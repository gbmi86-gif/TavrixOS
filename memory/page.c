/* memory/page.c - page table walker based on the classic recursive
 * mapping trick: PML4[510] -> PML4. With that single self entry every
 * table of the currently loaded address space appears in memory:
 *   PDPT table of PML4[a]        : 510<<39 | 510<<30 | 510<<21 | a<<12
 *   PD   table of (a,b)          : 510<<39 | 510<<30 | a   <<21 | b<<12
 *   PT   table of (a,b,c)        : 510<<39 | a   <<30 | b   <<21 | c<<12
 * (all canonical 48-bit addresses). New tables are allocated from the
 * PMM and zeroed through the very same recursive view, so no physical
 * memory needs to be touched directly.
 */
#include "page.h"
#include "pmm.h"
#include "cpu/cpu.h"
#include "kernel/string.h"
#include "kprintf.h"
#include "../cpu/spinlock.h"

#define RECUR_IDX 510u

static inline uint64_t canon48(uint64_t va) {
    if (va & (1ull << 47))
        va |= 0xFFFF000000000000ull;
    return va;
}

static inline volatile uint64_t *pml4_view(void) {
    return (volatile uint64_t *)canon48(
        ((uint64_t)RECUR_IDX << 39) | ((uint64_t)RECUR_IDX << 30) |
        ((uint64_t)RECUR_IDX << 21) | ((uint64_t)RECUR_IDX << 12));
}

static inline volatile uint64_t *pdpt_view(uint64_t a) {
    return (volatile uint64_t *)canon48(
        ((uint64_t)RECUR_IDX << 39) | ((uint64_t)RECUR_IDX << 30) |
        ((uint64_t)RECUR_IDX << 21) | (a << 12));
}

static inline volatile uint64_t *pd_view(uint64_t a, uint64_t b) {
    return (volatile uint64_t *)canon48(
        ((uint64_t)RECUR_IDX << 39) | ((uint64_t)RECUR_IDX << 30) |
        (a << 21) | (b << 12));
}

static inline volatile uint64_t *pt_view(uint64_t a, uint64_t b, uint64_t c) {
    return (volatile uint64_t *)canon48(
        ((uint64_t)RECUR_IDX << 39) | (a << 30) | (b << 21) | (c << 12));
}

void page_enable_recursive(void) {
    uint64_t cr3 = cpu_read_cr3() & ~0xFFFull;
    volatile uint64_t *pml4 = (volatile uint64_t *)canon48(cr3);
    pml4[RECUR_IDX] = cr3 | PAGE_PRESENT | PAGE_WRITE;
}

uint64_t page_current_pml4(void) { return cpu_read_cr3() & ~0xFFFull; }

void page_switch_pml4(uint64_t pml4_phys) { cpu_write_cr3(pml4_phys); }

uint64_t page_get_phys(uint64_t vaddr) {
    uint64_t a = (vaddr >> 39) & 0x1FF;
    uint64_t b = (vaddr >> 30) & 0x1FF;
    uint64_t c = (vaddr >> 21) & 0x1FF;
    uint64_t d = (vaddr >> 12) & 0x1FF;

    uint64_t e = pml4_view()[a];
    if (!(e & PAGE_PRESENT))
        return 0;
    e = pdpt_view(a)[b];
    if (!(e & PAGE_PRESENT))
        return 0;
    if (e & 0x80)                                   /* 1 GiB huge page */
        return (e & 0x000FFFFFC0000000ull) + (vaddr & 0x3FFFFFFFull);
    e = pd_view(a, b)[c];
    if (!(e & PAGE_PRESENT))
        return 0;
    if (e & 0x80)                                   /* 2 MiB huge page */
        return (e & 0x000FFFFFFFE00000ull) + (vaddr & 0x1FFFFFull);
    e = pt_view(a, b, c)[d];
    if (!(e & PAGE_PRESENT))
        return 0;
    return (e & 0x000FFFFFFFFFF000ull) + (vaddr & 0xFFFull);
}

