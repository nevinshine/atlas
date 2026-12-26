#include "kernel/vmm.h"
#include "kernel/pmm.h"
#include "kernel/interrupts.h"
#include "kernel/log.h"
#include "kernel/sync/spinlock.h"
#include "lib/memory.h"
#include "kernel/scheduler/thread.h"
#include "kernel/scheduler/process.h"

// Access page tables via recursive mapping
static uint32_t *const page_directory = (uint32_t *)0xFFFFF000;
static uint32_t *const page_tables = (uint32_t *)0xFFC00000;

/* Canonical kernel page directory defined in kernel/boot.s (higher-half VA). */
extern uint32_t boot_page_directory[1024];

#define VMM_KERNEL_PDE_START    768
#define VMM_KERNEL_PDE_END      1023 /* exclusive: PDE 1023 is each AS's recursive entry */

/* All five global temporary mapping slots are serialized under vmm_temp_lock.
 * Lock hierarchy: vmm_temp_lock -> pmm_lock. Never acquire vmm_temp_lock while
 * holding pmm_lock, and never sleep/log while holding vmm_temp_lock. */
#define VMM_TEMP_CLONE_DIR_SLOT 0xE0000000
#define VMM_TEMP_COW_SLOT       0xE0001000
#define VMM_TEMP_AS_DIR_SLOT    0xE0002000
#define VMM_TEMP_AS_PT_SLOT     0xE0003000
#define VMM_TEMP_SYNC_SLOT      0xE0004000

static spinlock_t vmm_temp_lock = SPINLOCK_INIT;

phys_addr_t vmm_get_current_cr3(void) {
    phys_addr_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3;
}

uint32_t *vmm_get_kernel_directory(void) {
    return boot_page_directory;
}

