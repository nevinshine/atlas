#include "kernel/sync/waitqueue.h"
#include "kernel/scheduler/scheduler.h"
#include "kernel/interrupts.h"
#include <stddef.h>

void waitqueue_init(wait_queue_t *wq) {
    list_init(&wq->list);
    wq->lock.lock = 0;
}

void waitqueue_sleep(wait_queue_t *wq, spinlock_t *lock) {
    uint32_t irq = irq_save();

    spin_lock(&wq->lock);

    current_thread->state = THREAD_BLOCKED;
    list_push_back(&wq->list, current_thread);
    
    spin_unlock(&wq->lock);

    if (lock) {
        spin_unlock(lock);
    }
    
    scheduler_dequeue(current_thread);
    scheduler_yield();
    
    irq_restore(irq);
}

bool waitqueue_sleep_interruptible(wait_queue_t *wq, spinlock_t *lock) {
    uint32_t irq = irq_save();

    if (current_thread->kill_pending) {
        if (lock) {
            spin_unlock(lock);
        }
        irq_restore(irq);
        return false;
    }

    spin_lock(&wq->lock);
    current_thread->state = THREAD_BLOCKED;
    current_thread->blocked_wq = wq;
    list_push_back(&wq->list, current_thread);
    spin_unlock(&wq->lock);

    if (lock) {
        spin_unlock(lock);
    }

    scheduler_dequeue(current_thread);
    scheduler_yield();

    spin_lock(&wq->lock);
    if (current_thread->blocked_wq == wq) {
        current_thread->blocked_wq = NULL;
    }
    bool interrupted = current_thread->kill_pending;
    spin_unlock(&wq->lock);

    irq_restore(irq);
    return !interrupted;
}

bool waitqueue_cancel_thread(wait_queue_t *wq, thread_t *thread) {
    if (!wq || !thread) return false;
    uint32_t irq = irq_save();
    spin_lock(&wq->lock);

    list_node_t *node = list_find(&wq->list, thread);
    if (!node) {
        if (thread->blocked_wq == wq) {
            thread->blocked_wq = NULL;
        }
        spin_unlock(&wq->lock);
        irq_restore(irq);
        return false;
    }

    list_remove(&wq->list, node);
    if (thread->blocked_wq == wq) {
        thread->blocked_wq = NULL;
    }
    spin_unlock(&wq->lock);

    scheduler_make_ready(thread);
    irq_restore(irq);
    return true;
}

void waitqueue_wake_one(wait_queue_t *wq) {
    uint32_t irq = irq_save();
    spin_lock(&wq->lock);

    thread_t *thread = NULL;
    while ((thread = (thread_t *)list_pop_front(&wq->list)) != NULL) {
        if (thread->blocked_wq == wq) {
            thread->blocked_wq = NULL;
        }
        if (thread->state != THREAD_TERMINATED) {
            break;
        }
    }

    spin_unlock(&wq->lock);

    if (thread) {
        scheduler_make_ready(thread);
    }

    irq_restore(irq);
}

void waitqueue_wake_all(wait_queue_t *wq) {
    uint32_t irq = irq_save();
    spin_lock(&wq->lock);

    thread_t *thread;
    while ((thread = (thread_t *)list_pop_front(&wq->list)) != NULL) {
        if (thread->blocked_wq == wq) {
            thread->blocked_wq = NULL;
        }
        scheduler_make_ready(thread);
    }

    spin_unlock(&wq->lock);
    irq_restore(irq);
}
