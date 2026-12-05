#include "internal.h"

agentos_status_t agent_signal(uint32_t target_id, agent_signal_t sig) {
    agent_t *target = aos_pin_agent(target_id);
    if (target == NULL) {
        return AGENT_ENOTFOUND;
    }

    switch (sig) {
    case SIG_PAUSE:
        atomic_store_explicit(&target->paused, true, memory_order_release);
        aos_log_event("pause", ",\"id\":%u", target->id);
        aos_unpin_agent(target);
        return AGENT_OK;
    case SIG_RESUME:
        atomic_store_explicit(&target->paused, false, memory_order_release);
        aos_log_event("resume", ",\"id\":%u", target->id);
        pthread_mutex_lock(&g_rt.ready_lock);
        pthread_cond_broadcast(&g_rt.ready_cv);
        pthread_mutex_unlock(&g_rt.ready_lock);
        aos_unpin_agent(target);
        return AGENT_OK;
    case SIG_CANCEL:
        aos_cancel_agent(target);
        aos_unpin_agent(target);
        return AGENT_OK;
    case SIG_KILL:
        atomic_store_explicit(&target->kill_flag, true, memory_order_release);
        atomic_store_explicit(&target->cancel_flag, true, memory_order_release);
        if (!aos_mark_complete_if_inactive(target, (int)AGENT_ECANCELLED)) {
            aos_cancel_agent(target);
        }
        aos_log_event("kill", ",\"id\":%u", target->id);
        aos_unpin_agent(target);
        return AGENT_OK;
    default:
        aos_unpin_agent(target);
        return AGENT_EINVAL;
    }
}
