#include "kernel/scheduler/process.h"
#include "kernel/scheduler/scheduler.h"
#include "kernel/heap.h"
#include "kernel/log.h"
#include "kernel/futex.h"
#include "lib/memory.h"
#include "lib/string.h"

static uint32_t next_pid = 1;

/* Explicit tracking of terminated sibling TCBs/stacks retained until deferred
 * reaping (TODO: reclaim once generic waitqueues are reference-tracked/drained). */
static list_t retired_threads = { NULL, NULL, 0 };

process_t *process_create(const char *name) {
    process_t *proc = (process_t *)kmalloc(sizeof(process_t), KMALLOC_ZERO);
    if (!proc) {
        log_error("Failed to allocate process struct for '%s'", name);
        return NULL;
    }
    
    proc->pid = next_pid++;
    strncpy(proc->name, name, sizeof(proc->name) - 1);
    proc->name[sizeof(proc->name) - 1] = '\0';
    
    proc->state = PROCESS_NEW;
    proc->exit_status = 0;
    proc->generation = 0;
    proc->parent = NULL;
    list_init(&proc->children);
    waitqueue_init(&proc->exit_wait_queue);
    waitqueue_init(&proc->drain_wait_queue);
    
    proc->address_space = address_space_create();
    if (!proc->address_space) {
        log_error("Failed to create address space for process '%s'", name);
        kfree(proc);
        return NULL;
    }
    
    proc->vm_regions = NULL;
    
    list_init(&proc->threads);
    
    for (int i = 0; i < MAX_FDS; i++) {
        proc->fd_table[i] = NULL;
    }
    
    log_info("Process created: PID %u '%s'", proc->pid, proc->name);
    return proc;
}

void process_destroy(process_t *proc) {
    if (!proc) return;
    
    proc->state = PROCESS_DESTROYED;
    log_info("Process destroyed: PID %u '%s'", proc->pid, proc->name);
    
    // Remove from parent's children list
    if (proc->parent) {
        list_node_t *node = list_find(&proc->parent->children, proc);
        if (node) {
            list_remove(&proc->parent->children, node);
        }
    }
    
    kfree(proc);
}

extern void scheduler_exit_current(void);
#include "kernel/scheduler/thread.h"
extern thread_t *current_thread;

bool process_is_tearing_down(const process_t *proc) {
    if (!proc) return true;
    return proc->state == PROCESS_EXITING ||
           proc->state == PROCESS_EXECING ||
           proc->state == PROCESS_ZOMBIE ||
           proc->state == PROCESS_DESTROYED;
}

void vm_regions_set_owner(vm_region_t *head, process_t *owner) {
    for (vm_region_t *curr = head; curr; curr = curr->next) {
        curr->owner = owner;
    }
}

void vm_regions_destroy(vm_region_t *head) {
    vm_region_t *curr = head;
    while (curr) {
        vm_region_t *next = curr->next;
        if (curr->file) {
            file_t *f = curr->file;
            curr->file = NULL;
            vfs_close(f);
        }
        kfree(curr);
        curr = next;
    }
}

bool process_begin_exec(process_t *proc, thread_t *owner) {
    if (!proc || !owner) return false;
    uint32_t flags = irq_save();
    if (proc->state != PROCESS_RUNNING) {
        irq_restore(flags);
        return false;
    }
    proc->state = PROCESS_EXECING;
    proc->exec_owner = owner;
    proc->exit_requested = false;
    proc->pending_exit_status = 0;
    irq_restore(flags);
    return true;
}

bool process_abort_exec_take_exit(process_t *proc, thread_t *owner, int *out_exit_status) {
    if (!proc || !owner) return false;
    uint32_t flags = irq_save();
    if (proc->state != PROCESS_EXECING || proc->exec_owner != owner) {
        irq_restore(flags);
        return false;
    }
    bool do_exit = proc->exit_requested;
    int status = proc->pending_exit_status;
    proc->exit_requested = false;
    proc->pending_exit_status = 0;
    if (do_exit) {
        /* Never pass through PROCESS_RUNNING when a deferred exit is pending.
         * Keep exec_owner == owner as the handoff token into process_exit(). */
        proc->exit_status = status;
        proc->state = PROCESS_EXITING;
    } else {
        proc->exec_owner = NULL;
        proc->state = PROCESS_RUNNING;
    }
    irq_restore(flags);

    if (do_exit && out_exit_status) {
        *out_exit_status = status;
    }
    return do_exit;
}

