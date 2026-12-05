#include "agentos.h"

#include <stdio.h>

static void leaf(agent_t *self, void *arg) {
    (void)arg;
    while (agent_sleep(self, 5000000ull) == AGENT_OK) {
    }
    agent_log(self, "leaf observed cancellation");
}

static void parent(agent_t *self, void *arg) {
    (void)arg;
    uint32_t child;
    agent_spawn_args_t spawn = {
        .name = "leaf",
        .entry = leaf,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &spawn, &child);
    while (agent_sleep(self, 5000000ull) == AGENT_OK) {
    }
    agent_log(self, "parent observed cancellation");
}

static void root(agent_t *self, void *arg) {
    (void)arg;
    uint32_t p;
    agent_spawn_args_t spawn = {
        .name = "parent",
        .entry = parent,
        .cancel_policy = CANCEL_CASCADE,
    };
    agent_spawn(self, &spawn, &p);
    agent_sleep(self, 25000000ull);
    agent_signal(p, SIG_CANCEL);
    agent_join_cancel(self, p);
    printf("cancel cascade completed\n");
}

int main(void) {
    agentos_config_t cfg = {
        .worker_count = 2,
        .log_path = "cancel_demo.jsonl",
    };
    uint32_t root_id;
    agent_spawn_args_t spawn = {
        .name = "cancel_root",
        .entry = root,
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
