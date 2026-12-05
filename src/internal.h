#ifndef AGENTOS_INTERNAL_H
#define AGENTOS_INTERNAL_H

#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include "agentos.h"
#include "ctx/ctx.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <pthread.h>
#include <stdint.h>

#define AGENTOS_DEFAULT_STACK (64u * 1024u)
#define AGENTOS_DEFAULT_MAILBOX 64u
#define AGENTOS_DEFAULT_LOG_BUFFER 4096u
#define AGENTOS_DEFAULT_LOG "agentos.jsonl"
#define AGENTOS_TIMER_POLL_NS 1000000ull
#define AGENTOS_METER_POLL_NS 100000000ull

#ifndef AGENTOS_METER
#define AGENTOS_METER 1
#endif

#ifndef AGENTOS_BACKEND_PTHREAD
#define AGENTOS_BACKEND_PTHREAD 0
#endif

typedef struct message {
    char *payload;
    size_t len;
    uint32_t sender_id;
    uint64_t timestamp_ns;
    uint32_t kind;
    uint64_t correlation_id;
} message_t;

typedef struct mailbox {
    message_t *ring;
    size_t capacity;
    size_t head;
    size_t tail;
    size_t count;
    pthread_mutex_t lock;
    agent_t *waiter;
} mailbox_t;

struct agent {
    uint32_t id;
    uint32_t gen;
    uint32_t parent_id;
    char name[32];

    _Atomic agent_state_t state;
    pthread_mutex_t state_lock;
    agent_fn_t entry;
    void *arg;
    int exit_code;

    _Atomic bool paused;
    _Atomic bool cancel_flag;
    _Atomic bool kill_flag;
    _Atomic bool preempt_pending;

#if AGENTOS_BACKEND_PTHREAD
    pthread_t pt_thread;
    pthread_mutex_t pt_lock;
    pthread_cond_t pt_cv;
    struct worker *pt_worker;
    bool pt_started;
    bool pt_turn;
    bool pt_done;
#else
    aos_ctx_t ctx;
#endif
    void *stack;
    void *stack_alloc_base;
    size_t stack_alloc_size;
    size_t stack_size;
    size_t memory_limit_bytes;

    struct agent *parent;
    struct agent *first_child;
    struct agent *next_sibling;
    pthread_mutex_t children_lock;

    mailbox_t mailbox;
    cancel_policy_t cancel_policy;

    struct agent *join_waiter;
    uint32_t waiting_on_child;
    bool parent_joined;
    _Atomic bool worker_holding;
    _Atomic bool wakeup_pending;
    _Atomic uint32_t pins;

    uint64_t wake_time_ns;

    uint8_t priority;
    _Atomic uint64_t cpu_time_ns;
    uint64_t spawn_time_ns;
    _Atomic uint64_t last_scheduled_ns;
    _Atomic uint64_t ready_since_ns;

    _Atomic size_t bytes_allocated;
    _Atomic size_t bytes_freed;
    _Atomic uint32_t messages_sent;
    _Atomic uint32_t messages_recv;
    _Atomic uint32_t tool_call_count;
    _Atomic uint64_t tool_call_total_ns;
    _Atomic uint64_t mailbox_lock_wait_ns;
    _Atomic uint64_t schedule_wait_total_ns;
    _Atomic uint64_t schedule_wait_max_ns;
    _Atomic uint32_t schedule_count;

    struct agent *reg_next;
    struct agent *hash_next;
    struct agent *ready_next;
    agentos_runtime_t *rt;
    struct worker *active_worker;
    bool queued;
};

typedef struct worker {
    int id;
    pthread_t thread;
#if !AGENTOS_BACKEND_PTHREAD
    aos_ctx_t sched_ctx;
#endif
    agent_t *current;
    agentos_runtime_t *rt;
} worker_t;

typedef struct log_record {
    char line[1024];
} log_record_t;

typedef struct timer_entry {
    uint64_t wake_time_ns;
    uint32_t agent_id;
} timer_entry_t;

typedef struct llm_io_req {
    agent_t *agent;
    llm_provider_t *provider;
    char *prompt_copy;
    char *out_buf;
    size_t out_cap;
    llm_stats_t stats;
    int rc;
    bool done;
    bool detached;
    struct llm_io_req *next;
} llm_io_req_t;

