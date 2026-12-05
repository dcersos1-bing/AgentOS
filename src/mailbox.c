#include "internal.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static void lock_mailbox(agent_t *owner) {
    uint64_t start = aos_now_ns();
    pthread_mutex_lock(&owner->mailbox.lock);
    aos_note_mailbox_wait(owner, aos_now_ns() - start);
}

static void *mailbox_alloc(agent_t *owner, size_t size) {
    void *ptr = malloc(size == 0 ? 1 : size);
    if (ptr != NULL && owner != NULL) {
        atomic_fetch_add_explicit(&owner->bytes_allocated, size, memory_order_relaxed);
    }
    return ptr;
}

static void mailbox_free(agent_t *owner, void *ptr, size_t size) {
    if (ptr == NULL) {
        return;
    }
    if (owner != NULL) {
        atomic_fetch_add_explicit(&owner->bytes_freed, size, memory_order_relaxed);
    }
    free(ptr);
}

agentos_status_t aos_mailbox_init(mailbox_t *mailbox, size_t capacity) {
    memset(mailbox, 0, sizeof(*mailbox));
    mailbox->capacity = capacity == 0 ? AGENTOS_DEFAULT_MAILBOX : capacity;
    mailbox->ring = calloc(mailbox->capacity, sizeof(*mailbox->ring));
    if (mailbox->ring == NULL) {
        return AGENT_ENOMEM;
    }
    pthread_mutex_init(&mailbox->lock, NULL);
    return AGENT_OK;
}

void aos_mailbox_destroy(mailbox_t *mailbox) {
    if (mailbox == NULL) {
        return;
    }
    if (mailbox->ring != NULL) {
        for (size_t i = 0; i < mailbox->capacity; i++) {
            free(mailbox->ring[i].payload);
        }
    }
    free(mailbox->ring);
    pthread_mutex_destroy(&mailbox->lock);
}

void aos_mailbox_clear_waiter(agent_t *agent) {
    if (agent == NULL) {
        return;
    }
    lock_mailbox(agent);
    if (agent->mailbox.waiter == agent) {
        agent->mailbox.waiter = NULL;
    }
    pthread_mutex_unlock(&agent->mailbox.lock);
}

static agentos_status_t mailbox_pop(agent_t *self,
                                    void *buf,
                                    size_t buf_cap,
                                    size_t *out_len,
                                    uint32_t *out_sender) {
    message_t *msg;
    if (self->mailbox.count == 0) {
        return AGENT_EAGAIN;
    }
    msg = &self->mailbox.ring[self->mailbox.head];
    if (msg->len > buf_cap) {
        return AGENT_EINVAL;
    }
    memcpy(buf, msg->payload, msg->len);
    if (out_len != NULL) {
        *out_len = msg->len;
    }
    if (out_sender != NULL) {
        *out_sender = msg->sender_id;
    }
    mailbox_free(self, msg->payload, msg->len);
    memset(msg, 0, sizeof(*msg));
    self->mailbox.head = (self->mailbox.head + 1) % self->mailbox.capacity;
    self->mailbox.count--;
    atomic_fetch_add_explicit(&self->messages_recv, 1, memory_order_relaxed);
    return AGENT_OK;
}

