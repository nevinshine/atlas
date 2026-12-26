#include "kernel/pmm.h"
#include "kernel/vmm.h"
#include "kernel/log.h"
#include "kernel/sync/spinlock.h"
#include "lib/memory.h"
#include "lib/printf.h"

#define PMM_ADDR_LIMIT_64     0x100000000ULL
#define PMM_BOOT_MAP_LIMIT_64 0x400000ULL

// Defined in linker.ld
extern uint32_t kernel_start;
extern uint32_t kernel_end;

static spinlock_t pmm_lock = SPINLOCK_INIT;

static memory_region_t regions[MAX_MEMORY_REGIONS];
static size_t region_count = 0;

static uint32_t *frame_bitmap;
static uint32_t *frame_refcount;
static uint32_t total_frames = 0;
static uint32_t used_frames = 0;
static uint32_t total_memory_kb = 0;
static uint32_t reserved_memory_kb = 0;
static phys_addr_t bitmap_paddr;
static size_t bitmap_size_bytes = 0;

#ifdef ATLAS_PMM_TESTING
static bool pmm_test_force_oom = false;
static bool pmm_test_countdown_active = false;
static uint32_t pmm_test_allowed_allocs = 0;

void pmm_test_set_force_oom(bool enable) {
    uint32_t irq_flags;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    pmm_test_force_oom = enable;
    pmm_test_countdown_active = false;
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
}

void pmm_test_set_oom_after(uint32_t allowed_allocs) {
    uint32_t irq_flags;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    pmm_test_force_oom = false;
    pmm_test_countdown_active = true;
    pmm_test_allowed_allocs = allowed_allocs;
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
}

void pmm_test_clear_oom(void) {
    uint32_t irq_flags;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    pmm_test_force_oom = false;
    pmm_test_countdown_active = false;
    pmm_test_allowed_allocs = 0;
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
}

static bool pmm_test_should_fail_locked(void) {
    if (pmm_test_force_oom) return true;
    if (pmm_test_countdown_active) {
        if (pmm_test_allowed_allocs == 0) return true;
        pmm_test_allowed_allocs--;
    }
    return false;
}
#endif

// Bitmap manipulation macros
#define BITMAP_SET(bit)   (frame_bitmap[(bit) / 32] |= (1U << ((bit) % 32)))
#define BITMAP_CLEAR(bit) (frame_bitmap[(bit) / 32] &= ~(1U << ((bit) % 32)))
#define BITMAP_TEST(bit)  ((frame_bitmap[(bit) / 32] & (1U << ((bit) % 32))) != 0)

static void pmm_require_boot_map_range(uint64_t start, uint64_t size, const char *label) {
    if (start >= PMM_BOOT_MAP_LIMIT_64 || size > PMM_BOOT_MAP_LIMIT_64 - start) {
        panic("Boot structure outside initial 4 MiB mapping: %s", label);
    }
}

static bool pmm_ranges_overlap(uint64_t a_start, uint64_t a_end,
                               uint64_t b_start, uint64_t b_end) {
    if (a_start >= a_end || b_start >= b_end) return false;
    return a_start < b_end && b_start < a_end;
}

