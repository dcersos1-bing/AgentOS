#include "internal.h"

#include <inttypes.h>
#include <string.h>
#include <sys/resource.h>

#if defined(__linux__) && defined(__GLIBC__)
#include <malloc.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

#if AGENTOS_METER
static void read_proc_status(size_t *rss_kb, size_t *vm_kb, size_t *peak_kb) {
    *rss_kb = 0;
    *vm_kb = 0;
    *peak_kb = 0;
#if defined(__linux__)
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    if (f != NULL) {
        while (fgets(line, sizeof(line), f) != NULL) {
            char key[64];
            size_t value = 0;
            if (sscanf(line, "%63s %zu", key, &value) != 2) {
                continue;
            }
            if (strcmp(key, "VmRSS:") == 0) {
                *rss_kb = value;
            } else if (strcmp(key, "VmSize:") == 0) {
                *vm_kb = value;
            } else if (strcmp(key, "VmPeak:") == 0) {
                *peak_kb = value;
            }
        }
        fclose(f);
    }
#elif defined(__APPLE__)
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  (task_info_t)&info, &count) == KERN_SUCCESS) {
        *rss_kb = (size_t)(info.resident_size / 1024u);
        *vm_kb = (size_t)(info.virtual_size / 1024u);
    }
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        *peak_kb = (size_t)(ru.ru_maxrss / 1024u);
    }
#else
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        *rss_kb = (size_t)ru.ru_maxrss;
        *peak_kb = (size_t)ru.ru_maxrss;
    }
#endif
}

static void read_heap_stats(size_t *used_bytes, size_t *free_bytes) {
#if defined(__linux__) && defined(__GLIBC__)
    struct mallinfo2 mi = mallinfo2();
    *used_bytes = (size_t)mi.uordblks;
    *free_bytes = (size_t)mi.fordblks;
#else
    *used_bytes = 0;
    *free_bytes = 0;
#endif
}

static void *meter_main(void *arg) {
    tls_rt = (agentos_runtime_t *)arg;
    while (true) {
        pthread_mutex_lock(&g_rt.registry_lock);
        bool done = g_rt.shutting_down;
        size_t live = g_rt.live_agents;
        size_t alloc = 0;
        size_t freed = 0;
        for (agent_t *it = g_rt.agents; it != NULL; it = it->reg_next) {
            alloc += atomic_load_explicit(&it->bytes_allocated, memory_order_relaxed);
            freed += atomic_load_explicit(&it->bytes_freed, memory_order_relaxed);
        }
        pthread_mutex_unlock(&g_rt.registry_lock);
        if (done) {
            break;
        }

        size_t rss_kb;
        size_t vm_kb;
        size_t peak_kb;
        size_t heap_used;
        size_t heap_free;
        read_proc_status(&rss_kb, &vm_kb, &peak_kb);
        read_heap_stats(&heap_used, &heap_free);

        uint64_t sched_events =
            atomic_load_explicit(&g_rt.sched_latency_events, memory_order_relaxed);
        uint64_t sched_total =
            atomic_load_explicit(&g_rt.sched_latency_total_ns, memory_order_relaxed);
        uint64_t sched_max =
            atomic_load_explicit(&g_rt.sched_latency_max_ns, memory_order_relaxed);
        uint64_t mb_events =
            atomic_load_explicit(&g_rt.mailbox_lock_events, memory_order_relaxed);
        uint64_t mb_wait =
            atomic_load_explicit(&g_rt.mailbox_lock_wait_ns, memory_order_relaxed);
        uint64_t log_dropped =
            atomic_load_explicit(&g_rt.log_dropped, memory_order_relaxed);

        pthread_mutex_lock(&g_rt.ready_lock);
        size_t ready_depth = g_rt.ready_count;
        pthread_mutex_unlock(&g_rt.ready_lock);

        pthread_mutex_lock(&g_rt.timer_lock);
        size_t timer_depth = g_rt.timer_len;
        pthread_mutex_unlock(&g_rt.timer_lock);

        pthread_mutex_lock(&g_rt.meter_lock);
        if (g_rt.meter_file != NULL) {
            fprintf(g_rt.meter_file,
                    "%" PRIu64 ",%zu,%zu,%zu,%zu,%zu,%zu,%zu,%zu,%" PRIu64
                    ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                    ",%zu,%zu,%" PRIu64 "\n",
                    aos_now_ns(), rss_kb, vm_kb, peak_kb, live, alloc, freed,
                    heap_used, heap_free,
                    sched_events, sched_total, sched_max, mb_events, mb_wait,
                    ready_depth, timer_depth, log_dropped);
            fflush(g_rt.meter_file);
        }
        pthread_mutex_unlock(&g_rt.meter_lock);

        aos_sleep_ns(AGENTOS_METER_POLL_NS);
    }
    return NULL;
}

agentos_status_t aos_meter_start(void) {
    if (g_rt.meter_file == NULL) {
        return AGENT_OK;
    }
    fputs("t_ns,rss_kb,vm_kb,vmpeak_kb,live_agents,bytes_allocated,"
          "bytes_freed,mallinfo_used,mallinfo_free,sched_events,"
          "sched_latency_total_ns,sched_latency_max_ns,mailbox_lock_events,"
          "mailbox_lock_wait_ns,ready_depth,timer_depth,log_dropped\n",
          g_rt.meter_file);
    if (pthread_create(&g_rt.meter_thread, NULL, meter_main, aos_current_rt()) != 0) {
        return AGENT_EINVAL;
    }
    g_rt.meter_started = true;
    return AGENT_OK;
}

void aos_meter_stop(void) {
    if (!g_rt.meter_started) {
        return;
    }
    pthread_join(g_rt.meter_thread, NULL);
    g_rt.meter_started = false;
}
#else
agentos_status_t aos_meter_start(void) {
    return AGENT_OK;
}

void aos_meter_stop(void) {
}
#endif
