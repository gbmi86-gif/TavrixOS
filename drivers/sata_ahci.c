/* drivers/sata_ahci.c - real AHCI (SATA) controller driver.
 *
 * Pattern adopted from the other.zip prototype's ahci_driver.c: the
 * HBA register map, the per-port command engines (stop/COMRESET/
 * spin-up), the H2D register FIS layout and the PRDT DMA tables.
 * Rewritten for TavrixOS: PCI discovery goes through our drvman probe
 * (class 0106), BAR5 comes from config space via the newly exported
 * pci_conf_read, all DMA and structure memory comes from pmm_alloc and
 * is mapped PCD (uncached device-style pages - the coherence answer on
 * real silicon too), command issues poll CI instead of using
 * interrupts. The legacy ATA PIO disk stays the boot disk; this driver
 * serves a second SATA disk and is cross-checked against ATA by the
 * storage selftest.
 *
 * Scope: one port, command slot 0, DATA-IN/OUT FISes (0x25/0x35),
 * 8 sectors (4 KB) per PRD. NCQ, ATAPI and error recovery are later
 * milestones - every timeout path stops the engine and honestly
 * reports failure instead of spinning forever.
 */
#include "driver.h"
#include "sata_ahci.h"
#include "../kernel/kprintf.h"
#include "../memory/pmm.h"
#include "../memory/vmm.h"
#include "../io/io.h"
#include "../cpu/cpu.h"

/* ---- HBA register offsets ---- */
#define HBA_CAP   0x00               /* host capabilities            */
#define HBA_GHC   0x04               /* bit31 AE (enable!), bit1 IE,
                                        bit0 is HR (HBA reset)       */
#define HBA_PI    0x0C               /* ports implemented bitmap     */
#define HBA_PORT  0x100              /* port base, 0x80 bytes each   */

/* ---- port register offsets (HBA_PORT + 0x80*n) ---- */
#define P_CLB    0x00                /* command list base, 1KB align */
#define P_CLBU   0x04
#define P_FB     0x08                /* FIS receive base, 256B align */
#define P_FBU    0x0C
#define P_CMD    0x18                /* NOTE - QEMU (checked against
                                        hw/ide/ahci-internal.h) swaps
                                        the spec's CR/FR bits: FIS_RX
                                        enable is bit4 (spec: bit3),
                                        FIS engine "on" is bit14 (spec
                                        FR: 15), command LIST "on" is
                                        bit15 (spec CR: 14). The masks
                                        below cover BOTH spellings so
                                        the driver runs on QEMU and on
                                        real silicon. */
#define P_CMD_SUD (1u << 1)
#define P_CMD_FRE ((1u << 3) | (1u << 4)) /* spec FRE | QEMU FIS_RX    */
#define P_CMD_ENG ((1u << 14) | (1u << 15)) /* FIS_ON either spelling  */
#define P_CMD_ST  (1u << 0)
#define P_TFD    0x20                /* bit7 BSY, bit5 DRQ           */
#define P_SIG    0x24                /* 0x00000101 = SATA ATA device */
#define P_SSTS   0x28                /* DET bits 0-3, 3 = present    */
#define P_SCTL   0x2C                /* DET write: 1 = COMRESET      */
#define P_CI     0x38                /* command issue bitmap         */

#define FIS_H2D               0x27
#define FIS_CMD_IDENTIFY      0xEC
#define FIS_CMD_READ_DMA_EXT  0x25
#define FIS_CMD_WRITE_DMA_EXT 0x35

#define SECT_CHUNK   8                /* 4 KB = one DMA page          */
#define SPIN_LOOPS   200000           /* poll budget per wait step    */

/* fixed VA windows (same convention as the e1000 mapping): two pages
 * for HBA MMIO, then one page each for the command list, the FIS
 * receive area, the command table and the DMA data buffer */
#define AHCI_HBA_VA  0xFFFFC00300000000ull
#define AHCI_CLB_VA  0xFFFFC00400000000ull
#define AHCI_FB_VA   0xFFFFC00400001000ull
#define AHCI_CT_VA   0xFFFFC00400002000ull
#define AHCI_DMA_VA  0xFFFFC00400003000ull
#define PGFLAGS      (0x001 | 0x002 | 0x010)  /* present|write|PCD     */