static void pmm_check_metadata_multiboot_overlap(uint64_t meta_start, uint64_t meta_end,
                                                 const multiboot_info_t *mboot_info) {
    uint64_t mb_start = (uint64_t)VIRT_TO_PHYS(mboot_info);
    uint64_t mb_end = mb_start + sizeof(multiboot_info_t);
    if (pmm_ranges_overlap(meta_start, meta_end, mb_start, mb_end)) {
        panic("PMM metadata overlaps Multiboot info structure!");
    }

    if (mboot_info->flags & (1 << 6)) {
        uint64_t mmap_start = (uint64_t)mboot_info->mmap_addr;
        uint64_t mmap_end = mmap_start + (uint64_t)mboot_info->mmap_length;
        if (pmm_ranges_overlap(meta_start, meta_end, mmap_start, mmap_end)) {
            panic("PMM metadata overlaps Multiboot memory map!");
        }
    }

    if ((mboot_info->flags & (1 << 3)) && mboot_info->mods_count > 0) {
        uint64_t mods_start = (uint64_t)mboot_info->mods_addr;
        uint64_t mods_bytes = (uint64_t)mboot_info->mods_count * sizeof(multiboot_module_t);
        if (mods_bytes > PMM_ADDR_LIMIT_64 - mods_start) {
            panic("Multiboot module descriptor table overflows 32-bit range!");
        }
        uint64_t mods_end = mods_start + mods_bytes;
        if (pmm_ranges_overlap(meta_start, meta_end, mods_start, mods_end)) {
            panic("PMM metadata overlaps Multiboot module descriptors!");
        }

        const multiboot_module_t *mods = (const multiboot_module_t *)mboot_info->mods_addr;
        for (uint32_t i = 0; i < mboot_info->mods_count; i++) {
            if (mods[i].mod_end > mods[i].mod_start) {
                if (pmm_ranges_overlap(meta_start, meta_end,
                                       (uint64_t)mods[i].mod_start,
                                       (uint64_t)mods[i].mod_end)) {
                    panic("PMM metadata overlaps Multiboot module payload!");
                }
            }
        }
    }
}

static bool pmm_validate_frame_addr(phys_addr_t paddr, uint32_t *out_frame) {
    if (paddr == 0) return false;
    if ((paddr & (PAGE_SIZE - 1)) != 0) return false;
    uint32_t frame = paddr / PAGE_SIZE;
    if (frame >= total_frames) return false;
    *out_frame = frame;
    return true;
}

static void pmm_reserve_region(uint64_t start, uint64_t size) {
    if (size == 0 || start >= PMM_ADDR_LIMIT_64) return;
    uint64_t max_size = PMM_ADDR_LIMIT_64 - start;
    uint64_t clamped_size = (size > max_size) ? max_size : size;
    uint64_t end = start + clamped_size;

    uint32_t align_start = (uint32_t)(start / PAGE_SIZE);
    uint64_t end_frames = (end + (PAGE_SIZE - 1)) / PAGE_SIZE;
    if (end_frames > total_frames) end_frames = total_frames;
    uint32_t align_end = (uint32_t)end_frames;

    for (uint32_t i = align_start; i < align_end; i++) {
        if (!BITMAP_TEST(i)) {
            BITMAP_SET(i);
            used_frames++;
        }
        /* Reserved / pinned frames use bitmap = 1, refcount = 0 so
         * pmm_free_frame() and pmm_ref_frame() cannot mutate them. */
        frame_refcount[i] = 0;
    }
}

