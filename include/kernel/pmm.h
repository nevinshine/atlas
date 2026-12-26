#ifndef ATLAS_PMM_H
#define ATLAS_PMM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "kernel/multiboot.h"

typedef uint32_t phys_addr_t;

#define PAGE_SIZE 4096
#define MAX_MEMORY_REGIONS 32

typedef struct {
    uint64_t base;
    uint64_t length;
    uint32_t type;
} memory_region_t;

/* Frame state contract:
 *   Free:                 bitmap = 0, refcount = 0
 *   Allocated (1 owner):  bitmap = 1, refcount = 1
 *   Allocated (shared):   bitmap = 1, refcount >= 2
 *   Reserved / pinned:    bitmap = 1, refcount = 0
 *
 * Frame 0 is permanently reserved, so 0 is an unambiguous failure sentinel for
 * pmm_alloc_frame() and pmm_alloc_contiguous().
 *
 * Current boot-map constraint: PMM bitmap + 32-bit refcount metadata are placed
 * immediately after kernel_end inside the initial 4 MiB boot mapping. Memory
 * configurations whose metadata does not fit below 0x400000 will panic in
 * pmm_init() (not every configuration below 4 GiB is supported yet). */
void pmm_init(multiboot_info_t *mboot_info);
phys_addr_t pmm_alloc_frame(void);
phys_addr_t pmm_alloc_contiguous(size_t frames);
bool pmm_ref_frame(phys_addr_t paddr);
bool pmm_free_frame(phys_addr_t paddr);
uint32_t pmm_get_refcount(phys_addr_t paddr);

uint32_t pmm_get_total_frames(void);
uint32_t pmm_get_used_frames(void);
uint32_t pmm_get_free_frames(void);

#ifdef ATLAS_PMM_TESTING
/* Compile-time test hooks only; never compiled into production kernels. */
void pmm_test_set_force_oom(bool enable);
void pmm_test_set_oom_after(uint32_t allowed_allocs);
void pmm_test_clear_oom(void);
#endif

void pmm_print_map(void);
void pmm_print_stats(void);

#endif
