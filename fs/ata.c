/* fs/ata.c - ATA PIO disk driver: primary master, LBA28, pure polling.
 *
 * The kernel has run without a disk driver so far (the bootloader did
 * every read); this is the first read/write block device. No interrupts
 * are used - every transfer polls the status register, so it works the
 * same with PIC, IO-APIC or with IRQs off. Chunks are capped at 8
 * sectors per command to keep poll timeouts bounded; callers chunk
 * transparently up to 64 sectors per call.
 */
#include "fs/ata.h"
#include "../cpu/spinlock.h"
#include "io/io.h"

#define ATA_DATA   0x1F0
#define ATA_SECTOR 0x1F2
#define ATA_LBA0   0x1F3
#define ATA_LBA1   0x1F4
#define ATA_LBA2   0x1F5
#define ATA_DRV    0x1F6
#define ATA_CMD    0x1F7
#define ATA_CTRL   0x3F6

#define ST_BSY 0x80
#define ST_DRQ 0x08
#define ST_ERR 0x01

#define ATA_CMD_READ    0x20
#define ATA_CMD_WRITE   0x30
#define ATA_CMD_FLUSH   0xE7
#define ATA_CMD_IDENT   0xEC

static bool     ata_ok;
static uint32_t ata_nsectors;

/* ~400ns on the alternate status register */
static void ata_delay(void) {
    for (int i = 0; i < 4; i++)
        inb(ATA_CTRL);
}

/* poll until BSY clears; false on timeout */
static bool wait_not_busy(void) {
    for (uint32_t i = 0; i < 20000000u; i++) {
        if (!(inb(ATA_CMD) & ST_BSY))
            return true;
    }
    return false;
}

/* poll until DRQ sets (or ERR); false on timeout/error */
static bool wait_drq(void) {
    for (uint32_t i = 0; i < 20000000u; i++) {
        uint8_t st = inb(ATA_CMD);
        if (st & ST_ERR)
            return false;
        if (!(st & ST_BSY) && (st & ST_DRQ))
            return true;
        ata_delay();
    }
    return false;
}

bool ata_init(void) {
    ata_ok = false;
    ata_nsectors = 0;

    uint16_t id[256];
    outb(ATA_DRV, 0xA0);                 /* select master, LBA mode      */
    ata_delay();
    outb(ATA_SECTOR, 0);
    outb(ATA_LBA0, 0);
    outb(ATA_LBA1, 0);
    outb(ATA_LBA2, 0);
    outb(ATA_CMD, ATA_CMD_IDENT);
    ata_delay();

    uint8_t st = inb(ATA_CMD);
    /* 0x00 = nothing answers; 0xFF = floating bus (no IDE controller at
     * all - every SATA-only/USB machine). With 0xFF the BSY bit reads as
     * set forever, so the poll below would burn tens of seconds on real
     * hardware before giving up. */
    if (st == 0x00 || st == 0xFF)
        return false;
    if (!wait_not_busy())
        return false;
    st = inb(ATA_CMD);
    if (!(st & ST_DRQ) || (st & ST_ERR))
        return false;                    /* aborted / not an ATA disk    */
    for (unsigned w = 0; w < 256; w++)
        id[w] = inw(ATA_DATA);

    if (!(id[49] & (1u << 9)))
        return false;                    /* LBA not supported            */
    ata_nsectors = (uint32_t)id[60] | ((uint32_t)id[61] << 16);
    ata_ok = ata_nsectors > 0;
    return ata_ok;
}

bool ata_active(void) { return ata_ok; }
uint32_t ata_sectors(void) { return ata_nsectors; }

static bool ata_rw(uint32_t lba, uint32_t count, void *buf, bool write) {
    if (!ata_ok || count == 0 || lba + count > ata_nsectors)
        return false;
    uint8_t *p = (uint8_t *)buf;
    while (count) {
        /* one sector per command: multi-sector PIO transfers depend on
         * the between-sector state machine (IRQ/DRQ handshakes) that we
         * deliberately avoid - single-sector commands are slower but
         * dead simple and work identically on any host */
        if (!wait_not_busy())
            return false;
        outb(ATA_DRV, 0xE0 | (uint8_t)((lba >> 24) & 0x0F));
        outb(ATA_SECTOR, 1);
        outb(ATA_LBA0, (uint8_t)lba);
        outb(ATA_LBA1, (uint8_t)(lba >> 8));
        outb(ATA_LBA2, (uint8_t)(lba >> 16));
        outb(ATA_CMD, write ? ATA_CMD_WRITE : ATA_CMD_READ);
        ata_delay();                     /* 400ns before first status read */
        if (!wait_drq())
            return false;
        /* paced word loop instead of one rep burst: QEMU-TCG PIO data
         * paths can misplace tail sectors of large rep bursts, so each
         * 16 words get an io_wait breath */
        for (unsigned w = 0; w < 256; w++) {
            if (write)
                outw(ATA_DATA, ((const uint16_t *)p)[w]);
            else
                ((uint16_t *)p)[w] = inw(ATA_DATA);
            if ((w & 15) == 15)
                io_wait();
        }
        p += 512;
        lba++;
        count--;
    }
    if (write) {                         /* one flush per call, at end   */
        if (!wait_not_busy())
            return false;
        outb(ATA_CMD, ATA_CMD_FLUSH);
    }
    return true;
}

/* one sector sequence must not interleave with another CPU's: the
 * driver drives shared task-file registers with polling, so concurrent
 * tf sd flushes vs uload archive reads corrupted both (smp4 BUG-019) */
static spinlock_t ata_io_lock = SPINLOCK_INIT;

bool ata_read_sectors(uint32_t lba, uint32_t count, void *buf) {
    if (count > 64)
        return false;
    uint64_t fl = spin_lock_irqsave(&ata_io_lock);
    bool ok = ata_rw(lba, count, buf, false);
    spin_unlock_irqrestore(&ata_io_lock, fl);
    return ok;
}

bool ata_write_sectors(uint32_t lba, uint32_t count, const void *buf) {
    if (count > 64)
        return false;
    uint64_t fl = spin_lock_irqsave(&ata_io_lock);
    bool ok = ata_rw(lba, count, (void *)buf, true);
    spin_unlock_irqrestore(&ata_io_lock, fl);
    return ok;
}

void ata_flush_cache(void) {
    uint64_t fl = spin_lock_irqsave(&ata_io_lock);
    if (!ata_ok) {
        spin_unlock_irqrestore(&ata_io_lock, fl);
        return;
    }
    if (!wait_not_busy()) {
        spin_unlock_irqrestore(&ata_io_lock, fl);
        return;
    }
    outb(ATA_CMD, ATA_CMD_FLUSH);
    spin_unlock_irqrestore(&ata_io_lock, fl);
}
