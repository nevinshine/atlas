#ifndef ATLAS_VMM_H
#define ATLAS_VMM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "kernel/pmm.h"

#define KERNEL_VIRT_BASE 0xC0000000

#define PHYS_TO_VIRT(p) ((uint32_t)(p) + KERNEL_VIRT_BASE)
#define VIRT_TO_PHYS(v) ((uint32_t)(v) - KERNEL_VIRT_BASE)

// Page Table Flags
#define PAGE_PRESENT  0x01
#define PAGE_WRITE    0x02
#define PAGE_USER     0x04

/* Hardware permission bits controllable via vmm_map() / vmm_protect().
 * Software-available PTE bits (9-11) are excluded and reserved for later
 * subphases (e.g., M2.3e COW metadata). */
#define VMM_PTE_PERM_MASK  (PAGE_WRITE | PAGE_USER)
#define VMM_PTE_FLAGS_MASK (PAGE_PRESENT | VMM_PTE_PERM_MASK)

void vmm_init(void);

/* Install a present, page-aligned mapping virt -> phys.
 * Rejects unaligned addresses, kernel-range PAGE_USER requests, and non-present
 * flags. Caller retains ownership of any replaced physical frame. */
bool vmm_map(uint32_t virt, uint32_t phys, uint32_t flags);

/* Change only PAGE_WRITE / PAGE_USER on an existing present mapping, preserving
 * the physical frame address and unrelated hardware/software PTE bits. Never
 * allocates a missing page table. Rejects unaligned addresses, kernel-range
 * PAGE_USER escalation, and non-present (PROT_NONE) transitions (deferred to M2.2). */
bool vmm_protect(uint32_t virt, uint32_t flags);

void vmm_unmap(uint32_t virt);
uint32_t vmm_translate(uint32_t virt);
bool vmm_is_mapped(uint32_t virt);
bool vmm_check_user_access(uint32_t virt, size_t size, bool write);
void vmm_invalidate(uint32_t virt);
uint32_t *vmm_clone_directory(void);
uint32_t *vmm_clone_address_space(void);
/* Destroy an inactive, owned page directory along with its user page tables and
 * frame references. Returns false (without modifying CR3, temp slots, or PMM
 * state) if phys_dir is NULL, unaligned, invalid/unowned/already freed, the
 * canonical kernel page directory, or the currently active CR3.
 * Internal temporary-slot mapping failures panic explicitly after unlocking. */
bool vmm_destroy_directory(uint32_t *phys_dir);
/* Synchronize canonical kernel PDEs into phys_dir and load it into CR3.
 * Returns false (leaving CR3 unchanged) if phys_dir is NULL, unaligned, or
 * kernel PDE synchronization fails. */
bool vmm_switch_directory(uint32_t *phys_dir);

/* Physical CR3 value currently loaded in the CPU (never cast to a dereferenceable
 * kernel pointer because the identity mapping is removed during vmm_init()). */
phys_addr_t vmm_get_current_cr3(void);

/* Higher-half virtual pointer to the canonical kernel page directory
 * (boot_page_directory). Use VIRT_TO_PHYS(vmm_get_kernel_directory()) for CR3. */
uint32_t *vmm_get_kernel_directory(void);

/* Reconcile target address space's kernel PDEs (768..1022) from the canonical
 * kernel page directory, preserving PDE 1023 (recursive) and user PDEs 0..767. */
bool vmm_sync_kernel_pdes(phys_addr_t target_phys_dir);

#endif