void process_abort_exec(process_t *proc, thread_t *owner) {
    int status = 0;
    if (process_abort_exec_take_exit(proc, owner, &status)) {
        process_exit(status);
    }
}

uint32_t process_get_retired_thread_count(void) {
    uint32_t flags = irq_save();
    uint32_t count = retired_threads.count;
    irq_restore(flags);
    return count;
}

static bool process_has_other_active_ops_locked(const process_t *proc, const thread_t *keep) {
    if (!proc) return false;
    if (proc->active_fork_ops > 0 || proc->active_clone_ops > 0) {
        return true;
    }
    uint32_t self_k = (keep && keep->process == proc && keep->kernel_depth > 0) ? 1 : 0;
    return proc->active_kernel_ops > self_k;
}

bool process_has_other_active_ops(const process_t *proc, const thread_t *keep) {
    uint32_t flags = irq_save();
    bool active = process_has_other_active_ops_locked(proc, keep);
    irq_restore(flags);
    return active;
}

static void process_maybe_wake_drain_locked(process_t *proc) {
    if (!proc) return;
    thread_t *keep = proc->drain_owner ? proc->drain_owner : proc->exec_owner;
    if (!process_has_other_active_ops_locked(proc, keep)) {
        waitqueue_wake_all(&proc->drain_wait_queue);
    }
}

bool process_begin_fork_op(process_t *proc) {
    if (!proc) return false;
    uint32_t flags = irq_save();
    if (process_is_tearing_down(proc)) {
        irq_restore(flags);
        return false;
    }
    proc->active_fork_ops++;
    irq_restore(flags);
    return true;
}

void process_end_fork_op(process_t *proc) {
    if (!proc) return;
    uint32_t flags = irq_save();
    if (proc->active_fork_ops > 0) {
        proc->active_fork_ops--;
    }
    process_maybe_wake_drain_locked(proc);
    irq_restore(flags);
}

bool process_begin_clone_op(process_t *proc) {
    if (!proc) return false;
    uint32_t flags = irq_save();
    if (process_is_tearing_down(proc)) {
        irq_restore(flags);
        return false;
    }
    proc->active_clone_ops++;
    irq_restore(flags);
    return true;
}

void process_end_clone_op(process_t *proc) {
    if (!proc) return;
    uint32_t flags = irq_save();
    if (proc->active_clone_ops > 0) {
        proc->active_clone_ops--;
    }
    process_maybe_wake_drain_locked(proc);
    irq_restore(flags);
}

void process_begin_kernel_op(process_t *proc, thread_t *t) {
    if (!proc || !t) return;
    uint32_t flags = irq_save();
    if (t->kernel_depth == 0) {
        proc->active_kernel_ops++;
    }
    t->kernel_depth++;
    irq_restore(flags);
}

void process_end_kernel_op(process_t *proc, thread_t *t) {
    if (!proc || !t) return;
    uint32_t flags = irq_save();
    if (t->kernel_depth > 0) {
        t->kernel_depth--;
        if (t->kernel_depth == 0 && proc->active_kernel_ops > 0) {
            proc->active_kernel_ops--;
        }
    }
    process_maybe_wake_drain_locked(proc);
    irq_restore(flags);
}

void process_retire_current_locked(process_t *proc, thread_t *t) {
    if (!proc || !t) return;
    if (t->kernel_depth > 0) {
        t->kernel_depth = 0;
        if (proc->active_kernel_ops > 0) {
            proc->active_kernel_ops--;
        }
    }
    t->state = THREAD_TERMINATED;
    t->active_as_override = NULL;
    if (t->blocked_wq != NULL) {
        waitqueue_cancel_thread(t->blocked_wq, t);
    }
    scheduler_dequeue(t);
    scheduler_sleep_remove(t);
    futex_remove_thread(t);
    list_node_t *node = list_find(&proc->threads, t);
    if (node) {
        list_remove(&proc->threads, node);
        /* Retain TCB and kernel stack on retired_threads until deferred
         * reaping ensures no generic wait_queue_t references t. */
        list_push_back(&retired_threads, t);
    }
    process_maybe_wake_drain_locked(proc);
}

