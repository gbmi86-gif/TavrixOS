/* drivers/devmgr.c - device manager: the instance table.
 *
 * Devices are created by the bus enumerators (pci.c for the PCI bus,
 * legacy_init below for port-I/O hardware that needs no bus scan).
 * The manager also answers class lookups used by the block layer and
 * the self tests. The legacy ATA disk only appears when fs/ata.c has
 * already identified it.
 */
#include "driver.h"
#include "fs/ata.h"
#include "kernel/string.h"

static device_t devs[24];
static unsigned ndev;

device_t *devmgr_add(const char *name, const char *desc, drv_bus_t bus,
                     uint8_t slot, uint8_t func, uint32_t vid,
                     uint32_t did, uint32_t classcode, uint32_t bar0,
                     uint8_t irq) {
    if (ndev >= sizeof(devs) / sizeof(devs[0]))
        return (void *)0;
    device_t *d = &devs[ndev++];
    memset(d, 0, sizeof(*d));
    strncpy(d->name, name, sizeof(d->name) - 1);
    d->desc      = desc;
    d->bus       = bus;
    d->slot      = slot;
    d->func      = func;
    d->vid       = vid;
    d->did       = did;
    d->classcode = classcode;
    d->bar0      = bar0;
    d->irq       = irq;
    return d;
}

void devmgr_legacy_init(void) {
    if (ata_active())
        devmgr_add("ata0", "primary master LBA28 disk",
                   BUS_LEGACY, 0, 0, 0, 0, 0, 0x1F0, 14);
}

unsigned devmgr_count(void) { return ndev; }

device_t *devmgr_at(unsigned idx) {
    return idx < ndev ? &devs[idx] : (void *)0;
}

device_t *devmgr_find(const char *name) {
    for (unsigned i = 0; i < ndev; i++)
        if (strcmp(devs[i].name, name) == 0)
            return &devs[i];
    return (void *)0;
}

device_t *devmgr_first(drv_class_t c) {
    for (unsigned i = 0; i < ndev; i++)
        if (devs[i].active && devs[i].drv &&
            devs[i].drv->class == c)
            return &devs[i];
    return (void *)0;
}

void devmgr_attach(device_t *d, driver_t *drv) { d->drv = drv; }