void pmm_init(multiboot_info_t *mboot_info) {
    /* Preflight all bootloader pointers against the initial 4 MiB mapping
     * before dereferencing them (module payloads themselves are NOT required
     * to reside below 4 MiB). */
    if (!mboot_info || (uintptr_t)mboot_info < KERNEL_VIRT_BASE) {
        panic("Invalid Multiboot info pointer!");
    }
    pmm_require_boot_map_range((uint64_t)VIRT_TO_PHYS(mboot_info),
                               sizeof(multiboot_info_t), "multiboot_info");

    if (!(mboot_info->flags & (1 << 6))) {
        panic("No memory map provided by Multiboot!");
    }

    uint64_t mmap_start = (uint64_t)mboot_info->mmap_addr;
    uint64_t mmap_length = (uint64_t)mboot_info->mmap_length;
    pmm_require_boot_map_range(mmap_start, mmap_length, "multiboot mmap");

    if ((mboot_info->flags & (1 << 3)) && mboot_info->mods_count > 0) {
        uint64_t mods_start = (uint64_t)mboot_info->mods_addr;
        uint64_t mods_bytes = (uint64_t)mboot_info->mods_count * sizeof(multiboot_module_t);
        pmm_require_boot_map_range(mods_start, mods_bytes, "multiboot module descriptors");
    }

    uint64_t mmap_end = mmap_start + mmap_length;
    multiboot_memory_map_t *mmap = (multiboot_memory_map_t *)mboot_info->mmap_addr;

    uint64_t highest_address = 0;

    // 1. Discover memory (use 64-bit arithmetic and clamp to 4 GiB addressable space)
    while ((uint64_t)(uintptr_t)mmap < mmap_end) {
        if ((uint64_t)(uintptr_t)mmap + sizeof(multiboot_memory_map_t) > mmap_end) {
            panic("Truncated Multiboot memory map entry!");
        }
        uint64_t base = mmap->addr;
        uint64_t len = mmap->len;

        if (region_count < MAX_MEMORY_REGIONS) {
            regions[region_count].base = base;
            regions[region_count].length = len;
            regions[region_count].type = mmap->type;
            region_count++;
        }

        if (base < PMM_ADDR_LIMIT_64) {
            uint64_t max_len = PMM_ADDR_LIMIT_64 - base;
            uint64_t clamped_len = (len > max_len) ? max_len : len;
            uint64_t region_end = base + clamped_len;

            total_memory_kb += (uint32_t)(clamped_len / 1024ULL);
            if (mmap->type != MULTIBOOT_MEMORY_AVAILABLE) {
                reserved_memory_kb += (uint32_t)(clamped_len / 1024ULL);
            } else if (region_end > highest_address) {
                /* Size bitmap/refcount only from allocatable RAM so high MMIO/BIOS
                 * reserved regions (e.g. 0xFFFC0000-0x100000000) do not inflate
                 * metadata past the 4 MiB boot map. */
                highest_address = region_end;
            }
        }

        uint64_t step = (uint64_t)mmap->size + sizeof(mmap->size);
        if (step < sizeof(multiboot_memory_map_t) ||
            step > mmap_end - (uint64_t)(uintptr_t)mmap) {
            break;
        }
        mmap = (multiboot_memory_map_t *)((uintptr_t)mmap + (uintptr_t)step);
    }

    // 2. Initialize Frame Bitmap and aligned 32-bit refcount array with checked sizing
    total_frames = (uint32_t)(highest_address / PAGE_SIZE);
    if (total_frames == 0) {
        panic("PMM discovered zero addressable frames!");
    }

    bitmap_size_bytes = (total_frames / 8) + ((total_frames % 8) ? 1 : 0);
    if (bitmap_size_bytes > SIZE_MAX - (sizeof(uint32_t) - 1)) {
        panic("PMM bitmap size overflow!");
    }
    size_t refcount_offset = (bitmap_size_bytes + (sizeof(uint32_t) - 1)) & ~(sizeof(uint32_t) - 1);
    if ((size_t)total_frames > (SIZE_MAX - refcount_offset) / sizeof(uint32_t)) {
        panic("PMM metadata size overflow!");
    }
    size_t refcount_bytes = (size_t)total_frames * sizeof(uint32_t);
    size_t metadata_size = refcount_offset + refcount_bytes;

    // Place bitmap immediately after the kernel (in physical memory)
    bitmap_paddr = VIRT_TO_PHYS(&kernel_end);
    uint64_t metadata_start = (uint64_t)bitmap_paddr;
    uint64_t metadata_end = metadata_start + (uint64_t)metadata_size;
    if (metadata_end > PMM_BOOT_MAP_LIMIT_64) {
        panic("PMM metadata exceeds 4 MiB boot map!");
    }

    // Fail explicitly BEFORE touching memory if metadata would overwrite any
    // Multiboot-owned structure (info struct, mmap array, module descriptors,
    // or module payloads).
    pmm_check_metadata_multiboot_overlap(metadata_start, metadata_end, mboot_info);

    // Access bitmap and refcounts via virtual addresses
    frame_bitmap = (uint32_t *)&kernel_end;
    frame_refcount = (uint32_t *)((uint8_t *)frame_bitmap + refcount_offset);

    // Initially mark every frame as RESERVED / PINNED (bitmap = 1, refcount = 0)
    memset(frame_bitmap, 0xFF, bitmap_size_bytes);
    memset(frame_refcount, 0, refcount_bytes);
    used_frames = total_frames;

    // 3. Mark AVAILABLE regions as FREE (bitmap = 0, refcount = 0).
    // Round start UP and end DOWN so partial boundary pages remain reserved.
    for (size_t i = 0; i < region_count; i++) {
        if (regions[i].type == MULTIBOOT_MEMORY_AVAILABLE) {
            uint64_t base = regions[i].base;
            uint64_t len = regions[i].length;
            if (base >= PMM_ADDR_LIMIT_64 || len == 0) continue;

            uint64_t max_len = PMM_ADDR_LIMIT_64 - base;
            uint64_t clamped_len = (len > max_len) ? max_len : len;
            uint64_t end = base + clamped_len;

            uint64_t start_frame64 = (base + (PAGE_SIZE - 1)) / PAGE_SIZE;
            uint64_t end_frame64 = end / PAGE_SIZE;
            if (end_frame64 > total_frames) end_frame64 = total_frames;
            if (start_frame64 >= end_frame64) continue;

            for (uint32_t j = (uint32_t)start_frame64; j < (uint32_t)end_frame64; j++) {
                if (BITMAP_TEST(j)) {
                    BITMAP_CLEAR(j);
                    frame_refcount[j] = 0;
                    used_frames--;
                }
            }
        }
    }

    // 4. Reserve kernel, metadata, frame 0, multiboot info, and modules
    phys_addr_t phys_kernel_start = VIRT_TO_PHYS(&kernel_start);
    phys_addr_t phys_kernel_end = VIRT_TO_PHYS(&kernel_end);
    pmm_reserve_region(phys_kernel_start, phys_kernel_end - phys_kernel_start);
    pmm_reserve_region(bitmap_paddr, metadata_size);

    // Reserve frame 0 — physical address 0x0 contains the real-mode IVT/BDA
    // and returning 0 from pmm_alloc_frame() is the OOM sentinel.
    pmm_reserve_region(0x0, PAGE_SIZE);

    // Reserve multiboot struct and memory map storage
    // Note: mboot_info was already translated to virtual by boot.s, but we need physical here
    pmm_reserve_region(VIRT_TO_PHYS(mboot_info), sizeof(multiboot_info_t));
    if (mboot_info->flags & (1 << 6)) {
        pmm_reserve_region(mboot_info->mmap_addr, mboot_info->mmap_length);
    }

    // Reserve module descriptor table and payloads
    if ((mboot_info->flags & (1 << 3)) && mboot_info->mods_count > 0) {
        uint64_t mods_bytes = (uint64_t)mboot_info->mods_count * sizeof(multiboot_module_t);
        pmm_reserve_region(mboot_info->mods_addr, mods_bytes);
        multiboot_module_t *mods = (multiboot_module_t *)mboot_info->mods_addr;
        for (uint32_t i = 0; i < mboot_info->mods_count; i++) {
            if (mods[i].mod_end > mods[i].mod_start) {
                pmm_reserve_region(mods[i].mod_start, mods[i].mod_end - mods[i].mod_start);
            }
        }
    }
}