void process_end_kernel_op_and_exit_if_killed(process_t *proc, thread_t *t) {
    if (!proc || !t) return;
    uint32_t flags = irq_save();
    if (t->kernel_depth > 0) {
        t->kernel_depth--;
        if (t->kernel_depth == 0 && proc->active_kernel_ops > 0) {
            proc->active_kernel_ops--;
        }
    }
    bool should_exit = (t->kernel_depth == 0 && t->kill_pending &&
                        proc->exec_owner != t && proc->drain_owner != t);
    if (should_exit) {
        process_retire_current_locked(proc, t);
        irq_restore(flags);
        scheduler_exit_current();
        return;
    }
    process_maybe_wake_drain_locked(proc);
    irq_restore(flags);
}

void process_request_stop_siblings_locked(process_t *proc, thread_t *keep) {
    if (!proc) return;
    list_node_t *node = proc->threads.head;
    while (node) {
        list_node_t *next = node->next;
        thread_t *t = (thread_t *)node->value;
        if (t && t != keep) {
            t->kill_pending = true;
            if (t->kernel_depth > 0) {
                /* Thread is executing inside a syscall/fork/clone/VFS operation.
                 * Do NOT terminate abruptly or drop its kernel stack context; wake
                 * it if sleeping/futex-blocked/waitqueue-blocked so it unwinds safely. */
                if (t->state == THREAD_SLEEPING) {
                    scheduler_sleep_remove(t);
                    scheduler_make_ready(t);
                } else if (t->futex_uaddr != NULL) {
                    futex_remove_thread(t);
                    scheduler_make_ready(t);
                } else if (t->blocked_wq != NULL) {
                    waitqueue_cancel_thread(t->blocked_wq, t);
                }
            } else {
                t->state = THREAD_TERMINATED;
                t->active_as_override = NULL;
                if (t->blocked_wq != NULL) {
                    waitqueue_cancel_thread(t->blocked_wq, t);
                }
                scheduler_dequeue(t);
                scheduler_sleep_remove(t);
                futex_remove_thread(t);
                list_remove(&proc->threads, node);
                /* Retain TCB and kernel stack on retired_threads until deferred
                 * reaping ensures no generic wait_queue_t references t. */
                list_push_back(&retired_threads, t);
            }
        }
        node = next;
    }
}

void process_drain_siblings(process_t *proc, thread_t *keep) {
    if (!proc) return;
    while (1) {
        uint32_t flags = irq_save();
        proc->drain_owner = keep;
        process_request_stop_siblings_locked(proc, keep);
        if (!process_has_other_active_ops_locked(proc, keep)) {
            proc->drain_owner = NULL;
            irq_restore(flags);
            return;
        }
        spinlock_t dummy_lock = SPINLOCK_INIT;
        spin_lock(&dummy_lock);
        waitqueue_sleep(&proc->drain_wait_queue, &dummy_lock);
        irq_restore(flags);
    }
}

void process_terminate_other_threads_locked(process_t *proc, thread_t *keep) {
    /* Safe-point aware wrapper: threads with kernel_depth == 0 are retired
     * immediately; threads inside kernel ops receive kill_pending and wakeups. */
    process_request_stop_siblings_locked(proc, keep);
}

void process_rollback_unpublished_child(process_t *child, thread_t *child_thread) {
    if (child_thread) {
        thread_destroy(child_thread);
    }
    if (!child) return;
    for (int i = 0; i < MAX_FDS; i++) {
        if (child->fd_table[i]) {
            file_t *f = child->fd_table[i];
            child->fd_table[i] = NULL;
            vfs_close(f);
        }
    }
    vm_regions_destroy(child->vm_regions);
    child->vm_regions = NULL;
    if (child->address_space) {
        address_space_destroy(child->address_space);
        child->address_space = NULL;
    }
    process_destroy(child);
}

