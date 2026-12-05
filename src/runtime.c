#include "internal.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <unistd.h>

agentos_runtime_t *g_default_rt = NULL;
_Thread_local agentos_runtime_t *tls_rt = NULL;
_Thread_local worker_t *tls_worker;
_Thread_local agent_t *tls_agent;

typedef struct alloc_header {
    size_t size;
} alloc_header_t;

static void config_string(char *dst, size_t cap, const char *src) {
    if (cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, cap, "%s", src);
}

static int default_worker_count(void) {
    long n = get_nprocs();
    if (n < 1) {
        return 1;
    }
    if (n > 4) {
        return 4;
    }
    return (int)n;
}

static llm_provider_t *provider_from_env(void) {
    const char *name = getenv("AGENTOS_LLM");
    if (name == NULL || name[0] == '\0' || strcmp(name, "mock") == 0) {
        return llm_mock_new(NULL);
    }
    if (strcmp(name, "ollama") == 0) {
        return llm_ollama_new(getenv("OLLAMA_HOST"), getenv("OLLAMA_MODEL"));
    }
    if (strcmp(name, "anthropic") == 0) {
        return llm_anthropic_new(getenv("ANTHROPIC_API_KEY"), getenv("ANTHROPIC_MODEL"));
    }
    if (strcmp(name, "openai") == 0) {
        return llm_openai_new(getenv("OPENAI_API_KEY"), getenv("OPENAI_MODEL"));
    }
    return llm_mock_new(NULL);
}

void *aos_malloc(size_t size) {
    if (tls_agent != NULL && tls_agent->memory_limit_bytes != 0) {
        size_t allocated = atomic_load_explicit(&tls_agent->bytes_allocated, memory_order_relaxed);
        size_t freed = atomic_load_explicit(&tls_agent->bytes_freed, memory_order_relaxed);
        size_t live = allocated > freed ? allocated - freed : 0;
        if (size > tls_agent->memory_limit_bytes ||
            live + size > tls_agent->memory_limit_bytes) {
            return NULL;
        }
    }
    alloc_header_t *hdr = malloc(sizeof(*hdr) + size);
    if (hdr == NULL) {
        return NULL;
    }
    hdr->size = size;
    if (tls_agent != NULL) {
        atomic_fetch_add_explicit(&tls_agent->bytes_allocated, size, memory_order_relaxed);
    }
    return hdr + 1;
}

void aos_free(void *ptr) {
    if (ptr == NULL) {
        return;
    }
    alloc_header_t *hdr = ((alloc_header_t *)ptr) - 1;
    if (tls_agent != NULL) {
        atomic_fetch_add_explicit(&tls_agent->bytes_freed, hdr->size, memory_order_relaxed);
    }
    free(hdr);
}

void *agent_alloc(agent_t *self, size_t size) {
    if (self == NULL || tls_agent != self) {
        return NULL;
    }
    return aos_malloc(size);
}