bool page_map(uint64_t vaddr, uint64_t paddr, uint64_t flags) {
    uint64_t a = (vaddr >> 39) & 0x1FF;
    uint64_t b = (vaddr >> 30) & 0x1FF;
    uint64_t c = (vaddr >> 21) & 0x1FF;
    uint64_t d = (vaddr >> 12) & 0x1FF;

    volatile uint64_t *pml4 = pml4_view();
    if (!(pml4[a] & PAGE_PRESENT)) {
        uint64_t f = pmm_alloc();
        if (!f)
            return false;
        pml4[a] = f | PAGE_PRESENT | PAGE_WRITE | (flags & PAGE_USER);
        volatile uint64_t *tbl = pdpt_view(a);
        for (int i = 0; i < 512; i++)
            tbl[i] = 0;
    } else {
        pml4[a] |= (flags & PAGE_USER);   /* boot-built tables lack U/S */
    }
    volatile uint64_t *pdpt = pdpt_view(a);
    if (!(pdpt[b] & PAGE_PRESENT)) {
        uint64_t f = pmm_alloc();
        if (!f)
            return false;
        pdpt[b] = f | PAGE_PRESENT | PAGE_WRITE | (flags & PAGE_USER);
        volatile uint64_t *tbl = pd_view(a, b);
        for (int i = 0; i < 512; i++)
            tbl[i] = 0;
    } else {
        pdpt[b] |= (flags & PAGE_USER);
    }
    volatile uint64_t *pd = pd_view(a, b);
    if (!(pd[c] & PAGE_PRESENT)) {
        uint64_t f = pmm_alloc();
        if (!f)
            return false;
        pd[c] = f | PAGE_PRESENT | PAGE_WRITE | (flags & PAGE_USER);
        volatile uint64_t *tbl = pt_view(a, b, c);
        for (int i = 0; i < 512; i++)
            tbl[i] = 0;
    } else {
        pd[c] |= (flags & PAGE_USER);
    }
    volatile uint64_t *pt = pt_view(a, b, c);
    pt[d] = (paddr & ~0xFFFull) | flags | PAGE_PRESENT;
    cpu_inv_page(vaddr & ~0xFFFull);
    return true;
}

bool page_unmap(uint64_t vaddr) {
    uint64_t a = (vaddr >> 39) & 0x1FF;
    uint64_t b = (vaddr >> 30) & 0x1FF;
    uint64_t c = (vaddr >> 21) & 0x1FF;
    uint64_t d = (vaddr >> 12) & 0x1FF;

    if (!(pml4_view()[a] & PAGE_PRESENT))
        return false;
    if (!(pdpt_view(a)[b] & PAGE_PRESENT))
        return false;
    volatile uint64_t *pd = pd_view(a, b);
    if (!(pd[c] & PAGE_PRESENT))
        return false;
    volatile uint64_t *pt = pt_view(a, b, c);
    if (!(pt[d] & PAGE_PRESENT))
        return false;
    pt[d] = 0;
    cpu_inv_page(vaddr & ~0xFFFull);
    return true;
}

bool page_remap_flags(uint64_t vaddr, uint64_t flags) {
    uint64_t phys = page_get_phys(vaddr);
    if (!phys)
        return false;
    uint64_t a = (vaddr >> 39) & 0x1FF, b = (vaddr >> 30) & 0x1FF,
             c = (vaddr >> 21) & 0x1FF, d = (vaddr >> 12) & 0x1FF;
    pt_view(a, b, c)[d] = (phys & ~0xFFFull) | flags | PAGE_PRESENT;
    cpu_inv_page(vaddr & ~0xFFFull);
    return true;
}

/* scratch slot inside the current PML4 used to zero new roots */
#define PML4_SCRATCH 385u