void process_exit(int status) {
    thread_t *curr_thread = current_thread;
    if (!curr_thread || !curr_thread->process) {
        scheduler_exit_current();
        return;
    }

    process_t *proc = curr_thread->process;

    /* 1-5: Protected exit transition: reject duplicate exit, defer sibling exits
     * during an active exec transaction (never abandoning exec_owner's staging AS),
     * block forks/clones, terminate siblings, and snapshot owned resources. */
    uint32_t flags = irq_save();
    /* Allow the exec owner to complete a deferred PROCESS_EXECING -> PROCESS_EXITING
     * handoff without ever briefly returning to PROCESS_RUNNING. */
    if (proc->state == PROCESS_EXITING && proc->exec_owner == curr_thread) {
        proc->exec_owner = NULL;
        proc->exit_requested = false;
        proc->pending_exit_status = 0;
        proc->exit_status = status;
        irq_restore(flags);
        goto do_exit_teardown;
    }
    if (proc->state == PROCESS_EXITING || proc->state == PROCESS_ZOMBIE ||
        proc->state == PROCESS_DESTROYED) {
        process_retire_current_locked(proc, curr_thread);
        irq_restore(flags);
        scheduler_exit_current();
        return;
    }
    if (proc->state == PROCESS_EXECING && proc->exec_owner != curr_thread) {
        if (!proc->exit_requested) {
            proc->exit_requested = true;
            proc->pending_exit_status = status;
        }
        process_retire_current_locked(proc, curr_thread);
        irq_restore(flags);
        scheduler_exit_current();
        return;
    }
    proc->exec_owner = NULL;
    proc->exit_requested = false;
    proc->pending_exit_status = 0;
    proc->state = PROCESS_EXITING;
    proc->exit_status = status;
    irq_restore(flags);

do_exit_teardown:
    /* Wait until any sibling mid-fork/clone/syscall finishes unwinding safely. */
    process_drain_siblings(proc, curr_thread);

    flags = irq_save();
    vm_region_t *old_regions = proc->vm_regions;
    proc->vm_regions = NULL;
    irq_restore(flags);

    log_info("Process %d exited with status %d", proc->pid, status);

    /* 6-7: Close FDs and release VM-region file refs exactly once with IRQs enabled. */
    for (int i = 0; i < MAX_FDS; i++) {
        if (proc->fd_table[i]) {
            file_t *f = proc->fd_table[i];
            proc->fd_table[i] = NULL;
            vfs_close(f);
        }
    }
    vm_regions_destroy(old_regions);

    /* 8-10: Detach proc->address_space and switch CPU to canonical kernel PD atomically
     * so a preemption cannot reload old_as before address_space_destroy() finishes. */
    flags = irq_save();
    address_space_t *old_as = proc->address_space;
    proc->address_space = NULL;
    curr_thread->active_as_override = NULL;
    phys_addr_t kernel_cr3 = VIRT_TO_PHYS(vmm_get_kernel_directory()) & 0xFFFFF000;
    if ((vmm_get_current_cr3() & 0xFFFFF000) != kernel_cr3) {
        if (!vmm_switch_directory((uint32_t *)kernel_cr3)) {
            panic("process_exit: failed to switch to canonical kernel CR3");
        }
    }
    irq_restore(flags);

    if (old_as) {
        address_space_destroy(old_as);
    }

    /* 11-13: Atomically mark ZOMBIE, wake parent, and switch away permanently
     * with IRQs disabled so a woken parent can never observe ZOMBIE and reap
     * resources while this thread is still running. */
    __asm__ volatile("cli" ::: "memory");
    if (curr_thread->kernel_depth > 0) {
        curr_thread->kernel_depth = 0;
        if (proc->active_kernel_ops > 0) {
            proc->active_kernel_ops--;
        }
    }
    proc->state = PROCESS_ZOMBIE;
    if (proc->parent) {
        /* waitqueue_wake_all uses irq_save/irq_restore, preserving IF=0. */
        waitqueue_wake_all(&proc->parent->exit_wait_queue);
    }
    scheduler_exit_current();
}

