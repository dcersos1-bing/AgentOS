#include "agentos.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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

static void sanitize_preview(const char *src, char *dst, size_t dst_cap) {
    size_t n = strlen(src);
    if (n >= dst_cap) {
        n = dst_cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
    for (size_t i = 0; i < n; i++) {
        if (dst[i] == '\n' || dst[i] == '\r' || dst[i] == ',') {
            dst[i] = ' ';
        }
    }
}

/* Strip optional markdown code fences (```python ... ```) if emitted. */
static void strip_code_fences(const char *src, char *dst, size_t dst_cap) {
    const char *p = skip_think_block(src);
    const char *fence = strstr(p, "```");
    if (fence != NULL) {
        const char *line_end = strchr(fence + 3, '\n');
        if (line_end != NULL) {
            const char *start = line_end + 1;
            const char *end_fence = strstr(start, "```");
            size_t len = end_fence ? (size_t)(end_fence - start) : strlen(start);
            if (len >= dst_cap) {
                len = dst_cap - 1;
            }
            memcpy(dst, start, len);
            dst[len] = '\0';
            return;
        }
    }
    snprintf(dst, dst_cap, "%s", p);
}

/* =========================================================================
 * Workflow 1: Map-Reduce Incident Log Triage (1 Dispatcher + 3 Analysts + 1 Aggregator)
 * ========================================================================= */

typedef struct {
    const char *subsystem;
    const char *log_line;
} shard_spec_t;

typedef struct {
    uint32_t agg_id;
    uint32_t disp_id;
    const shard_spec_t *shards;
    atomic_uint_fast32_t in_tok;
    atomic_uint_fast32_t out_tok;
    int recall_count;
    bool priority_ok;
    uint64_t wall_ns;
    char report_preview[128];
} mapreduce_ctx_t;

typedef struct {
    mapreduce_ctx_t *mr;
    int idx;
} analyst_arg_t;

static void mr_analyst(agent_t *self, void *arg) {
    analyst_arg_t *a = arg;
    char msg[512];
    size_t mlen = 0;
    uint32_t sender = 0;
    if (agent_recv(self, msg, sizeof(msg) - 1, &mlen, &sender) != AGENT_OK) {
        return;
    }
    msg[mlen] = '\0';

    char prompt[1024];
    snprintf(prompt, sizeof(prompt),
             "Analyze this %s log line. Reply in one short line with SEVERITY (LOW, WARN, HIGH, or CRITICAL) and CAUSE: %s /no_think",
             a->mr->shards[a->idx].subsystem, msg);

    char resp[2048];
    size_t rlen = 0;
    llm_stats_t stats;
    if (agent_llm_generate(self, prompt, resp, sizeof(resp), &rlen, &stats) != AGENT_OK) {
        snprintf(resp, sizeof(resp), "ERROR");
    } else {
        atomic_fetch_add(&a->mr->in_tok, stats.input_tokens);
        atomic_fetch_add(&a->mr->out_tok, stats.output_tokens);
    }

    char out[2304];
    snprintf(out, sizeof(out), "[%s] %s",
             a->mr->shards[a->idx].subsystem, skip_think_block(resp));
    agent_send(a->mr->agg_id, out, strlen(out));
}

static void mr_aggregator(agent_t *self, void *arg) {
    mapreduce_ctx_t *mr = arg;
    char combined[4096];
    size_t pos = 0;
    combined[0] = '\0';

    for (int i = 0; i < 3; i++) {
        char buf[2304];
        size_t len = 0;
        uint32_t sender = 0;
        if (agent_recv(self, buf, sizeof(buf) - 1, &len, &sender) == AGENT_OK) {
            buf[len] = '\0';
            int w = snprintf(combined + pos, sizeof(combined) - pos, "%s\n", buf);
            if (w > 0 && (size_t)w < sizeof(combined) - pos) {
                pos += (size_t)w;
            }
        }
    }

    char prompt[4600];
    snprintf(prompt, sizeof(prompt),
             "Given these 3 subsystem triage findings, identify the highest-severity subsystem and summarize the top action in 2 short sentences:\n%s /no_think",
             combined);

    char resp[2048];
    size_t rlen = 0;
    llm_stats_t stats;
    if (agent_llm_generate(self, prompt, resp, sizeof(resp), &rlen, &stats) != AGENT_OK) {
        snprintf(resp, sizeof(resp), "ERROR");
    } else {
        atomic_fetch_add(&mr->in_tok, stats.input_tokens);
        atomic_fetch_add(&mr->out_tok, stats.output_tokens);
    }

    const char *clean = skip_think_block(resp);
    int recall = 0;
    if (ci_contains(combined, "auth") || ci_contains(combined, "JWT")) recall++;
    if (ci_contains(combined, "sched") || ci_contains(combined, "fiber")) recall++;
    if (ci_contains(combined, "storage") || ci_contains(combined, "nvme") || ci_contains(combined, "I/O")) recall++;
    mr->recall_count = recall;
    mr->priority_ok = ci_contains(clean, "storage") || ci_contains(clean, "nvme") ||
                      ci_contains(clean, "I/O") || ci_contains(clean, "CRITICAL");
    sanitize_preview(clean, mr->report_preview, sizeof(mr->report_preview));

    agent_send(mr->disp_id, "DONE", 4);
}

static void mr_dispatcher(agent_t *self, void *arg) {
    mapreduce_ctx_t *mr = arg;
    uint64_t t0 = now_ns();

    agent_spawn_args_t agg_sp = {
        .name = "mr_agg",
        .entry = mr_aggregator,
        .arg = mr,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &agg_sp, &mr->agg_id);

    analyst_arg_t a_args[3];
    uint32_t aids[3] = {0};
    for (int i = 0; i < 3; i++) {
        a_args[i].mr = mr;
        a_args[i].idx = i;
        agent_spawn_args_t sp = {
            .name = "mr_analyst",
            .entry = mr_analyst,
            .arg = &a_args[i],
            .cancel_policy = CANCEL_CASCADE,
        };
        agent_spawn(self, &sp, &aids[i]);
        agent_send(aids[i], mr->shards[i].log_line, strlen(mr->shards[i].log_line));
    }

    char done[16];
    size_t dlen = 0;
    uint32_t sender = 0;
    agent_recv(self, done, sizeof(done) - 1, &dlen, &sender);

    for (int i = 0; i < 3; i++) {
        agent_join(self, aids[i], NULL);
    }
    agent_join(self, mr->agg_id, NULL);
    mr->wall_ns = now_ns() - t0;
}

static int run_workflow1_mapreduce(void) {
    static const shard_spec_t shards[3] = {
        {"auth", "2026-12-03T10:01Z ERROR authd: invalid JWT signature from 10.0.4.12 (3 retries)"},
        {"scheduler", "2026-12-03T10:02Z WARN sched: fiber queue depth reached 128 on worker 2"},
        {"storage", "2026-12-03T10:03Z CRITICAL storage: nvme0n1 read I/O timeout after 5000ms, fs remounted ro"},
    };
    mapreduce_ctx_t mr;
    memset(&mr, 0, sizeof(mr));
    mr.shards = shards;
    atomic_init(&mr.in_tok, 0);
    atomic_init(&mr.out_tok, 0);

    agentos_config_t cfg = {.worker_count = 4, .log_path = NULL};
    agentos_runtime_t *rt = NULL;
    if (agentos_create(&cfg, &rt) != AGENT_OK || rt == NULL) {
        return 1;
    }
    agent_spawn_args_t sp = {
        .name = "mr_disp",
        .entry = mr_dispatcher,
        .arg = &mr,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn_rt(rt, NULL, &sp, &mr.disp_id);
    agentos_run_rt(rt);
    agentos_shutdown_rt(rt);

    double ms = (double)mr.wall_ns / 1e6;
    uint32_t in_t = atomic_load(&mr.in_tok);
    uint32_t out_t = atomic_load(&mr.out_tok);
    double tok_s = ms > 0.0 ? ((double)out_t / (ms / 1000.0)) : 0.0;

    printf("WF1,mapreduce_triage,agents=5,recall=%d/3,priority_ok=%d,wall_ms=%.2f,in_tok=%u,out_tok=%u,tok_per_s=%.2f,preview=%.64s\n",
           mr.recall_count,
           mr.priority_ok ? 1 : 0,
           ms,
           in_t,
           out_t,
           tok_s,
           mr.report_preview);
    return 0;
}

/* =========================================================================
 * Workflow 2: Generate -> Sandbox-Execute -> Repair Loop
 * ========================================================================= */

typedef struct {
    const char *id;
    const char *spec_prompt;
    const char *test_footer;
} code_task_t;

static const code_task_t g_code_tasks[] = {
    {
        "C1",
        "Write a Python 3 function def sum_even(nums): that returns the sum of even integers in list nums. Reply with ONLY raw Python code, no markdown fences, no explanation. /no_think",
        "\nassert sum_even([1, 2, 3, 4, 6]) == 12\nassert sum_even([-2, 5, 8]) == 6\nassert sum_even([]) == 0\nprint('OK')\n"
    },
    {
        "C2",
        "Write a Python 3 function def count_words(s): that returns the number of whitespace-separated words in string s. Reply with ONLY raw Python code, no markdown fences, no explanation. /no_think",
        "\nassert count_words('hello world  from agentos') == 4\nassert count_words('   ') == 0\nassert count_words('') == 0\nprint('OK')\n"
    },
};

/* Runs inside agent_isolated_run child process: executes python3 -c <code> */
static int sandbox_python_exec(const void *in,
                               size_t in_len,
                               void *out,
                               size_t out_cap,
                               size_t *out_len) {
    char script[8192];
    size_t n = in_len < sizeof(script) - 1 ? in_len : sizeof(script) - 1;
    memcpy(script, in, n);
    script[n] = '\0';

    int pfd[2];
    if (pipe(pfd) != 0) {
        return 125;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return 125;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        execlp("python3", "python3", "-c", script, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    size_t total = 0;
    while (total + 1 < out_cap) {
        ssize_t r = read(pfd[0], (char *)out + total, out_cap - 1 - total);
        if (r <= 0) {
            break;
        }
        total += (size_t)r;
    }
    close(pfd[0]);
    ((char *)out)[total] = '\0';
    *out_len = total;

    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        return 125;
    }
    if (WIFEXITED(st)) {
        return WEXITSTATUS(st);
    }
    return 128;
}

typedef struct {
    const code_task_t *task;
    uint32_t runner_id;
    uint32_t coord_id;
    bool pass_at_1;
    bool pass_final;
    int rounds;
    uint32_t in_tok;
    uint32_t out_tok;
    uint64_t wall_ns;
    char err_preview[96];
} repair_ctx_t;

static void wf2_runner(agent_t *self, void *arg) {
    repair_ctx_t *ctx = arg;
    for (;;) {
        char code[4096];
        size_t len = 0;
        uint32_t sender = 0;
        if (agent_recv(self, code, sizeof(code) - 1, &len, &sender) != AGENT_OK) {
            return;
        }
        code[len] = '\0';
        if (strcmp(code, "QUIT") == 0) {
            return;
        }

        char combined[6144];
        snprintf(combined, sizeof(combined), "%s\n%s", code, ctx->task->test_footer);

        char out[1024];
        size_t out_len = 0;
        int exit_code = -1;
        agent_isolated_limits_t lim = {
            .memory_limit_bytes = 128u * 1024u * 1024u,
            .cpu_limit_sec = 2,
            .wall_timeout_ns = 3000000000ull,
        };
        agentos_status_t rc = agent_isolated_run(
            self,
            sandbox_python_exec,
            combined,
            strlen(combined),
            out,
            sizeof(out),
            &out_len,
            &lim,
            &exit_code);
        out[out_len] = '\0';

        char reply[1200];
        if (rc == AGENT_OK && exit_code == 0 && strstr(out, "OK") != NULL) {
            snprintf(reply, sizeof(reply), "PASS");
        } else {
            snprintf(reply, sizeof(reply), "FAIL(rc=%d,exit=%d): %.800s",
                     (int)rc, exit_code, out);
        }
        agent_send(sender, reply, strlen(reply));
    }
}

static void wf2_coder_reviewer(agent_t *self, void *arg) {
    repair_ctx_t *ctx = arg;
    uint64_t t0 = now_ns();
    char prompt[2048];
    snprintf(prompt, sizeof(prompt), "%s", ctx->task->spec_prompt);

    for (int round = 1; round <= 3; round++) {
        ctx->rounds = round;
        char resp[4096];
        size_t rlen = 0;
        llm_stats_t stats;
        if (agent_llm_generate(self, prompt, resp, sizeof(resp), &rlen, &stats) != AGENT_OK) {
            snprintf(ctx->err_preview, sizeof(ctx->err_preview), "llm_error");
            break;
        }
        ctx->in_tok += stats.input_tokens;
        ctx->out_tok += stats.output_tokens;

        char code[4096];
        strip_code_fences(resp, code, sizeof(code));
        agent_send(ctx->runner_id, code, strlen(code));

        char verdict[1200];
        size_t vlen = 0;
        uint32_t sender = 0;
        if (agent_recv(self, verdict, sizeof(verdict) - 1, &vlen, &sender) != AGENT_OK) {
            break;
        }
        verdict[vlen] = '\0';

        if (strncmp(verdict, "PASS", 4) == 0) {
            if (round == 1) {
                ctx->pass_at_1 = true;
            }
            ctx->pass_final = true;
            snprintf(ctx->err_preview, sizeof(ctx->err_preview), "none");
            break;
        }
        sanitize_preview(verdict, ctx->err_preview, sizeof(ctx->err_preview));
        snprintf(prompt, sizeof(prompt),
                 "Your previous Python code failed tests with: %.300s\nFix the function for: %s",
                 verdict, ctx->task->spec_prompt);
    }

    agent_send(ctx->runner_id, "QUIT", 4);
    ctx->wall_ns = now_ns() - t0;
    agent_send(ctx->coord_id, "DONE", 4);
}

static void wf2_coord(agent_t *self, void *arg) {
    repair_ctx_t *ctx = arg;
    uint32_t coder_id = 0;

    agent_spawn_args_t r_sp = {
        .name = "wf2_runner",
        .entry = wf2_runner,
        .arg = ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &r_sp, &ctx->runner_id);

    agent_spawn_args_t c_sp = {
        .name = "wf2_coder",
        .entry = wf2_coder_reviewer,
        .arg = ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &c_sp, &coder_id);

    char done[16];
    size_t dlen = 0;
    uint32_t sender = 0;
    agent_recv(self, done, sizeof(done) - 1, &dlen, &sender);

    agent_join(self, coder_id, NULL);
    agent_join(self, ctx->runner_id, NULL);
}

static int run_workflow2_sandbox_repair(void) {
    size_t n = sizeof(g_code_tasks) / sizeof(g_code_tasks[0]);
    size_t p1 = 0, pfinal = 0;
    double total_ms = 0.0;
    uint64_t total_in = 0, total_out = 0;

    for (size_t i = 0; i < n; i++) {
        repair_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.task = &g_code_tasks[i];

        agentos_config_t cfg = {.worker_count = 2, .log_path = NULL};
        agentos_runtime_t *rt = NULL;
        if (agentos_create(&cfg, &rt) != AGENT_OK || rt == NULL) {
            return 1;
        }
        agent_spawn_args_t sp = {
            .name = "wf2_coord",
            .entry = wf2_coord,
            .arg = &ctx,
            .cancel_policy = CANCEL_CASCADE,
        };
        agent_spawn_rt(rt, NULL, &sp, &ctx.coord_id);
        agentos_run_rt(rt);
        agentos_shutdown_rt(rt);

        double ms = (double)ctx.wall_ns / 1e6;
        total_ms += ms;
        total_in += ctx.in_tok;
        total_out += ctx.out_tok;
        if (ctx.pass_at_1) p1++;
        if (ctx.pass_final) pfinal++;

        printf("WF2,%s,pass1=%d,pass_repair=%d,rounds=%d,wall_ms=%.2f,in_tok=%u,out_tok=%u,last_err=%.48s\n",
               g_code_tasks[i].id,
               ctx.pass_at_1 ? 1 : 0,
               ctx.pass_final ? 1 : 0,
               ctx.rounds,
               ms,
               ctx.in_tok,
               ctx.out_tok,
               ctx.err_preview);
    }

    printf("WF2_SUMMARY,pass1=%zu/%zu,pass_repair=%zu/%zu,total_ms=%.2f,total_in=%llu,total_out=%llu\n",
           p1, n, pfinal, n, total_ms,
           (unsigned long long)total_in,
           (unsigned long long)total_out);
    return 0;
}

/* =========================================================================
 * Workflow 3: Guarded Escalation Pipeline (Classifier -> Planner + BudgetSupervisor)
 * ========================================================================= */

typedef struct {
    const char *id;
    const char *ticket;
    bool expect_high;
} ticket_t;

static const ticket_t g_tickets[] = {
    {"TK1", "Users report 502 Bad Gateway on /api/v2/checkout after TLS cert rotation.", true},
    {"TK2", "Typo in README.md installation section: 'agnetos' instead of 'agentos'.", false},
    {"TK3", "Worker memory usage grows by 12MB/hour under sustained mailbox traffic.", true},
};

typedef struct {
    const ticket_t *ticket;
    uint32_t planner_id;
    uint32_t sup_id;
    uint32_t token_budget;
    uint32_t in_tok;
    uint32_t out_tok;
    bool urgency_ok;
    bool budget_ok;
    uint64_t wall_ns;
    char action_preview[96];
} escalate_ctx_t;

static void wf3_planner(agent_t *self, void *arg) {
    escalate_ctx_t *ctx = arg;
    char cls[1024];
    size_t clen = 0;
    uint32_t sender = 0;
    if (agent_recv(self, cls, sizeof(cls) - 1, &clen, &sender) != AGENT_OK) {
        return;
    }
    cls[clen] = '\0';

    char prompt[1600];
    snprintf(prompt, sizeof(prompt),
             "Ticket: %s\nTriage: %s\nPropose one concrete next engineering action in 1 short sentence. /no_think",
             ctx->ticket->ticket, cls);

    char resp[2048];
    size_t rlen = 0;
    llm_stats_t stats;
    if (agent_llm_generate(self, prompt, resp, sizeof(resp), &rlen, &stats) == AGENT_OK) {
        ctx->in_tok += stats.input_tokens;
        ctx->out_tok += stats.output_tokens;
        sanitize_preview(skip_think_block(resp), ctx->action_preview, sizeof(ctx->action_preview));
    } else {
        snprintf(ctx->action_preview, sizeof(ctx->action_preview), "llm_error");
    }
    agent_send(ctx->sup_id, "DONE", 4);
}

static void wf3_classifier(agent_t *self, void *arg) {
    escalate_ctx_t *ctx = arg;
    char prompt[1024];
    snprintf(prompt, sizeof(prompt),
             "Classify urgency (LOW, MEDIUM, or HIGH) and category (OUTAGE, BUG, or DOCS) for this ticket in one short line: %s /no_think",
             ctx->ticket->ticket);

    char resp[2048];
    size_t rlen = 0;
    llm_stats_t stats;
    if (agent_llm_generate(self, prompt, resp, sizeof(resp), &rlen, &stats) != AGENT_OK) {
        snprintf(resp, sizeof(resp), "ERROR");
    } else {
        ctx->in_tok += stats.input_tokens;
        ctx->out_tok += stats.output_tokens;
    }
    const char *clean = skip_think_block(resp);
    if (ctx->ticket->expect_high) {
        ctx->urgency_ok = !ci_contains(clean, "LOW") &&
                          (ci_contains(clean, "HIGH") || ci_contains(clean, "MEDIUM") ||
                           ci_contains(clean, "OUTAGE") || ci_contains(clean, "BUG"));
    } else {
        ctx->urgency_ok = ci_contains(clean, "LOW") || ci_contains(clean, "DOCS");
    }
    agent_send(ctx->planner_id, clean, strlen(clean));
}

static void wf3_supervisor(agent_t *self, void *arg) {
    escalate_ctx_t *ctx = arg;
    uint64_t t0 = now_ns();
    uint32_t cls_id = 0;

    agent_spawn_args_t p_sp = {
        .name = "wf3_planner",
        .entry = wf3_planner,
        .arg = ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &p_sp, &ctx->planner_id);

    agent_spawn_args_t c_sp = {
        .name = "wf3_classifier",
        .entry = wf3_classifier,
        .arg = ctx,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &c_sp, &cls_id);

    char done[16];
    size_t dlen = 0;
    uint32_t sender = 0;
    agent_recv(self, done, sizeof(done) - 1, &dlen, &sender);

    agent_join(self, cls_id, NULL);
    agent_join(self, ctx->planner_id, NULL);
    ctx->wall_ns = now_ns() - t0;
    ctx->budget_ok = (ctx->in_tok + ctx->out_tok) <= ctx->token_budget;
}

static int run_workflow3_escalation(void) {
    size_t n = sizeof(g_tickets) / sizeof(g_tickets[0]);
    size_t urg_ok = 0, bud_ok = 0;
    double total_ms = 0.0;
    uint64_t total_in = 0, total_out = 0;

    for (size_t i = 0; i < n; i++) {
        escalate_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.ticket = &g_tickets[i];
        ctx.token_budget = 600;

        agentos_config_t cfg = {.worker_count = 2, .log_path = NULL};
        agentos_runtime_t *rt = NULL;
        if (agentos_create(&cfg, &rt) != AGENT_OK || rt == NULL) {
            return 1;
        }
        agent_spawn_args_t sp = {
            .name = "wf3_sup",
            .entry = wf3_supervisor,
            .arg = &ctx,
            .cancel_policy = CANCEL_CASCADE,
        };
        agent_spawn_rt(rt, NULL, &sp, &ctx.sup_id);
        agentos_run_rt(rt);
        agentos_shutdown_rt(rt);

        double ms = (double)ctx.wall_ns / 1e6;
        total_ms += ms;
        total_in += ctx.in_tok;
        total_out += ctx.out_tok;
        if (ctx.urgency_ok) urg_ok++;
        if (ctx.budget_ok) bud_ok++;

        printf("WF3,%s,urgency_ok=%d,budget_ok=%d,wall_ms=%.2f,in_tok=%u,out_tok=%u,action=%.64s\n",
               g_tickets[i].id,
               ctx.urgency_ok ? 1 : 0,
               ctx.budget_ok ? 1 : 0,
               ms,
               ctx.in_tok,
               ctx.out_tok,
               ctx.action_preview);
    }

    printf("WF3_SUMMARY,urgency_ok=%zu/%zu,budget_ok=%zu/%zu,mean_ms=%.2f,total_in=%llu,total_out=%llu\n",
           urg_ok, n, bud_ok, n, total_ms / (double)n,
           (unsigned long long)total_in,
           (unsigned long long)total_out);
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *provider = getenv("AGENTOS_LLM");
    const char *model = getenv("OLLAMA_MODEL");
    printf("CONFIG,provider=%s,model=%s\n",
           provider ? provider : "mock",
           model ? model : "default");

    if (run_workflow1_mapreduce() != 0) {
        return 1;
    }
    if (run_workflow2_sandbox_repair() != 0) {
        return 1;
    }
    if (run_workflow3_escalation() != 0) {
        return 1;
    }
    return 0;
}
