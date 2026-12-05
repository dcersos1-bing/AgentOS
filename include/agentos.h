#ifndef AGENTOS_H
#define AGENTOS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AGENT_OK = 0,
    AGENT_ENOMEM,
    AGENT_ENOTFOUND,
    AGENT_EINVAL,
    AGENT_EAGAIN,
    AGENT_ETIMEDOUT,
    AGENT_ECANCELLED,
    AGENT_ESHUTDOWN,
    AGENT_ELLM,
} agentos_status_t;

typedef enum {
    AGENT_READY,
    AGENT_RUNNING,
    AGENT_BLOCKED_RECV,
    AGENT_BLOCKED_JOIN,
    AGENT_BLOCKED_SLEEP,
    AGENT_BLOCKED_IO,
    AGENT_CANCELLING,
    AGENT_COMPLETED,
    AGENT_ZOMBIE,
} agent_state_t;

typedef enum {
    CANCEL_DETACH,
    CANCEL_CASCADE,
    CANCEL_WAIT,
} cancel_policy_t;

typedef struct agent agent_t;
typedef struct agentos_runtime agentos_runtime_t;
typedef void (*agent_fn_t)(agent_t *self, void *arg);

typedef struct {
    uint64_t latency_ns;
    uint32_t input_tokens;
    uint32_t output_tokens;
    int http_status;
} llm_stats_t;

typedef struct llm_provider {
    const char *name;
    int (*generate)(void *ctx, const char *prompt,
                    char *out, size_t out_cap, llm_stats_t *stats);
    void (*destroy)(void *ctx);
    void *ctx;
} llm_provider_t;

typedef struct {
    uint64_t base_latency_ns;
    uint64_t jitter_ns;
    uint64_t per_output_token_ns;
    uint32_t output_tokens;
    double error_rate;
    uint64_t rng_seed;
} llm_mock_config_t;

llm_provider_t *llm_mock_new(const llm_mock_config_t *cfg);
llm_provider_t *llm_ollama_new(const char *base_url, const char *model);
llm_provider_t *llm_anthropic_new(const char *api_key, const char *model);
llm_provider_t *llm_openai_new(const char *api_key, const char *model);

typedef enum {
    LOG_DROP_NEWEST = 0,
    LOG_BLOCK,
} log_backpressure_t;

typedef struct {
    int worker_count;
    size_t default_stack_size;
    size_t default_mailbox_cap;
    size_t default_log_buffer;
    const char *log_path;
    const char *meter_csv_path;
    llm_provider_t *llm_provider;
    bool owns_llm_provider;
    bool priority_scheduler;
    uint64_t time_slice_ns;
    log_backpressure_t log_backpressure;
} agentos_config_t;

agentos_status_t agentos_init(const agentos_config_t *cfg);
agentos_status_t agentos_run(void);
agentos_status_t agentos_shutdown(void);
agentos_status_t agentos_shutdown_timeout(uint64_t drain_timeout_ns);

agentos_status_t agentos_create(const agentos_config_t *cfg,
                                agentos_runtime_t **out_rt);
agentos_status_t agentos_run_rt(agentos_runtime_t *rt);
agentos_status_t agentos_shutdown_rt(agentos_runtime_t *rt);
agentos_status_t agentos_shutdown_timeout_rt(agentos_runtime_t *rt,
                                             uint64_t drain_timeout_ns);

typedef struct {
    const char *name;
    agent_fn_t entry;
    void *arg;
    uint8_t priority;
    cancel_policy_t cancel_policy;
    size_t stack_size;
    size_t mailbox_capacity;
    size_t memory_limit_bytes;
} agent_spawn_args_t;

agentos_status_t agent_spawn(agent_t *parent,
                             const agent_spawn_args_t *args,
                             uint32_t *out_id);
agentos_status_t agent_spawn_rt(agentos_runtime_t *rt,
                                agent_t *parent,
                                const agent_spawn_args_t *args,
                                uint32_t *out_id);

