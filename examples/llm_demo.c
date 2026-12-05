#include "agentos.h"

#include <stdio.h>

static void root(agent_t *self, void *arg) {
    (void)arg;
    char response[1024];
    size_t len = 0;
    llm_stats_t stats;
    agentos_status_t rc = agent_llm_generate(self,
                                             "Give one short sentence about cooperative scheduling.",
                                             response,
                                             sizeof(response),
                                             &len,
                                             &stats);
    if (rc != AGENT_OK) {
        printf("llm error: %s\n%s\n", agentos_status_str(rc), response);
        return;
    }
    printf("provider response (%zu bytes): %s\n", len, response);
}

int main(void) {
    agentos_config_t cfg = {
        .worker_count = 1,
        .log_path = "llm_demo.jsonl",
    };
    uint32_t root_id;
    agent_spawn_args_t spawn = {
        .name = "llm_root",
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
