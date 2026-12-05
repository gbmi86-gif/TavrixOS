/* drivers/uvc_cam.c - webcam driver: USB video class stub.
 *
 * 0.29.0: the Device Manager must show the webcam class even when no
 * camera sits on the bus (the default QEMU machine ships none), so
 * the entry states exactly that instead of staying invisible - the
 * driver is registered and probing, it just has no hardware to claim.
 * Claims PCI class 0Eh (imaging / video capture controllers, e.g. a
 * PCIe capture card). Real UVC cameras hang off the USB bus, so their
 * stream bring-up lands with the USB transfer engine.
 */
#include "driver.h"
#include "kernel/kprintf.h"

static bool uvc_probe(device_t *d) {
    return d->bus == BUS_PCI &&
           (d->classcode >> 16) == 0x0E;   /* imaging / video capture */
}

static bool uvc_start(device_t *d) {
    kprintf("[drv] uvc: capture controller at %02u:%02u - streams "
            "need the USB engine\n", d->slot, d->func);
    return true;
}

driver_t drv_uvc = {
    "uvc", "webcam / USB video class stub (probe, claims none yet)",
    DCLASS_USB, BUS_PCI, uvc_probe, uvc_start, 0,
    "0.29.0", 0
};