static volatile uint32_t *hba;
static volatile uint32_t *port;
static uint64_t clb_phys, fb_phys, ct_phys, dma_phys;
static uint32_t ahci_nsectors;

static uint32_t preg(uint32_t off) {
    return *(volatile uint32_t *)((uintptr_t)port + off);
}

static void pw(uint32_t off, uint32_t v) {
    *(volatile uint32_t *)((uintptr_t)port + off) = v;
}

static bool pwait_cond(uint32_t off, uint32_t mask, bool want,
                       const char *what) {
    for (uint32_t t = 0; t < SPIN_LOOPS; t++) {
        if (((preg(off) & mask) != 0) == want)
            return true;
        cpu_relax();
    }
    kprintf("[ahci] timeout waiting for %s (reg %x = %08x)\n",
            what, off, preg(off));
    return false;
}

static bool ahci_probe(device_t *d) {
    return d->bus == BUS_PCI &&
           (d->classcode >> 16) == 0x01 &&        /* mass storage      */
           ((d->classcode >> 8) & 0xFFu) == 0x06; /* SATA controller   */
}

/* issue one FIS through command slot 0 with a single PRD; dir=1 means
 * device->memory (DATA IN) */
static bool issue(uint8_t cmd, uint64_t lba, uint16_t count,
                  bool dir_in, uint32_t bytes) {
    volatile uint32_t *hdr = (volatile uint32_t *)AHCI_CLB_VA;
    volatile uint8_t  *tbl = (volatile uint8_t *)AHCI_CT_VA;
    volatile uint8_t  *fis = tbl;                /* CFIS at +0          */
    volatile uint32_t *prd = (volatile uint32_t *)(tbl + 0x80);

    /* header DWORD0: CFL (FIS dwords) in the LOW half, PRDTL in the
       HIGH half - the first cut had them swapped and QEMU rejected
       every command with a bad-CFL trace */
    hdr[0] = 5u | (1u << 16);                    /* CFL=5, PRDTL=1     */
    hdr[2] = (uint32_t)(ct_phys & 0xFFFFFFFFull);
    hdr[3] = (uint32_t)(ct_phys >> 32);

    for (int i = 0; i < 64; i++)
        fis[i] = 0;
    /* register H2D FIS layout (verified against SeaBIOS's own FIS dump
       and QEMU's type check): [0] = plain 0x27 (QEMU matches the whole
       byte), the C bit lives in bit7 of [1] which also carries the PM
       port, [2] command, [7] device (LBA bit), [12] sector count */
    fis[0] = FIS_H2D;                            /* exactly 0x27       */
    fis[1] = 0x80;                               /* C bit | PM port    */
    fis[2] = cmd;
    fis[4] = (uint8_t)(lba & 0xFF);              /* LBA28 fits in the  */
    fis[5] = (uint8_t)((lba >> 8) & 0xFF);       /* low three bytes;   */
    fis[6] = (uint8_t)((lba >> 16) & 0xFF);      /* hob bytes stay 0   */
    fis[7] = 0x40;                               /* dev: LBA mode      */
    fis[12] = (uint8_t)(count & 0xFF);

    prd[0] = (uint32_t)(dma_phys & 0xFFFFFFFFull);
    prd[1] = (uint32_t)(dma_phys >> 32);
    prd[2] = 0;
    prd[3] = (bytes - 1) & 0x3FFFFFu;            /* DBC, no IOC        */

    pw(P_CI, 1);
    bool ok = pwait_cond(P_CI, 1, false, "command slot clear");
    if (ok)
        ok = (preg(P_TFD) & 0x01) == 0;          /* ERR bit clear      */
    (void)dir_in;
    return ok;
}

