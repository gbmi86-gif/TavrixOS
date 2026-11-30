/* drivers/drvman.c - driver manager + loader.
 *
 * The manager owns the driver registry. The loader is the boot-time
 * loop: after the device manager has enumerated the buses (legacy +
 * PCI), every device is matched against every registered driver -
 * probe() claims it, start() brings it online. First match wins.
 */
#include "driver.h"
#include "kernel/kprintf.h"

static driver_t *registry[16];
static unsigned  nreg;

unsigned drvman_register(driver_t *d) {
    if (nreg < sizeof(registry) / sizeof(registry[0]))
        registry[nreg++] = d;
    return nreg;
}

unsigned drvman_count(void) { return nreg; }

unsigned drvman_attached(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < devmgr_count(); i++)
        if (devmgr_at(i)->drv)
            n++;
    return n;
}

void drvman_init(void) {
    /* legacy devices first (ata0 appears only when the disk answered),
     * then the builtins, then the buses and the probe loop */
    devmgr_add("com1", "serial 0x3f8 irq4 (io-owned)",
               BUS_LEGACY, 0, 0, 0, 0, 0, 0x3F8, 4);
    devmgr_add("vga0", "80x25 text at 0xb8000 (io-owned)",
               BUS_LEGACY, 0, 0, 0, 0, 0, 0xB8000, 0);
    devmgr_add("ps2", "keyboard IRQ1 + mouse IRQ12 (io-owned)",
               BUS_LEGACY, 0, 0, 0, 0, 0, 0, 1);
    devmgr_legacy_init();

    drvman_register(&drv_ata);
    drvman_register(&drv_serial);
    drvman_register(&drv_monitor);
    drvman_register(&drv_e1000);
    drvman_register(&drv_ahci);
    drvman_register(&drv_usb);

    /* enumerate the buses, then run the loader */
    pci_scan();
    for (unsigned i = 0; i < devmgr_count(); i++) {
        device_t *d = devmgr_at(i);
        for (unsigned j = 0; j < nreg; j++) {
            driver_t *drv = registry[j];
            if (drv->bus != d->bus || !drv->probe(d))
                continue;
            devmgr_attach(d, drv);
            if (!drv->start || drv->start(d))
                d->active = true;
            break;
        }
    }
    kprintf("[drv] %u driver(s) registered, %u/%u device(s) attached\n",
            drvman_count(), drvman_attached(), devmgr_count());
}