static void page_fault_handler(registers_t *regs) {
    uint32_t faulting_address;
    __asm__ volatile("mov %%cr2, %0" : "=r" (faulting_address));

    int present   = regs->err_code & 0x1;    // Page present?
    int rw        = regs->err_code & 0x2;    // Write operation?
    int us        = regs->err_code & 0x4;    // Processor was in user-mode?
    int reserved  = regs->err_code & 0x8;    // Overwritten CPU-reserved bits of page entry?
    int id        = regs->err_code & 0x10;   // Caused by an instruction fetch?
    
    // Demand Paging & COW Logic
    if (us || faulting_address < 0xC0000000) {
        extern thread_t *current_thread;
        if (current_thread && current_thread->process) {
            process_t *proc = current_thread->process;
            vm_region_t *curr = proc->vm_regions;
            while (curr) {
                if (faulting_address >= curr->start && faulting_address < curr->end) {
                    uint32_t page_aligned = faulting_address & 0xFFFFF000;
                    
                    if (!present) {
                        /* Do not demand-page PROT_NONE or non-user regions; let the
                         * normal fault path terminate the offending process.
                         * Note: mprotect(PROT_NONE) on already-present mappings remains
                         * deferred until M2.2. */
                        if (!(curr->flags & PAGE_PRESENT)) break;
                        if (us && !(curr->flags & PAGE_USER)) break;

                        // Demand Paging
                        phys_addr_t paddr = pmm_alloc_frame();
                        if (!paddr) {
                            if (us) {
                                /* Avoid kernel panic on unprivileged OOM; fall through to the
                                 * existing user fault-termination path. Safe deferred CR3
                                 * teardown is coordinated with M2.3d. */
                                log_error("Out of memory during user demand paging!");
                                break;
                            }
                            panic("Out of memory during demand paging!");
                        }

                        if (!vmm_map(page_aligned, paddr, curr->flags)) {
                            pmm_free_frame(paddr);
                            break;
                        }
                        memset((void *)page_aligned, 0, PAGE_SIZE);
                        
                        if (curr->file && curr->file->node && curr->file->node->ops->read) {
                            uint32_t file_offset = curr->offset + (page_aligned - curr->start);
                            uint32_t to_read = PAGE_SIZE;
                            if (file_offset < curr->file->node->size) {
                                if (file_offset + to_read > curr->file->node->size) {
                                    to_read = curr->file->node->size - file_offset;
                                }
                                curr->file->node->ops->read(curr->file, (void *)page_aligned, to_read, file_offset);
                            }
                        }
                        return; // Successfully resolved page fault
                        
                    } else if (present && rw) {
                        // Check if this is a Copy-On-Write fault
                        if (curr->flags & PAGE_WRITE) {
                            phys_addr_t old_paddr = vmm_translate(page_aligned) & 0xFFFFF000;
                            
                            // Allocate a new physical frame
                            phys_addr_t new_paddr = pmm_alloc_frame();
                            if (!new_paddr) {
                                if (us) {
                                    /* Avoid kernel panic on unprivileged OOM; coordinated
                                     * with M2.3d deferred address-space teardown. */
                                    log_error("Out of memory during user COW fault!");
                                    break;
                                }
                                panic("Out of memory during COW!");
                            }
                            
                            // Temporarily map it to copy data under vmm_temp_lock
                            uint32_t irq_flags;
                            spin_lock_irqsave(&vmm_temp_lock, &irq_flags);
                            if (!vmm_map(VMM_TEMP_COW_SLOT, new_paddr, PAGE_PRESENT | PAGE_WRITE)) {
                                spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
                                pmm_free_frame(new_paddr);
                                break;
                            }
                            memcpy((void *)VMM_TEMP_COW_SLOT, (void *)page_aligned, PAGE_SIZE);
                            vmm_unmap(VMM_TEMP_COW_SLOT);
                            spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
                            
                            // Remap the original virtual address to the new frame, making it writable
                            if (!vmm_map(page_aligned, new_paddr, curr->flags)) {
                                pmm_free_frame(new_paddr);
                                break;
                            }
                            
                            // Decrease refcount of the old physical frame
                            pmm_free_frame(old_paddr);
                            
                            return; // Successfully resolved COW fault
                        }
                        // If it's present, a write fault, but the region does NOT have PAGE_WRITE,
                        // this is a genuine protection violation. Break out to error reporting.
                        break;
                    }
                }
                curr = curr->next;
            }
        }
    }

    log_error("========== PAGE FAULT ==========");
    log_error("Virtual Address : 0x%x", faulting_address);
    log_error("Present         : %s", present ? "No" : "Yes");
    log_error("Write           : %s", rw ? "Yes" : "No");
    log_error("User            : %s", us ? "Yes" : "No");
    log_error("Reserved        : %s", reserved ? "Yes" : "No");
    log_error("Instruction     : %s", id ? "Yes" : "No");
    log_error("EIP             : 0x%x", regs->eip);
    log_error("ESP             : 0x%x", regs->useresp);
    
    if (us) {
        if (present && rw) {
            log_error("Cause           : Protection Violation (Write to read-only memory)");
        } else if (!present) {
            log_error("Cause           : Unmapped Address (Segmentation Fault)");
        } else {
            log_error("Cause           : Access Violation");
        }
    } else {
        log_error("Cause           : Kernel Page Fault");
    }
    
    log_error("================================");
    if (us) {
        log_error("User-mode page fault! Terminating process.");
        
        if (current_thread && current_thread->process) {
            process_t *proc = current_thread->process;
            vm_region_t *curr = proc->vm_regions;
            log_error("VM Regions for PID %d:", proc->pid);
            while (curr) {
                log_error("  0x%x - 0x%x (Flags: 0x%x, Anon: %d, Lazy: %d)", curr->start, curr->end, curr->flags, curr->is_anonymous, curr->is_lazy);
                curr = curr->next;
            }
        }
        
        extern void process_exit(int status);
        process_exit(139);
        return;
    }
    
    panic("Kernel Page fault");
}

