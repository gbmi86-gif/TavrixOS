/* drivers/sata_ahci.c - AHCI (SATA) controller driver skeleton.
 *
 * Claims PCI class 0106h controllers when one is present and reports
 * the HBA without driving it yet: this machine's disk is served by
 * the legacy ATA PIO path. The queue/command-table bring-up is the
 * next storage milestone - until then the claim is deliberately
 * honest about being a skeleton.
 */
#include "driver.h"
#include "kernel/kprintf.h"

static bool ahci_probe(device_t *d) {
    return d->bus == BUS_PCI &&
           (d->classcode >> 16) == 0x01 &&       /* mass storage      */
           ((d->classcode >> 8) & 0xFFu) == 0x06;/* SATA controller   */
}

static bool ahci_start(device_t *d) {
    kprintf("[drv] ahci: HBA detected at %02x:%02x.%u (skeleton - "
            "disk stays on legacy ATA)\n", d->slot, 0, d->func);
    return true;
}

driver_t drv_ahci = {
    "ahci", "AHCI SATA controller skeleton (probe/report)",
    DCLASS_STORAGE, BUS_PCI, ahci_probe, ahci_start, 0
};
