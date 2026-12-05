#include "agentos.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int stage;
    uint32_t next_id;
} stage_arg_t;

static stage_arg_t g_args[3];

static void stage(agent_t *self, void *arg) {
    stage_arg_t *cfg = arg;
    char buf[128];
    char out[160];
    size_t len = 0;
    uint32_t sender = 0;
    if (agent_recv(self, buf, sizeof(buf) - 1, &len, &sender) != AGENT_OK) {
        return;
    }
    buf[len] = '\0';
    snprintf(out, sizeof(out), "%s -> stage%d", buf, cfg->stage);
    agent_log(self, "stage %d received from %u", cfg->stage, sender);
    if (cfg->next_id != 0) {
        agent_send(cfg->next_id, out, strlen(out));
    } else {
        printf("%s\n", out);
    }
}

static void root(agent_t *self, void *arg) {
    (void)arg;
    uint32_t ids[3];
    for (int i = 2; i >= 0; i--) {
        g_args[i].stage = i + 1;
        g_args[i].next_id = i == 2 ? 0 : ids[i + 1];
        agent_spawn_args_t spawn = {
            .name = "stage",
            .entry = stage,
            .arg = &g_args[i],
            .cancel_policy = CANCEL_CASCADE,
        };
        agent_spawn(self, &spawn, &ids[i]);
    }
    agent_send(ids[0], "start", 5);
    for (int i = 0; i < 3; i++) {
        agent_join(self, ids[i], NULL);
    }
}

int main(void) {
    agentos_config_t cfg = {
        .worker_count = 2,
        .log_path = "pipeline.jsonl",
        .meter_csv_path = "pipeline_meter.csv",
    };
    uint32_t root_id;
    agent_spawn_args_t spawn = {
        .name = "pipeline_root",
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
