#include "agentos.h"
#include "util/json.h"

#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK_OK(expr) do { \
    agentos_status_t _rc = (expr); \
    if (_rc != AGENT_OK) { \
        fprintf(stderr, "%s:%d: %s -> %s\n", __FILE__, __LINE__, #expr, agentos_status_str(_rc)); \
        exit(1); \
    } \
} while (0)

#define CHECK_TRUE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: assertion failed: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

static atomic_int g_counter;
static atomic_int g_sequence_index;
static int g_sequence[4];
static int g_priority_values[2] = {7, 0};

static void child_count(agent_t *self, void *arg) {
    (void)self;
    (void)arg;
    atomic_fetch_add(&g_counter, 1);
}

static void root_spawn_join(agent_t *self, void *arg) {
    (void)arg;
    uint32_t child;
    int code = -1;
    agent_spawn_args_t args = {
        .name = "count",
        .entry = child_count,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agent_spawn(self, &args, &child));
    CHECK_OK(agent_join(self, child, &code));
    CHECK_TRUE(code == 0);
    atomic_fetch_add(&g_counter, 10);
}

static void child_recv(agent_t *self, void *arg) {
    (void)arg;
    char buf[32];
    size_t len = 0;
    uint32_t sender = 0;
    CHECK_OK(agent_recv(self, buf, sizeof(buf), &len, &sender));
    CHECK_TRUE(sender != 0);
    CHECK_TRUE(len == 5);
    CHECK_TRUE(memcmp(buf, "hello", 5) == 0);
    atomic_fetch_add(&g_counter, 1);
}

static void root_mailbox(agent_t *self, void *arg) {
    (void)arg;
    uint32_t child;
    agent_spawn_args_t args = {
        .name = "rx",
        .entry = child_recv,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agent_spawn(self, &args, &child));
    CHECK_OK(agent_send(child, "hello", 5));
    CHECK_OK(agent_join(self, child, NULL));
}

static void sleeper(agent_t *self, void *arg) {
    (void)arg;
    while (agent_sleep(self, 10000000ull) == AGENT_OK) {
    }
    atomic_fetch_add(&g_counter, 1);
}

static void cancel_parent(agent_t *self, void *arg) {
    (void)arg;
    uint32_t child;
    agent_spawn_args_t args = {
        .name = "leaf",
        .entry = sleeper,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agent_spawn(self, &args, &child));
    while (agent_sleep(self, 10000000ull) == AGENT_OK) {
    }
    atomic_fetch_add(&g_counter, 1);
}

static void root_cancel(agent_t *self, void *arg) {
    (void)arg;
    uint32_t parent;
    agent_spawn_args_t args = {
        .name = "cancel_parent",
        .entry = cancel_parent,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agent_spawn(self, &args, &parent));
    CHECK_OK(agent_sleep(self, 20000000ull));
    CHECK_OK(agent_signal(parent, SIG_CANCEL));
    CHECK_OK(agent_join_cancel(self, parent));
}

static void root_llm(agent_t *self, void *arg) {
    (void)arg;
    char out[256];
    size_t out_len = 0;
    llm_stats_t stats;
    CHECK_OK(agent_llm_generate(self, "say hello", out, sizeof(out), &out_len, &stats));
    CHECK_TRUE(out_len > 0);
    CHECK_TRUE(stats.output_tokens > 0);
    atomic_fetch_add(&g_counter, 1);
}

static void root_alloc(agent_t *self, void *arg) {
    (void)arg;
    char *buf = agent_calloc(self, 32, 4);
    CHECK_TRUE(buf != NULL);
    for (size_t i = 0; i < 128; i++) {
        CHECK_TRUE(buf[i] == 0);
    }
    agent_free(self, buf);
    atomic_fetch_add(&g_counter, 1);
}

static void priority_child(agent_t *self, void *arg) {
    (void)self;
    int value = arg != NULL ? *(int *)arg : -1;
    int slot = atomic_fetch_add(&g_sequence_index, 1);
    if (slot >= 0 && slot < 4) {
        g_sequence[slot] = value;
    }
}

