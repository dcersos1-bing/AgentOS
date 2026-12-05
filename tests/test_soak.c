#include "agentos.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

static atomic_int g_done;

static void soak_worker(agent_t *self, void *arg) {
    int mode = *(int *)arg;
    if (mode % 3 == 0) {
        agent_sleep(self, 200000ull);
    } else if (mode % 3 == 1) {
        char buf[32];
        size_t len = 0;
        agent_recv_timeout(self, buf, sizeof(buf), &len, NULL, 200000ull);
    } else {
        void *p = agent_alloc(self, 64);
        agent_free(self, p);
    }
    atomic_fetch_add(&g_done, 1);
}

static void soak_root(agent_t *self, void *arg) {
    int rounds = *(int *)arg;
    enum { BATCH = 32 };
    static int modes[BATCH];
    for (int r = 0; r < rounds; r++) {
        uint32_t ids[BATCH];
        for (int i = 0; i < BATCH; i++) {
            modes[i] = r * BATCH + i;
            agent_spawn_args_t args = {
                .name = "soak",
                .entry = soak_worker,
                .arg = &modes[i],
                .priority = (uint8_t)(i % 8),
                .cancel_policy = CANCEL_DETACH,
                .memory_limit_bytes = 4096,
            };
            if (agent_spawn(self, &args, &ids[i]) != AGENT_OK) {
                fprintf(stderr, "soak spawn failed\n");
                exit(1);
            }
            if (i % 4 == 1) {
                agent_send(ids[i], "hi", 2);
            }
            if (i % 11 == 0) {
                agent_signal(ids[i], SIG_PAUSE);
                agent_signal(ids[i], SIG_RESUME);
            }
            if (i % 13 == 0) {
                agent_signal(ids[i], SIG_KILL);
            } else if (i % 7 == 0) {
                agent_signal(ids[i], SIG_CANCEL);
            }
        }
        for (int i = 0; i < BATCH; i++) {
            agent_join(self, ids[i], NULL);
        }
        agent_reap_completed(NULL);
    }
}

int main(void) {
    const char *env_rounds = getenv("AGENTOS_SOAK_ROUNDS");
    int rounds = env_rounds != NULL ? atoi(env_rounds) : 10;
    if (rounds < 1) {
        rounds = 10;
    }
    agentos_config_t cfg = {
        .worker_count = 4,
        .log_path = "test_soak.jsonl",
        .priority_scheduler = true,
        .time_slice_ns = 1000000ull,
    };
    agentos_runtime_t *rt = NULL;
    uint32_t root = 0;
    agent_spawn_args_t args = {
        .name = "soak_root",
        .entry = soak_root,
        .arg = &rounds,
        .cancel_policy = CANCEL_CASCADE,
    };
    atomic_store(&g_done, 0);
    if (agentos_create(&cfg, &rt) != AGENT_OK) {
        return 1;
    }
    if (agent_spawn_rt(rt, NULL, &args, &root) != AGENT_OK) {
        return 1;
    }
    if (agentos_run_rt(rt) != AGENT_OK) {
        return 1;
    }
    if (agentos_shutdown_rt(rt) != AGENT_OK) {
        return 1;
    }
    int min_done = rounds * 22;
    int max_done = rounds * 32;
    if (atomic_load(&g_done) < min_done || atomic_load(&g_done) > max_done) {
        fprintf(stderr, "soak expected %d..%d completions, got %d\n",
                min_done, max_done, atomic_load(&g_done));
        return 1;
    }
    puts("agentos soak passed");
    return 0;
}