agentos_status_t agent_join(agent_t *self,
                            uint32_t child_id,
                            int *out_exit_code);

agentos_status_t agent_send(uint32_t target_id,
                            const void *payload,
                            size_t len);

agentos_status_t agent_recv(agent_t *self,
                            void *buf,
                            size_t buf_cap,
                            size_t *out_len,
                            uint32_t *out_sender);

agentos_status_t agent_recv_timeout(agent_t *self,
                                    void *buf,
                                    size_t buf_cap,
                                    size_t *out_len,
                                    uint32_t *out_sender,
                                    uint64_t timeout_ns);

typedef enum {
    SIG_PAUSE,
    SIG_RESUME,
    SIG_CANCEL,
    SIG_KILL,
} agent_signal_t;

agentos_status_t agent_signal(uint32_t target_id, agent_signal_t sig);

agentos_status_t agent_check_cancel(agent_t *self);
agentos_status_t agent_join_cancel(agent_t *self, uint32_t target_id);

agentos_status_t agent_sleep(agent_t *self, uint64_t ns);
bool agent_should_yield(agent_t *self);
void agent_yield(agent_t *self);

void *agent_alloc(agent_t *self, size_t size);
void *agent_calloc(agent_t *self, size_t count, size_t size);
void agent_free(agent_t *self, void *ptr);

typedef struct {
    size_t memory_limit_bytes;
    uint64_t cpu_limit_sec;
    uint64_t wall_timeout_ns;
} agent_isolated_limits_t;

typedef int (*agent_isolated_fn_t)(const void *in,
                                   size_t in_len,
                                   void *out,
                                   size_t out_cap,
                                   size_t *out_len);

agentos_status_t agent_isolated_run(agent_t *self,
                                    agent_isolated_fn_t fn,
                                    const void *in,
                                    size_t in_len,
                                    void *out,
                                    size_t out_cap,
                                    size_t *out_len,
                                    const agent_isolated_limits_t *limits,
                                    int *out_exit_code);

agentos_status_t agent_llm_generate(agent_t *self,
                                    const char *prompt,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len,
                                    llm_stats_t *out_stats);

typedef struct {
    uint32_t id;
    uint32_t parent_id;
    char name[32];
    agent_state_t state;
    bool paused;
    uint8_t priority;
    uint64_t cpu_time_ns;
    uint64_t spawn_time_ns;
    uint32_t messages_sent;
    uint32_t messages_recv;
    uint32_t tool_call_count;
    uint64_t tool_call_total_ns;
    size_t bytes_allocated;
    size_t bytes_freed;
    uint32_t schedule_count;
    uint64_t schedule_wait_total_ns;
    uint64_t schedule_wait_max_ns;
    uint64_t mailbox_lock_wait_ns;
} agent_snapshot_t;

typedef struct {
    size_t live_agents;
    size_t total_agents;
    size_t ready_depth;
    size_t timer_depth;
    uint64_t log_dropped;
    uint64_t sched_latency_events;
    uint64_t sched_latency_total_ns;
    uint64_t sched_latency_max_ns;
    uint64_t mailbox_lock_events;
    uint64_t mailbox_lock_wait_ns;
} agentos_metrics_t;

agentos_status_t agentos_metrics_get(agentos_metrics_t *out);
agentos_status_t agentos_metrics_get_rt(agentos_runtime_t *rt,
                                        agentos_metrics_t *out);

agentos_status_t agent_ps(agent_snapshot_t *out, size_t cap, size_t *out_n);
agentos_status_t agent_get(uint32_t id, agent_snapshot_t *out);
agentos_status_t agent_reap(uint32_t id);
agentos_status_t agent_reap_completed(size_t *out_reaped);

void agent_log(agent_t *self, const char *fmt, ...);

const char *agentos_status_str(agentos_status_t status);
const char *agentos_state_str(agent_state_t state);

#ifdef __cplusplus
}
#endif

#endif
