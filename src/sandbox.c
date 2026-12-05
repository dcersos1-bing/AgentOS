#include "internal.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int write_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len) {
    char *p = buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

agentos_status_t agent_isolated_run(agent_t *self,
                                    agent_isolated_fn_t fn,
                                    const void *in,
                                    size_t in_len,
                                    void *out,
                                    size_t out_cap,
                                    size_t *out_len,
                                    const agent_isolated_limits_t *limits,
                                    int *out_exit_code) {
    int pfd[2];
    pid_t pid;
    uint64_t start;

    if (self == NULL || tls_agent != self || fn == NULL ||
        (in == NULL && in_len != 0) || (out == NULL && out_cap != 0)) {
        return AGENT_EINVAL;
    }
    if (agent_check_cancel(self) == AGENT_ECANCELLED) {
        return AGENT_ECANCELLED;
    }
    if (pipe(pfd) != 0) {
        return AGENT_EINVAL;
    }

    start = aos_now_ns();
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return AGENT_EINVAL;
    }

    if (pid == 0) {
        close(pfd[0]);
        if (limits != NULL) {
            if (limits->memory_limit_bytes > 0) {
                struct rlimit rl = {
                    (rlim_t)limits->memory_limit_bytes,
                    (rlim_t)limits->memory_limit_bytes,
                };
                setrlimit(RLIMIT_AS, &rl);
            }
            if (limits->cpu_limit_sec > 0) {
                struct rlimit rl = {
                    (rlim_t)limits->cpu_limit_sec,
                    (rlim_t)limits->cpu_limit_sec,
                };
                setrlimit(RLIMIT_CPU, &rl);
            }
        }
        void *child_out = out_cap > 0 ? calloc(1, out_cap) : NULL;
        size_t child_len = 0;
        if (out_cap > 0 && child_out == NULL) {
            close(pfd[1]);
            _exit(125);
        }
        int code = fn(in, in_len, child_out, out_cap, &child_len);
        if (child_len > out_cap) {
            child_len = out_cap;
        }
        if (write_all(pfd[1], &child_len, sizeof(child_len)) == 0 && child_len > 0) {
            (void)write_all(pfd[1], child_out, child_len);
        }
        free(child_out);
        close(pfd[1]);
        _exit(code);
    }

    close(pfd[1]);
    int wstatus = 0;
    while (true) {
        pid_t w = waitpid(pid, &wstatus, WNOHANG);
        if (w == pid) {
            break;
        }
        if (w < 0 && errno != EINTR) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            close(pfd[0]);
            return AGENT_EINVAL;
        }
        if (agent_check_cancel(self) == AGENT_ECANCELLED) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            close(pfd[0]);
            return AGENT_ECANCELLED;
        }
        if (limits != NULL && limits->wall_timeout_ns > 0 &&
            (aos_now_ns() - start) >= limits->wall_timeout_ns) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            close(pfd[0]);
            aos_log_event("isolated_timeout", ",\"id\":%u,\"pid\":%d", self->id, (int)pid);
            return AGENT_ETIMEDOUT;
        }
        if (agent_sleep(self, AGENTOS_TIMER_POLL_NS) == AGENT_ECANCELLED) {
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            close(pfd[0]);
            return AGENT_ECANCELLED;
        }
    }

    if (WIFSIGNALED(wstatus)) {
        int code = 128 + WTERMSIG(wstatus);
        if (out_exit_code != NULL) {
            *out_exit_code = code;
        }
        close(pfd[0]);
        aos_log_event("isolated_fault", ",\"id\":%u,\"pid\":%d,\"sig\":%d",
                      self->id, (int)pid, WTERMSIG(wstatus));
        return AGENT_EINVAL;
    }

    int exit_code = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : 1;
    if (out_exit_code != NULL) {
        *out_exit_code = exit_code;
    }

    size_t rlen = 0;
    if (read_all(pfd[0], &rlen, sizeof(rlen)) == 0 && rlen <= out_cap) {
        if (rlen > 0 && read_all(pfd[0], out, rlen) != 0) {
            rlen = 0;
        }
    } else {
        rlen = 0;
    }
    if (out_len != NULL) {
        *out_len = rlen;
    }
    close(pfd[0]);

    aos_log_event("isolated", ",\"id\":%u,\"pid\":%d,\"exit\":%d",
                  self->id, (int)pid, exit_code);
    return AGENT_OK;
}