void vmm_init(void) {
    register_interrupt_handler(14, page_fault_handler);

    // Unmap the identity map at the bottom 4MB created in boot.s
    page_directory[0] = 0;
    vmm_invalidate(0);
    
    log_info("VMM initialized. Identity map removed.");
}

void vmm_invalidate(uint32_t virt) {
    __asm__ volatile("invlpg (%0)" ::"r" (virt) : "memory");
}

bool vmm_map(uint32_t virt, uint32_t phys, uint32_t flags) {
    /* Require explicit page alignment; never silently round down. */
    if ((virt & (PAGE_SIZE - 1)) != 0 || (phys & (PAGE_SIZE - 1)) != 0) {
        return false;
    }

    /* Fail closed on attempts to grant user access to kernel virtual addresses. */
    if (virt >= KERNEL_VIRT_BASE && (flags & PAGE_USER)) {
        return false;
    }

    /* vmm_map() installs present mappings only; PROT_NONE is deferred to M2.2. */
    if (!(flags & PAGE_PRESENT)) {
        return false;
    }

    uint32_t pd_index = virt >> 22;
    uint32_t pt_index = (virt >> 12) & 0x03FF;
    uint32_t pt_virtual_addr = 0xFFC00000 + (pd_index * PAGE_SIZE);
    uint32_t *pt = (uint32_t *)pt_virtual_addr;

    if (!(page_directory[pd_index] & PAGE_PRESENT)) {
        // Allocate a new page table
        phys_addr_t new_table_phys = pmm_alloc_frame();
        if (!new_table_phys) {
            return false;
        }

        uint32_t pde_flags = PAGE_PRESENT | PAGE_WRITE;
        if (virt < KERNEL_VIRT_BASE && (flags & PAGE_USER)) {
            pde_flags |= PAGE_USER;
        }
        page_directory[pd_index] = new_table_phys | pde_flags;
        if (virt >= KERNEL_VIRT_BASE && pd_index < VMM_KERNEL_PDE_END) {
            boot_page_directory[pd_index] = page_directory[pd_index];
        }

        /* Invalidate recursive PT slot before touching/zeroing the new page table. */
        vmm_invalidate(pt_virtual_addr);
        memset(pt, 0, PAGE_SIZE);
    } else {
        bool pde_changed = false;
        if (virt < KERNEL_VIRT_BASE && (flags & PAGE_USER) &&
            !(page_directory[pd_index] & PAGE_USER)) {
            /* Upgrade an existing user-range PDE when a later user mapping shares it. */
            page_directory[pd_index] |= PAGE_USER;
            pde_changed = true;
        }
        if ((flags & PAGE_WRITE) && !(page_directory[pd_index] & PAGE_WRITE)) {
            /* Upgrade an existing PDE when a writable mapping shares it; never clear
             * PDE PAGE_WRITE when protecting an individual page read-only. */
            page_directory[pd_index] |= PAGE_WRITE;
            pde_changed = true;
        }
        if (pde_changed) {
            if (virt >= KERNEL_VIRT_BASE && pd_index < VMM_KERNEL_PDE_END) {
                boot_page_directory[pd_index] = page_directory[pd_index];
            }
            vmm_invalidate(pt_virtual_addr);
        }
    }

    pt[pt_index] = phys | (flags & VMM_PTE_PERM_MASK) | PAGE_PRESENT;
    vmm_invalidate(virt);
    return true;
}

