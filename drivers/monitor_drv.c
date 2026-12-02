/* drivers/monitor_drv.c - VGA text display driver.
 *
 * The screen is rendered by the ui module (splash + terminal); this
 * driver registers the display in the framework so the device tree
 * lists it and a future fbcon/kms-style stack can take it over.
 */
#include "driver.h"
#include "kernel/string.h"

static bool monitor_probe(device_t *d) {
    return d->bus == BUS_LEGACY && strcmp(d->name, "vga0") == 0;
}

static bool monitor_start(device_t *d) {
    d->priv = (void *)(uintptr_t)d->bar0;   /* 0xb8000 */
    return true;
}

driver_t drv_monitor = {
    "monitor", "VGA 80x25 text display (ui-owned)",
    DCLASS_DISPLAY, BUS_LEGACY, monitor_probe, monitor_start, 0,
    "1.0.0", 0
};
