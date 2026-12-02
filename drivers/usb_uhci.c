/* drivers/usb_uhci.c - USB controller driver skeleton.
 *
 * Claims PCI class 0c03h (USB) host controllers when present and
 * reports them. No HC scheduling yet - the default QEMU machine has
 * no USB controller, so the driver is normally silent. The root-hub
 * and transfer-descriptor bring-up comes with the first real USB
 * device.
 */
#include "driver.h"
#include "kernel/kprintf.h"

static bool usb_probe(device_t *d) {
    return d->bus == BUS_PCI &&
           (d->classcode >> 16) == 0x0C &&       /* serial bus        */
           ((d->classcode >> 8) & 0xFFu) == 0x03;/* USB controller    */
}

static bool usb_start(device_t *d) {
    kprintf("[drv] usb: host controller at %02x:%02x.%u (skeleton)\n",
            d->slot, 0, d->func);
    return true;
}

driver_t drv_usb = {
    "usb", "USB host controller skeleton (probe/report)",
    DCLASS_USB, BUS_PCI, usb_probe, usb_start, 0,
    "0.9.0", 0
};