bool vmm_protect(uint32_t virt, uint32_t flags) {
    /* Require explicit page alignment. */
    if ((virt & (PAGE_SIZE - 1)) != 0) {
        return false;
    }

    /* Fail closed on attempts to grant user access to kernel virtual addresses. */
    if (virt >= KERNEL_VIRT_BASE && (flags & PAGE_USER)) {
        return false;
    }

    /* Non-present (PROT_NONE) transitions are deferred to M2.2. */
    if (!(flags & PAGE_PRESENT)) {
        return false;
    }

    uint32_t pd_index = virt >> 22;
    if (!(page_directory[pd_index] & PAGE_PRESENT)) {
        return false;
    }

    uint32_t pt_index = (virt >> 12) & 0x03FF;
    uint32_t pt_virtual_addr = 0xFFC00000 + (pd_index * PAGE_SIZE);
    uint32_t *pt = (uint32_t *)pt_virtual_addr;
    uint32_t entry = pt[pt_index];

    if (!(entry & PAGE_PRESENT)) {
        return false;
    }

    {
        bool pde_changed = false;
        if (virt < KERNEL_VIRT_BASE && (flags & PAGE_USER) &&
            !(page_directory[pd_index] & PAGE_USER)) {
            page_directory[pd_index] |= PAGE_USER;
            pde_changed = true;
        }
        if ((flags & PAGE_WRITE) && !(page_directory[pd_index] & PAGE_WRITE)) {
            page_directory[pd_index] |= PAGE_WRITE;
            pde_changed = true;
        }
        if (pde_changed) {
            if (virt >= KERNEL_VIRT_BASE && pd_index < VMM_KERNEL_PDE_END) {
                boot_page_directory[pd_index] = page_directory[pd_index];
            }
            vmm_invalidate(pt_virtual_addr);
        }
    }

    /* Preserve the physical frame address and all unrelated hardware/software bits. */
    pt[pt_index] = (entry & ~VMM_PTE_PERM_MASK) | (flags & VMM_PTE_PERM_MASK);
    vmm_invalidate(virt);
    return true;
}

void vmm_unmap(uint32_t virt) {
    uint32_t pd_index = virt >> 22;
    uint32_t pt_index = (virt >> 12) & 0x03FF;

    if (page_directory[pd_index] & PAGE_PRESENT) {
        uint32_t *pt = (uint32_t *)(0xFFC00000 + (pd_index * 4096));
        pt[pt_index] = 0;
        vmm_invalidate(virt);
    }
}

uint32_t vmm_translate(uint32_t virt) {
    uint32_t pd_index = virt >> 22;
    uint32_t pt_index = (virt >> 12) & 0x03FF;

    if (page_directory[pd_index] & PAGE_PRESENT) {
        uint32_t *pt = (uint32_t *)(0xFFC00000 + (pd_index * 4096));
        if (pt[pt_index] & PAGE_PRESENT) {
            return (pt[pt_index] & 0xFFFFF000) | (virt & 0xFFF);
        }
    }
    return 0;
}

bool vmm_is_mapped(uint32_t virt) {
    uint32_t pd_index = virt >> 22;
    uint32_t pt_index = (virt >> 12) & 0x03FF;

    if (page_directory[pd_index] & PAGE_PRESENT) {
        uint32_t *pt = (uint32_t *)(0xFFC00000 + (pd_index * 4096));
        if (pt[pt_index] & PAGE_PRESENT) {
            return true;
        }
    }
    return false;
}

