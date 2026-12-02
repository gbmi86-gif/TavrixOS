/* drivers/ata_drv.c - ATA PIO block driver (wraps fs/ata.c).
 *
 * Claims the legacy "ata0" device created by the device manager when
 * the primary master answered IDENTIFY, and registers it with the
 * block layer. fs/tfsd.c keeps talking to fs/ata.c directly; routing
 * TFSD through this layer is the planned next step.
 */
#include "driver.h"
#include "fs/ata.h"
#include "kernel/string.h"

static bool ata_rd(uint32_t lba, uint32_t n, void *buf) {
    return ata_read_sectors(lba, n, buf);
}

static bool ata_wr(uint32_t lba, uint32_t n, const void *buf) {
    if (!ata_write_sectors(lba, n, buf))
        return false;
    ata_flush_cache();
    return true;
}

static blk_ops_t ata_ops = { ata_rd, ata_wr, 0 };

static bool ata_probe(device_t *d) {
    return d->bus == BUS_LEGACY && strcmp(d->name, "ata0") == 0;
}

static bool ata_start(device_t *d) {
    if (!ata_active())
        return false;
    ata_ops.nsectors = ata_sectors();
    d->priv = &ata_ops;
    return blk_register(d, &ata_ops);
}

driver_t drv_ata = {
    "ata", "ATA PIO primary-master block driver",
    DCLASS_BLOCK, BUS_LEGACY, ata_probe, ata_start, 0,
    "1.2.0", "blkdev"
};