static void root_priority(agent_t *self, void *arg) {
    (void)arg;
    uint32_t low;
    uint32_t high;
    agent_spawn_args_t low_args = {
        .name = "low",
        .entry = priority_child,
        .arg = &g_priority_values[0],
        .priority = 7,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn_args_t high_args = {
        .name = "high",
        .entry = priority_child,
        .arg = &g_priority_values[1],
        .priority = 0,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agent_spawn(self, &low_args, &low));
    CHECK_OK(agent_spawn(self, &high_args, &high));
    CHECK_OK(agent_join(self, low, NULL));
    CHECK_OK(agent_join(self, high, NULL));
}

static void root_reap(agent_t *self, void *arg) {
    (void)arg;
    uint32_t child;
    agent_snapshot_t snap;
    agent_spawn_args_t args = {
        .name = "reap_child",
        .entry = child_count,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agent_spawn(self, &args, &child));
    CHECK_OK(agent_join(self, child, NULL));
    CHECK_OK(agent_get(child, &snap));
    CHECK_TRUE(snap.state == AGENT_COMPLETED);
    CHECK_OK(agent_reap(child));
    CHECK_TRUE(agent_get(child, &snap) == AGENT_ENOTFOUND);
}

static void root_recv_timeout_zero(agent_t *self, void *arg) {
    (void)arg;
    char buf[16];
    size_t len = 0;
    uint32_t sender = 0;
    agent_snapshot_t snap;
    size_t n = 0;
    CHECK_OK(agent_ps(&snap, 1, &n));
    CHECK_TRUE(n == 1);
    CHECK_TRUE(agent_recv_timeout(self, buf, sizeof(buf), &len, &sender, 0) == AGENT_ETIMEDOUT);
    CHECK_OK(agent_send(snap.id, "ping", 4));
    CHECK_OK(agent_recv_timeout(self, buf, sizeof(buf), &len, &sender, 0));
    CHECK_TRUE(len == 4);
    CHECK_TRUE(memcmp(buf, "ping", 4) == 0);
    atomic_fetch_add(&g_counter, 1);
}

static void root_kill_sleeping(agent_t *self, void *arg) {
    (void)arg;
    uint32_t child;
    int code = 0;
    agent_spawn_args_t args = {
        .name = "kill_target",
        .entry = sleeper,
        .cancel_policy = CANCEL_DETACH,
    };
    CHECK_OK(agent_spawn(self, &args, &child));
    CHECK_OK(agent_sleep(self, 10000000ull));
    CHECK_OK(agent_signal(child, SIG_KILL));
    CHECK_OK(agent_join(self, child, &code));
    CHECK_TRUE(code == (int)AGENT_ECANCELLED);
    CHECK_OK(agent_reap(child));
    atomic_fetch_add(&g_counter, 1);
}

static void quota_child(agent_t *self, void *arg) {
    (void)arg;
    void *p1 = agent_alloc(self, 128);
    CHECK_TRUE(p1 != NULL);
    CHECK_TRUE(agent_alloc(self, 256) == NULL);
    agent_free(self, p1);
    void *p2 = agent_alloc(self, 200);
    CHECK_TRUE(p2 != NULL);
    agent_free(self, p2);
    atomic_fetch_add(&g_counter, 1);
}

static void root_quota(agent_t *self, void *arg) {
    (void)arg;
    uint32_t child;
    agent_spawn_args_t args = {
        .name = "quota_child",
        .entry = quota_child,
        .cancel_policy = CANCEL_CASCADE,
        .memory_limit_bytes = 256,
    };
    CHECK_OK(agent_spawn(self, &args, &child));
    CHECK_OK(agent_join(self, child, NULL));
}

static void fast_sleeper(agent_t *self, void *arg) {
    (void)arg;
    CHECK_OK(agent_sleep(self, 1000000ull));
    atomic_fetch_add(&g_counter, 1);
}

static void root_many_timers(agent_t *self, void *arg) {
    (void)arg;
    enum { N = 300 };
    uint32_t children[N];
    for (int i = 0; i < N; i++) {
        agent_spawn_args_t args = {
            .name = "timer_child",
            .entry = fast_sleeper,
            .cancel_policy = CANCEL_CASCADE,
        };
        CHECK_OK(agent_spawn(self, &args, &children[i]));
    }
    for (int i = 0; i < N; i++) {
        CHECK_OK(agent_join(self, children[i], NULL));
    }
}

static void run_root_cfg(const char *log_path, agent_fn_t fn, bool priority_scheduler) {
    agentos_config_t cfg = {
        .worker_count = 1,
        .log_path = log_path,
        .priority_scheduler = priority_scheduler,
    };
    uint32_t root;
    agent_spawn_args_t args = {
        .name = "root",
        .entry = fn,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agentos_init(&cfg));
    CHECK_OK(agent_spawn(NULL, &args, &root));
    CHECK_TRUE(root != 0);
    CHECK_OK(agentos_run());
    CHECK_OK(agent_reap_completed(NULL));
    CHECK_OK(agentos_shutdown());
}

static void run_root(const char *log_path, agent_fn_t fn) {
    run_root_cfg(log_path, fn, false);
}

static void preempt_child(agent_t *self, void *arg) {
    (void)arg;
    volatile uint64_t spin = 0;
    while (!agent_should_yield(self) && spin < 50000000ull) {
        spin++;
    }
    agent_yield(self);
    atomic_fetch_add(&g_counter, 1);
}

static void test_instance_and_preempt(void) {
    agentos_config_t cfg = {
        .worker_count = 2,
        .log_path = "test_instance.jsonl",
        .time_slice_ns = 1000000ull,
    };
    agentos_runtime_t *rt = NULL;
    uint32_t root = 0;
    agent_spawn_args_t args = {
        .name = "preempt",
        .entry = preempt_child,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agentos_create(&cfg, &rt));
    CHECK_OK(agent_spawn_rt(rt, NULL, &args, &root));
    CHECK_OK(agentos_run_rt(rt));
    CHECK_OK(agentos_shutdown_rt(rt));
}

typedef struct {
    uint32_t agg_id;
    int worker_num;
} collab_worker_arg_t;

typedef struct {
    uint32_t coord_id;
    uint32_t worker_ids[2];
} collab_agg_arg_t;

static void collab_worker(agent_t *self, void *arg) {
    collab_worker_arg_t *cfg = arg;
    char prompt[64];
    char llm_out[256];
    char msg[300];
    size_t plen = 0;
    size_t llm_len = 0;
    uint32_t sender = 0;

    CHECK_OK(agent_recv(self, prompt, sizeof(prompt) - 1, &plen, &sender));
    prompt[plen] = '\0';
    CHECK_TRUE(sender != 0);
    CHECK_OK(agent_llm_generate(self, prompt, llm_out, sizeof(llm_out), &llm_len, NULL));
    CHECK_TRUE(llm_len > 0);
    snprintf(msg, sizeof(msg), "w%d:%s", cfg->worker_num, llm_out);
    CHECK_OK(agent_send(cfg->agg_id, msg, strlen(msg)));
}

static void collab_aggregator(agent_t *self, void *arg) {
    collab_agg_arg_t *cfg = arg;
    char combined[700];
    size_t off = 0;
    uint32_t seen[2] = {0, 0};

    for (int i = 0; i < 2; i++) {
        char buf[320];
        size_t len = 0;
        uint32_t sender = 0;
        CHECK_OK(agent_recv(self, buf, sizeof(buf) - 1, &len, &sender));
        buf[len] = '\0';
        CHECK_TRUE(sender == cfg->worker_ids[0] || sender == cfg->worker_ids[1]);
        seen[i] = sender;
        int n = snprintf(combined + off, sizeof(combined) - off, "%s%s",
                         i == 0 ? "" : " | ", buf);
        CHECK_TRUE(n > 0);
        off += (size_t)n;
    }
    CHECK_TRUE(seen[0] != seen[1]);
    CHECK_OK(agent_send(cfg->coord_id, combined, off));
}

static void collab_coord(agent_t *self, void *arg) {
    uint32_t coord_id = *(uint32_t *)arg;
    static collab_agg_arg_t agg_arg;
    static collab_worker_arg_t w_args[2];
    uint32_t agg_id = 0;
    char final_buf[700];
    size_t final_len = 0;
    uint32_t sender = 0;

    agg_arg.coord_id = coord_id;
    agent_spawn_args_t agg_spawn = {
        .name = "collab_agg",
        .entry = collab_aggregator,
        .arg = &agg_arg,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agent_spawn(self, &agg_spawn, &agg_id));

    for (int i = 0; i < 2; i++) {
        w_args[i].agg_id = agg_id;
        w_args[i].worker_num = i + 1;
        agent_spawn_args_t w_spawn = {
            .name = i == 0 ? "collab_w1" : "collab_w2",
            .entry = collab_worker,
            .arg = &w_args[i],
            .cancel_policy = CANCEL_CASCADE,
        };
        CHECK_OK(agent_spawn(self, &w_spawn, &agg_arg.worker_ids[i]));
    }

    CHECK_OK(agent_send(agg_arg.worker_ids[0], "subtask one", 11));
    CHECK_OK(agent_send(agg_arg.worker_ids[1], "subtask two", 11));

    CHECK_OK(agent_recv(self, final_buf, sizeof(final_buf) - 1, &final_len, &sender));
    final_buf[final_len] = '\0';
    CHECK_TRUE(sender == agg_id);
    CHECK_TRUE(strstr(final_buf, "w1:") != NULL);
    CHECK_TRUE(strstr(final_buf, "w2:") != NULL);

    CHECK_OK(agent_join(self, agg_arg.worker_ids[0], NULL));
    CHECK_OK(agent_join(self, agg_arg.worker_ids[1], NULL));
    CHECK_OK(agent_join(self, agg_id, NULL));
    atomic_fetch_add(&g_counter, 1);
}

static void test_multi_agent_collab(void) {
    agentos_config_t cfg = {
        .worker_count = 4,
        .log_path = "test_collab.jsonl",
    };
    agentos_runtime_t *rt = NULL;
    static uint32_t coord_id = 0;
    agent_spawn_args_t args = {
        .name = "collab_coord",
        .entry = collab_coord,
        .arg = &coord_id,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agentos_create(&cfg, &rt));
    CHECK_OK(agent_spawn_rt(rt, NULL, &args, &coord_id));
    CHECK_OK(agentos_run_rt(rt));
    CHECK_OK(agentos_shutdown_rt(rt));
}

static void test_json_util(void) {
    char escaped[128];
    char out[128];
    uint64_t val = 0;

    aos_json_escape_str("a\"b\\c\nd\t\x01", escaped, sizeof(escaped));
    CHECK_TRUE(strcmp(escaped, "a\\\"b\\\\c\\nd\\t\\u0001") == 0);

    const char *ollama = "{\"response\":\"line1\\n\\\"quoted\\\" \\u0041\","
                         "\"prompt_eval_count\":12,\"eval_count\":34}";
    CHECK_TRUE(aos_json_get_string(ollama, "response", out, sizeof(out)) == 0);
    CHECK_TRUE(strcmp(out, "line1\n\"quoted\" A") == 0);
    CHECK_TRUE(aos_json_get_uint64(ollama, "prompt_eval_count", &val) == 0 && val == 12);
    CHECK_TRUE(aos_json_get_uint64(ollama, "eval_count", &val) == 0 && val == 34);

    const char *anthropic = "{\"content\":[{\"type\":\"text\",\"text\":\"hello anthropic\"}],"
                            "\"usage\":{\"input_tokens\":9,\"output_tokens\":21}}";
    CHECK_TRUE(aos_json_get_string(anthropic, "content.0.text", out, sizeof(out)) == 0);
    CHECK_TRUE(strcmp(out, "hello anthropic") == 0);
    CHECK_TRUE(aos_json_get_uint64(anthropic, "usage.output_tokens", &val) == 0 && val == 21);

    const char *openai = "{\"output\":[{\"content\":[{\"text\":\"hello openai\"}]}]}";
    CHECK_TRUE(aos_json_get_string(openai, "output.0.content.0.text", out, sizeof(out)) == 0);
    CHECK_TRUE(strcmp(out, "hello openai") == 0);

    CHECK_TRUE(aos_json_get_string("{bad", "response", out, sizeof(out)) != 0);
    CHECK_TRUE(aos_json_get_string(openai, "missing.0.text", out, sizeof(out)) != 0);
}

static atomic_int g_fast_ran_during_io;
static atomic_int g_io_finished;

static int slow_custom_generate(void *vctx,
                                const char *prompt,
                                char *out,
                                size_t out_cap,
                                llm_stats_t *stats) {
    (void)vctx;
    struct timespec ts = {0, 40000000l}; /* 40 ms */
    nanosleep(&ts, NULL);
    snprintf(out, out_cap, "async:%s", prompt);
    if (stats != NULL) {
        stats->http_status = 200;
        stats->output_tokens = 8;
    }
    atomic_fetch_add(&g_io_finished, 1);
    return 0;
}

static void fast_peer_agent(agent_t *self, void *arg) {
    (void)self;
    (void)arg;
    /* Must run on the single worker before the 40ms blocking I/O finishes. */
    if (atomic_load(&g_io_finished) == 0) {
        atomic_store(&g_fast_ran_during_io, 1);
    }
    atomic_fetch_add(&g_counter, 1);
}

static void slow_io_agent(agent_t *self, void *arg) {
    (void)arg;
    char out[64];
    size_t len = 0;
    llm_stats_t stats;
    agentos_status_t rc = agent_llm_generate(self, "ok", out, sizeof(out), &len, &stats);
    CHECK_TRUE(rc == AGENT_OK);
    CHECK_TRUE(strcmp(out, "async:ok") == 0);
    CHECK_TRUE(stats.http_status == 200);
    atomic_fetch_add(&g_counter, 10);
}

static void cancelled_io_agent(agent_t *self, void *arg) {
    (void)arg;
    char out[64];
    agentos_status_t rc = agent_llm_generate(self, "cancelme", out, sizeof(out), NULL, NULL);
    CHECK_TRUE(rc == AGENT_ECANCELLED);
    atomic_fetch_add(&g_counter, 100);
}

static void async_io_root(agent_t *self, void *arg) {
    (void)arg;
    uint32_t io_id = 0;
    uint32_t fast_id = 0;
    uint32_t cancel_id = 0;
    agent_spawn_args_t io_args = {.name = "io_agent", .entry = slow_io_agent, .cancel_policy = CANCEL_CASCADE};
    agent_spawn_args_t fast_args = {.name = "fast_peer", .entry = fast_peer_agent, .cancel_policy = CANCEL_CASCADE};
    agent_spawn_args_t cancel_args = {.name = "cancel_io", .entry = cancelled_io_agent, .cancel_policy = CANCEL_CASCADE};

    CHECK_OK(agent_spawn(self, &io_args, &io_id));
    CHECK_OK(agent_spawn(self, &fast_args, &fast_id));
    CHECK_OK(agent_join(self, fast_id, NULL));
    CHECK_OK(agent_join(self, io_id, NULL));

    CHECK_OK(agent_spawn(self, &cancel_args, &cancel_id));
    CHECK_OK(agent_sleep(self, 5000000ull));
    CHECK_OK(agent_signal(cancel_id, SIG_CANCEL));
    CHECK_OK(agent_join(self, cancel_id, NULL));
}

static void test_async_llm_io(void) {
    llm_provider_t custom = {
        .name = "custom_async",
        .generate = slow_custom_generate,
        .destroy = NULL,
        .ctx = NULL,
    };
    agentos_config_t cfg = {
        .worker_count = 1,
        .log_path = "test_async_io.jsonl",
        .llm_provider = &custom,
    };
    agentos_runtime_t *rt = NULL;
    uint32_t root = 0;
    agent_spawn_args_t args = {
        .name = "async_io_root",
        .entry = async_io_root,
        .cancel_policy = CANCEL_CASCADE,
    };
    atomic_store(&g_fast_ran_during_io, 0);
    atomic_store(&g_io_finished, 0);
    CHECK_OK(agentos_create(&cfg, &rt));
    CHECK_OK(agent_spawn_rt(rt, NULL, &args, &root));
    CHECK_OK(agentos_run_rt(rt));
    CHECK_OK(agentos_shutdown_rt(rt));
    CHECK_TRUE(atomic_load(&g_fast_ran_during_io) == 1);
}

static void log_burst_agent(agent_t *self, void *arg) {
    (void)arg;
    for (int i = 0; i < 32; i++) {
        agent_log(self, "burst event %d", i);
    }
    atomic_fetch_add(&g_counter, 1);
}

static void long_sleeper_agent(agent_t *self, void *arg) {
    (void)arg;
    (void)agent_sleep(self, 500000000ull);
}

static void test_metrics_and_shutdown_timeout(void) {
    agentos_config_t cfg = {
        .worker_count = 2,
        .default_log_buffer = 4,
        .log_path = "test_metrics_block.jsonl",
        .log_backpressure = LOG_BLOCK,
    };
    agentos_runtime_t *rt = NULL;
    uint32_t id = 0;
    agentos_metrics_t m;
    agent_spawn_args_t args = {
        .name = "log_burst",
        .entry = log_burst_agent,
        .cancel_policy = CANCEL_CASCADE,
    };
    CHECK_OK(agentos_create(&cfg, &rt));
    CHECK_OK(agent_spawn_rt(rt, NULL, &args, &id));
    CHECK_OK(agentos_run_rt(rt));
    CHECK_OK(agentos_metrics_get_rt(rt, &m));
    CHECK_TRUE(m.log_dropped == 0);
    CHECK_TRUE(m.sched_latency_events > 0);
    CHECK_TRUE(m.ready_depth == 0);
    CHECK_TRUE(agentos_shutdown_timeout_rt(rt, 1000000000ull) == AGENT_OK);

    agentos_config_t cfg2 = {
        .worker_count = 1,
        .log_path = "test_shutdown_timeout.jsonl",
    };
    agent_spawn_args_t sleep_args = {
        .name = "long_sleep",
        .entry = long_sleeper_agent,
        .cancel_policy = CANCEL_DETACH,
    };
    rt = NULL;
    CHECK_OK(agentos_create(&cfg2, &rt));
    CHECK_OK(agent_spawn_rt(rt, NULL, &sleep_args, &id));
    CHECK_TRUE(agentos_shutdown_timeout_rt(rt, 10000000ull) == AGENT_ETIMEDOUT);
}

static int isolated_echo(const void *in,
                         size_t in_len,
                         void *out,
                         size_t out_cap,
                         size_t *out_len) {
    int n = snprintf(out, out_cap, "isolated:%.*s", (int)in_len, (const char *)in);
    *out_len = n > 0 ? (size_t)n : 0;
    return 7;
}

static int isolated_infinite_loop(const void *in,
                                  size_t in_len,
                                  void *out,
                                  size_t out_cap,
                                  size_t *out_len) {
    (void)in;
    (void)in_len;
    (void)out;
    (void)out_cap;
    (void)out_len;
    while (1) {
    }
    return 0;
}

static int isolated_crash(const void *in,
                          size_t in_len,
                          void *out,
                          size_t out_cap,
                          size_t *out_len) {
    (void)in;
    (void)in_len;
    (void)out;
    (void)out_cap;
    (void)out_len;
    kill(getpid(), SIGKILL);
    return 0;
}

static void root_isolated(agent_t *self, void *arg) {
    (void)arg;
    char out[64];
    size_t out_len = 0;
    int code = 0;
    agent_isolated_limits_t lim = {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
        .memory_limit_bytes = 0,
#else
        .memory_limit_bytes = 64u * 1024u * 1024u,
#endif
        .cpu_limit_sec = 2,
        .wall_timeout_ns = 1000000000ull,
    };

    CHECK_OK(agent_isolated_run(self, isolated_echo, "hello", 5,
                                out, sizeof(out), &out_len, &lim, &code));
    out[out_len] = '\0';
    CHECK_TRUE(code == 7);
    CHECK_TRUE(strcmp(out, "isolated:hello") == 0);

    agent_isolated_limits_t tight = {
        .wall_timeout_ns = 15000000ull, /* 15 ms hard preemption */
    };
    CHECK_TRUE(agent_isolated_run(self, isolated_infinite_loop, NULL, 0,
                                  NULL, 0, NULL, &tight, &code) == AGENT_ETIMEDOUT);

    agentos_status_t crash_rc = agent_isolated_run(self, isolated_crash, NULL, 0,
                                                   NULL, 0, NULL, &lim, &code);
    CHECK_TRUE((crash_rc == AGENT_EINVAL && code > 128) ||
               (crash_rc == AGENT_OK && code != 0));
    atomic_fetch_add(&g_counter, 1);
}

int main(void) {
    atomic_store(&g_counter, 0);
    run_root("test_spawn_join.jsonl", root_spawn_join);
    CHECK_TRUE(atomic_load(&g_counter) == 11);

    atomic_store(&g_counter, 0);
    run_root("test_mailbox.jsonl", root_mailbox);
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    atomic_store(&g_counter, 0);
    run_root("test_cancel.jsonl", root_cancel);
    CHECK_TRUE(atomic_load(&g_counter) == 2);

    atomic_store(&g_counter, 0);
    run_root("test_llm.jsonl", root_llm);
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    atomic_store(&g_counter, 0);
    run_root("test_alloc.jsonl", root_alloc);
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    atomic_store(&g_sequence_index, 0);
    g_sequence[0] = -1;
    g_sequence[1] = -1;
    run_root_cfg("test_priority.jsonl", root_priority, true);
    CHECK_TRUE(atomic_load(&g_sequence_index) == 2);
    CHECK_TRUE(g_sequence[0] == 0);
    CHECK_TRUE(g_sequence[1] == 7);

    atomic_store(&g_counter, 0);
    run_root("test_reap.jsonl", root_reap);
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    atomic_store(&g_counter, 0);
    run_root("test_recv_timeout_zero.jsonl", root_recv_timeout_zero);
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    atomic_store(&g_counter, 0);
    run_root("test_kill_sleeping.jsonl", root_kill_sleeping);
    CHECK_TRUE(atomic_load(&g_counter) >= 1 && atomic_load(&g_counter) <= 2);

    atomic_store(&g_counter, 0);
    run_root("test_quota.jsonl", root_quota);
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    atomic_store(&g_counter, 0);
    run_root("test_many_timers.jsonl", root_many_timers);
    CHECK_TRUE(atomic_load(&g_counter) == 300);

    atomic_store(&g_counter, 0);
    test_instance_and_preempt();
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    atomic_store(&g_counter, 0);
    test_multi_agent_collab();
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    test_json_util();

    atomic_store(&g_counter, 0);
    test_async_llm_io();
    CHECK_TRUE(atomic_load(&g_counter) == 111);

    atomic_store(&g_counter, 0);
    test_metrics_and_shutdown_timeout();
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    atomic_store(&g_counter, 0);
    run_root("test_isolated.jsonl", root_isolated);
    CHECK_TRUE(atomic_load(&g_counter) == 1);

    puts("agentos tests passed");
    return 0;
}
