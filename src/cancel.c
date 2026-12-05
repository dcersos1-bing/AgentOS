#include "internal.h"

#include <stdlib.h>

static void snapshot_children(agent_t *agent, agent_t ***out_children, size_t *out_n) {
    size_t n = 0;
    size_t i = 0;
    agent_t **children = NULL;

    pthread_mutex_lock(&agent->children_lock);
    for (agent_t *it = agent->first_child; it != NULL; it = it->next_sibling) {
        n++;
    }
    if (n != 0) {
        children = calloc(n, sizeof(*children));
        if (children != NULL) {
            for (agent_t *it = agent->first_child; it != NULL; it = it->next_sibling) {
                children[i++] = it;
            }
        } else {
            n = 0;
        }
    }
    pthread_mutex_unlock(&agent->children_lock);
    *out_children = children;
    *out_n = n;
}

void aos_cancel_agent(agent_t *agent) {
    agent_t **children = NULL;
    size_t child_count = 0;
    cancel_policy_t policy;

    if (agent == NULL) {
        return;
    }

    pthread_mutex_lock(&agent->state_lock);
    agent_state_t state = atomic_load_explicit(&agent->state, memory_order_acquire);
    if (aos_state_terminal(state)) {
        pthread_mutex_unlock(&agent->state_lock);
        return;
    }
    atomic_store_explicit(&agent->cancel_flag, true, memory_order_release);
    if (state == AGENT_BLOCKED_RECV) {
        pthread_mutex_lock(&agent->mailbox.lock);
        if (agent->mailbox.waiter == agent) {
            agent->mailbox.waiter = NULL;
        }
        pthread_mutex_unlock(&agent->mailbox.lock);
        atomic_store_explicit(&agent->state, AGENT_CANCELLING, memory_order_release);
        pthread_mutex_unlock(&agent->state_lock);
        aos_ready_push(agent);
    } else if (state == AGENT_BLOCKED_SLEEP || state == AGENT_BLOCKED_JOIN ||
               state == AGENT_BLOCKED_IO || state == AGENT_READY) {
        atomic_store_explicit(&agent->state, AGENT_CANCELLING, memory_order_release);
        pthread_mutex_unlock(&agent->state_lock);
        aos_ready_push(agent);
    } else {
        pthread_mutex_unlock(&agent->state_lock);
    }

    aos_log_event("cancel_req", ",\"id\":%u,\"policy\":%d",
                  agent->id, agent->cancel_policy);
    policy = agent->cancel_policy;
    if (policy == CANCEL_DETACH) {
        return;
    }

    snapshot_children(agent, &children, &child_count);
    for (size_t i = 0; i < child_count; i++) {
        aos_cancel_agent(children[i]);
    }
    free(children);
}

bool aos_subtree_terminal(agent_t *agent) {
    agent_t **children = NULL;
    size_t child_count = 0;
    bool terminal;

    pthread_mutex_lock(&agent->state_lock);
    terminal = aos_state_terminal(atomic_load_explicit(&agent->state, memory_order_acquire));
    pthread_mutex_unlock(&agent->state_lock);
    if (!terminal) {
        return false;
    }
    snapshot_children(agent, &children, &child_count);
    for (size_t i = 0; i < child_count; i++) {
        if (!aos_subtree_terminal(children[i])) {
            free(children);
            return false;
        }
    }
    free(children);
    return true;
}

agentos_status_t agent_check_cancel(agent_t *self) {
    if (self == NULL) {
        return AGENT_EINVAL;
    }
    if (atomic_load_explicit(&self->cancel_flag, memory_order_acquire) ||
        atomic_load_explicit(&self->kill_flag, memory_order_acquire)) {
        aos_log_event("cancel_observed", ",\"id\":%u", self->id);
        return AGENT_ECANCELLED;
    }
    return AGENT_OK;
}

agentos_status_t agent_join_cancel(agent_t *self, uint32_t target_id) {
    agent_t *target;
    if (self == NULL || tls_agent != self) {
        return AGENT_EINVAL;
    }
    target = aos_pin_agent(target_id);
    if (target == NULL) {
        return AGENT_ENOTFOUND;
    }
    while (!aos_subtree_terminal(target)) {
        agentos_status_t rc = agent_sleep(self, AGENTOS_TIMER_POLL_NS);
        if (rc == AGENT_ECANCELLED) {
            aos_unpin_agent(target);
            return rc;
        }
    }
    aos_unpin_agent(target);
    return AGENT_OK;
}
