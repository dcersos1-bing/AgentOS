#include "agentos.h"

#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int loops;
} worker_arg_t;

static void yielder(agent_t *self, void *arg) {
    worker_arg_t *cfg = arg;
    for (int i = 0; i < cfg->loops; i++) {
        if (agent_sleep(self, 1000000ull) != AGENT_OK) {
            return;
        }
    }
}

static void root(agent_t *self, void *arg) {
    int n = ((int *)arg)[0];
    int loops = ((int *)arg)[1];
    int priority_mode = ((int *)arg)[2];
    uint32_t *ids = calloc((size_t)n, sizeof(*ids));
    worker_arg_t cfg = { .loops = loops };
    for (int i = 0; i < n; i++) {
        agent_spawn_args_t spawn = {
            .name = "lat_worker",
            .entry = yielder,
            .arg = &cfg,
            .priority = priority_mode ? (uint8_t)(i % 8) : 4,
            .cancel_policy = CANCEL_DETACH,
        };
        agent_spawn(self, &spawn, &ids[i]);
    }
    for (int i = 0; i < n; i++) {
        agent_join(self, ids[i], NULL);
    }
    free(ids);
}

int main(int argc, char **argv) {
    int params[3] = {
        argc > 1 ? atoi(argv[1]) : 100,
        argc > 2 ? atoi(argv[2]) : 20,
        argc > 3 ? atoi(argv[3]) : 0,
    };
    agentos_config_t cfg = {
        .worker_count = 4,
        .log_path = "bench_sched_latency.jsonl",
        .meter_csv_path = "bench_sched_latency.csv",
        .priority_scheduler = params[2] != 0,
    };
    uint32_t root_id;
    agent_spawn_args_t spawn = {
        .name = "bench_sched_root",
        .entry = root,
        .arg = params,
        .cancel_policy = CANCEL_CASCADE,
    };
    agentos_init(&cfg);
    agent_spawn(NULL, &spawn, &root_id);
    agentos_run();
    agentos_shutdown();
    printf("benchmark,agents,loops,scheduler\nsched_latency,%d,%d,%s\n",
           params[0], params[1], params[2] != 0 ? "priority" : "fifo");
    return 0;
}
