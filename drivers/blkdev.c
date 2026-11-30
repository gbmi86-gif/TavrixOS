/* drivers/blkdev.c - block device layer.
 *
 * Block drivers register operations here; consumers (and the self
 * tests) read/write through this layer without knowing which driver
 * serves the request. Sector counts and stats are kept per layer.
 */
#include "driver.h"
#include "kernel/kprintf.h"

static struct {
    device_t       *d;
    const blk_ops_t *ops;
} blks[4];
static unsigned  nblk;
static uint32_t  stat_reads, stat_writes;

bool blk_register(device_t *d, const blk_ops_t *ops) {
    if (nblk >= sizeof(blks) / sizeof(blks[0]) || !ops || !ops->read)
        return false;
    blks[nblk].d   = d;
    blks[nblk].ops = ops;
    kprintf("[blk] %s: %u sector(s) registered\n", d->name, ops->nsectors);
    nblk++;
    return true;
}

unsigned blk_count(void) { return nblk; }

bool blk_read(uint32_t lba, uint32_t n, void *buf) {
    if (!nblk)
        return false;
    if (blks[0].ops->read(lba, n, buf)) {
        stat_reads += n;
        return true;
    }
    return false;
}

bool blk_write(uint32_t lba, uint32_t n, const void *buf) {
    if (!nblk)
        return false;
    if (blks[0].ops->write(lba, n, buf)) {
        stat_writes += n;
        return true;
    }
    return false;
}

void blk_stats(uint32_t *reads, uint32_t *writes) {
    if (reads)
        *reads = stat_reads;
    if (writes)
        *writes = stat_writes;
}
