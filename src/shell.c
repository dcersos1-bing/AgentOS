#include "agentos.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void echo_agent(agent_t *self, void *arg) {
    (void)arg;
    char buf[512];
    while (true) {
        size_t len = 0;
        uint32_t sender = 0;
        agentos_status_t rc = agent_recv(self, buf, sizeof(buf) - 1, &len, &sender);
        if (rc == AGENT_ECANCELLED) {
            return;
        }
        if (rc != AGENT_OK) {
            continue;
        }
        buf[len] = '\0';
        if (strcmp(buf, "quit") == 0) {
            return;
        }
        printf("[echo <- %u] %s\n", sender, buf);
        fflush(stdout);
    }
}

static void ticker_agent(agent_t *self, void *arg) {
    int count = arg != NULL ? *(int *)arg : 10;
    for (int i = 0; i < count; i++) {
        if (agent_sleep(self, 1000000000ull) != AGENT_OK) {
            return;
        }
        agent_log(self, "tick %d", i + 1);
    }
}

static void print_help(void) {
    puts("commands:");
    puts("  spawn echo [name]");
    puts("  spawn ticker [count]");
    puts("  ps");
    puts("  send <id> <text>");
    puts("  pause <id> | resume <id> | cancel <id> | kill <id>");
    puts("  reap <id> | reap all");
    puts("  log tail [n]");
    puts("  meter");
    puts("  help");
    puts("  quit");
}

static void cmd_ps(void) {
    agent_snapshot_t rows[256];
    size_t n = 0;
    agentos_status_t rc = agent_ps(rows, 256, &n);
    if (rc != AGENT_OK && rc != AGENT_EAGAIN) {
        printf("error: %s\n", agentos_status_str(rc));
        return;
    }
    puts("ID  NAME                 PARENT  STATE          PRI  PAUSED  CPU(ms)  MSGS");
    for (size_t i = 0; i < n; i++) {
        printf("%-3u %-20s %-7u %-14s %-4u %-7s %-8.2f sent=%u recv=%u\n",
               rows[i].id, rows[i].name, rows[i].parent_id,
               agentos_state_str(rows[i].state), rows[i].priority,
               rows[i].paused ? "yes" : "no",
               rows[i].cpu_time_ns / 1000000.0,
               rows[i].messages_sent, rows[i].messages_recv);
    }
}

static void cmd_meter(void) {
    agent_snapshot_t rows[512];
    size_t n = 0;
    size_t live = 0;
    size_t zombies = 0;
    size_t alloc = 0;
    size_t freed = 0;
    uint64_t sched_count = 0;
    uint64_t sched_total = 0;
    uint64_t sched_max = 0;
    agent_ps(rows, 512, &n);
    for (size_t i = 0; i < n; i++) {
        if (rows[i].state != AGENT_COMPLETED && rows[i].state != AGENT_ZOMBIE) {
            live++;
        } else if (rows[i].state == AGENT_ZOMBIE) {
            zombies++;
        }
        alloc += rows[i].bytes_allocated;
        freed += rows[i].bytes_freed;
        sched_count += rows[i].schedule_count;
        sched_total += rows[i].schedule_wait_total_ns;
        if (rows[i].schedule_wait_max_ns > sched_max) {
            sched_max = rows[i].schedule_wait_max_ns;
        }
    }
    agentos_metrics_t m;
    printf("agents: %zu live, %zu zombies, %zu total\n", live, zombies, n);
    printf("agentos-counted allocation: %zu allocated, %zu freed\n", alloc, freed);
    printf("sched latency: avg %.2f us, max %.2f us over %" PRIu64 " dispatches\n",
           sched_count == 0 ? 0.0 : (sched_total / (double)sched_count) / 1000.0,
           sched_max / 1000.0, sched_count);
    if (agentos_metrics_get(&m) == AGENT_OK) {
        printf("queues: ready=%zu, timers=%zu, log_dropped=%" PRIu64 "\n",
               m.ready_depth, m.timer_depth, m.log_dropped);
    }
}

static void cmd_log_tail(int n) {
    FILE *f = fopen("agentos_shell.jsonl", "r");
    char lines[64][1024];
    int count = 0;
    if (n < 1) {
        n = 10;
    }
    if (n > 64) {
        n = 64;
    }
    if (f == NULL) {
        puts("no log file");
        return;
    }
    while (fgets(lines[count % n], sizeof(lines[0]), f) != NULL) {
        count++;
    }
    fclose(f);
    int start = count > n ? count - n : 0;
    for (int i = start; i < count; i++) {
        fputs(lines[i % n], stdout);
    }
}

