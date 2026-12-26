#ifndef ATLAS_WAITQUEUE_H
#define ATLAS_WAITQUEUE_H

#include "kernel/list.h"
#include <stdbool.h>
#include "kernel/sync/spinlock.h"

struct thread;

typedef struct wait_queue {
    list_t list;
    spinlock_t lock; // protects the wait queue itself
} wait_queue_t;

void waitqueue_init(wait_queue_t *wq);

/*
 * Block the current thread and put it on the wait queue.
 * The provided spinlock `lock` is released atomically just before sleeping,
 * avoiding the lost wakeup race.
 */
void waitqueue_sleep(wait_queue_t *wq, spinlock_t *lock);

/* Interruptible sleep on wq. Releases `lock` after enqueueing atomically under wq->lock.
 * Returns true on an ordinary wake, or false if current_thread->kill_pending interrupted
 * the wait (including if already set on entry). Never re-acquires `lock`. */
bool waitqueue_sleep_interruptible(wait_queue_t *wq, spinlock_t *lock);

/* Remove thread from wq if queued, clear thread->blocked_wq, and make it ready ONLY
 * if it was actually removed from wq. Returns true if removed, false otherwise. */
bool waitqueue_cancel_thread(wait_queue_t *wq, struct thread *thread);

/* Wake up a single thread blocked on the wait queue. */
void waitqueue_wake_one(wait_queue_t *wq);

/* Wake up all threads blocked on the wait queue. */
void waitqueue_wake_all(wait_queue_t *wq);

#endif