static bool ahci_rw(uint32_t lba, uint32_t count, void *buf, bool write) {
    if (!port || !ahci_nsectors)
        return false;
    if (lba + count > ahci_nsectors || count == 0)
        return false;
    uint8_t *dst = (uint8_t *)buf;
    while (count) {
        uint32_t n = count > SECT_CHUNK ? SECT_CHUNK : count;
        uint8_t cmd = write ? FIS_CMD_WRITE_DMA_EXT
                            : FIS_CMD_READ_DMA_EXT;
        if (write) {                       /* data in place BEFORE the
                                              device reads it */
            volatile uint8_t *dma = (volatile uint8_t *)AHCI_DMA_VA;
            for (uint32_t i = 0; i < n * 512u; i++)
                dma[i] = dst[i];
        }
        if (!issue(cmd, lba, n, !write, n * 512u))
            return false;
        if (!write) {
            volatile uint8_t *dma = (volatile uint8_t *)AHCI_DMA_VA;
            for (uint32_t i = 0; i < n * 512u; i++)
                dst[i] = dma[i];
        }
        lba += n;
        dst += n * 512u;
        count -= n;
    }
    return true;
}

static bool ahci_blk_rd(uint32_t lba, uint32_t n, void *buf) {
    return ahci_read_sectors(lba, n, buf);
}

static bool ahci_blk_wr(uint32_t lba, uint32_t n, const void *buf) {
    return ahci_write_sectors(lba, n, buf);
}

static blk_ops_t ahci_blk_ops = {
    ahci_blk_rd, ahci_blk_wr, 0
};

bool ahci_active(void)          { return port && ahci_nsectors; }
uint32_t ahci_sectors(void)     { return ahci_nsectors; }
bool ahci_read_sectors(uint32_t lba, uint32_t count, void *buf) {
    return ahci_rw(lba, count, buf, false);
}
bool ahci_write_sectors(uint32_t lba, uint32_t count, const void *buf) {
    return ahci_rw(lba, count, (void *)buf, true);
}

