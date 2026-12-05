#include "internal.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

void aos_json_escape(const char *src, char *dst, size_t cap) {
    size_t out = 0;
    if (cap == 0) {
        return;
    }
    for (size_t i = 0; src != NULL && src[i] != '\0' && out + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if ((c == '"' || c == '\\') && out + 2 < cap) {
            dst[out++] = '\\';
            dst[out++] = (char)c;
        } else if (c == '\n' && out + 2 < cap) {
            dst[out++] = '\\';
            dst[out++] = 'n';
        } else if (c == '\r' && out + 2 < cap) {
            dst[out++] = '\\';
            dst[out++] = 'r';
        } else if (c == '\t' && out + 2 < cap) {
            dst[out++] = '\\';
            dst[out++] = 't';
        } else if (isprint(c)) {
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
}

static void write_line(const char *line) {
    if (g_rt.log_file != NULL) {
        fputs(line, g_rt.log_file);
        fputc('\n', g_rt.log_file);
        fflush(g_rt.log_file);
    }
}

static void *logger_main(void *arg) {
    tls_rt = (agentos_runtime_t *)arg;
    while (true) {
        char line[1024];
        bool has_line = false;

        pthread_mutex_lock(&g_rt.log_lock);
        while (g_rt.log_count == 0 && !g_rt.log_stopping) {
            pthread_cond_wait(&g_rt.log_cv, &g_rt.log_lock);
        }
        if (g_rt.log_count > 0 && g_rt.log_ring != NULL) {
            memcpy(line, g_rt.log_ring[g_rt.log_head].line, sizeof(line));
            g_rt.log_head = (g_rt.log_head + 1u) % g_rt.log_cap;
            g_rt.log_count--;
            has_line = true;
            pthread_cond_signal(&g_rt.log_space_cv);
        } else if (g_rt.log_stopping) {
            pthread_mutex_unlock(&g_rt.log_lock);
            break;
        }
        pthread_mutex_unlock(&g_rt.log_lock);

        if (has_line) {
            write_line(line);
        }
    }
    return NULL;
}

agentos_status_t aos_log_start(void) {
    if (g_rt.log_cap == 0) {
        g_rt.log_cap = AGENTOS_DEFAULT_LOG_BUFFER;
    }
    g_rt.log_ring = calloc(g_rt.log_cap, sizeof(*g_rt.log_ring));
    if (g_rt.log_ring == NULL) {
        return AGENT_ENOMEM;
    }
    g_rt.log_head = 0;
    g_rt.log_tail = 0;
    g_rt.log_count = 0;
    atomic_store_explicit(&g_rt.log_dropped, 0, memory_order_relaxed);
    g_rt.log_stopping = false;
    if (pthread_create(&g_rt.log_thread, NULL, logger_main, aos_current_rt()) != 0) {
        free(g_rt.log_ring);
        g_rt.log_ring = NULL;
        return AGENT_EINVAL;
    }
    g_rt.log_started = true;
    return AGENT_OK;
}

void aos_log_stop(void) {
    if (!g_rt.log_started) {
        return;
    }
    pthread_mutex_lock(&g_rt.log_lock);
    g_rt.log_stopping = true;
    pthread_cond_broadcast(&g_rt.log_cv);
    pthread_cond_broadcast(&g_rt.log_space_cv);
    pthread_mutex_unlock(&g_rt.log_lock);
    pthread_join(g_rt.log_thread, NULL);
    free(g_rt.log_ring);
    g_rt.log_ring = NULL;
    g_rt.log_started = false;
}

void aos_log_eventv(const char *ev, const char *fmt, va_list ap) {
    char extra[768];
    char line[1024];

    extra[0] = '\0';
    if (fmt != NULL && fmt[0] != '\0') {
        vsnprintf(extra, sizeof(extra), fmt, ap);
    }
    snprintf(line, sizeof(line), "{\"t_ns\":%" PRIu64 ",\"ev\":\"%s\"%s}",
             aos_now_ns(), ev, extra);

    pthread_mutex_lock(&g_rt.log_lock);
    if (!g_rt.log_started || g_rt.log_stopping || g_rt.log_ring == NULL) {
        write_line(line);
        pthread_mutex_unlock(&g_rt.log_lock);
        return;
    }
    if (g_rt.log_count == g_rt.log_cap) {
        if (g_rt.log_backpressure == LOG_BLOCK) {
            while (g_rt.log_count == g_rt.log_cap && !g_rt.log_stopping) {
                pthread_cond_wait(&g_rt.log_space_cv, &g_rt.log_lock);
            }
            if (g_rt.log_stopping || g_rt.log_ring == NULL) {
                write_line(line);
                pthread_mutex_unlock(&g_rt.log_lock);
                return;
            }
        } else {
            atomic_fetch_add_explicit(&g_rt.log_dropped, 1, memory_order_relaxed);
            pthread_mutex_unlock(&g_rt.log_lock);
            return;
        }
    }
    memcpy(g_rt.log_ring[g_rt.log_tail].line, line, sizeof(line));
    g_rt.log_tail = (g_rt.log_tail + 1u) % g_rt.log_cap;
    g_rt.log_count++;
    pthread_cond_signal(&g_rt.log_cv);
    pthread_mutex_unlock(&g_rt.log_lock);
}

void aos_log_event(const char *ev, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    aos_log_eventv(ev, fmt, ap);
    va_end(ap);
}

void agent_log(agent_t *self, const char *fmt, ...) {
    char msg[512];
    char escaped[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    aos_json_escape(msg, escaped, sizeof(escaped));
    aos_log_event("user", ",\"id\":%u,\"msg\":\"%s\"",
                  self != NULL ? self->id : 0, escaped);
}