bool vmm_check_user_access(uint32_t virt, size_t size, bool write) {
    /* Reject kernel-space base addresses even for zero-length checks. */
    if (virt >= KERNEL_VIRT_BASE) return false;
    if (size == 0) return true;

    /* Overflow-safe check that [virt, virt + size) stays strictly below KERNEL_VIRT_BASE. */
    if (size > KERNEL_VIRT_BASE - virt) return false;

    uint32_t start_page = virt & 0xFFFFF000;
    uint32_t end_page = (virt + (size - 1)) & 0xFFFFF000;

    for (uint32_t page = start_page; page <= end_page; page += PAGE_SIZE) {
        uint32_t pd_index = page >> 22;
        uint32_t pt_index = (page >> 12) & 0x03FF;

        bool present = false;
        uint32_t pde = page_directory[pd_index];
        if (pde & PAGE_PRESENT) {
            /* On x86, Ring 3 effective permissions require PAGE_USER (and PAGE_WRITE
             * for writes) at both the PDE and PTE levels. */
            if (!(pde & PAGE_USER)) return false;
            if (write && !(pde & PAGE_WRITE)) return false;

            uint32_t *pt = (uint32_t *)(0xFFC00000 + (pd_index * 4096));
            uint32_t entry = pt[pt_index];
            if (entry & PAGE_PRESENT) {
                if (!(entry & PAGE_USER)) return false;
                if (write && (!(entry & PAGE_WRITE))) return false;
                present = true;
            }
        }

        if (!present) {
            /* Not present in page tables: validate against vm_regions for lazy mappings. */
            extern thread_t *current_thread;
            if (!current_thread || !current_thread->process) return false;

            bool found = false;
            vm_region_t *curr = current_thread->process->vm_regions;
            while (curr) {
                if (curr->start < curr->end &&
                    page >= (curr->start & 0xFFFFF000) && page < curr->end) {
                    /* Reject PROT_NONE (missing PAGE_PRESENT) and non-user regions. */
                    if (!(curr->flags & PAGE_PRESENT)) return false;
                    if (!(curr->flags & PAGE_USER)) return false;
                    if (write && !(curr->flags & PAGE_WRITE)) return false;
                    found = true;
                    break;
                }
                curr = curr->next;
            }
            if (!found) return false;
        }
    }

    return true;
}

/* Internal helper: caller MUST already hold vmm_temp_lock.
 * Returns false without freeing phys_dir if a required temp slot cannot be
 * mapped. Clears pt[j] and dir[i] immediately as frames/PTs are released so
 * partial cleanup can never double-free on retry. */
static bool vmm_destroy_directory_locked(uint32_t *phys_dir) {
    if (!phys_dir) return true;

    if (!vmm_map(VMM_TEMP_AS_DIR_SLOT, (phys_addr_t)phys_dir, PAGE_PRESENT | PAGE_WRITE)) {
        return false;
    }
    uint32_t *dir = (uint32_t *)VMM_TEMP_AS_DIR_SLOT;

    for (int i = 0; i < 768; i++) {
        if (dir[i] & PAGE_PRESENT) {
            phys_addr_t pt_phys = dir[i] & 0xFFFFF000;

            if (!vmm_map(VMM_TEMP_AS_PT_SLOT, pt_phys, PAGE_PRESENT | PAGE_WRITE)) {
                vmm_unmap(VMM_TEMP_AS_DIR_SLOT);
                return false;
            }
            uint32_t *pt = (uint32_t *)VMM_TEMP_AS_PT_SLOT;

            for (int j = 0; j < 1024; j++) {
                if (pt[j] & PAGE_PRESENT) {
                    pmm_free_frame(pt[j] & 0xFFFFF000);
                    pt[j] = 0;
                }
            }
            vmm_unmap(VMM_TEMP_AS_PT_SLOT);
            pmm_free_frame(pt_phys);
            dir[i] = 0;
        }
    }

    vmm_unmap(VMM_TEMP_AS_DIR_SLOT);
    pmm_free_frame((phys_addr_t)phys_dir);
    return true;
}

uint32_t *vmm_clone_directory(void) {
    phys_addr_t new_dir_phys = pmm_alloc_frame();
    if (!new_dir_phys) return NULL;

    uint32_t irq_flags;
    spin_lock_irqsave(&vmm_temp_lock, &irq_flags);
    if (!vmm_map(VMM_TEMP_CLONE_DIR_SLOT, new_dir_phys, PAGE_PRESENT | PAGE_WRITE)) {
        spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
        pmm_free_frame(new_dir_phys);
        return NULL;
    }

    uint32_t *new_dir = (uint32_t *)VMM_TEMP_CLONE_DIR_SLOT;
    memset(new_dir, 0, PAGE_SIZE);

    // Link canonical kernel page tables (768 to 1022)
    for (int i = VMM_KERNEL_PDE_START; i < VMM_KERNEL_PDE_END; i++) {
        new_dir[i] = boot_page_directory[i];
    }

    // Recursive mapping for the new directory itself
    new_dir[1023] = new_dir_phys | PAGE_PRESENT | PAGE_WRITE;

    vmm_unmap(VMM_TEMP_CLONE_DIR_SLOT);
    spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);

    return (uint32_t *)new_dir_phys;
}

