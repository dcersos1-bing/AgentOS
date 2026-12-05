#include "internal.h"

#include <inttypes.h>
#include <stdlib.h>

static bool agent_runnable(agent_t *agent) {
    agent_state_t state = atomic_load_explicit(&agent->state, memory_order_acquire);
    bool paused = atomic_load_explicit(&agent->paused, memory_order_acquire);
    return (state == AGENT_READY || state == AGENT_CANCELLING) &&
           (!paused || state == AGENT_CANCELLING) &&
           !aos_state_terminal(state);
}

static agent_t *pop_from_list(agent_t **head, agent_t **tail) {
    agent_t *prev = NULL;
    agent_t *it = *head;
    while (it != NULL) {
        if (agent_runnable(it)) {
            if (prev == NULL) {
                *head = it->ready_next;
            } else {
                prev->ready_next = it->ready_next;
            }
            if (*tail == it) {
                *tail = prev;
            }
            it->ready_next = NULL;
            it->queued = false;
            if (g_rt.ready_count > 0) {
                g_rt.ready_count--;
            }
            atomic_store_explicit(&it->worker_holding, true, memory_order_seq_cst);
            atomic_store_explicit(&it->wakeup_pending, false, memory_order_seq_cst);
            return it;
        }
        prev = it;
        it = it->ready_next;
    }
    return NULL;
}

static agent_t *ready_pop(void) {
    pthread_mutex_lock(&g_rt.ready_lock);
    while (!g_rt.shutting_down) {
        agent_t *agent = NULL;
        if (g_rt.priority_scheduler) {
            for (size_t priority = 0; priority < 8 && agent == NULL; priority++) {
                agent = pop_from_list(&g_rt.ready_bucket_head[priority],
                                      &g_rt.ready_bucket_tail[priority]);
            }
        } else {
            agent = pop_from_list(&g_rt.ready_head, &g_rt.ready_tail);
        }
        if (agent != NULL) {
            pthread_mutex_unlock(&g_rt.ready_lock);
            return agent;
        }
        pthread_cond_wait(&g_rt.ready_cv, &g_rt.ready_lock);
    }
    pthread_mutex_unlock(&g_rt.ready_lock);
    return NULL;
}

void aos_yield(agent_t *self) {
    if (self == NULL || tls_worker == NULL) {
        return;
    }
#if AGENTOS_BACKEND_PTHREAD
    pthread_mutex_lock(&self->pt_lock);
    self->pt_turn = false;
    pthread_cond_signal(&self->pt_cv);
    while (!self->pt_turn && !self->pt_done) {
        pthread_cond_wait(&self->pt_cv, &self->pt_lock);
    }
    bool done = self->pt_done;
    worker_t *w = self->pt_worker;
    pthread_mutex_unlock(&self->pt_lock);
    if (done) {
        tls_agent = NULL;
        tls_worker = NULL;
        pthread_exit(NULL);
    }
    tls_worker = w;
    tls_agent = self;
#else
    aos_ctx_swap(&self->ctx, &self->active_worker->sched_ctx);
#endif
}

#if AGENTOS_BACKEND_PTHREAD
void *aos_pthread_agent_entry(void *raw) {
    agent_t *self = (agent_t *)raw;
    pthread_mutex_lock(&self->pt_lock);
    while (!self->pt_turn && !self->pt_done) {
        pthread_cond_wait(&self->pt_cv, &self->pt_lock);
    }
    if (self->pt_done) {
        pthread_mutex_unlock(&self->pt_lock);
        return NULL;
    }
    tls_worker = self->pt_worker;
    pthread_mutex_unlock(&self->pt_lock);

    tls_agent = self;
    if (atomic_load_explicit(&self->cancel_flag, memory_order_acquire)) {
        agent_log(self, "cancelled before entry");
        aos_mark_complete(self, (int)AGENT_ECANCELLED);
    } else {
        self->entry(self, self->arg);
        aos_mark_complete(self, 0);
    }
    tls_agent = NULL;
    tls_worker = NULL;

    pthread_mutex_lock(&self->pt_lock);
    self->pt_done = true;
    self->pt_turn = false;
    pthread_cond_signal(&self->pt_cv);
    pthread_mutex_unlock(&self->pt_lock);
    return NULL;
}
#endif

