/* memory/vmm.c - thin wrapper over memory/page.c for the kernel.
 * Also owns the kernel heap window reservation bookkeeping.
 */
#include "vmm.h"
#include "page.h"
#include "pmm.h"
#include "kernel/string.h"

static bool vmm_ready;

void vmm_init(void) {
    page_enable_recursive();
    vmm_ready = true;
}

bool vmm_map(uint64_t vaddr, uint64_t paddr, uint64_t flags) {
    if (!vmm_ready)
        return false;
    if (vaddr & 0xFFF || paddr & 0xFFF)
        return false;
    return page_map(vaddr, paddr, flags);
}

bool vmm_unmap(uint64_t vaddr) { return page_unmap(vaddr); }

uint64_t vmm_get_phys(uint64_t vaddr) { return page_get_phys(vaddr); }

bool vmm_alloc_at(uint64_t vaddr, uint64_t flags) {
    uint64_t f = pmm_alloc();
    if (!f)
        return false;
    if (!page_map(vaddr, f, flags)) {
        pmm_free(f);
        return false;
    }
    return true;
}
