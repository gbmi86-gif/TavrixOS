/* fs/diskman.c - the Disk Management module (see diskman.h).
 *
 * Everything here is policy + presentation; the table mechanics live
 * in tdf.c (one header context per block device, CRC-protected commit
 * with readback verify). The mounted filesystem belongs to the boot
 * disk only, so data disks resize and delete their partitions freely
 * as long as they are not system types. */
#include "diskman.h"
#include "../drivers/driver.h"
#include "../kernel/string.h"
#include "../kernel/kprintf.h"

bool diskman_scan(void) {
    bool any = false;
    for (unsigned dev = 0; dev < blk_count(); dev++)
        any = tdf_tab_valid(dev) || any;
    return any;
}

unsigned diskman_count(void)           { return blk_count(); }
const char *diskman_name(unsigned dev) { return blk_name(dev); }
uint32_t diskman_lbas(unsigned dev)    { return blk_sectors(dev); }
bool diskman_has_tdf(unsigned dev)     { return tdf_tab_valid(dev); }
unsigned diskman_part_count(unsigned dev) { return tdf_tab_parts(dev); }
const tdf_part_t *diskman_part(unsigned dev, unsigned i) {
    return tdf_tab_part(dev, i);
}

const char *diskman_type_name(uint32_t type) {
    switch (type) {
    case TDF_P_BOOT:    return "boot";
    case TDF_P_KERNEL:  return "kernel";
    case TDF_P_USERARC: return "userarc";
    case TDF_P_TFS:     return "tfs";
    case TDF_P_DATA:    return "data";
    case TDF_P_OTHER:   return "other";
    default:            return "?";
    }
}

bool diskman_create(unsigned dev, const char *label, uint32_t size_lbas) {
    if (dev >= blk_count()) {
        kprintf("[diskman] create: no disk %u on the bus\n", dev);
        return false;
    }
    return tdf_tab_create(dev, label, size_lbas);
}

bool diskman_delete(unsigned dev, const char *label) {
    if (dev >= blk_count()) {
        kprintf("[diskman] delete: no disk %u on the bus\n", dev);
        return false;
    }
    return tdf_tab_delete(dev, label);
}

bool diskman_resize(unsigned dev, const char *label, uint32_t size_lbas) {
    if (dev >= blk_count()) {
        kprintf("[diskman] resize: no disk %u on the bus\n", dev);
        return false;
    }
    return tdf_tab_resize(dev, label, size_lbas);
}

void diskman_report(void) {
    kprintf("[diskman] %u disk(s) on the bus\n", blk_count());
    for (unsigned dev = 0; dev < blk_count(); dev++) {
        bool tdf = tdf_tab_valid(dev);
        kprintf("[diskman] disk %u %s: %u LBA(s), %s\n", dev,
                blk_name(dev) ? blk_name(dev) : "?", blk_sectors(dev),
                tdf ? "TDF" : "no TDF table");
        if (!tdf)
            continue;
        unsigned n = tdf_tab_parts(dev);
        for (unsigned i = 0; i < n; i++) {
            const tdf_part_t *p = tdf_tab_part(dev, i);
            kprintf("[diskman]   %u: %-6s %-7s start %u size %u%s\n", i,
                    p->label, diskman_type_name(p->type), p->start_lba,
                    p->size_lbas, p->flags & TDF_F_RDONLY ? " ro" : "");
        }
    }
}
