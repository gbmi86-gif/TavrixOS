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

uint64_t page_new_pml4(void) {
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

void page_free_pml4(uint64_t pml4_phys) {
    if (pml4_phys)
        pmm_free(pml4_phys);
}