static uint64_t page_new_pml4_impl(void) {
    uint64_t frame = pmm_alloc();
    if (!frame)
        return 0;
    volatile uint64_t *pml4 = pml4_view();

    /* temporarily link the new root into the current address space so we
     * can reach it through the recursive view, then zero + seed it */
    pml4[PML4_SCRATCH] = frame | PAGE_PRESENT | PAGE_WRITE;
    volatile uint64_t *nw = pdpt_view(PML4_SCRATCH);   /* == new root */
    for (int i = 0; i < 512; i++)
        nw[i] = 0;
    /* copy the kernel halves: low identity, heap, recursion, kernel high */
    nw[0]               = pml4[0];
    nw[PAGE_PML4_HEAP]  = pml4[PAGE_PML4_HEAP];
    nw[RECUR_IDX]       = frame | PAGE_PRESENT | PAGE_WRITE;
    nw[PAGE_PML4_HIGH]  = pml4[PAGE_PML4_HIGH];
    pml4[PML4_SCRATCH] = 0;
    return frame;
}

uint64_t page_new_pml4(void) {
    /* BUG-024b: PML4_SCRATCH is a global slot in the CURRENT tables -
     * a preemption between linking the new root and clearing it lets a
     * concurrent process_create point the scratch at ITS frame, and
     * our zero-loop then trashes its live tables. Hold the same
     * root-construction lock as page_new_pml4_user, irq-off. */
    uint64_t fl = irq_save();
    spin_lock(&page_window_lock);
    uint64_t r = page_new_pml4_impl();
    spin_unlock(&page_window_lock);
    irq_restore(fl);
    return r;
}

/* frame staging helpers: reach an arbitrary physical frame through the
 * dedicated copy window (PAGE_COPY_VA, PML4[400]) in the CURRENT space.
 * Every step uses only the proven page_map/page_unmap primitives. */
static bool frame_stage(uint64_t frame) {
    return page_map(PAGE_COPY_VA, frame, PAGE_PRESENT | PAGE_WRITE);
}

static void frame_release(void) {
    page_unmap(PAGE_COPY_VA);
}

/* BUG-024: global page-construction state must never be touched under
 * preemption: (a) the copy window is a GLOBAL scratch slot whose leaf
 * PTE is SHARED across address spaces (PML4[400] is copied into every
 * new root) - concurrent users overwrite each other's frames; (b)
 * PML4_SCRATCH is likewise global. All users hold this lock with
 * interrupts off, so a holder can never be preempted. */
spinlock_t page_window_lock;

/* fork/exec roots: like page_new_pml4 but the caller inherits NO user
 * mappings. The low half is rebuilt as: copy of the parent's low PDPT
 * (identity + VGA + LAPIC/IOAPIC MMIO stay visible to the kernel while
 * running under this CR3) with the 0-1GB PD deep-copied and its user
 * window (VA 0x10000000-0x12000000 -> PD entries 128..143) blanked, so
 * no sibling program's pages leak into the new space. */
