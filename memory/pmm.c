/* memory/pmm.c - bitmap physical frame allocator.
 * One bit per 4 KiB frame; covers every usable E820 region up to 4 GiB.
 * Regions that are not "usable" plus the low 1 MiB and the kernel image
 * are permanently reserved.
 */
#include "pmm.h"
#include "../cpu/spinlock.h"

static spinlock_t pmm_lock;

/* BUG-025: the frame bitmap, free counter and cursor are shared state;
 * without a lock two concurrent allocators (fork copy loop, uload
 * spawn, AP bring-up) could both claim the SAME frame - a page-table
 * frame then aliases a live kernel stack and the machine corrupts in
 * impossible-to-triage ways (rsp inside the recursive map, garbage
 * ds/es with page-table VA values). */
#include "kernel/string.h"
#include "kprintf.h"

/* 4 GiB worth of frames = 1M bits = 128 KiB bitmap (kept in kernel bss) */
#define PMM_MAX_FRAMES (1u << 20)
static uint8_t pmm_bitmap[PMM_MAX_FRAMES / 8];

static uint64_t total_frames, free_frames;
static uint64_t cursor;                 /* rotating scan cursor (frame no.) */
static bool     inited;

static inline bool bit_test(uint64_t f)  { return pmm_bitmap[f >> 3] &  (1u << (f & 7)); }
static inline void bit_set(uint64_t f)   { pmm_bitmap[f >> 3] |=  (1u << (f & 7)); }
static inline void bit_clear(uint64_t f) { pmm_bitmap[f >> 3] &= ~(1u << (f & 7)); }

static void mark_range(uint64_t base, uint64_t len, bool used) {
    uint64_t start = base / PMM_FRAME_SIZE;
    uint64_t end   = (base + len + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    /* firmware E820s have been seen with usable regions straddling or
     * beyond the bitmap window - clamp BOTH edges or the free counter
     * drifts away from the bitmap content */
    if (start >= PMM_MAX_FRAMES)
        return;
    if (end > PMM_MAX_FRAMES)
        end = PMM_MAX_FRAMES;
    for (uint64_t f = start; f < end; f++) {
        if (used) {
            if (!bit_test(f)) { bit_set(f); free_frames--; }
        } else {
            if (bit_test(f)) { bit_clear(f); free_frames++; }
        }
        if (f >= total_frames)
            total_frames = f + 1;
    }
}

void pmm_init(const bootinfo_memmap_t *map, uint32_t count,
              uint64_t kernel_phys) {
    total_frames = 0;
    free_frames  = 0;
    memset(pmm_bitmap, 0xFF, sizeof(pmm_bitmap));  /* every frame reserved */

    /* first pass: unmark usable memory */
    for (uint32_t i = 0; i < count; i++) {
        if (map[i].type == 1)
            mark_range(map[i].base, map[i].length, false);
    }
    /* second pass: hard reservations. The flat kernel image ends at .data;
     * .bss lives BEYOND it and must be reserved as well, or the first page
     * table allocations land squarely on kernel memory and the allocator
     * hands out frames the kernel is actively using. */
    extern uint8_t __bss_end[];
    mark_range(0, 0x100000, true);                        /* low legacy   */
    uint64_t virt_base = 0xFFFFFFFF80000000ull;           /* KERNEL_VMA-0x100000 */
    uint64_t bss_end_phys = (uint64_t)(uintptr_t)__bss_end - virt_base;
    mark_range(kernel_phys, bss_end_phys - kernel_phys, true); /* image+bss */

    /* hard invariant: free can never exceed the window the bitmap covers.
     * A machine whose E820 drifts (firmware quirks, hypervisor overlays)
     * would otherwise report free > total and poison allocation stats. */
    if (free_frames > total_frames) {
        kprintf("[pmm] WARNING: e820 anomaly - free %llu > total %llu, clamped\n",
                (unsigned long long)free_frames,
                (unsigned long long)total_frames);
        free_frames = total_frames;
    }
    cursor = kernel_phys / PMM_FRAME_SIZE + 1;
    inited = true;
}

static uint64_t pmm_alloc_impl(void) {
    if (!inited || free_frames == 0)
        return 0;
    for (uint64_t i = 0; i < total_frames; i++) {
        uint64_t f = (cursor + i) % total_frames;
        if (!bit_test(f)) {
            bit_set(f);
            free_frames--;
            cursor = (f + 1) % total_frames;
            return f * PMM_FRAME_SIZE;
        }
    }
    return 0;
}

uint64_t pmm_alloc_n(uint32_t n) {
    if (!n)
        return 0;
    for (uint64_t start = 0; start + n <= total_frames; start++) {
        uint32_t k = 0;
        while (k < n && !bit_test(start + k))
            k++;
        if (k == n) {
            for (uint32_t j = 0; j < n; j++) {
                bit_set(start + j);
                free_frames--;
            }
            return start * PMM_FRAME_SIZE;
        }
        start += k;                     /* skip the run we just scanned */
    }
    return 0;
}

static void pmm_free_impl(uint64_t frame_phys) {
    if (!inited)
        return;
    uint64_t f = frame_phys / PMM_FRAME_SIZE;
    if (f >= PMM_MAX_FRAMES || f < 0x100)
        return;                         /* never hand out low memory */
    if (f >= total_frames)
        return;                         /* outside the covered window */
    if (bit_test(f)) {
        bit_clear(f);
        free_frames++;
    }
}

uint64_t pmm_alloc(void) {
    if (!inited)
        return 0;
    uint64_t fl = spin_lock_irqsave(&pmm_lock);
    uint64_t r = pmm_alloc_impl();
    spin_unlock_irqrestore(&pmm_lock, fl);
    return r;
}

void pmm_free(uint64_t frame_phys) {
    if (!inited)
        return;
    uint64_t fl = spin_lock_irqsave(&pmm_lock);
    pmm_free_impl(frame_phys);
    spin_unlock_irqrestore(&pmm_lock, fl);
}

bool pmm_reserve(uint64_t frame_phys) {
    uint64_t f = frame_phys / PMM_FRAME_SIZE;
    if (f >= PMM_MAX_FRAMES)
        return false;
    if (bit_test(f))
        return true;
    bit_set(f);
    free_frames--;
    return true;
}

uint64_t pmm_total_frames(void) { return total_frames; }
uint64_t pmm_free_frames(void)  { return free_frames; }
uint64_t pmm_used_bytes(void)   { return (total_frames - free_frames) * PMM_FRAME_SIZE; }
