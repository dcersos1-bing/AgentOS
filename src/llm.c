#include "internal.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

_Thread_local const _Atomic bool *tls_io_cancel_flag = NULL;

bool aos_io_cancelled(void) {
    return tls_io_cancel_flag != NULL &&
           atomic_load_explicit(tls_io_cancel_flag, memory_order_acquire);
}

static void free_io_req(llm_io_req_t *req) {
    if (req == NULL) {
        return;
    }
    free(req->prompt_copy);
    free(req->out_buf);
    free(req);
}

static void *llm_io_main(void *arg) {
    tls_rt = (agentos_runtime_t *)arg;
    while (true) {
        llm_io_req_t *req = NULL;

        pthread_mutex_lock(&g_rt.io_lock);
        while (g_rt.io_head == NULL && !g_rt.shutting_down) {
            pthread_cond_wait(&g_rt.io_cv, &g_rt.io_lock);
        }
        if (g_rt.io_head != NULL) {
            req = g_rt.io_head;
            g_rt.io_head = req->next;
            if (g_rt.io_head == NULL) {
                g_rt.io_tail = NULL;
            }
            req->next = NULL;
        } else if (g_rt.shutting_down) {
            pthread_mutex_unlock(&g_rt.io_lock);
            break;
        }
        pthread_mutex_unlock(&g_rt.io_lock);

        if (req == NULL) {
            continue;
        }

        agent_t *agent = req->agent;
        tls_io_cancel_flag = &agent->cancel_flag;
        if (!aos_io_cancelled()) {
            req->rc = req->provider->generate(req->provider->ctx,
                                              req->prompt_copy,
                                              req->out_buf,
                                              req->out_cap,
                                              &req->stats);
        } else {
            req->rc = -1;
        }
        tls_io_cancel_flag = NULL;

        bool should_free = false;
        pthread_mutex_lock(&g_rt.io_lock);
        req->done = true;
        should_free = req->detached;
        pthread_mutex_unlock(&g_rt.io_lock);

        pthread_mutex_lock(&agent->state_lock);
        agent_state_t state = atomic_load_explicit(&agent->state, memory_order_acquire);
        if (state == AGENT_BLOCKED_IO) {
            atomic_store_explicit(&agent->state, AGENT_READY, memory_order_release);
            pthread_mutex_unlock(&agent->state_lock);
            aos_ready_push(agent);
        } else {
            pthread_mutex_unlock(&agent->state_lock);
        }

        aos_unpin_agent(agent);
        if (should_free) {
            free_io_req(req);
        }
    }
    return NULL;
}

agentos_status_t aos_io_start(void) {
    if (pthread_create(&g_rt.io_thread, NULL, llm_io_main, aos_current_rt()) != 0) {
        return AGENT_EINVAL;
    }
    g_rt.io_started = true;
    return AGENT_OK;
}

void aos_io_stop(void) {
    if (!g_rt.io_started) {
        return;
    }
    pthread_mutex_lock(&g_rt.io_lock);
    pthread_cond_broadcast(&g_rt.io_cv);
    pthread_mutex_unlock(&g_rt.io_lock);
    pthread_join(g_rt.io_thread, NULL);
    g_rt.io_started = false;

    pthread_mutex_lock(&g_rt.io_lock);
    llm_io_req_t *it = g_rt.io_head;
    g_rt.io_head = NULL;
    g_rt.io_tail = NULL;
    pthread_mutex_unlock(&g_rt.io_lock);
    while (it != NULL) {
        llm_io_req_t *next = it->next;
        aos_unpin_agent(it->agent);
        free_io_req(it);
        it = next;
    }
}