void *agent_calloc(agent_t *self, size_t count, size_t size) {
    if (self == NULL || tls_agent != self ||
        (count != 0 && size > SIZE_MAX / count)) {
        return NULL;
    }
    size_t total = count * size;
    void *ptr = aos_malloc(total);
    if (ptr != NULL) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void agent_free(agent_t *self, void *ptr) {
    if (self == NULL || tls_agent != self) {
        return;
    }
    aos_free(ptr);
}

bool aos_state_terminal(agent_state_t state) {
    return state == AGENT_COMPLETED || state == AGENT_ZOMBIE;
}

#if AGENTOS_METER
static void atomic_max_u64(_Atomic uint64_t *target, uint64_t value) {
    uint64_t old = atomic_load_explicit(target, memory_order_relaxed);
    while (value > old &&
           !atomic_compare_exchange_weak_explicit(target, &old, value,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed)) {
    }
}
#endif

void aos_note_sched_latency(agent_t *agent, uint64_t latency_ns) {
#if AGENTOS_METER
    if (agent != NULL) {
        atomic_fetch_add_explicit(&agent->schedule_count, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&agent->schedule_wait_total_ns, latency_ns,
                                  memory_order_relaxed);
        atomic_max_u64(&agent->schedule_wait_max_ns, latency_ns);
    }
    atomic_fetch_add_explicit(&g_rt.sched_latency_events, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_rt.sched_latency_total_ns, latency_ns,
                              memory_order_relaxed);
    atomic_max_u64(&g_rt.sched_latency_max_ns, latency_ns);
#else
    (void)agent;
    (void)latency_ns;
#endif
}

void aos_note_mailbox_wait(agent_t *agent, uint64_t wait_ns) {
#if AGENTOS_METER
    if (agent != NULL) {
        atomic_fetch_add_explicit(&agent->mailbox_lock_wait_ns, wait_ns,
                                  memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&g_rt.mailbox_lock_events, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_rt.mailbox_lock_wait_ns, wait_ns,
                              memory_order_relaxed);
#else
    (void)agent;
    (void)wait_ns;
#endif
}

static size_t registry_hash(uint32_t id, size_t cap) {
    return ((size_t)id * 2654435761u) & (cap - 1u);
}

static void registry_rehash_locked(size_t new_cap) {
    agent_t **buckets = calloc(new_cap, sizeof(*buckets));
    if (buckets == NULL) {
        return;
    }
    for (agent_t *it = g_rt.agents; it != NULL; it = it->reg_next) {
        size_t idx = registry_hash(it->id, new_cap);
        it->hash_next = buckets[idx];
        buckets[idx] = it;
    }
    free(g_rt.reg_buckets);
    g_rt.reg_buckets = buckets;
    g_rt.reg_bucket_cap = new_cap;
}

static void registry_insert_locked(agent_t *agent) {
    if (g_rt.reg_bucket_cap == 0) {
        registry_rehash_locked(256);
    } else if ((g_rt.reg_count + 1u) * 4u >= g_rt.reg_bucket_cap * 3u) {
        registry_rehash_locked(g_rt.reg_bucket_cap * 2u);
    }
    agent->reg_next = g_rt.agents;
    g_rt.agents = agent;
    if (g_rt.reg_buckets != NULL && g_rt.reg_bucket_cap != 0) {
        size_t idx = registry_hash(agent->id, g_rt.reg_bucket_cap);
        agent->hash_next = g_rt.reg_buckets[idx];
        g_rt.reg_buckets[idx] = agent;
    }
    g_rt.reg_count++;
    g_rt.live_agents++;
}

void aos_registry_remove_locked(agent_t *agent) {
    agent_t *prev = NULL;
    agent_t *it = g_rt.agents;
    while (it != NULL) {
        if (it == agent) {
            if (prev == NULL) {
                g_rt.agents = it->reg_next;
            } else {
                prev->reg_next = it->reg_next;
            }
            it->reg_next = NULL;
            break;
        }
        prev = it;
        it = it->reg_next;
    }
    if (g_rt.reg_buckets != NULL && g_rt.reg_bucket_cap != 0) {
        size_t idx = registry_hash(agent->id, g_rt.reg_bucket_cap);
        agent_t *hprev = NULL;
        agent_t *hit = g_rt.reg_buckets[idx];
        while (hit != NULL) {
            if (hit == agent) {
                if (hprev == NULL) {
                    g_rt.reg_buckets[idx] = hit->hash_next;
                } else {
                    hprev->hash_next = hit->hash_next;
                }
                hit->hash_next = NULL;
                break;
            }
            hprev = hit;
            hit = hit->hash_next;
        }
    }
    if (g_rt.reg_count > 0) {
        g_rt.reg_count--;
    }
}

agent_t *aos_find_agent_locked(uint32_t id) {
    if (g_rt.reg_buckets != NULL && g_rt.reg_bucket_cap != 0) {
        size_t idx = registry_hash(id, g_rt.reg_bucket_cap);
        for (agent_t *it = g_rt.reg_buckets[idx]; it != NULL; it = it->hash_next) {
            if (it->id == id) {
                return it;
            }
        }
        return NULL;
    }
    for (agent_t *it = g_rt.agents; it != NULL; it = it->reg_next) {
        if (it->id == id) {
            return it;
        }
    }
    return NULL;
}

agent_t *aos_find_agent(uint32_t id) {
    pthread_mutex_lock(&g_rt.registry_lock);
    agent_t *agent = aos_find_agent_locked(id);
    pthread_mutex_unlock(&g_rt.registry_lock);
    return agent;
}

agent_t *aos_pin_agent(uint32_t id) {
    pthread_mutex_lock(&g_rt.registry_lock);
    agent_t *agent = aos_find_agent_locked(id);
    if (agent != NULL) {
        atomic_fetch_add_explicit(&agent->pins, 1, memory_order_acq_rel);
    }
    pthread_mutex_unlock(&g_rt.registry_lock);
    return agent;
}

void aos_unpin_agent(agent_t *agent) {
    if (agent != NULL) {
        atomic_fetch_sub_explicit(&agent->pins, 1, memory_order_acq_rel);
    }
}

void aos_ready_push(agent_t *agent) {
    if (agent == NULL) {
        return;
    }
    pthread_mutex_lock(&g_rt.ready_lock);
    if (atomic_load_explicit(&agent->worker_holding, memory_order_acquire)) {
        atomic_store_explicit(&agent->wakeup_pending, true, memory_order_seq_cst);
        if (atomic_load_explicit(&agent->worker_holding, memory_order_seq_cst)) {
            pthread_mutex_unlock(&g_rt.ready_lock);
            return;
        }
    }
    agent_state_t state = atomic_load_explicit(&agent->state, memory_order_acquire);
    if (!agent->queued && !aos_state_terminal(state)) {
        agent->ready_next = NULL;
        agent->queued = true;
        g_rt.ready_count++;
        atomic_store_explicit(&agent->ready_since_ns, aos_now_ns(), memory_order_release);
        if (g_rt.priority_scheduler) {
            uint8_t priority = agent->priority <= 7 ? agent->priority : 4;
            if (g_rt.ready_bucket_tail[priority] == NULL) {
                g_rt.ready_bucket_head[priority] = agent;
                g_rt.ready_bucket_tail[priority] = agent;
            } else {
                g_rt.ready_bucket_tail[priority]->ready_next = agent;
                g_rt.ready_bucket_tail[priority] = agent;
            }
        } else if (g_rt.ready_tail == NULL) {
            g_rt.ready_head = agent;
            g_rt.ready_tail = agent;
        } else {
            g_rt.ready_tail->ready_next = agent;
            g_rt.ready_tail = agent;
        }
    }
    pthread_cond_broadcast(&g_rt.ready_cv);
    pthread_mutex_unlock(&g_rt.ready_lock);
}

void aos_wake_joiner(agent_t *agent) {
    agent_t *waiter = NULL;
    pthread_mutex_lock(&agent->state_lock);
    waiter = agent->join_waiter;
    agent->join_waiter = NULL;
    pthread_mutex_unlock(&agent->state_lock);

    if (waiter == NULL) {
        return;
    }
    pthread_mutex_lock(&waiter->state_lock);
    if (!aos_state_terminal(atomic_load_explicit(&waiter->state, memory_order_acquire))) {
        atomic_store_explicit(&waiter->state, AGENT_READY, memory_order_release);
        waiter->waiting_on_child = 0;
    }
    pthread_mutex_unlock(&waiter->state_lock);
    aos_ready_push(waiter);
}

static bool mark_complete_internal(agent_t *agent, int exit_code, bool only_if_inactive) {
    bool transitioned = false;

    if (agent == NULL) {
        return false;
    }

    pthread_mutex_lock(&agent->state_lock);
    agent_state_t state = atomic_load_explicit(&agent->state, memory_order_acquire);
    bool active = (state == AGENT_RUNNING ||
                   atomic_load_explicit(&agent->worker_holding, memory_order_acquire));
    if (!aos_state_terminal(state) && (!only_if_inactive || !active)) {
        agent_state_t final_state =
            agent->parent != NULL && agent->cancel_policy != CANCEL_DETACH &&
                    !agent->parent_joined
                ? AGENT_ZOMBIE
                : AGENT_COMPLETED;
        atomic_store_explicit(&agent->state, final_state, memory_order_release);
        agent->exit_code = exit_code;
        transitioned = true;
    }
    pthread_mutex_unlock(&agent->state_lock);

    if (!transitioned) {
        return false;
    }

    pthread_mutex_lock(&agent->state_lock);
    if (!atomic_load_explicit(&agent->worker_holding, memory_order_acquire) &&
        agent->stack != NULL) {
        aos_free_stack(agent);
    }
    pthread_mutex_unlock(&agent->state_lock);

    aos_mailbox_clear_waiter(agent);
    aos_wake_joiner(agent);
    aos_log_event("complete",
                  ",\"id\":%u,\"cpu_ns\":%" PRIu64 ",\"msgs_sent\":%u,\"msgs_recv\":%u",
                  agent->id,
                  atomic_load_explicit(&agent->cpu_time_ns, memory_order_relaxed),
                  atomic_load_explicit(&agent->messages_sent, memory_order_relaxed),
                  atomic_load_explicit(&agent->messages_recv, memory_order_relaxed));

    pthread_mutex_lock(&g_rt.registry_lock);
    if (g_rt.live_agents > 0) {
        g_rt.live_agents--;
    }
    pthread_cond_broadcast(&g_rt.empty_cv);
    pthread_mutex_unlock(&g_rt.registry_lock);
    return true;
}

void aos_mark_complete(agent_t *agent, int exit_code) {
    (void)mark_complete_internal(agent, exit_code, false);
}

bool aos_mark_complete_if_inactive(agent_t *agent, int exit_code) {
    return mark_complete_internal(agent, exit_code, true);
}

void aos_timer_push(uint32_t agent_id, uint64_t wake_time_ns) {
    pthread_mutex_lock(&g_rt.timer_lock);
    if (g_rt.timer_len == g_rt.timer_cap) {
        size_t new_cap = g_rt.timer_cap == 0 ? 64u : g_rt.timer_cap * 2u;
        timer_entry_t *grown = realloc(g_rt.timer_heap, new_cap * sizeof(*grown));
        if (grown == NULL) {
            pthread_mutex_unlock(&g_rt.timer_lock);
            return;
        }
        g_rt.timer_heap = grown;
        g_rt.timer_cap = new_cap;
    }
    size_t idx = g_rt.timer_len++;
    g_rt.timer_heap[idx].wake_time_ns = wake_time_ns;
    g_rt.timer_heap[idx].agent_id = agent_id;
    while (idx > 0) {
        size_t parent = (idx - 1u) / 2u;
        if (g_rt.timer_heap[parent].wake_time_ns <= g_rt.timer_heap[idx].wake_time_ns) {
            break;
        }
        timer_entry_t tmp = g_rt.timer_heap[parent];
        g_rt.timer_heap[parent] = g_rt.timer_heap[idx];
        g_rt.timer_heap[idx] = tmp;
        idx = parent;
    }
    if (idx == 0) {
        pthread_cond_signal(&g_rt.timer_cv);
    }
    pthread_mutex_unlock(&g_rt.timer_lock);
}

static timer_entry_t timer_pop_locked(void) {
    timer_entry_t top = g_rt.timer_heap[0];
    g_rt.timer_len--;
    if (g_rt.timer_len > 0) {
        g_rt.timer_heap[0] = g_rt.timer_heap[g_rt.timer_len];
        size_t idx = 0;
        while (true) {
            size_t left = idx * 2u + 1u;
            size_t right = left + 1u;
            size_t smallest = idx;
            if (left < g_rt.timer_len &&
                g_rt.timer_heap[left].wake_time_ns < g_rt.timer_heap[smallest].wake_time_ns) {
                smallest = left;
            }
            if (right < g_rt.timer_len &&
                g_rt.timer_heap[right].wake_time_ns < g_rt.timer_heap[smallest].wake_time_ns) {
                smallest = right;
            }
            if (smallest == idx) {
                break;
            }
            timer_entry_t tmp = g_rt.timer_heap[idx];
            g_rt.timer_heap[idx] = g_rt.timer_heap[smallest];
            g_rt.timer_heap[smallest] = tmp;
            idx = smallest;
        }
    }
    return top;
}

static void *timer_main(void *arg) {
    tls_rt = (agentos_runtime_t *)arg;
    pthread_mutex_lock(&g_rt.timer_lock);
    while (!g_rt.shutting_down) {
        if (g_rt.timer_len == 0) {
            pthread_cond_wait(&g_rt.timer_cv, &g_rt.timer_lock);
            continue;
        }
        uint64_t now = aos_now_ns();
        timer_entry_t top = g_rt.timer_heap[0];
        if (top.wake_time_ns <= now) {
            (void)timer_pop_locked();
            pthread_mutex_unlock(&g_rt.timer_lock);
            agent_t *agent = aos_pin_agent(top.agent_id);
            if (agent != NULL) {
                pthread_mutex_lock(&agent->state_lock);
                agent_state_t state = atomic_load_explicit(&agent->state, memory_order_acquire);
                if (state == AGENT_BLOCKED_SLEEP && agent->wake_time_ns <= now) {
                    atomic_store_explicit(&agent->state, AGENT_READY, memory_order_release);
                    pthread_mutex_unlock(&agent->state_lock);
                    aos_ready_push(agent);
                } else if (state == AGENT_RUNNING && g_rt.time_slice_ns != 0) {
                    uint64_t last = atomic_load_explicit(&agent->last_scheduled_ns,
                                                         memory_order_acquire);
                    bool should_warn = last != 0 && now >= last &&
                                       (now - last) >= g_rt.time_slice_ns &&
                                       !atomic_exchange_explicit(&agent->preempt_pending, true,
                                                                 memory_order_acq_rel);
                    pthread_mutex_unlock(&agent->state_lock);
                    if (should_warn) {
                        aos_log_event("preempt_warn", ",\"id\":%u", agent->id);
                    }
                } else {
                    pthread_mutex_unlock(&agent->state_lock);
                }
                aos_unpin_agent(agent);
            }
            pthread_mutex_lock(&g_rt.timer_lock);
        } else {
            struct timespec ts;
            ts.tv_sec = (time_t)(top.wake_time_ns / 1000000000ull);
            ts.tv_nsec = (long)(top.wake_time_ns % 1000000000ull);
            pthread_cond_timedwait(&g_rt.timer_cv, &g_rt.timer_lock, &ts);
        }
    }
    pthread_mutex_unlock(&g_rt.timer_lock);
    return NULL;
}

#if !AGENTOS_BACKEND_PTHREAD
static bool alloc_agent_stack(agent_t *agent) {
    long page_raw = sysconf(_SC_PAGESIZE);
    size_t page_size = page_raw > 0 ? (size_t)page_raw : 4096u;
    size_t aligned = ((agent->stack_size + page_size - 1u) / page_size) * page_size;
    if (aligned == 0) {
        aligned = page_size;
    }
    size_t total = page_size + aligned;
    void *base = mmap(NULL, total, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        return false;
    }
    if (mprotect(base, page_size, PROT_NONE) != 0) {
        munmap(base, total);
        return false;
    }
    agent->stack_alloc_base = base;
    agent->stack_alloc_size = total;
    agent->stack = (char *)base + page_size;
    agent->stack_size = aligned;
    return true;
}
#endif

void aos_free_stack(agent_t *agent) {
    if (agent != NULL && agent->stack_alloc_base != NULL) {
        munmap(agent->stack_alloc_base, agent->stack_alloc_size);
        agent->stack_alloc_base = NULL;
        agent->stack_alloc_size = 0;
        agent->stack = NULL;
    }
}

void aos_free_agent(agent_t *agent) {
    if (agent == NULL) {
        return;
    }
#if AGENTOS_BACKEND_PTHREAD
    if (agent->pt_started) {
        pthread_mutex_lock(&agent->pt_lock);
        agent->pt_done = true;
        pthread_cond_signal(&agent->pt_cv);
        pthread_mutex_unlock(&agent->pt_lock);
        pthread_join(agent->pt_thread, NULL);
    }
    pthread_mutex_destroy(&agent->pt_lock);
    pthread_cond_destroy(&agent->pt_cv);
#endif
    aos_free_stack(agent);
    aos_mailbox_destroy(&agent->mailbox);
    pthread_mutex_destroy(&agent->state_lock);
    pthread_mutex_destroy(&agent->children_lock);
    free(agent);
}

agentos_status_t agentos_create(const agentos_config_t *cfg,
                                agentos_runtime_t **out_rt) {
    agentos_runtime_t *rt;
    agentos_runtime_t *prev_rt;

    if (out_rt == NULL) {
        return AGENT_EINVAL;
    }
    rt = calloc(1, sizeof(*rt));
    if (rt == NULL) {
        return AGENT_ENOMEM;
    }
    prev_rt = tls_rt;
    tls_rt = rt;

    pthread_mutex_init(&g_rt.registry_lock, NULL);
    pthread_mutex_init(&g_rt.ready_lock, NULL);
    pthread_mutex_init(&g_rt.log_lock, NULL);
    pthread_mutex_init(&g_rt.meter_lock, NULL);
    pthread_mutex_init(&g_rt.timer_lock, NULL);
    pthread_mutex_init(&g_rt.io_lock, NULL);
    pthread_cond_init(&g_rt.ready_cv, NULL);
    pthread_cond_init(&g_rt.log_cv, NULL);
    pthread_cond_init(&g_rt.log_space_cv, NULL);
    pthread_cond_init(&g_rt.io_cv, NULL);
    {
        pthread_condattr_t cattr;
        pthread_condattr_init(&cattr);
        pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
        pthread_cond_init(&g_rt.timer_cv, &cattr);
        pthread_cond_init(&g_rt.empty_cv, &cattr);
        pthread_condattr_destroy(&cattr);
    }

    g_rt.default_stack_size = cfg != NULL && cfg->default_stack_size != 0
                                  ? cfg->default_stack_size
                                  : AGENTOS_DEFAULT_STACK;
    g_rt.default_mailbox_cap = cfg != NULL && cfg->default_mailbox_cap != 0
                                   ? cfg->default_mailbox_cap
                                   : AGENTOS_DEFAULT_MAILBOX;
    g_rt.log_cap = cfg != NULL && cfg->default_log_buffer != 0
                       ? cfg->default_log_buffer
                       : AGENTOS_DEFAULT_LOG_BUFFER;
    g_rt.worker_count = cfg != NULL && cfg->worker_count > 0
                            ? cfg->worker_count
                            : default_worker_count();
    if (g_rt.worker_count > 256) {
        g_rt.worker_count = 256;
    }
    g_rt.priority_scheduler = cfg != NULL && cfg->priority_scheduler;
    g_rt.time_slice_ns = cfg != NULL ? cfg->time_slice_ns : 0;
    g_rt.log_backpressure = cfg != NULL ? cfg->log_backpressure : LOG_DROP_NEWEST;

    config_string(g_rt.log_path, sizeof(g_rt.log_path),
                  cfg != NULL && cfg->log_path != NULL ? cfg->log_path : AGENTOS_DEFAULT_LOG);
    config_string(g_rt.meter_csv_path, sizeof(g_rt.meter_csv_path),
                  cfg != NULL ? cfg->meter_csv_path : NULL);

    g_rt.log_file = fopen(g_rt.log_path, "w");
    if (g_rt.log_file == NULL) {
        tls_rt = prev_rt;
        free(rt);
        return AGENT_EINVAL;
    }
    if (aos_log_start() != AGENT_OK) {
        fclose(g_rt.log_file);
        g_rt.log_file = NULL;
        tls_rt = prev_rt;
        free(rt);
        return AGENT_EINVAL;
    }

    if (g_rt.meter_csv_path[0] != '\0') {
        g_rt.meter_file = fopen(g_rt.meter_csv_path, "w");
        if (g_rt.meter_file == NULL) {
            aos_log_stop();
            fclose(g_rt.log_file);
            g_rt.log_file = NULL;
            tls_rt = prev_rt;
            free(rt);
            return AGENT_EINVAL;
        }
    }

    if (cfg != NULL && cfg->llm_provider != NULL) {
        g_rt.llm_provider = cfg->llm_provider;
    } else {
        g_rt.llm_provider = provider_from_env();
        g_rt.owns_llm_provider = true;
        if (g_rt.llm_provider == NULL) {
            tls_rt = prev_rt;
            free(rt);
            return AGENT_ENOMEM;
        }
    }

    g_rt.next_id = 1;
    g_rt.initialized = true;
    aos_log_event("runtime_init", ",\"workers\":%d", g_rt.worker_count);

    agentos_status_t rc = aos_start_workers();
    if (rc != AGENT_OK) {
        tls_rt = prev_rt;
        return rc;
    }
    if (pthread_create(&g_rt.timer_thread, NULL, timer_main, rt) == 0) {
        g_rt.timer_started = true;
    }
    rc = aos_io_start();
    if (rc != AGENT_OK) {
        tls_rt = prev_rt;
        return rc;
    }
    if (g_rt.meter_file != NULL) {
        rc = aos_meter_start();
        if (rc != AGENT_OK) {
            tls_rt = prev_rt;
            return rc;
        }
    }
    *out_rt = rt;
    tls_rt = prev_rt;
    return AGENT_OK;
}

agentos_status_t agentos_init(const agentos_config_t *cfg) {
    if (g_default_rt != NULL) {
        agentos_shutdown();
    }
    return agentos_create(cfg, &g_default_rt);
}

agentos_status_t agent_spawn_rt(agentos_runtime_t *rt,
                                agent_t *parent,
                                const agent_spawn_args_t *args,
                                uint32_t *out_id) {
    agent_t *agent;
    size_t mailbox_cap;
    agentos_runtime_t *prev_rt;

    if (rt == NULL || !rt->initialized || rt->shutting_down) {
        return AGENT_ESHUTDOWN;
    }
    if (args == NULL || args->entry == NULL || out_id == NULL) {
        return AGENT_EINVAL;
    }

    prev_rt = tls_rt;
    tls_rt = rt;

    agent = calloc(1, sizeof(*agent));
    if (agent == NULL) {
        tls_rt = prev_rt;
        return AGENT_ENOMEM;
    }
    agent->rt = rt;
    pthread_mutex_init(&agent->state_lock, NULL);
    pthread_mutex_init(&agent->children_lock, NULL);
    atomic_store(&agent->state, AGENT_READY);
    atomic_store(&agent->paused, false);
    atomic_store(&agent->cancel_flag, false);
    atomic_store(&agent->kill_flag, false);
    agent->entry = args->entry;
    agent->arg = args->arg;
    agent->priority = args->priority <= 7 ? args->priority : 4;
    agent->cancel_policy = args->cancel_policy;
    agent->stack_size = args->stack_size != 0 ? args->stack_size : g_rt.default_stack_size;
    agent->memory_limit_bytes = args->memory_limit_bytes;
    agent->spawn_time_ns = aos_now_ns();
    snprintf(agent->name, sizeof(agent->name), "%s",
             args->name != NULL ? args->name : "agent");

    mailbox_cap = args->mailbox_capacity != 0 ? args->mailbox_capacity
                                              : g_rt.default_mailbox_cap;
    if (aos_mailbox_init(&agent->mailbox, mailbox_cap) != AGENT_OK) {
        aos_free_agent(agent);
        tls_rt = prev_rt;
        return AGENT_ENOMEM;
    }

#if !AGENTOS_BACKEND_PTHREAD
    if (!alloc_agent_stack(agent)) {
        aos_free_agent(agent);
        tls_rt = prev_rt;
        return AGENT_ENOMEM;
    }
    if (aos_ctx_init(&agent->ctx, agent->stack, agent->stack_size,
                     aos_agent_trampoline, (uintptr_t)agent) != 0) {
        aos_free_agent(agent);
        tls_rt = prev_rt;
        return AGENT_EINVAL;
    }
#else
    pthread_mutex_init(&agent->pt_lock, NULL);
    pthread_cond_init(&agent->pt_cv, NULL);
    if (pthread_create(&agent->pt_thread, NULL, aos_pthread_agent_entry, agent) != 0) {
        aos_free_agent(agent);
        tls_rt = prev_rt;
        return AGENT_EINVAL;
    }
    agent->pt_started = true;
#endif

    pthread_mutex_lock(&g_rt.registry_lock);
    agent->id = g_rt.next_id++;
    agent->gen = 1;
    if (parent != NULL) {
        agent->parent = parent;
        agent->parent_id = parent->id;
        pthread_mutex_lock(&parent->children_lock);
        agent->next_sibling = parent->first_child;
        parent->first_child = agent;
        pthread_mutex_unlock(&parent->children_lock);
    }
    registry_insert_locked(agent);
    pthread_mutex_unlock(&g_rt.registry_lock);

    *out_id = agent->id;
    aos_log_event("spawn", ",\"id\":%u,\"parent\":%u,\"name\":\"%s\",\"policy\":%d",
                  agent->id, agent->parent_id, agent->name, agent->cancel_policy);
    aos_ready_push(agent);
    tls_rt = prev_rt;
    return AGENT_OK;
}

agentos_status_t agent_spawn(agent_t *parent,
                             const agent_spawn_args_t *args,
                             uint32_t *out_id) {
    agentos_runtime_t *rt = parent != NULL && parent->rt != NULL ? parent->rt : aos_current_rt();
    return agent_spawn_rt(rt, parent, args, out_id);
}

agentos_status_t agentos_run_rt(agentos_runtime_t *rt) {
    if (rt == NULL || !rt->initialized) {
        return AGENT_ESHUTDOWN;
    }
    pthread_mutex_lock(&rt->registry_lock);
    while (!rt->shutting_down && rt->live_agents > 0) {
        pthread_cond_wait(&rt->empty_cv, &rt->registry_lock);
    }
    pthread_mutex_unlock(&rt->registry_lock);
    return AGENT_OK;
}

agentos_status_t agentos_run(void) {
    return agentos_run_rt(g_default_rt);
}

agentos_status_t agentos_shutdown_rt(agentos_runtime_t *rt) {
    if (rt == NULL || !rt->initialized) {
        return AGENT_OK;
    }
    agentos_runtime_t *prev_rt = tls_rt;
    tls_rt = rt;

    pthread_mutex_lock(&g_rt.registry_lock);
    g_rt.shutting_down = true;
    pthread_cond_broadcast(&g_rt.empty_cv);
    pthread_mutex_unlock(&g_rt.registry_lock);

    pthread_mutex_lock(&g_rt.ready_lock);
    pthread_cond_broadcast(&g_rt.ready_cv);
    pthread_mutex_unlock(&g_rt.ready_lock);

    pthread_mutex_lock(&g_rt.timer_lock);
    pthread_cond_broadcast(&g_rt.timer_cv);
    pthread_mutex_unlock(&g_rt.timer_lock);

    pthread_mutex_lock(&g_rt.io_lock);
    pthread_cond_broadcast(&g_rt.io_cv);
    pthread_mutex_unlock(&g_rt.io_lock);

    aos_join_workers();
    if (g_rt.timer_started) {
        pthread_join(g_rt.timer_thread, NULL);
    }
    aos_io_stop();
    aos_meter_stop();

    aos_log_event("runtime_shutdown", ",\"live_agents\":%zu", g_rt.live_agents);
    aos_log_stop();

    pthread_mutex_lock(&g_rt.registry_lock);
    agent_t *it = g_rt.agents;
    g_rt.agents = NULL;
    pthread_mutex_unlock(&g_rt.registry_lock);
    while (it != NULL) {
        agent_t *next = it->reg_next;
        aos_free_agent(it);
        it = next;
    }

    if (g_rt.owns_llm_provider && g_rt.llm_provider != NULL &&
        g_rt.llm_provider->destroy != NULL) {
        g_rt.llm_provider->destroy(g_rt.llm_provider->ctx);
        free(g_rt.llm_provider);
    }
    if (g_rt.log_file != NULL) {
        fclose(g_rt.log_file);
    }
    if (g_rt.meter_file != NULL) {
        fclose(g_rt.meter_file);
    }
    free(g_rt.workers);
    free(g_rt.reg_buckets);
    free(g_rt.timer_heap);

    pthread_mutex_destroy(&g_rt.registry_lock);
    pthread_mutex_destroy(&g_rt.ready_lock);
    pthread_mutex_destroy(&g_rt.log_lock);
    pthread_mutex_destroy(&g_rt.meter_lock);
    pthread_mutex_destroy(&g_rt.timer_lock);
    pthread_mutex_destroy(&g_rt.io_lock);
    pthread_cond_destroy(&g_rt.ready_cv);
    pthread_cond_destroy(&g_rt.empty_cv);
    pthread_cond_destroy(&g_rt.log_cv);
    pthread_cond_destroy(&g_rt.log_space_cv);
    pthread_cond_destroy(&g_rt.timer_cv);
    pthread_cond_destroy(&g_rt.io_cv);

    tls_rt = prev_rt == rt ? NULL : prev_rt;
    if (g_default_rt == rt) {
        g_default_rt = NULL;
    }
    free(rt);
    return AGENT_OK;
}

agentos_status_t agentos_shutdown_timeout_rt(agentos_runtime_t *rt,
                                             uint64_t drain_timeout_ns) {
    bool timed_out = false;
    if (rt == NULL || !rt->initialized) {
        return AGENT_OK;
    }
    if (drain_timeout_ns > 0) {
        uint64_t deadline = aos_now_ns() + drain_timeout_ns;
        struct timespec ts;
        ts.tv_sec = (time_t)(deadline / 1000000000ull);
        ts.tv_nsec = (long)(deadline % 1000000000ull);

        pthread_mutex_lock(&rt->registry_lock);
        while (!rt->shutting_down && rt->live_agents > 0) {
            int rc = pthread_cond_timedwait(&rt->empty_cv, &rt->registry_lock, &ts);
            if (rc == ETIMEDOUT) {
                break;
            }
        }
        timed_out = (rt->live_agents > 0);
        pthread_mutex_unlock(&rt->registry_lock);
    }
    agentos_status_t rc = agentos_shutdown_rt(rt);
    if (rc != AGENT_OK) {
        return rc;
    }
    return timed_out ? AGENT_ETIMEDOUT : AGENT_OK;
}

agentos_status_t agentos_shutdown_timeout(uint64_t drain_timeout_ns) {
    return agentos_shutdown_timeout_rt(g_default_rt, drain_timeout_ns);
}

agentos_status_t agentos_shutdown(void) {
    return agentos_shutdown_rt(g_default_rt);
}

agentos_status_t agentos_metrics_get_rt(agentos_runtime_t *rt,
                                        agentos_metrics_t *out) {
    if (out == NULL) {
        return AGENT_EINVAL;
    }
    if (rt == NULL || !rt->initialized) {
        return AGENT_ESHUTDOWN;
    }
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&rt->registry_lock);
    out->live_agents = rt->live_agents;
    out->total_agents = rt->reg_count;
    pthread_mutex_unlock(&rt->registry_lock);

    pthread_mutex_lock(&rt->ready_lock);
    out->ready_depth = rt->ready_count;
    pthread_mutex_unlock(&rt->ready_lock);

    pthread_mutex_lock(&rt->timer_lock);
    out->timer_depth = rt->timer_len;
    pthread_mutex_unlock(&rt->timer_lock);

    out->log_dropped = atomic_load_explicit(&rt->log_dropped, memory_order_relaxed);
    out->sched_latency_events =
        atomic_load_explicit(&rt->sched_latency_events, memory_order_relaxed);
    out->sched_latency_total_ns =
        atomic_load_explicit(&rt->sched_latency_total_ns, memory_order_relaxed);
    out->sched_latency_max_ns =
        atomic_load_explicit(&rt->sched_latency_max_ns, memory_order_relaxed);
    out->mailbox_lock_events =
        atomic_load_explicit(&rt->mailbox_lock_events, memory_order_relaxed);
    out->mailbox_lock_wait_ns =
        atomic_load_explicit(&rt->mailbox_lock_wait_ns, memory_order_relaxed);
    return AGENT_OK;
}

agentos_status_t agentos_metrics_get(agentos_metrics_t *out) {
    return agentos_metrics_get_rt(aos_current_rt(), out);
}

agentos_status_t agent_ps(agent_snapshot_t *out, size_t cap, size_t *out_n) {
    size_t n = 0;
    if (out_n == NULL || (cap > 0 && out == NULL)) {
        return AGENT_EINVAL;
    }
    pthread_mutex_lock(&g_rt.registry_lock);
    for (agent_t *it = g_rt.agents; it != NULL; it = it->reg_next) {
        if (n < cap) {
            out[n].id = it->id;
            out[n].parent_id = it->parent_id;
            snprintf(out[n].name, sizeof(out[n].name), "%s", it->name);
            out[n].state = atomic_load_explicit(&it->state, memory_order_acquire);
            out[n].paused = atomic_load_explicit(&it->paused, memory_order_acquire);
            out[n].priority = it->priority;
            out[n].cpu_time_ns =
                atomic_load_explicit(&it->cpu_time_ns, memory_order_relaxed);
            out[n].spawn_time_ns = it->spawn_time_ns;
            out[n].messages_sent = atomic_load_explicit(&it->messages_sent, memory_order_relaxed);
            out[n].messages_recv = atomic_load_explicit(&it->messages_recv, memory_order_relaxed);
            out[n].tool_call_count = atomic_load_explicit(&it->tool_call_count, memory_order_relaxed);
            out[n].tool_call_total_ns =
                atomic_load_explicit(&it->tool_call_total_ns, memory_order_relaxed);
            out[n].bytes_allocated = atomic_load_explicit(&it->bytes_allocated, memory_order_relaxed);
            out[n].bytes_freed = atomic_load_explicit(&it->bytes_freed, memory_order_relaxed);
            out[n].schedule_count = atomic_load_explicit(&it->schedule_count, memory_order_relaxed);
            out[n].schedule_wait_total_ns =
                atomic_load_explicit(&it->schedule_wait_total_ns, memory_order_relaxed);
            out[n].schedule_wait_max_ns =
                atomic_load_explicit(&it->schedule_wait_max_ns, memory_order_relaxed);
            out[n].mailbox_lock_wait_ns =
                atomic_load_explicit(&it->mailbox_lock_wait_ns, memory_order_relaxed);
        }
        n++;
    }
    pthread_mutex_unlock(&g_rt.registry_lock);
    *out_n = n < cap ? n : cap;
    return n > cap ? AGENT_EAGAIN : AGENT_OK;
}

agentos_status_t agent_get(uint32_t id, agent_snapshot_t *out) {
    if (out == NULL) {
        return AGENT_EINVAL;
    }
    pthread_mutex_lock(&g_rt.registry_lock);
    agent_t *it = aos_find_agent_locked(id);
    if (it == NULL) {
        pthread_mutex_unlock(&g_rt.registry_lock);
        return AGENT_ENOTFOUND;
    }
    out->id = it->id;
    out->parent_id = it->parent_id;
    snprintf(out->name, sizeof(out->name), "%s", it->name);
    out->state = atomic_load_explicit(&it->state, memory_order_acquire);
    out->paused = atomic_load_explicit(&it->paused, memory_order_acquire);
    out->priority = it->priority;
    out->cpu_time_ns = atomic_load_explicit(&it->cpu_time_ns, memory_order_relaxed);
    out->spawn_time_ns = it->spawn_time_ns;
    out->messages_sent = atomic_load_explicit(&it->messages_sent, memory_order_relaxed);
    out->messages_recv = atomic_load_explicit(&it->messages_recv, memory_order_relaxed);
    out->tool_call_count = atomic_load_explicit(&it->tool_call_count, memory_order_relaxed);
    out->tool_call_total_ns =
        atomic_load_explicit(&it->tool_call_total_ns, memory_order_relaxed);
    out->bytes_allocated = atomic_load_explicit(&it->bytes_allocated, memory_order_relaxed);
    out->bytes_freed = atomic_load_explicit(&it->bytes_freed, memory_order_relaxed);
    out->schedule_count = atomic_load_explicit(&it->schedule_count, memory_order_relaxed);
    out->schedule_wait_total_ns =
        atomic_load_explicit(&it->schedule_wait_total_ns, memory_order_relaxed);
    out->schedule_wait_max_ns =
        atomic_load_explicit(&it->schedule_wait_max_ns, memory_order_relaxed);
    out->mailbox_lock_wait_ns =
        atomic_load_explicit(&it->mailbox_lock_wait_ns, memory_order_relaxed);
    pthread_mutex_unlock(&g_rt.registry_lock);
    return AGENT_OK;
}

const char *agentos_status_str(agentos_status_t status) {
    switch (status) {
    case AGENT_OK: return "ok";
    case AGENT_ENOMEM: return "out of memory";
    case AGENT_ENOTFOUND: return "not found";
    case AGENT_EINVAL: return "invalid argument";
    case AGENT_EAGAIN: return "try again";
    case AGENT_ETIMEDOUT: return "timed out";
    case AGENT_ECANCELLED: return "cancelled";
    case AGENT_ESHUTDOWN: return "runtime shutting down";
    case AGENT_ELLM: return "llm provider error";
    default: return "unknown";
    }
}

const char *agentos_state_str(agent_state_t state) {
    switch (state) {
    case AGENT_READY: return "ready";
    case AGENT_RUNNING: return "running";
    case AGENT_BLOCKED_RECV: return "blocked_recv";
    case AGENT_BLOCKED_JOIN: return "blocked_join";
    case AGENT_BLOCKED_SLEEP: return "blocked_sleep";
    case AGENT_BLOCKED_IO: return "blocked_io";
    case AGENT_CANCELLING: return "cancelling";
    case AGENT_COMPLETED: return "completed";
    case AGENT_ZOMBIE: return "zombie";
    default: return "unknown";
    }
}