phys_addr_t pmm_alloc_frame(void) {
    uint32_t irq_flags;
    phys_addr_t result = 0;

    spin_lock_irqsave(&pmm_lock, &irq_flags);
#ifdef ATLAS_PMM_TESTING
    if (pmm_test_should_fail_locked()) {
        spin_unlock_irqrestore(&pmm_lock, irq_flags);
        return 0;
    }
#endif
    for (uint32_t i = 0; i < total_frames; i++) {
        if (!BITMAP_TEST(i)) {
            BITMAP_SET(i);
            used_frames++;
            frame_refcount[i] = 1;
            result = i * PAGE_SIZE;
            break;
        }
    }
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
    return result;
}

bool pmm_ref_frame(phys_addr_t paddr) {
    uint32_t frame;
    if (!pmm_validate_frame_addr(paddr, &frame)) {
        return false;
    }

    uint32_t irq_flags;
    bool ok = false;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    /* Only allocated frames (bitmap = 1, refcount >= 1) may gain references.
     * Free (0, 0) and reserved/pinned (1, 0) frames are rejected. */
    if (BITMAP_TEST(frame) && frame_refcount[frame] > 0 && frame_refcount[frame] < UINT32_MAX) {
        frame_refcount[frame]++;
        ok = true;
    }
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
    return ok;
}

