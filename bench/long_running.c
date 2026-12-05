#include "agentos.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int loops;
    int bytes;
} churn_arg_t;

static void churn(agent_t *self, void *arg) {
    churn_arg_t cfg = *(churn_arg_t *)arg;
    for (int i = 0; i < cfg.loops; i++) {
        char *buf = agent_alloc(self, (size_t)cfg.bytes);
        if (buf != NULL) {
            memset(buf, i & 0xff, (size_t)cfg.bytes);
            agent_free(self, buf);
        }
        if (agent_sleep(self, 1000000ull) != AGENT_OK) {
            return;
        }
    }
}

static void root(agent_t *self, void *arg) {
    churn_arg_t cfg = *(churn_arg_t *)arg;
    uint32_t ids[16];
    for (int i = 0; i < 16; i++) {
        agent_spawn_args_t spawn = {
            .name = "churn",
            .entry = churn,
            .arg = &cfg,
            .cancel_policy = CANCEL_DETACH,
        };
        agent_spawn(self, &spawn, &ids[i]);
    }
    for (int i = 0; i < 16; i++) {
        agent_join(self, ids[i], NULL);
    }
}

int main(int argc, char **argv) {
    churn_arg_t cfg = {
        .loops = argc > 1 ? atoi(argv[1]) : 1000,
        .bytes = argc > 2 ? atoi(argv[2]) : 4096,
    };
    agentos_config_t rt = {
        .worker_count = 4,
        .log_path = "bench_long_running.jsonl",
        .meter_csv_path = "bench_long_running.csv",
    };
    uint32_t root_id;
    agent_spawn_args_t spawn = {
        .name = "bench_long_root",
        .entry = root,
        .arg = &cfg,
        .cancel_policy = CANCEL_CASCADE,
    };
    agentos_init(&rt);
    agent_spawn(NULL, &spawn, &root_id);
    agentos_run();
    agentos_shutdown();
    printf("benchmark,agents,loops,bytes\nlong_running,16,%d,%d\n",
           cfg.loops, cfg.bytes);
    return 0;
}