int process_waitpid(int pid, int *status) {
    thread_t *curr_thread = current_thread;
    if (!curr_thread || !curr_thread->process) return -1;
    
    process_t *parent = curr_thread->process;
    
    // A process with no children cannot wait
    if (parent->children.count == 0) return -1;
    
    while (1) {
        process_t *found_zombie = NULL;
        
        list_node_t *curr = parent->children.head;
        while (curr) {
            process_t *child = (process_t *)curr->value;
            if ((pid <= 0 || child->pid == (uint32_t)pid) && child->state == PROCESS_ZOMBIE) {
                found_zombie = child;
                break;
            }
            curr = curr->next;
        }
        
        if (found_zombie) {
            int child_pid = found_zombie->pid;
            if (status) {
                *status = found_zombie->exit_status;
            }
            process_destroy(found_zombie);
            return child_pid;
        }
        
        // Wait for a child to exit
        spinlock_t dummy_lock = {0}; // Simplification: in a real kernel, we'd lock the parent or waitqueue
        if (!waitqueue_sleep_interruptible(&parent->exit_wait_queue, &dummy_lock)) {
            return -1;
        }
    }
    return -1;
}

extern void fork_ret(void);

int process_fork(registers_t *regs) {
    thread_t *curr_thread = current_thread;
    if (!curr_thread || !curr_thread->process) return -1;
    
    process_t *parent = curr_thread->process;

    /* Register in-flight fork op under IRQ protection before any allocation.
     * Prevents exec/exit from terminating this thread while child is unpublished. */
    if (!process_begin_fork_op(parent)) {
        return -1;
    }

    // Create new process
    process_t *child = process_create("forked");
    if (!child) {
        process_end_fork_op(parent);
        return -1;
    }
    
    // Free the default empty address space created by process_create
    address_space_destroy(child->address_space);
    child->address_space = NULL;

    // Clone address space
    child->address_space = (address_space_t *)kmalloc(sizeof(address_space_t), KMALLOC_ZERO);
    if (!child->address_space) {
        goto fork_rollback;
    }
    child->address_space->page_directory = vmm_clone_address_space();
    if (!child->address_space->page_directory) {
        goto fork_rollback;
    }
    child->address_space->user_base = parent->address_space->user_base;
    child->address_space->user_limit = parent->address_space->user_limit;
    child->address_space->heap_base = parent->address_space->heap_base;
    child->address_space->heap_end = parent->address_space->heap_end;
    child->address_space->stack_top = parent->address_space->stack_top;
    
    // Clone vm_regions (metadata only, physical frames are shared via COW in vmm)
    vm_region_t *parent_region = parent->vm_regions;
    vm_region_t **child_region_ptr = &child->vm_regions;
    while (parent_region) {
        vm_region_t *new_region = (vm_region_t *)kmalloc(sizeof(vm_region_t), KMALLOC_ZERO);
        if (!new_region) {
            goto fork_rollback;
        }
        *new_region = *parent_region;
        new_region->owner = child;
        new_region->next = NULL;
        
        if (new_region->file) {
            new_region->file->refcount++;
        }
        
        *child_region_ptr = new_region;
        child_region_ptr = &new_region->next;
        parent_region = parent_region->next;
    }
    
    // Duplicate FDs
    for (int i = 0; i < MAX_FDS; i++) {
        if (parent->fd_table[i]) {
            child->fd_table[i] = parent->fd_table[i];
            child->fd_table[i]->refcount++;
        }
    }
    
    // Create child thread before publishing child to parent->children or ready queue
    thread_t *child_thread = thread_create(child->name, NULL, NULL);
    if (!child_thread) {
        goto fork_rollback;
    }

    // Setup child thread's kernel stack to return to userspace via fork_ret
    uint32_t *stack_top = (uint32_t *)((uint32_t)child_thread->kernel_stack + child_thread->kernel_stack_size);

    // 1. Push a copy of the trap frame (registers_t)
    stack_top -= (sizeof(registers_t) / sizeof(uint32_t));
    registers_t *child_regs = (registers_t *)stack_top;
    *child_regs = *regs;
    child_regs->eax = 0; // Return 0 to the child

    // 2. Push the context_switch frame for fork_ret
    *(--stack_top) = (uint32_t)fork_ret; // ret target
    *(--stack_top) = 0x202;              // eflags
    *(--stack_top) = 0;                  // edi
    *(--stack_top) = 0;                  // esi
    *(--stack_top) = 0;                  // ebx
    *(--stack_top) = 0;                  // ebp

    child_thread->context.esp = (uint32_t)stack_top;

    /* Recheck parent state with IRQs disabled immediately before publication so
     * a child can never become runnable after parent teardown/exec begins. */
    uint32_t flags = irq_save();
    if (process_is_tearing_down(parent)) {
        irq_restore(flags);
        process_rollback_unpublished_child(child, child_thread);
        process_end_fork_op(parent);
        return -1;
    }
    child->parent = parent;
    child->state = PROCESS_RUNNING;
    child_thread->process = child;
    list_push_back(&child->threads, child_thread);
    list_push_back(&parent->children, child);
    scheduler_enqueue(child_thread);
    irq_restore(flags);

    process_end_fork_op(parent);
    return child->pid;

fork_rollback:
    process_rollback_unpublished_child(child, NULL);
    process_end_fork_op(parent);
    return -1;
}