void aos_agent_trampoline(uintptr_t raw) {
    agent_t *self = (agent_t *)raw;
    tls_agent = self;
    if (atomic_load_explicit(&self->cancel_flag, memory_order_acquire)) {
        agent_log(self, "cancelled before entry");
        aos_mark_complete(self, (int)AGENT_ECANCELLED);
    } else {
        self->entry(self, self->arg);
        aos_mark_complete(self, 0);
    }
    tls_agent = NULL;
    aos_yield(self);
    abort();
}

static void dispatch_agent(worker_t *worker, agent_t *agent) {
    uint64_t start;
    uint64_t end;

    worker->current = agent;
    agent->active_worker = worker;
    tls_worker = worker;
    tls_agent = agent;

    pthread_mutex_lock(&agent->state_lock);
    agent_state_t pre_state = atomic_load_explicit(&agent->state, memory_order_acquire);
    if (aos_state_terminal(pre_state)) {
        if (agent->stack != NULL) {
            aos_free_stack(agent);
        }
        atomic_store_explicit(&agent->worker_holding, false, memory_order_seq_cst);
        pthread_mutex_unlock(&agent->state_lock);
        tls_agent = NULL;
        worker->current = NULL;
        return;
    }
    if (atomic_load_explicit(&agent->cancel_flag, memory_order_acquire)) {
        atomic_store_explicit(&agent->state, AGENT_CANCELLING, memory_order_release);
    } else {
        atomic_store_explicit(&agent->state, AGENT_RUNNING, memory_order_release);
    }
    pthread_mutex_unlock(&agent->state_lock);

    start = aos_now_ns();
    atomic_store_explicit(&agent->last_scheduled_ns, start, memory_order_release);
    atomic_store_explicit(&agent->preempt_pending, false, memory_order_release);
    if (g_rt.time_slice_ns != 0) {
        aos_timer_push(agent->id, start + g_rt.time_slice_ns);
    }
    uint64_t ready_since = atomic_load_explicit(&agent->ready_since_ns, memory_order_acquire);
    uint64_t sched_latency = ready_since == 0 ? 0 : start - ready_since;
    aos_note_sched_latency(agent, sched_latency);
    aos_log_event("schedule", ",\"id\":%u,\"worker\":%d,\"lat_ns\":%" PRIu64,
                  agent->id, worker->id, sched_latency);
#if AGENTOS_BACKEND_PTHREAD
    pthread_mutex_lock(&agent->pt_lock);
    agent->pt_worker = worker;
    agent->pt_turn = true;
    pthread_cond_signal(&agent->pt_cv);
    while (agent->pt_turn && !agent->pt_done) {
        pthread_cond_wait(&agent->pt_cv, &agent->pt_lock);
    }
    pthread_mutex_unlock(&agent->pt_lock);
#else
    aos_ctx_swap(&worker->sched_ctx, &agent->ctx);
#endif
    end = aos_now_ns();
    atomic_fetch_add_explicit(&agent->cpu_time_ns, end - start, memory_order_relaxed);

    tls_agent = NULL;
    worker->current = NULL;

    pthread_mutex_lock(&agent->state_lock);
    agent_state_t state = atomic_load_explicit(&agent->state, memory_order_acquire);
    bool requeue = atomic_exchange_explicit(&agent->wakeup_pending, false, memory_order_seq_cst);
    bool need_requeue = (state == AGENT_READY || state == AGENT_CANCELLING || requeue) &&
                        !aos_state_terminal(state);
    if (aos_state_terminal(state) && agent->stack != NULL) {
        aos_free_stack(agent);
    }
    if (need_requeue) {
        atomic_fetch_add_explicit(&agent->pins, 1, memory_order_acq_rel);
    }
    atomic_store_explicit(&agent->worker_holding, false, memory_order_seq_cst);
    pthread_mutex_unlock(&agent->state_lock);

    if (need_requeue) {
        aos_ready_push(agent);
        aos_unpin_agent(agent);
    }
}

static void *worker_main(void *arg) {
    worker_t *worker = arg;
    tls_worker = worker;
    tls_rt = worker->rt;
    while (true) {
        agent_t *agent = ready_pop();
        if (agent == NULL) {
            break;
        }
        dispatch_agent(worker, agent);
    }
    tls_worker = NULL;
    return NULL;
}

