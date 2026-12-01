/* memory/page.h - 4-level page table editing via recursive mapping.
 * PML4[510] is wired to itself so every table in the CURRENT address
 * space is reachable through virtual addresses without temporary maps.
 */
#ifndef TAVRIX_PAGE_H
#define TAVRIX_PAGE_H

#include <stdint.h>
#include "../cpu/spinlock.h"
#include <stdbool.h>

#define PAGE_PRESENT 0x001u
#define PAGE_WRITE   0x002u
#define PAGE_USER    0x004u
#define PAGE_NOEXEC  0x8000000000000000ull

/* page table indexes used by the boot/kernel layout */
#define PAGE_PML4_RECUR 510u   /* self-map slot                  */
#define PAGE_PML4_HEAP  384u   /* kernel heap window             */
#define PAGE_PML4_HIGH  511u   /* higher-half kernel window      */

void     page_enable_recursive(void);   /* wire PML4[510] to CR3 */

uint64_t page_get_phys(uint64_t vaddr);          /* 0 if unmapped */
bool     page_map(uint64_t vaddr, uint64_t paddr, uint64_t flags);
bool     page_unmap(uint64_t vaddr);             /* true if it was mapped */
bool     page_remap_flags(uint64_t vaddr, uint64_t flags);

/* create a fresh PML4 with the kernel mappings copied (for processes) */
uint64_t page_new_pml4(void);
/* same, but PML4[0] becomes a NEW EMPTY PDPT: the caller gets no user
   mappings at all (fork/exec isolation; page_new_pml4 shares the parent's
   whole low half, which is useless for private user space) */
uint64_t page_new_pml4_user(void);
void     page_free_pml4(uint64_t pml4_phys);    /* frees it (frames leak) */

/* map a page into an ARBITRARY address space root without switching CR3:
   the target root is temporarily linked into the current PML4's scratch
   slot (385) and the 4-level descent runs through the recursive views */
bool     page_map_into(uint64_t root_phys, uint64_t vaddr, uint64_t paddr,
                       uint64_t flags);

/* dedicated scratch VA (PML4[386], unused slot) used to reach arbitrary
   physical frames from the current address space: map, memcpy, unmap */
#define PAGE_COPY_VA 0xffffc80000000000ull   /* PML4[400]: free slot, far from heap(384) */

/* load a page-table root into CR3 */
void page_switch_pml4(uint64_t pml4_phys);
uint64_t page_current_pml4(void);

/* BUG-024: global copy-window scratch slot; hold this (irq-off) while
 * mapping/copying through PAGE_COPY_VA */
extern spinlock_t page_window_lock;

#endif /* TAVRIX_PAGE_H */