agentos_status_t agent_send(uint32_t target_id,
                            const void *payload,
                            size_t len) {
    agent_t *target;
    message_t *slot;
    char *copy;
    uint32_t sender_id = tls_agent != NULL ? tls_agent->id : 0;

    if (payload == NULL && len != 0) {
        return AGENT_EINVAL;
    }
    target = aos_pin_agent(target_id);
    if (target == NULL) {
        return AGENT_ENOTFOUND;
    }
    if (aos_state_terminal(atomic_load_explicit(&target->state, memory_order_acquire))) {
        aos_unpin_agent(target);
        return AGENT_ENOTFOUND;
    }

    copy = mailbox_alloc(target, len);
    if (copy == NULL) {
        aos_unpin_agent(target);
        return AGENT_ENOMEM;
    }
    if (len != 0) {
        memcpy(copy, payload, len);
    }

    pthread_mutex_lock(&target->state_lock);
    lock_mailbox(target);
    if (target->mailbox.count == target->mailbox.capacity) {
        pthread_mutex_unlock(&target->mailbox.lock);
        pthread_mutex_unlock(&target->state_lock);
        mailbox_free(target, copy, len);
        aos_unpin_agent(target);
        return AGENT_EAGAIN;
    }

    slot = &target->mailbox.ring[target->mailbox.tail];
    slot->payload = copy;
    slot->len = len;
    slot->sender_id = sender_id;
    slot->timestamp_ns = aos_now_ns();
    target->mailbox.tail = (target->mailbox.tail + 1) % target->mailbox.capacity;
    target->mailbox.count++;

    if (target->mailbox.waiter == target &&
        atomic_load_explicit(&target->state, memory_order_acquire) == AGENT_BLOCKED_RECV) {
        target->mailbox.waiter = NULL;
        atomic_store_explicit(&target->state, AGENT_READY, memory_order_release);
        pthread_mutex_unlock(&target->mailbox.lock);
        pthread_mutex_unlock(&target->state_lock);
        aos_ready_push(target);
    } else {
        pthread_mutex_unlock(&target->mailbox.lock);
        pthread_mutex_unlock(&target->state_lock);
    }

    if (tls_agent != NULL) {
        atomic_fetch_add_explicit(&tls_agent->messages_sent, 1, memory_order_relaxed);
    }
    aos_unpin_agent(target);
    aos_log_event("send", ",\"from\":%u,\"to\":%u,\"bytes\":%zu",
                  sender_id, target_id, len);
    return AGENT_OK;
}

agentos_status_t agent_recv(agent_t *self,
                            void *buf,
                            size_t buf_cap,
                            size_t *out_len,
                            uint32_t *out_sender) {
    if (self == NULL || tls_agent != self || (buf == NULL && buf_cap != 0)) {
        return AGENT_EINVAL;
    }
    while (true) {
        if (agent_check_cancel(self) == AGENT_ECANCELLED) {
            return AGENT_ECANCELLED;
        }
        pthread_mutex_lock(&self->state_lock);
        lock_mailbox(self);
        agentos_status_t rc = mailbox_pop(self, buf, buf_cap, out_len, out_sender);
        if (rc == AGENT_OK || rc == AGENT_EINVAL) {
            pthread_mutex_unlock(&self->mailbox.lock);
            pthread_mutex_unlock(&self->state_lock);
            if (rc == AGENT_OK) {
                aos_log_event("recv", ",\"id\":%u,\"from\":%u",
                              self->id, out_sender != NULL ? *out_sender : 0);
            }
            return rc;
        }
        self->mailbox.waiter = self;
        atomic_store_explicit(&self->state, AGENT_BLOCKED_RECV, memory_order_release);
        pthread_mutex_unlock(&self->mailbox.lock);
        pthread_mutex_unlock(&self->state_lock);
        aos_yield(self);
    }
}

agentos_status_t agent_recv_timeout(agent_t *self,
                                    void *buf,
                                    size_t buf_cap,
                                    size_t *out_len,
                                    uint32_t *out_sender,
                                    uint64_t timeout_ns) {
    uint64_t start;
    if (self == NULL || tls_agent != self || (buf == NULL && buf_cap != 0)) {
        return AGENT_EINVAL;
    }
    start = aos_now_ns();
    while (true) {
        uint32_t sender = 0;
        if (agent_check_cancel(self) == AGENT_ECANCELLED) {
            return AGENT_ECANCELLED;
        }
        pthread_mutex_lock(&self->state_lock);
        lock_mailbox(self);
        agentos_status_t rc = mailbox_pop(self, buf, buf_cap, out_len, &sender);
        pthread_mutex_unlock(&self->mailbox.lock);
        pthread_mutex_unlock(&self->state_lock);
        if (rc == AGENT_OK || rc == AGENT_EINVAL) {
            if (rc == AGENT_OK) {
                if (out_sender != NULL) {
                    *out_sender = sender;
                }
                aos_log_event("recv", ",\"id\":%u,\"from\":%u", self->id, sender);
            }
            return rc;
        }
        uint64_t elapsed = aos_now_ns() - start;
        if (elapsed >= timeout_ns) {
            break;
        }
        uint64_t remaining = timeout_ns - elapsed;
        uint64_t nap = remaining < AGENTOS_TIMER_POLL_NS ? remaining
                                                         : AGENTOS_TIMER_POLL_NS;
        rc = agent_sleep(self, nap);
        if (rc == AGENT_ECANCELLED) {
            return rc;
        }
    }
    return AGENT_ETIMEDOUT;
}