bool pmm_free_frame(phys_addr_t paddr) {
    uint32_t frame;
    if (!pmm_validate_frame_addr(paddr, &frame)) {
        return false;
    }

    uint32_t irq_flags;
    bool ok = false;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    /* Reject double-free (bitmap = 0, refcount = 0) and reserved/pinned frames (1, 0). */
    if (BITMAP_TEST(frame) && frame_refcount[frame] > 0) {
        frame_refcount[frame]--;
        if (frame_refcount[frame] == 0) {
            BITMAP_CLEAR(frame);
            used_frames--;
        }
        ok = true;
    }
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
    return ok;
}

uint32_t pmm_get_refcount(phys_addr_t paddr) {
    uint32_t frame;
    if (!pmm_validate_frame_addr(paddr, &frame)) {
        return 0;
    }

    uint32_t irq_flags;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    uint32_t rc = BITMAP_TEST(frame) ? frame_refcount[frame] : 0;
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
    return rc;
}

phys_addr_t pmm_alloc_contiguous(size_t frames) {
    if (frames == 0) {
        return 0;
    }

    uint32_t irq_flags;
    phys_addr_t result = 0;

    spin_lock_irqsave(&pmm_lock, &irq_flags);
#ifdef ATLAS_PMM_TESTING
    if (pmm_test_should_fail_locked()) {
        spin_unlock_irqrestore(&pmm_lock, irq_flags);
        return 0;
    }
#endif
    if (frames <= total_frames) {
        uint32_t start_frame = 0;
        uint32_t free_run = 0;

        for (uint32_t i = 0; i < total_frames; i++) {
            if (!BITMAP_TEST(i)) {
                if (free_run == 0) start_frame = i;
                free_run++;
                if (free_run == frames) {
                    for (uint32_t j = start_frame; j < start_frame + frames; j++) {
                        BITMAP_SET(j);
                        frame_refcount[j] = 1;
                        used_frames++;
                    }
                    result = start_frame * PAGE_SIZE;
                    break;
                }
            } else {
                free_run = 0;
            }
        }
    }
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
    return result;
}

uint32_t pmm_get_total_frames(void) {
    uint32_t irq_flags;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    uint32_t val = total_frames;
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
    return val;
}

uint32_t pmm_get_used_frames(void) {
    uint32_t irq_flags;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    uint32_t val = used_frames;
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
    return val;
}

uint32_t pmm_get_free_frames(void) {
    uint32_t irq_flags;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    uint32_t val = total_frames - used_frames;
    spin_unlock_irqrestore(&pmm_lock, irq_flags);
    return val;
}

void pmm_print_map(void) {
    log_info("=== Physical Memory Map ===");
    for (size_t i = 0; i < region_count; i++) {
        const char *type_str = (regions[i].type == MULTIBOOT_MEMORY_AVAILABLE) ? "Available" : "Reserved";
        log_info("0x%x - 0x%x %s",
                 (uint32_t)regions[i].base,
                 (uint32_t)(regions[i].base + regions[i].length),
                 type_str);
    }
}

void pmm_print_stats(void) {
    uint32_t irq_flags;
    spin_lock_irqsave(&pmm_lock, &irq_flags);
    uint32_t tot = total_frames;
    uint32_t used = used_frames;
    spin_unlock_irqrestore(&pmm_lock, irq_flags);

    log_info("=== Memory Statistics ===");
    log_info("Total RAM:  %d KB", total_memory_kb);
    log_info("Reserved:   %d KB", reserved_memory_kb);
    log_info("Total Frames: %d", tot);
    log_info("Used Frames:  %d", used);
    log_info("Free Frames:  %d", tot - used);
    log_info("Bitmap Size:  %d B", bitmap_size_bytes);

    uint32_t kernel_start_val = (uint32_t)&kernel_start;
    uint32_t kernel_end_val = (uint32_t)&kernel_end;
    log_info("Kernel: 0x%x - 0x%x", kernel_start_val, kernel_end_val);
}