static char *next_token(char **cursor) {
    char *s = *cursor;
    while (*s != '\0' && isspace((unsigned char)*s)) {
        s++;
    }
    if (*s == '\0') {
        *cursor = s;
        return NULL;
    }
    char *start = s;
    while (*s != '\0' && !isspace((unsigned char)*s)) {
        s++;
    }
    if (*s != '\0') {
        *s++ = '\0';
    }
    *cursor = s;
    return start;
}

int main(void) {
    agentos_config_t cfg = {
        .worker_count = 2,
        .log_path = "agentos_shell.jsonl",
        .meter_csv_path = "agentos_shell.csv",
    };
    char line[1024];
    int ticker_count = 10;

    if (agentos_init(&cfg) != AGENT_OK) {
        fputs("failed to initialize AgentOS\n", stderr);
        return 1;
    }
    print_help();
    while (true) {
        fputs("agentos> ", stdout);
        fflush(stdout);
        if (fgets(line, sizeof(line), stdin) == NULL) {
            break;
        }
        line[strcspn(line, "\n")] = '\0';
        char *cursor = line;
        char *cmd = next_token(&cursor);
        if (cmd == NULL) {
            continue;
        }
        if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0) {
            break;
        } else if (strcmp(cmd, "help") == 0) {
            print_help();
        } else if (strcmp(cmd, "ps") == 0) {
            cmd_ps();
        } else if (strcmp(cmd, "meter") == 0) {
            cmd_meter();
        } else if (strcmp(cmd, "log") == 0) {
            char *sub = next_token(&cursor);
            char *num = next_token(&cursor);
            if (sub != NULL && strcmp(sub, "tail") == 0) {
                cmd_log_tail(num != NULL ? atoi(num) : 10);
            }
        } else if (strcmp(cmd, "reap") == 0) {
            char *arg = next_token(&cursor);
            if (arg == NULL) {
                puts("usage: reap <id>|all");
            } else if (strcmp(arg, "all") == 0) {
                size_t reaped = 0;
                agentos_status_t rc = agent_reap_completed(&reaped);
                printf("%s reaped=%zu\n", agentos_status_str(rc), reaped);
            } else {
                uint32_t id = (uint32_t)strtoul(arg, NULL, 10);
                puts(agentos_status_str(agent_reap(id)));
            }
        } else if (strcmp(cmd, "spawn") == 0) {
            char *kind = next_token(&cursor);
            uint32_t id = 0;
            if (kind != NULL && strcmp(kind, "ticker") == 0) {
                char *count = next_token(&cursor);
                ticker_count = count != NULL ? atoi(count) : 10;
                agent_spawn_args_t spawn = {
                    .name = "ticker",
                    .entry = ticker_agent,
                    .arg = &ticker_count,
                    .cancel_policy = CANCEL_DETACH,
                };
                agentos_status_t rc = agent_spawn(NULL, &spawn, &id);
                printf("%s agent %u\n", agentos_status_str(rc), id);
            } else {
                char *name = next_token(&cursor);
                agent_spawn_args_t spawn = {
                    .name = name != NULL ? name : "echo",
                    .entry = echo_agent,
                    .cancel_policy = CANCEL_DETACH,
                };
                agentos_status_t rc = agent_spawn(NULL, &spawn, &id);
                printf("%s agent %u\n", agentos_status_str(rc), id);
            }
        } else if (strcmp(cmd, "send") == 0) {
            char *id_s = next_token(&cursor);
            while (*cursor != '\0' && isspace((unsigned char)*cursor)) {
                cursor++;
            }
            if (id_s == NULL || *cursor == '\0') {
                puts("usage: send <id> <text>");
            } else {
                uint32_t id = (uint32_t)strtoul(id_s, NULL, 10);
                agentos_status_t rc = agent_send(id, cursor, strlen(cursor));
                puts(agentos_status_str(rc));
            }
        } else if (strcmp(cmd, "pause") == 0 || strcmp(cmd, "resume") == 0 ||
                   strcmp(cmd, "cancel") == 0 || strcmp(cmd, "kill") == 0) {
            char *id_s = next_token(&cursor);
            if (id_s == NULL) {
                puts("missing id");
                continue;
            }
            uint32_t id = (uint32_t)strtoul(id_s, NULL, 10);
            agent_signal_t sig = SIG_CANCEL;
            if (strcmp(cmd, "pause") == 0) {
                sig = SIG_PAUSE;
            } else if (strcmp(cmd, "resume") == 0) {
                sig = SIG_RESUME;
            } else if (strcmp(cmd, "kill") == 0) {
                sig = SIG_KILL;
            }
            puts(agentos_status_str(agent_signal(id, sig)));
        } else {
            puts("unknown command");
        }
    }
    agentos_shutdown();
    return 0;
}
