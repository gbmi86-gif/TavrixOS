/* drivers/pci.c - PCI config-space enumerator (bus 0).
 *
 * Standard CF8/CFC config cycles; function 0 of every slot (all the
 * devices this machine exposes are single-function). Devices land in
 * the device manager with their BAR0 (io/mmio base stripped of the
 * type bits) and IRQ line so drivers can claim them later.
 */
#include "driver.h"
#include "io/io.h"
#include "kernel/kprintf.h"

#define PCI_CONF_ADDR 0xCF8
#define PCI_CONF_DATA 0xCFC

static uint32_t pci_conf(uint8_t slot, uint8_t func, uint8_t off) {
    outl(PCI_CONF_ADDR,
         0x80000000u | ((uint32_t)slot << 11) | ((uint32_t)func << 8) |
             (off & 0xFCu));
    return inl(PCI_CONF_DATA);
}

static const char hex[] = "0123456789abcdef";

static void pci_add(uint8_t slot, uint8_t func) {
    uint32_t id = pci_conf(slot, func, 0x00);
    if ((id & 0xFFFFu) == 0xFFFFu)
        return;                          /* no device at this function  */
    uint32_t cc  = pci_conf(slot, func, 0x08) >> 8;
    uint32_t b0  = pci_conf(slot, func, 0x10) & 0xFFFFFFF0u;
    uint8_t  irq = (uint8_t)(pci_conf(slot, func, 0x3C) & 0xFFu);
    char name[16];
    name[0] = 'p';
    name[1] = 'c';
    name[2] = 'i';
    name[3] = ':';
    name[4] = hex[(slot >> 4) & 0xF];
    name[5] = hex[slot & 0xF];
    name[6] = '.';
    name[7] = hex[func & 0xF];
    name[8] = 0;
    device_t *d = devmgr_add(name, "pci device", BUS_PCI, slot, func,
                             id & 0xFFFFu, id >> 16, cc, b0, irq);
    if (d)
        kprintf("[pci] %s: %04x:%04x class %06x bar0 %x irq %u\n",
                name, d->vid, d->did, d->classcode, d->bar0, d->irq);
}

void pci_scan(void) {
    for (uint8_t slot = 0; slot < 32; slot++) {
        if ((pci_conf(slot, 0, 0x00) & 0xFFFFu) == 0xFFFFu)
            continue;                    /* empty slot                  */
        pci_add(slot, 0);
        /* multi-function devices: PIIX3 keeps the IDE controller in
         * function 1 of the ISA-bridge slot */
        if (pci_conf(slot, 0, 0x0C) & 0x80000000u)
            for (uint8_t f = 1; f < 8; f++)
                pci_add(slot, f);
    }
}

/* exported: BAR5-style multi-BAR devices read their own config space */
uint32_t pci_conf_read(uint8_t slot, uint8_t func, uint8_t off) {
    return pci_conf(slot, func, off);
}

/* exported: DMA drivers enable bus-master + memory decoding on their
 * own device (the e1000 refuses to DMA without the master bit) */
void pci_conf_write(uint8_t slot, uint8_t func, uint8_t off, uint32_t val) {
    outl(PCI_CONF_ADDR,
         0x80000000u | ((uint32_t)slot << 11) | ((uint32_t)func << 8) |
             (off & 0xFCu));
    outl(PCI_CONF_DATA, val);
}
