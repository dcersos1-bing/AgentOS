#include "agentos.h"

#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int depth;
    int fanout;
} tree_arg_t;

static void node(agent_t *self, void *arg) {
    tree_arg_t cfg = *(tree_arg_t *)arg;
    uint32_t children[64];
    tree_arg_t child_cfg = {
        .depth = cfg.depth - 1,
        .fanout = cfg.fanout,
    };
    int n = cfg.fanout > 64 ? 64 : cfg.fanout;
    if (cfg.depth > 0) {
        for (int i = 0; i < n; i++) {
            agent_spawn_args_t spawn = {
                .name = "tree",
                .entry = node,
                .arg = &child_cfg,
                .cancel_policy = CANCEL_CASCADE,
            };
            agent_spawn(self, &spawn, &children[i]);
        }
    }
    while (agent_sleep(self, 10000000ull) == AGENT_OK) {
    }
}

static void root(agent_t *self, void *arg) {
    tree_arg_t cfg = *(tree_arg_t *)arg;
    uint32_t tree;
    agent_spawn_args_t spawn = {
        .name = "tree_root",
        .entry = node,
        .arg = &cfg,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &spawn, &tree);
    agent_sleep(self, 50000000ull);
    agent_signal(tree, SIG_CANCEL);
    agent_join_cancel(self, tree);
}

int main(int argc, char **argv) {
    tree_arg_t cfg = {
        .depth = argc > 1 ? atoi(argv[1]) : 4,
        .fanout = argc > 2 ? atoi(argv[2]) : 3,
    };
    agentos_config_t rt = {
        .worker_count = 4,
        .log_path = "bench_cancel_propagation.jsonl",
        .meter_csv_path = "bench_cancel_propagation.csv",
    };
    uint32_t root_id;
    agent_spawn_args_t spawn = {
        .name = "bench_cancel_root",
        .entry = root,
        .arg = &cfg,
        .cancel_policy = CANCEL_CASCADE,
    };
    agentos_init(&rt);
    agent_spawn(NULL, &spawn, &root_id);
    agentos_run();
    agentos_shutdown();
    printf("benchmark,depth,fanout\ncancel_propagation,%d,%d\n",
           cfg.depth, cfg.fanout);
    return 0;
}
