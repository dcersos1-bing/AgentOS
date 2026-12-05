#include "agentos.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static bool ci_contains(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return true;
    }
    for (const char *p = haystack; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

/* Strip <think>...</think> reasoning prefix if emitted by thinking models. */
static const char *skip_think_block(const char *resp) {
    const char *end_tag = strstr(resp, "</think>");
    if (end_tag != NULL) {
        const char *after = end_tag + strlen("</think>");
        while (*after == '\n' || *after == '\r' || *after == ' ') {
            after++;
        }
        return after;
    }
    return resp;
}

/* =========================================================================
 * Eval 1: Non-blocking concurrency under real inference (1 OS worker thread)
 * ========================================================================= */

typedef struct {
    atomic_int workers_done;
    atomic_uint_fast64_t workers_last_done_ns;
    uint64_t start_ns;
    uint64_t llm_done_ns;
    llm_stats_t llm_stats;
    agentos_status_t llm_rc;
    int workers_done_before_llm;
} nonblock_ctx_t;

static void eval1_worker(agent_t *self, void *arg) {
    nonblock_ctx_t *ctx = arg;
    volatile uint64_t acc = 0;
    for (int i = 0; i < 5000; i++) {
        acc += (uint64_t)i;
        agent_yield(self);
    }
    (void)acc;
    uint64_t t = now_ns();
    atomic_store(&ctx->workers_last_done_ns, t);
    atomic_fetch_add(&ctx->workers_done, 1);
}

static void eval1_llm(agent_t *self, void *arg) {
    nonblock_ctx_t *ctx = arg;
    char resp[2048];
    size_t len = 0;
    ctx->llm_rc = agent_llm_generate(
        self,
        "Explain cooperative multitasking in one short sentence. /no_think",
        resp,
        sizeof(resp),
        &len,
        &ctx->llm_stats);
    ctx->llm_done_ns = now_ns();
    ctx->workers_done_before_llm = atomic_load(&ctx->workers_done);
}

static void eval1_root(agent_t *self, void *arg) {
    nonblock_ctx_t *ctx = arg;
    uint32_t llm_id = 0;
    uint32_t wids[4] = {0};

    ctx->start_ns = now_ns();
    agent_spawn_args_t llm_spawn = {
        .name = "eval1_llm",
        .entry = eval1_llm,
        .arg = ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &llm_spawn, &llm_id);

    for (int i = 0; i < 4; i++) {
        agent_spawn_args_t w_spawn = {
            .name = "eval1_worker",
            .entry = eval1_worker,
            .arg = ctx,
            .cancel_policy = CANCEL_CASCADE,
        };
        agent_spawn(self, &w_spawn, &wids[i]);
    }

    for (int i = 0; i < 4; i++) {
        agent_join(self, wids[i], NULL);
    }
    agent_join(self, llm_id, NULL);
}

static int run_eval1_nonblocking(void) {
    nonblock_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    atomic_init(&ctx.workers_done, 0);
    atomic_init(&ctx.workers_last_done_ns, 0);

    agentos_config_t cfg = {
        .worker_count = 1,
        .log_path = NULL,
    };
    agentos_runtime_t *rt = NULL;
    if (agentos_create(&cfg, &rt) != AGENT_OK || rt == NULL) {
        fprintf(stderr, "eval1: agentos_create failed\n");
        return 1;
    }
    uint32_t root_id = 0;
    agent_spawn_args_t root_spawn = {
        .name = "eval1_root",
        .entry = eval1_root,
        .arg = &ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    if (agent_spawn_rt(rt, NULL, &root_spawn, &root_id) != AGENT_OK) {
        agentos_shutdown_rt(rt);
        return 1;
    }
    agentos_run_rt(rt);
    agentos_shutdown_rt(rt);

    double llm_ms = (double)(ctx.llm_done_ns - ctx.start_ns) / 1e6;
    double workers_ms = (double)(atomic_load(&ctx.workers_last_done_ns) - ctx.start_ns) / 1e6;
    double tok_s = llm_ms > 0.0 ? ((double)ctx.llm_stats.output_tokens / (llm_ms / 1000.0)) : 0.0;

    printf("EVAL1,nonblocking_1thread,rc=%s,llm_ms=%.2f,workers_ms=%.2f,workers_done_before_llm=%d/4,in_tok=%u,out_tok=%u,tok_per_s=%.2f\n",
           agentos_status_str(ctx.llm_rc),
           llm_ms,
           workers_ms,
           ctx.workers_done_before_llm,
           ctx.llm_stats.input_tokens,
           ctx.llm_stats.output_tokens,
           tok_s);
    return ctx.llm_rc == AGENT_OK ? 0 : 1;
}

/* =========================================================================
 * Eval 2: Multi-agent mailbox pipeline task suite (Coordinator->Solver->Verifier)
 * ========================================================================= */

typedef struct {
    const char *id;
    const char *category;
    const char *prompt;
    const char *expected;
} eval_task_t;

static const eval_task_t g_tasks[] = {
    {"T1", "arithmetic", "Compute 17 * 24. Reply with only the integer. /no_think", "408"},
    {"T2", "arithmetic", "Compute (144 / 12) + 19. Reply with only the integer. /no_think", "31"},
    {"T3", "classification", "Classify the sentiment of 'The runtime scheduler is fast and reliable.' as POSITIVE or NEGATIVE. Reply with one word. /no_think", "POSITIVE"},
    {"T4", "classification", "Classify 'Memory leak caused a crash during shutdown.' as BUG or FEATURE. Reply with one word. /no_think", "BUG"},
    {"T5", "systems", "In C, what header declares malloc and free? Reply with only the header name. /no_think", "stdlib.h"},
    {"T6", "systems", "In POSIX, what system call creates a new child process? Reply with only the function name. /no_think", "fork"},
};

typedef struct {
    const eval_task_t *task;
    uint32_t verifier_id;
    uint32_t coord_id;
    bool passed;
    uint64_t wall_ns;
    llm_stats_t stats;
    agentos_status_t llm_rc;
    char answer_preview[128];
} pipeline_ctx_t;

static void eval2_verifier(agent_t *self, void *arg) {
    pipeline_ctx_t *ctx = arg;
    char msg[4096];
    size_t len = 0;
    uint32_t sender = 0;
    if (agent_recv(self, msg, sizeof(msg) - 1, &len, &sender) != AGENT_OK) {
        return;
    }
    msg[len] = '\0';
    const char *clean = skip_think_block(msg);
    ctx->passed = (ctx->llm_rc == AGENT_OK) && ci_contains(clean, ctx->task->expected);

    size_t copy_len = strlen(clean);
    if (copy_len >= sizeof(ctx->answer_preview)) {
        copy_len = sizeof(ctx->answer_preview) - 1;
    }
    memcpy(ctx->answer_preview, clean, copy_len);
    ctx->answer_preview[copy_len] = '\0';
    for (size_t i = 0; i < copy_len; i++) {
        if (ctx->answer_preview[i] == '\n' || ctx->answer_preview[i] == '\r' ||
            ctx->answer_preview[i] == ',') {
            ctx->answer_preview[i] = ' ';
        }
    }

    const char *verdict = ctx->passed ? "PASS" : "FAIL";
    agent_send(ctx->coord_id, verdict, strlen(verdict));
}

static void eval2_solver(agent_t *self, void *arg) {
    pipeline_ctx_t *ctx = arg;
    char prompt_buf[512];
    size_t len = 0;
    uint32_t sender = 0;
    if (agent_recv(self, prompt_buf, sizeof(prompt_buf) - 1, &len, &sender) != AGENT_OK) {
        return;
    }
    prompt_buf[len] = '\0';

    char resp[4096];
    size_t rlen = 0;
    uint64_t t0 = now_ns();
    ctx->llm_rc = agent_llm_generate(self, prompt_buf, resp, sizeof(resp), &rlen, &ctx->stats);
    ctx->wall_ns = now_ns() - t0;
    if (ctx->llm_rc != AGENT_OK) {
        snprintf(resp, sizeof(resp), "ERROR");
        rlen = 5;
    }
    agent_send(ctx->verifier_id, resp, rlen);
}

static void eval2_coord(agent_t *self, void *arg) {
    pipeline_ctx_t *ctx = arg;

    uint32_t solver_id = 0;
    agent_spawn_args_t v_spawn = {
        .name = "verifier",
        .entry = eval2_verifier,
        .arg = ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &v_spawn, &ctx->verifier_id);

    agent_spawn_args_t s_spawn = {
        .name = "solver",
        .entry = eval2_solver,
        .arg = ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &s_spawn, &solver_id);

    agent_send(solver_id, ctx->task->prompt, strlen(ctx->task->prompt));

    char verdict[32];
    size_t vlen = 0;
    uint32_t sender = 0;
    agent_recv(self, verdict, sizeof(verdict) - 1, &vlen, &sender);

    agent_join(self, solver_id, NULL);
    agent_join(self, ctx->verifier_id, NULL);
}

static int run_eval2_task_suite(void) {
    size_t n_tasks = sizeof(g_tasks) / sizeof(g_tasks[0]);
    size_t passed = 0;
    double total_ms = 0.0;
    uint64_t total_in = 0;
    uint64_t total_out = 0;

    for (size_t i = 0; i < n_tasks; i++) {
        pipeline_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.task = &g_tasks[i];

        agentos_config_t cfg = {
            .worker_count = 2,
            .log_path = NULL,
        };
        agentos_runtime_t *rt = NULL;
        if (agentos_create(&cfg, &rt) != AGENT_OK || rt == NULL) {
            return 1;
        }
        agent_spawn_args_t c_spawn = {
            .name = "coord",
            .entry = eval2_coord,
            .arg = &ctx,
            .cancel_policy = CANCEL_CASCADE,
        };
        agent_spawn_rt(rt, NULL, &c_spawn, &ctx.coord_id);
        agentos_run_rt(rt);
        agentos_shutdown_rt(rt);

        double ms = (double)ctx.wall_ns / 1e6;
        total_ms += ms;
        total_in += ctx.stats.input_tokens;
        total_out += ctx.stats.output_tokens;
        if (ctx.passed) {
            passed++;
        }

        printf("EVAL2,%s,%s,pass=%d,wall_ms=%.2f,in_tok=%u,out_tok=%u,expected=%s,preview=%.64s\n",
               g_tasks[i].id,
               g_tasks[i].category,
               ctx.passed ? 1 : 0,
               ms,
               ctx.stats.input_tokens,
               ctx.stats.output_tokens,
               g_tasks[i].expected,
               ctx.answer_preview);
    }

    double tok_s = total_ms > 0.0 ? ((double)total_out / (total_ms / 1000.0)) : 0.0;
    printf("EVAL2_SUMMARY,passed=%zu/%zu,total_ms=%.2f,mean_ms=%.2f,total_in=%llu,total_out=%llu,tok_per_s=%.2f\n",
           passed,
           n_tasks,
           total_ms,
           total_ms / (double)n_tasks,
           (unsigned long long)total_in,
           (unsigned long long)total_out,
           tok_s);
    return 0;
}

/* =========================================================================
 * Eval 3: In-flight cancellation during active Ollama generation
 * ========================================================================= */

typedef struct {
    agentos_status_t llm_rc;
    uint64_t cancel_ack_ns;
    uint64_t total_ns;
} cancel_ctx_t;

static void eval3_llm(agent_t *self, void *arg) {
    cancel_ctx_t *ctx = arg;
    char resp[4096];
    size_t len = 0;
    llm_stats_t stats;
    ctx->llm_rc = agent_llm_generate(
        self,
        "Write a concise 120-word summary of operating system microkernels. /no_think",
        resp,
        sizeof(resp),
        &len,
        &stats);
}

static void eval3_root(agent_t *self, void *arg) {
    cancel_ctx_t *ctx = arg;
    uint32_t llm_id = 0;
    uint64_t t0 = now_ns();
    agent_spawn_args_t s = {
        .name = "eval3_llm",
        .entry = eval3_llm,
        .arg = ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &s, &llm_id);
    agent_sleep(self, 250000000ull); /* allow HTTP request to enter Ollama */
    uint64_t tc0 = now_ns();
    agent_signal(llm_id, SIG_CANCEL);
    agent_join_cancel(self, llm_id);
    uint64_t tc1 = now_ns();
    ctx->cancel_ack_ns = tc1 - tc0;
    ctx->total_ns = tc1 - t0;
}

static int run_eval3_cancel(void) {
    cancel_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));

    agentos_config_t cfg = {
        .worker_count = 1,
        .log_path = NULL,
    };
    agentos_runtime_t *rt = NULL;
    if (agentos_create(&cfg, &rt) != AGENT_OK || rt == NULL) {
        return 1;
    }
    uint32_t root_id = 0;
    agent_spawn_args_t s = {
        .name = "eval3_root",
        .entry = eval3_root,
        .arg = &ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn_rt(rt, NULL, &s, &root_id);
    agentos_run_rt(rt);
    agentos_shutdown_rt(rt);

    printf("EVAL3,inflight_cancel,llm_rc=%s,cancel_ack_ms=%.2f,total_ms=%.2f\n",
           agentos_status_str(ctx.llm_rc),
           (double)ctx.cancel_ack_ns / 1e6,
           (double)ctx.total_ns / 1e6);
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *provider = getenv("AGENTOS_LLM");
    const char *model = getenv("OLLAMA_MODEL");
    printf("CONFIG,provider=%s,model=%s\n",
           provider ? provider : "mock",
           model ? model : "default");

    if (run_eval1_nonblocking() != 0) {
        return 1;
    }
    if (run_eval2_task_suite() != 0) {
        return 1;
    }
    if (run_eval3_cancel() != 0) {
        return 1;
    }
    return 0;
}
