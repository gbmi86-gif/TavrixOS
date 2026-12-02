/* drivers/serial_drv.c - COM1 character driver.
 *
 * The port itself is owned and driven by the io module (kprintf and
 * the console mirror through it); this driver exists so the device
 * tree shows who serves COM1 and so a future tty layer can route
 * through the driver framework instead of calling io directly.
 */
#include "driver.h"
#include "kernel/string.h"

static bool serial_probe(device_t *d) {
    return d->bus == BUS_LEGACY && strcmp(d->name, "com1") == 0;
}

static bool serial_start(device_t *d) {
    d->priv = (void *)(uintptr_t)d->bar0;   /* 0x3f8 */
    return true;
}

driver_t drv_serial = {
    "serial", "COM1 115200 console (io-owned port)",
    DCLASS_CHAR, BUS_LEGACY, serial_probe, serial_start, 0,
    "1.0.0", 0
};