address_space_t *address_space_create(void) {
    address_space_t *as = (address_space_t *)kmalloc(sizeof(address_space_t), KMALLOC_ZERO);
    if (!as) return NULL;
    
    as->page_directory = vmm_clone_directory();
    if (!as->page_directory) {
        kfree(as);
        return NULL;
    }
    
    as->user_base = 0x400000;
    as->user_limit = 0x400000;
    as->mmap_next = 0x60000000;
    
    // ASLR Infrastructure (A7.2.3): Heap base randomization hook
    as->heap_base = 0x8000000; // Future: aslr_get_heap_base()
    as->heap_end = as->heap_base;
    
    // ASLR Infrastructure (A7.2.3): Stack top randomization hook
    as->stack_top = 0xBFFFF000; // Future: aslr_get_stack_top()
    
    return as;
}

void address_space_destroy(address_space_t *as) {
    if (!as) return;
    
    if (as->page_directory) {
        if (!vmm_destroy_directory(as->page_directory)) {
            log_error("address_space_destroy: refusing to free address space 0x%x (pd=0x%x active or invalid)",
                      (uint32_t)as, (uint32_t)as->page_directory);
            return;
        }
        as->page_directory = NULL;
    }
    
    kfree(as);
}

bool switch_address_space(address_space_t *as) {
    if (!as || !as->page_directory) return false;
    return vmm_switch_directory(as->page_directory);
}

extern void jump_to_usermode(uint32_t entry_point, uint32_t user_stack);
#include "kernel/pmm.h"

int process_exec(process_t *proc, exec_image_t *image) {
    if (!proc || !image || !image->space || !image->space->page_directory) {
        return -1;
    }

    uint32_t flags = irq_save();
    if (proc->state != PROCESS_NEW && proc->state != PROCESS_RUNNING) {
        irq_restore(flags);
        return -1;
    }
    process_state_t prev_state = proc->state;
    proc->state = PROCESS_EXECING;
    proc->exec_owner = current_thread;
    proc->exit_requested = false;
    proc->pending_exit_status = 0;
    irq_restore(flags);

    process_drain_siblings(proc, current_thread);

    flags = irq_save();
    if (proc->exit_requested) {
        int status = proc->pending_exit_status;
        proc->exit_requested = false;
        proc->pending_exit_status = 0;
        proc->exit_status = status;
        proc->state = PROCESS_EXITING; /* Keep exec_owner == current_thread for handoff */
        irq_restore(flags);
        process_exit(status);
        return -1;
    }

    /* Switch CR3 BEFORE mutating proc->address_space / proc->vm_regions so a
     * failed switch never leaves proc pointing at an inactive image. */
    if (!switch_address_space(image->space)) {
        proc->exec_owner = NULL;
        proc->state = prev_state;
        irq_restore(flags);
        return -1;
    }

    address_space_t *old_as = proc->address_space;
    vm_region_t *old_regions = proc->vm_regions;

    vm_regions_set_owner(image->regions, proc);
    proc->address_space = image->space;
    proc->vm_regions = image->regions;
    proc->generation++;
    if (current_thread) {
        current_thread->active_as_override = NULL;
    }
    proc->exec_owner = NULL;
    proc->exit_requested = false;
    proc->pending_exit_status = 0;
    proc->state = PROCESS_RUNNING;
    irq_restore(flags);

    if (old_regions && old_regions != image->regions) {
        vm_regions_destroy(old_regions);
    }
    if (old_as && old_as != image->space) {
        address_space_destroy(old_as);
    }

    // Jump to usermode
    jump_to_usermode((uint32_t)image->entry, (uint32_t)image->user_stack);

    return 0; // Should never reach here
}
