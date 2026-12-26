#ifndef ATLAS_PROCESS_H
#define ATLAS_PROCESS_H

#include <stdint.h>
#include "kernel/list.h"
#include "kernel/vmm.h"
#include "kernel/fs/vfs.h"
#include "kernel/sync/waitqueue.h"

typedef struct process process_t; // Forward declaration

typedef enum {
    PROCESS_NEW,
    PROCESS_RUNNING,
    PROCESS_EXECING,
    PROCESS_EXITING,
    PROCESS_ZOMBIE,
    PROCESS_DESTROYED
} process_state_t;

typedef struct vm_region {
    uintptr_t start;
    uintptr_t end;
    uint32_t flags; // Memory permissions (PAGE_PRESENT, PAGE_WRITE, PAGE_USER)
    
    // Type and Mapping properties
    int is_anonymous; // 1 if anonymous, 0 if file-backed
    int is_shared;    // 1 if MAP_SHARED, 0 if MAP_PRIVATE
    int is_lazy;      // 1 if demand paged, 0 if eager allocation
    
    // File backing
    file_t *file;
    uint32_t offset;
    
    // Ownership
    process_t *owner;
    
    struct vm_region *next;
} vm_region_t;

typedef struct address_space {
    uint32_t *page_directory; // Physical address of the page directory
    
    uintptr_t user_base;
    uintptr_t user_limit;
    
    uintptr_t heap_base;
    uintptr_t heap_end;
    
    uintptr_t mmap_next;
    
    uintptr_t stack_top;
} address_space_t;

typedef struct process {
    uint32_t pid;
    char name[32];
    
    process_state_t state;
    int exit_status;
    uint32_t generation;
    
    struct process *parent;
    list_t children;          // List of child processes
    
    wait_queue_t exit_wait_queue; // Parent waits on this for waitpid
    
    address_space_t *address_space;
    vm_region_t *vm_regions;
#define MAX_FDS 32
    file_t *fd_table[MAX_FDS];
    
    list_t threads; // List of thread_t

    /* Process-level exec/exit transaction state (serialized under IRQ-disabled sections). */
    struct thread *exec_owner;
    struct thread *drain_owner;
    bool exit_requested;
    int pending_exit_status;

    /* In-flight operation tracking so exec/exit never abandon or kill siblings
     * mid-fork, mid-clone, or mid-syscall/VFS operation. */
    uint32_t active_fork_ops;
    uint32_t active_clone_ops;
    uint32_t active_kernel_ops;
    wait_queue_t drain_wait_queue;
} process_t;

typedef struct exec_image {
    void *entry;
    void *user_stack;
    address_space_t *space;
    vm_region_t *regions; // Initial regions like stack
} exec_image_t;

/* Process lifecycle */
process_t *process_create(const char *name);
void process_destroy(process_t *proc);
int process_exec(process_t *proc, exec_image_t *image);
void process_exit(int status);
int process_waitpid(int pid, int *status);

#include "kernel/interrupts.h"
#include "kernel/scheduler/thread.h"
int process_fork(registers_t *regs);

/* Returns true when process state forbids new threads, forks, or overlapping teardown. */
bool process_is_tearing_down(const process_t *proc);

/* Process-level exec transaction helpers.
 * process_begin_exec() claims exclusive PROCESS_EXECING ownership before exec_load().
 * process_abort_exec() releases ownership (or executes a deferred sibling exit request). */
bool process_begin_exec(process_t *proc, thread_t *owner);
/* Complete or abort an exec transaction owned by owner.
 * If no sibling requested exit: clears exec_owner and restores PROCESS_RUNNING (returns false).
 * If a sibling requested exit: transitions directly PROCESS_EXECING -> PROCESS_EXITING
 * while keeping exec_owner == owner so no sibling can start work before process_exit()
 * completes teardown (returns true and writes *out_exit_status). */
bool process_abort_exec_take_exit(process_t *proc, thread_t *owner, int *out_exit_status);
void process_abort_exec(process_t *proc, thread_t *owner);

/* In-flight fork/clone/kernel operation tracking (IRQ-safe). */
bool process_begin_fork_op(process_t *proc);
void process_end_fork_op(process_t *proc);
bool process_begin_clone_op(process_t *proc);
void process_end_clone_op(process_t *proc);
void process_begin_kernel_op(process_t *proc, thread_t *t);
void process_end_kernel_op(process_t *proc, thread_t *t);
void process_end_kernel_op_and_exit_if_killed(process_t *proc, thread_t *t);
bool process_has_other_active_ops(const process_t *proc, const thread_t *keep);

/* Cooperative sibling termination: threads with kernel_depth > 0 get kill_pending
 * and are woken (if sleeping/futex-blocked/waitqueue-blocked) to unwind safely.
 * Threads with kernel_depth == 0 are terminated and moved to retired_threads. */
void process_retire_current_locked(process_t *proc, thread_t *t);
void process_request_stop_siblings_locked(process_t *proc, thread_t *keep);
void process_drain_siblings(process_t *proc, thread_t *keep);
void process_terminate_other_threads_locked(process_t *proc, thread_t *keep);
uint32_t process_get_retired_thread_count(void);

/* Release all resources of an unpublished child created by process_fork(). */
void process_rollback_unpublished_child(process_t *child, thread_t *child_thread);

/* VM region list ownership helpers */
void vm_regions_set_owner(vm_region_t *head, process_t *owner);
void vm_regions_destroy(vm_region_t *head);

/* Address space management */
address_space_t *address_space_create(void);
void address_space_destroy(address_space_t *as);
bool switch_address_space(address_space_t *as);

#endif /* ATLAS_PROCESS_H */
