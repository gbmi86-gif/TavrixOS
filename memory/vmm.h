/* memory/vmm.h - kernel virtual memory manager */
#ifndef TAVRIX_VMM_H
#define TAVRIX_VMM_H

#include <stdint.h>
#include <stdbool.h>

/* kernel heap window (PML4[384]) */
#define KERNEL_HEAP_BASE 0xFFFFC00000000000ull
#define KERNEL_HEAP_SIZE (32u * 1024u * 1024u)

void     vmm_init(void);   /* recursive map + heap window setup hook */
bool     vmm_map(uint64_t vaddr, uint64_t paddr, uint64_t flags);
bool     vmm_unmap(uint64_t vaddr);
uint64_t vmm_get_phys(uint64_t vaddr);
bool     vmm_alloc_at(uint64_t vaddr, uint64_t flags); /* map + fresh frame */

#endif /* TAVRIX_VMM_H */
