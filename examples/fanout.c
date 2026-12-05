#include "agentos.h"

#include <stdio.h>
#include <stdlib.h>

static void worker(agent_t *self, void *arg) {
    int id = *(int *)arg;
    agent_sleep(self, (uint64_t)(id % 5 + 1) * 1000000ull);
    agent_log(self, "fanout worker %d complete", id);
}

static void root(agent_t *self, void *arg) {
    int n = *(int *)arg;
    uint32_t ids[128];
    int worker_ids[128];
    if (n > 128) {
        n = 128;
    }
    for (int i = 0; i < n; i++) {
        worker_ids[i] = i;
        agent_spawn_args_t spawn = {
            .name = "fanout_worker",
            .entry = worker,
            .arg = &worker_ids[i],
            .cancel_policy = CANCEL_DETACH,
        };
        agent_spawn(self, &spawn, &ids[i]);
    }
    for (int i = 0; i < n; i++) {
        agent_join(self, ids[i], NULL);
    }
    printf("joined %d workers\n", n);
}

int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 16;
    agentos_config_t cfg = {
        .worker_count = 4,
        .log_path = "fanout.jsonl",
    };
    uint32_t root_id;
    agent_spawn_args_t spawn = {
        .name = "fanout_root",
        .entry = root,
        .arg = &n,
        .cancel_policy = CANCEL_CASCADE,
    };
    if (agentos_init(&cfg) != AGENT_OK) {
        return 1;
    }
    agent_spawn(NULL, &spawn, &root_id);
    agentos_run();
    agentos_shutdown();
    return 0;
}