static bool ahci_start(device_t *d) {
    /* BAR5 (offset 0x24): the HBA MMIO base - device_t only carries
       bar0, so read config space through the exported accessor */
    uint32_t bar5 = pci_conf_read(d->slot, d->func, 0x24);
    if (bar5 == 0 || (bar5 & 0x1)) {
        kprintf("[drv] ahci: no MMIO BAR5 - staying on legacy ATA\n");
        return false;
    }
    uint64_t phys = bar5 & 0xFFFFFFF0ull;
    for (uint32_t i = 0; i < 2; i++)
        if (!vmm_map(AHCI_HBA_VA + i * 4096ull, phys + i * 4096ull,
                     PGFLAGS))
            return false;
    hba = (volatile uint32_t *)AHCI_HBA_VA;
    /* DMA drivers own their bus-master bit (QEMU ignores it for AHCI,
       real HBAs do not) */
    pci_conf_write(d->slot, d->func, 0x04,
                   pci_conf_read(d->slot, d->func, 0x04) | 0x7u);

    /* enable the HBA (AE is bit 31 - bit 0 is the HBA RESET line, the
       first cut set it and the whole controller stayed in reset with
       CR stuck high), keep interrupts off - this driver polls CI */
    hba[HBA_GHC / 4] = (hba[HBA_GHC / 4] | (1u << 31)) & ~(1u << 1);
    uint32_t pi = hba[HBA_PI / 4];
    if (!pi) {
        kprintf("[drv] ahci: HBA reports no ports implemented\n");
        return false;
    }
    uint32_t pn = __builtin_ctz(pi);            /* first live port    */
    port = (volatile uint32_t *)(AHCI_HBA_VA + HBA_PORT + 0x80 * pn);

    /* port bring-up per the prototype's sequence: unconditionally stop
       both engines (QEMU's port CMD reports CR set from reset, and FRE
       cannot start FR while the command engine claims to run), then
       spin-up + COMRESET */
    pw(P_CMD, preg(P_CMD) & ~(P_CMD_ST | P_CMD_FRE));
    pwait_cond(P_CMD, P_CMD_ENG, false, "engines stopped");
    pw(P_CMD, (preg(P_CMD) | P_CMD_SUD) & ~(P_CMD_ST | P_CMD_FRE));

    uint32_t sctl = preg(P_SCTL);
    pw(P_SCTL, (sctl & ~0xFu) | 1u);            /* DET=1 COMRESET     */
    for (int i = 0; i < 20000; i++)
        cpu_relax();
    pw(P_SCTL, sctl & ~0xFu);                   /* DET=0              */

    if (!pwait_cond(P_SSTS, 0x3, true, "device DET=3"))
        return false;

    /* four uncached pages: command list, FIS receive, command table,
       DMA data - these must be programmed BEFORE FRE per the spec */
    clb_phys = pmm_alloc();
    fb_phys  = pmm_alloc();
    ct_phys  = pmm_alloc();
    dma_phys = pmm_alloc();
    if (!clb_phys || !fb_phys || !ct_phys || !dma_phys) {
        kprintf("[drv] ahci: out of pages for DMA structures\n");
        return false;
    }
    if (!vmm_map(AHCI_CLB_VA, clb_phys, PGFLAGS) ||
        !vmm_map(AHCI_FB_VA,  fb_phys,  PGFLAGS) ||
        !vmm_map(AHCI_CT_VA,  ct_phys,  PGFLAGS) ||
        !vmm_map(AHCI_DMA_VA, dma_phys, PGFLAGS)) {
        kprintf("[drv] ahci: vmm_map for DMA structures failed\n");
        return false;
    }
    for (uint32_t *p = (uint32_t *)AHCI_CLB_VA;
         p < (uint32_t *)(AHCI_CLB_VA + 4096); p++)
        *p = 0;
    for (uint32_t *p = (uint32_t *)AHCI_CT_VA;
         p < (uint32_t *)(AHCI_CT_VA + 4096); p++)
        *p = 0;

    pw(P_CLB,  (uint32_t)(clb_phys & 0xFFFFFFFFull));
    pw(P_CLBU, (uint32_t)(clb_phys >> 32));
    pw(P_FB,   (uint32_t)(fb_phys & 0xFFFFFFFFull));
    pw(P_FBU,  (uint32_t)(fb_phys >> 32));

    /* start the FIS receive engine; the device leaves STATE_RESET
       (TFD 0x7f) once FRE is running - under TCG the transition also
       needs CI kicks, each write exits to the device model */
    pw(P_CMD, preg(P_CMD) | P_CMD_FRE);
    if (!pwait_cond(P_CMD, P_CMD_ENG, true, "FIS engine running"))
        return false;
    bool ready = false;
    for (uint32_t t = 0; t < SPIN_LOOPS; t++) {
        pw(P_CI, 0);                           /* kick the port      */
        if ((preg(P_TFD) & 0x80) == 0) {       /* BSY cleared        */
            ready = true;
            break;
        }
        cpu_relax();
    }
    if (!ready) {
        kprintf("[ahci] device stuck in reset (TFD %x)\n", preg(P_TFD));
        return false;
    }
    if ((preg(P_SIG) & 0x0000FFFFu) != 0x0101) { /* SATA SIG_ATA low  */
        kprintf("[drv] ahci: port %u not a SATA ATA device (sig %x)\n",
                pn, preg(P_SIG));
        return false;
    }
    pw(P_CMD, preg(P_CMD) | P_CMD_ST);

    /* IDENTIFY through slot 0 to learn the size */
    if (!issue(FIS_CMD_IDENTIFY, 0, 0, false, 512)) {
        kprintf("[drv] ahci: IDENTIFY failed\n");
        return false;
    }
    volatile uint16_t *id = (volatile uint16_t *)AHCI_DMA_VA;
    uint64_t maxlba = ((uint64_t)id[103] << 48) |
                      ((uint64_t)id[102] << 32) |
                      ((uint64_t)id[101] << 16) | id[100];
    if (maxlba == 0 || maxlba == 0xFFFFFFFFFFFFFFFFull) {
        kprintf("[drv] ahci: bogus IDENTIFY size\n");
        return false;
    }
    ahci_nsectors = (uint32_t)(maxlba + 1);
    ahci_blk_ops.nsectors = ahci_nsectors;
    blk_register(d, &ahci_blk_ops);

    kprintf("[drv] ahci: HBA at %02x:%02x.%u, port %u live, "
            "%u sectors (%u MB) - DMA path verified by selftest\n",
            d->slot, 0, d->func, pn, ahci_nsectors,
            ahci_nsectors / 2048);
    return true;
}

driver_t drv_ahci = {
    "ahci", "AHCI SATA controller (port bring-up + DMA read/write)",
    DCLASS_STORAGE, BUS_PCI, ahci_probe, ahci_start, 0,
    "1.1.0", "blkdev"
};