typedef struct agentos_runtime {
    pthread_mutex_t registry_lock;
    pthread_mutex_t ready_lock;
    pthread_cond_t ready_cv;
    pthread_cond_t empty_cv;
    pthread_mutex_t log_lock;
    pthread_cond_t log_cv;
    pthread_cond_t log_space_cv;
    pthread_mutex_t meter_lock;
    pthread_mutex_t timer_lock;
    pthread_cond_t timer_cv;
    pthread_mutex_t io_lock;
    pthread_cond_t io_cv;

    bool initialized;
    _Atomic bool shutting_down;
    bool workers_started;

    agent_t *agents;
    agent_t **reg_buckets;
    size_t reg_bucket_cap;
    size_t reg_count;
    uint32_t next_id;
    size_t live_agents;

    agent_t *ready_head;
    agent_t *ready_tail;
    agent_t *ready_bucket_head[8];
    agent_t *ready_bucket_tail[8];
    size_t ready_count;
    bool priority_scheduler;
    uint64_t time_slice_ns;

    worker_t *workers;
    int worker_count;
    pthread_t timer_thread;
    bool timer_started;
    timer_entry_t *timer_heap;
    size_t timer_len;
    size_t timer_cap;
    pthread_t log_thread;
    bool log_started;
    bool log_stopping;
    log_record_t *log_ring;
    size_t log_cap;
    size_t log_head;
    size_t log_tail;
    size_t log_count;
    log_backpressure_t log_backpressure;
    _Atomic uint64_t log_dropped;
    pthread_t meter_thread;
    bool meter_started;
    pthread_t io_thread;
    bool io_started;
    llm_io_req_t *io_head;
    llm_io_req_t *io_tail;

    size_t default_stack_size;
    size_t default_mailbox_cap;
    char log_path[256];
    char meter_csv_path[256];
    FILE *log_file;
    FILE *meter_file;

    llm_provider_t *llm_provider;
    bool owns_llm_provider;

    _Atomic uint64_t sched_latency_events;
    _Atomic uint64_t sched_latency_total_ns;
    _Atomic uint64_t sched_latency_max_ns;
    _Atomic uint64_t mailbox_lock_events;
    _Atomic uint64_t mailbox_lock_wait_ns;
} agentos_runtime_t;

extern agentos_runtime_t *g_default_rt;
extern _Thread_local agentos_runtime_t *tls_rt;
extern _Thread_local worker_t *tls_worker;
extern _Thread_local agent_t *tls_agent;
extern _Thread_local const _Atomic bool *tls_io_cancel_flag;

static inline agentos_runtime_t *aos_current_rt(void) {
    if (tls_rt != NULL) {
        return tls_rt;
    }
    if (tls_agent != NULL && tls_agent->rt != NULL) {
        return tls_agent->rt;
    }
    if (tls_worker != NULL && tls_worker->rt != NULL) {
        return tls_worker->rt;
    }
    return g_default_rt;
}

#define g_rt (*aos_current_rt())

uint64_t aos_now_ns(void);
void aos_sleep_ns(uint64_t ns);

void *aos_malloc(size_t size);
void aos_free(void *ptr);

void aos_json_escape(const char *src, char *dst, size_t cap);
agent_t *aos_find_agent(uint32_t id);
agent_t *aos_find_agent_locked(uint32_t id);
void aos_registry_remove_locked(agent_t *agent);
void aos_timer_push(uint32_t agent_id, uint64_t wake_time_ns);
agent_t *aos_pin_agent(uint32_t id);
void aos_unpin_agent(agent_t *agent);
bool aos_state_terminal(agent_state_t state);
void aos_note_sched_latency(agent_t *agent, uint64_t latency_ns);
void aos_note_mailbox_wait(agent_t *agent, uint64_t wait_ns);
void aos_ready_push(agent_t *agent);
void aos_yield(agent_t *self);
void aos_mark_complete(agent_t *agent, int exit_code);
bool aos_mark_complete_if_inactive(agent_t *agent, int exit_code);
void aos_cancel_agent(agent_t *agent);
bool aos_subtree_terminal(agent_t *agent);
void aos_wake_joiner(agent_t *agent);
void aos_log_event(const char *ev, const char *fmt, ...);
void aos_log_eventv(const char *ev, const char *fmt, va_list ap);
agentos_status_t aos_log_start(void);
void aos_log_stop(void);
agentos_status_t aos_meter_start(void);
void aos_meter_stop(void);
agentos_status_t aos_io_start(void);
void aos_io_stop(void);
bool aos_io_cancelled(void);
void aos_mailbox_clear_waiter(agent_t *agent);
void aos_agent_trampoline(uintptr_t raw);
#if AGENTOS_BACKEND_PTHREAD
void *aos_pthread_agent_entry(void *raw);
#endif
agentos_status_t aos_start_workers(void);
void aos_join_workers(void);

agentos_status_t aos_mailbox_init(mailbox_t *mailbox, size_t capacity);
void aos_mailbox_destroy(mailbox_t *mailbox);
void aos_free_agent(agent_t *agent);
void aos_free_stack(agent_t *agent);
agentos_status_t aos_reap_agent_locked(agent_t *agent);
uint64_t aos_llm_latency_ns(llm_provider_t *provider);

#endif
