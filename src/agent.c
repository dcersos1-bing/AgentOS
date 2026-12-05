#include "internal.h"

static void remove_from_ready_list(agent_t *agent, agent_t **head, agent_t **tail) {
    agent_t *prev = NULL;
    agent_t *it = *head;
    while (it != NULL) {
        if (it == agent) {
            if (prev == NULL) {
                *head = it->ready_next;
            } else {
                prev->ready_next = it->ready_next;
            }
            if (*tail == it) {
                *tail = prev;
            }
            it->ready_next = NULL;
            it->queued = false;
            if (g_rt.ready_count > 0) {
                g_rt.ready_count--;
            }
            break;
        }
        prev = it;
        it = it->ready_next;
    }
}

static void ready_remove_locked(agent_t *agent) {
    pthread_mutex_lock(&g_rt.ready_lock);
    remove_from_ready_list(agent, &g_rt.ready_head, &g_rt.ready_tail);
    for (size_t priority = 0; priority < 8; priority++) {
        remove_from_ready_list(agent, &g_rt.ready_bucket_head[priority],
                               &g_rt.ready_bucket_tail[priority]);
    }
    pthread_mutex_unlock(&g_rt.ready_lock);
}

static void parent_unlink_locked(agent_t *agent) {
    agent_t *parent = agent->parent;
    if (parent == NULL) {
        return;
    }
    agent_t *prev = NULL;
    agent_t *it = parent->first_child;
    while (it != NULL) {
        if (it == agent) {
            if (prev == NULL) {
                parent->first_child = it->next_sibling;
            } else {
                prev->next_sibling = it->next_sibling;
            }
            it->next_sibling = NULL;
            return;
        }
        prev = it;
        it = it->next_sibling;
    }
}

static void orphan_children_locked(agent_t *agent) {
    agent_t *it = agent->first_child;
    while (it != NULL) {
        it->parent = NULL;
        it->parent_id = 0;
        it = it->next_sibling;
    }
    agent->first_child = NULL;
}

agentos_status_t aos_reap_agent_locked(agent_t *agent) {
    agent_t *parent;
    agentos_status_t rc = AGENT_OK;

    if (agent == NULL) {
        return AGENT_ENOTFOUND;
    }

    parent = agent->parent;
    if (parent != NULL) {
        pthread_mutex_lock(&parent->children_lock);
    }
    pthread_mutex_lock(&agent->children_lock);
    pthread_mutex_lock(&agent->state_lock);

    agent_state_t state = atomic_load_explicit(&agent->state, memory_order_acquire);
    bool parent_allows_reap =
        parent == NULL || agent->parent_joined || agent->cancel_policy == CANCEL_DETACH ||
        aos_state_terminal(atomic_load_explicit(&parent->state, memory_order_acquire));
    if (!aos_state_terminal(state) ||
        atomic_load_explicit(&agent->worker_holding, memory_order_acquire) ||
        atomic_load_explicit(&agent->pins, memory_order_acquire) != 0 ||
        !parent_allows_reap) {
        rc = AGENT_EAGAIN;
    } else {
        aos_registry_remove_locked(agent);
        parent_unlink_locked(agent);
        orphan_children_locked(agent);
        ready_remove_locked(agent);
        agent->gen++;
    }

    pthread_mutex_unlock(&agent->state_lock);
    pthread_mutex_unlock(&agent->children_lock);
    if (parent != NULL) {
        pthread_mutex_unlock(&parent->children_lock);
    }

    if (rc == AGENT_OK) {
        aos_log_event("reap", ",\"id\":%u,\"gen\":%u", agent->id, agent->gen);
        aos_free_agent(agent);
    }
    return rc;
}

agentos_status_t agent_reap(uint32_t id) {
    pthread_mutex_lock(&g_rt.registry_lock);
    agent_t *agent = aos_find_agent_locked(id);
    if (agent == NULL) {
        pthread_mutex_unlock(&g_rt.registry_lock);
        return AGENT_ENOTFOUND;
    }
    agentos_status_t rc = aos_reap_agent_locked(agent);
    pthread_mutex_unlock(&g_rt.registry_lock);
    return rc;
}

agentos_status_t agent_reap_completed(size_t *out_reaped) {
    size_t reaped = 0;
    pthread_mutex_lock(&g_rt.registry_lock);
    agent_t *it = g_rt.agents;
    while (it != NULL) {
        agent_t *next = it->reg_next;
        agent_state_t state = atomic_load_explicit(&it->state, memory_order_acquire);
        if (aos_state_terminal(state) && aos_reap_agent_locked(it) == AGENT_OK) {
            reaped++;
        }
        it = next;
    }
    pthread_mutex_unlock(&g_rt.registry_lock);
    if (out_reaped != NULL) {
        *out_reaped = reaped;
    }
    return AGENT_OK;
}