uint32_t *vmm_clone_address_space(void) {
    phys_addr_t new_dir_phys = pmm_alloc_frame();
    if (!new_dir_phys) return NULL;

    uint32_t irq_flags;
    spin_lock_irqsave(&vmm_temp_lock, &irq_flags);
    if (!vmm_map(VMM_TEMP_AS_DIR_SLOT, new_dir_phys, PAGE_PRESENT | PAGE_WRITE)) {
        spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
        pmm_free_frame(new_dir_phys);
        return NULL;
    }
    uint32_t *new_dir = (uint32_t *)VMM_TEMP_AS_DIR_SLOT;
    memset(new_dir, 0, PAGE_SIZE);

    // Copy canonical kernel PDEs (768 to 1022)
    for (int i = VMM_KERNEL_PDE_START; i < VMM_KERNEL_PDE_END; i++) {
        new_dir[i] = boot_page_directory[i];
    }

    // Recursive mapping
    new_dir[1023] = new_dir_phys | PAGE_PRESENT | PAGE_WRITE;

    // Pass 1: Allocate child PTs, take frame references, and populate child PTEs
    // read-only for writable pages WITHOUT mutating parent PTEs yet. Any failure
    // rolls back cleanly leaving parent permissions and refcounts untouched.
    for (int i = 0; i < 768; i++) {
        if (page_directory[i] & PAGE_PRESENT) {
            phys_addr_t new_pt_phys = pmm_alloc_frame();
            if (!new_pt_phys) {
                goto fail_rollback;
            }
            if (!vmm_map(VMM_TEMP_AS_PT_SLOT, new_pt_phys, PAGE_PRESENT | PAGE_WRITE)) {
                pmm_free_frame(new_pt_phys);
                goto fail_rollback;
            }

            uint32_t *new_pt = (uint32_t *)VMM_TEMP_AS_PT_SLOT;
            memset(new_pt, 0, PAGE_SIZE);
            new_dir[i] = new_pt_phys | (page_directory[i] & 0xFFF);

            uint32_t *src_pt = (uint32_t *)(0xFFC00000 + (i * PAGE_SIZE));
            for (int j = 0; j < 1024; j++) {
                if (src_pt[j] & PAGE_PRESENT) {
                    phys_addr_t frame_phys = src_pt[j] & 0xFFFFF000;
                    if (!pmm_ref_frame(frame_phys)) {
                        vmm_unmap(VMM_TEMP_AS_PT_SLOT);
                        goto fail_rollback;
                    }
                    new_pt[j] = src_pt[j] & ~PAGE_WRITE;
                }
            }
            vmm_unmap(VMM_TEMP_AS_PT_SLOT);
        }
    }

    // Pass 2 (Commit — infallible): mark shared writable parent PTEs read-only.
    for (int i = 0; i < 768; i++) {
        if (new_dir[i] & PAGE_PRESENT) {
            uint32_t *src_pt = (uint32_t *)(0xFFC00000 + (i * PAGE_SIZE));
            for (int j = 0; j < 1024; j++) {
                if ((src_pt[j] & PAGE_PRESENT) && (src_pt[j] & PAGE_WRITE)) {
                    src_pt[j] &= ~PAGE_WRITE;
                    vmm_invalidate((i << 22) | (j << 12));
                }
            }
        }
    }

    vmm_unmap(VMM_TEMP_AS_DIR_SLOT);
    spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
    return (uint32_t *)new_dir_phys;

fail_rollback:
    /* Call unlocked helper while holding vmm_temp_lock to avoid recursion.
     * Unmap VMM_TEMP_AS_DIR_SLOT first so vmm_destroy_directory_locked() starts
     * with clean slots and releases exactly the refs, PTs, and PD acquired so far. */
    vmm_unmap(VMM_TEMP_AS_DIR_SLOT);
    bool destroyed = vmm_destroy_directory_locked((uint32_t *)new_dir_phys);
    spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
    if (!destroyed) {
        panic("vmm_clone_address_space: temp slot mapping failed during rollback");
    }
    return NULL;
}

