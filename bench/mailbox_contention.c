#include "agentos.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t receiver;
    int messages;
} sender_arg_t;

static void receiver(agent_t *self, void *arg) {
    int total = *(int *)arg;
    char buf[32];
    for (int i = 0; i < total; i++) {
        size_t len = 0;
        uint32_t from = 0;
        if (agent_recv(self, buf, sizeof(buf), &len, &from) != AGENT_OK) {
            return;
        }
    }
}

static void sender(agent_t *self, void *arg) {
    (void)self;
    sender_arg_t *cfg = arg;
    for (int i = 0; i < cfg->messages; i++) {
        while (agent_send(cfg->receiver, "x", 1) == AGENT_EAGAIN) {
            agent_sleep(self, 1000000ull);
        }
    }
}

static void root(agent_t *self, void *arg) {
    int senders = ((int *)arg)[0];
    int messages = ((int *)arg)[1];
    int total = senders * messages;
    uint32_t rx;
    uint32_t *ids = calloc((size_t)senders, sizeof(*ids));
    sender_arg_t *sender_args = calloc((size_t)senders, sizeof(*sender_args));
    agent_spawn_args_t rx_spawn = {
        .name = "receiver",
        .entry = receiver,
        .arg = &total,
        .cancel_policy = CANCEL_CASCADE,
        .mailbox_capacity = 256,
    };
    agent_spawn(self, &rx_spawn, &rx);
    for (int i = 0; i < senders; i++) {
        sender_args[i].receiver = rx;
        sender_args[i].messages = messages;
        agent_spawn_args_t spawn = {
            .name = "sender",
            .entry = sender,
            .arg = &sender_args[i],
            .cancel_policy = CANCEL_DETACH,
        };
        agent_spawn(self, &spawn, &ids[i]);
    }
    for (int i = 0; i < senders; i++) {
        agent_join(self, ids[i], NULL);
    }
    agent_join(self, rx, NULL);
    free(sender_args);
    free(ids);
}

int main(int argc, char **argv) {
    int params[2] = {
        argc > 1 ? atoi(argv[1]) : 8,
        argc > 2 ? atoi(argv[2]) : 1000,
    };
    agentos_config_t cfg = {
        .worker_count = 4,
        .log_path = "bench_mailbox_contention.jsonl",
        .meter_csv_path = "bench_mailbox_contention.csv",
    };
    uint32_t root_id;
    agent_spawn_args_t spawn = {
        .name = "bench_mailbox_root",
        .entry = root,
        .arg = params,
        .cancel_policy = CANCEL_CASCADE,
    };
    agentos_init(&cfg);
    agent_spawn(NULL, &spawn, &root_id);
    agentos_run();
    agentos_shutdown();
    printf("benchmark,senders,messages\nmailbox_contention,%d,%d\n",
           params[0], params[1]);
    return 0;
}