static uint64_t page_new_pml4_user_impl(void) {
    uint64_t root     = pmm_alloc();
    uint64_t low_pdpt = pmm_alloc();
    uint64_t pd0      = pmm_alloc();
    if (!root || !low_pdpt || !pd0) {
        if (root) pmm_free(root);
        if (low_pdpt) pmm_free(low_pdpt);
        if (pd0) pmm_free(pd0);
        return 0;
    }
    frame_stage(root);     memset((void *)(uintptr_t)PAGE_COPY_VA, 0, 4096);
    frame_stage(low_pdpt); memset((void *)(uintptr_t)PAGE_COPY_VA, 0, 4096);
    frame_stage(pd0);      memset((void *)(uintptr_t)PAGE_COPY_VA, 0, 4096);
    frame_release();

    /* deep-copy the 0-1GB PD, blank the user window */
    if (!frame_stage(pd0))
        goto fail;
    memcpy((void *)(uintptr_t)PAGE_COPY_VA,
           (const void *)(uintptr_t)pd_view(0, 0), 4096);
    {   /* PD entry i covers VA i*2MB within the first gigabyte */
        volatile uint64_t *e = (volatile uint64_t *)(uintptr_t)PAGE_COPY_VA;
        for (uint64_t i = 0x10000000ull >> 21; i < 0x12000000ull >> 21; i++)
            e[i] = 0;
    }
    frame_release();

    /* low PDPT: copy of the parent's PML4[0] target, entry 0 -> our PD */
    if (!frame_stage(low_pdpt))
        goto fail;
    memcpy((void *)(uintptr_t)PAGE_COPY_VA,
           (const void *)(uintptr_t)pdpt_view(0), 4096);
    {   volatile uint64_t *e = (volatile uint64_t *)(uintptr_t)PAGE_COPY_VA;
        e[0] = pd0 | PAGE_PRESENT | PAGE_WRITE;
    }
    frame_release();

    /* seed the root: private low half + kernel halves + recursion */
    volatile uint64_t *pml4 = pml4_view();
    if (!frame_stage(root))
        goto fail;
    {   volatile uint64_t *e = (volatile uint64_t *)(uintptr_t)PAGE_COPY_VA;
        /* copy the WHOLE kernel half: heap window, per-CPU region
           (PML4[16]), AP trampoline, everything the kernel touches
           while running under this CR3 - only slot 0 is rebuilt
           privately and the recursion is re-pointed at our root */
        for (uint64_t i = 1; i < 512; i++)
            e[i] = pml4[i];
        e[0]         = low_pdpt | PAGE_PRESENT | PAGE_WRITE;
        e[RECUR_IDX] = root | PAGE_PRESENT | PAGE_WRITE;
    }
    frame_release();
    return root;
fail:
    pmm_free(root);
    pmm_free(low_pdpt);
    pmm_free(pd0);
    return 0;
}

uint64_t page_new_pml4_user(void) {
    /* irq-off hold: a preempted holder would deadlock an irq-off fork
     * gate spinning on this lock (single cpu) - the window work is a
     * few 4 KiB copies, microseconds */
    uint64_t fl = irq_save();
    spin_lock(&page_window_lock);
    uint64_t r = page_new_pml4_user_impl();
    spin_unlock(&page_window_lock);
    irq_restore(fl);
    return r;
}

/* map a page into an ARBITRARY address space root. The scratch-slot
 * rent-and-walk trick turned out to be untrustworthy on real hardware
 * here (the recursive walk disagreed with its own software reads), so
 * this does the honest thing: switch CR3 to the target root, use the
 * proven page_map(), switch back. All callers run in thread context
 * (uload spawn, fork gate), never inside an IRQ, so a CR3 round trip
 * is safe. The kernel halves are identical in every root, so the
 * window where the child CR3 is loaded needs nothing special. */
bool page_map_into(uint64_t root_phys, uint64_t vaddr, uint64_t paddr,
                   uint64_t flags) {
    if (!root_phys || (vaddr & 0xFFF) || (paddr & 0xFFF))
        return false;
    uint64_t prev = page_current_pml4();
    if (prev == root_phys)
        return page_map(vaddr, paddr, flags);
    /* BUG-022: interrupts must stay off while CR3 points at foreign
     * tables - a timer preemption in this window would switch tasks
     * and restore the caller's CR3 on resume, so page_map below would
     * silently write into the caller's tables instead of root_phys */
    uint64_t irqfl = irq_save();
    page_switch_pml4(root_phys);
    bool ok = page_map(vaddr, paddr, flags);
    page_switch_pml4(prev);
    irq_restore(irqfl);
    return ok;
}

void page_free_pml4(uint64_t pml4_phys) {
    if (pml4_phys)
        pmm_free(pml4_phys);
}