bool vmm_destroy_directory(uint32_t *phys_dir) {
    phys_addr_t target_phys = (phys_addr_t)phys_dir;
    if (target_phys == 0 || (target_phys & (PAGE_SIZE - 1)) != 0) {
        return false;
    }

    phys_addr_t kernel_phys = VIRT_TO_PHYS(boot_page_directory);
    if (target_phys == kernel_phys) {
        return false;
    }

    /* Validate active CR3 and exclusive PMM frame ownership under vmm_temp_lock
     * (preserving lock order vmm_temp_lock -> pmm_lock). Refusals return false;
     * internal temporary-slot mapping failures panic loudly after unlocking. */
    uint32_t irq_flags;
    spin_lock_irqsave(&vmm_temp_lock, &irq_flags);

    phys_addr_t current_cr3 = vmm_get_current_cr3() & 0xFFFFF000;
    if (target_phys == current_cr3) {
        spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
        return false;
    }

    /* Reject out-of-range, reserved/pinned, already-freed (refcount == 0), or
     * unexpectedly shared (refcount > 1) directory frames. */
    if (pmm_get_refcount(target_phys) != 1) {
        spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
        return false;
    }

    bool destroyed = vmm_destroy_directory_locked(phys_dir);
    spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
    if (!destroyed) {
        panic("vmm_destroy_directory: temp slot mapping failed during destruction");
    }
    return true;
}

bool vmm_sync_kernel_pdes(phys_addr_t target_phys_dir) {
    if (target_phys_dir == 0 || (target_phys_dir & (PAGE_SIZE - 1)) != 0) {
        return false;
    }

    phys_addr_t kernel_phys = VIRT_TO_PHYS(boot_page_directory);
    if (target_phys_dir == kernel_phys) {
        return true;
    }

    uint32_t irq_flags;
    spin_lock_irqsave(&vmm_temp_lock, &irq_flags);
    if (!vmm_map(VMM_TEMP_SYNC_SLOT, target_phys_dir, PAGE_PRESENT | PAGE_WRITE)) {
        spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
        return false;
    }

    uint32_t *target_dir = (uint32_t *)VMM_TEMP_SYNC_SLOT;
    /* Reconcile all kernel PDEs (768..1022), overwriting stale entries too.
     * Preserve target_dir[0..767] (user) and target_dir[1023] (recursive). */
    for (int i = VMM_KERNEL_PDE_START; i < VMM_KERNEL_PDE_END; i++) {
        if (target_dir[i] != boot_page_directory[i]) {
            target_dir[i] = boot_page_directory[i];
        }
    }

    vmm_unmap(VMM_TEMP_SYNC_SLOT);
    spin_unlock_irqrestore(&vmm_temp_lock, irq_flags);
    return true;
}

bool vmm_switch_directory(uint32_t *phys_dir) {
    phys_addr_t target_phys = (phys_addr_t)phys_dir;
    if (target_phys == 0 || (target_phys & (PAGE_SIZE - 1)) != 0) {
        return false;
    }
    if (!vmm_sync_kernel_pdes(target_phys)) {
        return false;
    }
    __asm__ volatile("mov %0, %%cr3" :: "r"(target_phys) : "memory");
    return true;
}