agentos_status_t agent_llm_generate(agent_t *self,
                                    const char *prompt,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len,
                                    llm_stats_t *out_stats) {
    llm_provider_t *provider = g_rt.llm_provider;
    llm_stats_t stats;
    uint64_t start;

    if (self == NULL || tls_agent != self || prompt == NULL || out == NULL || out_cap == 0 ||
        provider == NULL || provider->generate == NULL) {
        return AGENT_EINVAL;
    }
    if (agent_check_cancel(self) == AGENT_ECANCELLED) {
        return AGENT_ECANCELLED;
    }

    memset(&stats, 0, sizeof(stats));
    start = aos_now_ns();

    bool is_mock = provider->name != NULL && strcmp(provider->name, "mock") == 0;
    if (is_mock) {
        uint64_t latency = aos_llm_latency_ns(provider);
        agentos_status_t rc = agent_sleep(self, latency);
        if (rc == AGENT_ECANCELLED) {
            return rc;
        }
        if (provider->generate(provider->ctx, prompt, out, out_cap, &stats) != 0) {
            return AGENT_ELLM;
        }
    } else {
        llm_io_req_t *req = calloc(1, sizeof(*req));
        size_t prompt_len = strlen(prompt);
        if (req == NULL) {
            return AGENT_ENOMEM;
        }
        req->prompt_copy = malloc(prompt_len + 1u);
        req->out_buf = calloc(1, out_cap);
        if (req->prompt_copy == NULL || req->out_buf == NULL) {
            free_io_req(req);
            return AGENT_ENOMEM;
        }
        memcpy(req->prompt_copy, prompt, prompt_len + 1u);
        req->agent = self;
        req->provider = provider;
        req->out_cap = out_cap;
        req->rc = -1;

        atomic_fetch_add_explicit(&self->pins, 1, memory_order_acq_rel);

        pthread_mutex_lock(&self->state_lock);
        atomic_store_explicit(&self->state, AGENT_BLOCKED_IO, memory_order_release);
        pthread_mutex_unlock(&self->state_lock);

        pthread_mutex_lock(&g_rt.io_lock);
        if (g_rt.io_tail == NULL) {
            g_rt.io_head = req;
            g_rt.io_tail = req;
        } else {
            g_rt.io_tail->next = req;
            g_rt.io_tail = req;
        }
        pthread_cond_signal(&g_rt.io_cv);
        pthread_mutex_unlock(&g_rt.io_lock);

        while (true) {
            aos_yield(self);
            bool finished = false;
            pthread_mutex_lock(&g_rt.io_lock);
            finished = req->done;
            if (!finished && agent_check_cancel(self) == AGENT_ECANCELLED) {
                req->detached = true;
                pthread_mutex_unlock(&g_rt.io_lock);
                return AGENT_ECANCELLED;
            }
            pthread_mutex_unlock(&g_rt.io_lock);
            if (finished) {
                break;
            }
            if (agent_check_cancel(self) == AGENT_ECANCELLED) {
                free_io_req(req);
                return AGENT_ECANCELLED;
            }
            pthread_mutex_lock(&self->state_lock);
            if (!aos_state_terminal(atomic_load_explicit(&self->state, memory_order_acquire))) {
                atomic_store_explicit(&self->state, AGENT_BLOCKED_IO, memory_order_release);
            }
            pthread_mutex_unlock(&self->state_lock);
        }

        int gen_rc = req->rc;
        stats = req->stats;
        if (gen_rc == 0) {
            memcpy(out, req->out_buf, out_cap);
            out[out_cap - 1] = '\0';
        }
        free_io_req(req);

        if (agent_check_cancel(self) == AGENT_ECANCELLED) {
            return AGENT_ECANCELLED;
        }
        if (gen_rc != 0) {
            return AGENT_ELLM;
        }
    }

    stats.latency_ns = aos_now_ns() - start;
    if (out_len != NULL) {
        *out_len = strnlen(out, out_cap);
    }
    if (out_stats != NULL) {
        *out_stats = stats;
    }
    atomic_fetch_add_explicit(&self->tool_call_count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&self->tool_call_total_ns, stats.latency_ns,
                              memory_order_relaxed);
    aos_log_event("llm", ",\"id\":%u,\"provider\":\"%s\",\"lat_ns\":%" PRIu64,
                  self->id, provider->name != NULL ? provider->name : "custom",
                  stats.latency_ns);
    return AGENT_OK;
}