agentos_status_t aos_start_workers(void) {
    g_rt.workers = calloc((size_t)g_rt.worker_count, sizeof(*g_rt.workers));
    if (g_rt.workers == NULL) {
        return AGENT_ENOMEM;
    }
    for (int i = 0; i < g_rt.worker_count; i++) {
        g_rt.workers[i].id = i;
        g_rt.workers[i].rt = aos_current_rt();
        if (pthread_create(&g_rt.workers[i].thread, NULL, worker_main,
                           &g_rt.workers[i]) != 0) {
            g_rt.worker_count = i;
            g_rt.shutting_down = true;
            aos_join_workers();
            return AGENT_EINVAL;
        }
    }
    g_rt.workers_started = true;
    return AGENT_OK;
}

void aos_join_workers(void) {
    if (!g_rt.workers_started) {
        return;
    }
    for (int i = 0; i < g_rt.worker_count; i++) {
        pthread_join(g_rt.workers[i].thread, NULL);
    }
    g_rt.workers_started = false;
}

bool agent_should_yield(agent_t *self) {
    if (self == NULL) {
        return false;
    }
    return atomic_load_explicit(&self->preempt_pending, memory_order_acquire) ||
           atomic_load_explicit(&self->cancel_flag, memory_order_acquire);
}

void agent_yield(agent_t *self) {
    if (self == NULL || tls_agent != self) {
        return;
    }
    atomic_store_explicit(&self->preempt_pending, false, memory_order_release);
    pthread_mutex_lock(&self->state_lock);
    if (atomic_load_explicit(&self->state, memory_order_acquire) == AGENT_RUNNING) {
        atomic_store_explicit(&self->state, AGENT_READY, memory_order_release);
    }
    pthread_mutex_unlock(&self->state_lock);
    aos_yield(self);
}

agentos_status_t agent_sleep(agent_t *self, uint64_t ns) {
    if (self == NULL || tls_agent != self) {
        return AGENT_EINVAL;
    }
    if (agent_check_cancel(self) == AGENT_ECANCELLED) {
        return AGENT_ECANCELLED;
    }
    pthread_mutex_lock(&self->state_lock);
    uint64_t wake = aos_now_ns() + ns;
    self->wake_time_ns = wake;
    atomic_store_explicit(&self->state, AGENT_BLOCKED_SLEEP, memory_order_release);
    pthread_mutex_unlock(&self->state_lock);
    aos_timer_push(self->id, wake);
    aos_yield(self);
    return agent_check_cancel(self);
}

agentos_status_t agent_join(agent_t *self, uint32_t child_id, int *out_exit_code) {
    agent_t *child;
    if (self == NULL || tls_agent != self) {
        return AGENT_EINVAL;
    }
    if (agent_check_cancel(self) == AGENT_ECANCELLED) {
        return AGENT_ECANCELLED;
    }
    child = aos_pin_agent(child_id);
    if (child == NULL || child->parent != self) {
        aos_unpin_agent(child);
        return AGENT_ENOTFOUND;
    }
    while (true) {
        pthread_mutex_lock(&child->state_lock);
        agent_state_t child_state = atomic_load_explicit(&child->state, memory_order_acquire);
        if (aos_state_terminal(child_state)) {
            int code = child->exit_code;
            child->parent_joined = true;
            if (child_state == AGENT_ZOMBIE) {
                atomic_store_explicit(&child->state, AGENT_COMPLETED,
                                      memory_order_release);
            }
            pthread_mutex_unlock(&child->state_lock);
            aos_unpin_agent(child);
            if (out_exit_code != NULL) {
                *out_exit_code = code;
            }
            return AGENT_OK;
        }
        if (child->join_waiter != NULL && child->join_waiter != self) {
            pthread_mutex_unlock(&child->state_lock);
            aos_unpin_agent(child);
            return AGENT_EAGAIN;
        }
        child->join_waiter = self;
        pthread_mutex_unlock(&child->state_lock);

        pthread_mutex_lock(&self->state_lock);
        self->waiting_on_child = child_id;
        atomic_store_explicit(&self->state, AGENT_BLOCKED_JOIN, memory_order_release);
        pthread_mutex_unlock(&self->state_lock);
        aos_yield(self);
        if (agent_check_cancel(self) == AGENT_ECANCELLED) {
            pthread_mutex_lock(&child->state_lock);
            if (child->join_waiter == self) {
                child->join_waiter = NULL;
            }
            pthread_mutex_unlock(&child->state_lock);
            aos_unpin_agent(child);
            return AGENT_ECANCELLED;
        }
    }
}
