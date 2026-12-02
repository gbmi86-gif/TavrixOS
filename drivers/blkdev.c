/* drivers/blkdev.c - block device layer.
 *
 * Block drivers register operations here; consumers (and the self
 * tests) read/write through this layer without knowing which driver
 * serves the request. The default device (index 0 = first registered,
 * usually the boot disk) serves blk_read/blk_write; explicit-device
 * access goes through blk_read_at/blk_write_at - that is what lets
 * the AHCI-vs-ATA consistency test address both disks through one
 * API. Stats are kept per device.
 */
#include "driver.h"
#include "kernel/kprintf.h"

static struct {
    device_t       *d;
    const blk_ops_t *ops;
    uint32_t        reads, writes;
} blks[4];
static unsigned  nblk;
static unsigned  def_idx;                    /* default device (0)     */

bool blk_register(device_t *d, const blk_ops_t *ops) {
    if (nblk >= sizeof(blks) / sizeof(blks[0]) || !ops || !ops->read)
        return false;
    blks[nblk].d   = d;
    blks[nblk].ops = ops;
    kprintf("[blk] %s: %u sector(s) registered%s\n", d->name,
            ops->nsectors, nblk == 0 ? " (default)" : "");
    nblk++;
    return true;
}

unsigned blk_count(void) { return nblk; }

/* retarget the default device used by blk_read/blk_write */
bool blk_default(uint32_t idx) {
    if (idx >= nblk)
        return false;
    def_idx = idx;
    kprintf("[blk] default device -> %s (index %u)\n",
            blks[idx].d->name, idx);
    return true;
}

const char *blk_name(uint32_t idx) {
    return idx < nblk ? blks[idx].d->name : 0;
}

uint32_t blk_sectors(uint32_t idx) {
    return idx < nblk ? blks[idx].ops->nsectors : 0;
}

static bool blk_rw(uint32_t idx, uint32_t lba, uint32_t n, void *buf,
                   bool write) {
    if (idx >= nblk || n == 0)
        return false;
    const blk_ops_t *ops = blks[idx].ops;
    if (lba + n > ops->nsectors)             /* guard the capacity    */
        return false;
    bool ok = write ? ops->write(lba, n, buf) : ops->read(lba, n, buf);
    if (ok) {
        if (write)
            blks[idx].writes += n;
        else
            blks[idx].reads += n;
    }
    return ok;
}

bool blk_read_at(uint32_t idx, uint32_t lba, uint32_t n, void *buf) {
    return blk_rw(idx, lba, n, buf, false);
}

bool blk_write_at(uint32_t idx, uint32_t lba, uint32_t n, const void *buf) {
    return blk_rw(idx, lba, n, (void *)buf, true);
}

bool blk_read(uint32_t lba, uint32_t n, void *buf) {
    return blk_rw(def_idx, lba, n, buf, false);
}

bool blk_write(uint32_t lba, uint32_t n, const void *buf) {
    return blk_rw(def_idx, lba, n, (void *)buf, true);
}

void blk_stats(uint32_t *reads, uint32_t *writes) {
    if (reads)
        *reads = blks[def_idx].reads;
    if (writes)
        *writes = blks[def_idx].writes;
}
