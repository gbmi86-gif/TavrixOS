/* memory/pmm.h - physical memory manager (bitmap over E820) */
#ifndef TAVRIX_PMM_H
#define TAVRIX_PMM_H

#include <stdint.h>
#include <stdbool.h>
#include "bootinfo.h"

#define PMM_FRAME_SIZE 4096u

void     pmm_init(const bootinfo_memmap_t *map, uint32_t count,
                  uint64_t kernel_phys);

uint64_t pmm_alloc(void);                    /* frame phys or 0 */
uint64_t pmm_alloc_n(uint32_t n);            /* contiguous run or 0 */
void     pmm_free(uint64_t frame_phys);
bool     pmm_reserve(uint64_t frame_phys);   /* mark used (idempotent) */

uint64_t pmm_total_frames(void);
uint64_t pmm_free_frames(void);
uint64_t pmm_used_bytes(void);

#endif /* TAVRIX_PMM_H */
