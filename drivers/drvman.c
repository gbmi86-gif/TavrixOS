/* drivers/drvman.c - driver manager + loader.
 *
 * The manager owns the driver registry. The loader is the boot-time
 * loop: after the device manager has enumerated the buses (legacy +
 * PCI), every device is matched against every registered driver -
 * probe() claims it, start() brings it online. First match wins.
 */
#include "driver.h"
#include "kernel/kprintf.h"
#include "kernel/string.h"

static driver_t *registry[16];
static unsigned  nreg;

unsigned drvman_register(driver_t *d) {
    if (nreg < sizeof(registry) / sizeof(registry[0]))
        registry[nreg++] = d;
    return nreg;
}

unsigned drvman_count(void) { return nreg; }

driver_t *drvman_driver_at(unsigned idx) {
    return idx < nreg ? registry[idx] : (void *)0;
}

unsigned drvman_attached(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < devmgr_count(); i++)
        if (devmgr_at(i)->drv)
            n++;
    return n;
}

/* 0.19.0: one line per module for the shell and the boot log */
void drvman_modules_report(void (*emit)(const char *line)) {
    char line[96];
    ksprintf(line, sizeof(line), "modules: %u registered", nreg);
    emit(line);
    for (unsigned i = 0; i < nreg; i++) {
        const driver_t *m = registry[i];
        unsigned attached = 0;
        for (unsigned j = 0; j < devmgr_count(); j++)
            if (devmgr_at(j)->drv == m)
                attached++;
        ksprintf(line, sizeof(line), "  %-8s %-6s %-9s bus=%-5s dev=%u",
                 m->name,
                 m->mod_ver ? m->mod_ver : "-",
                 m->mod_deps ? m->mod_deps : "-",
                 m->bus == BUS_PCI ? "pci" : "legacy",
                 attached);
        emit(line);
    }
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
    drvman_register(&drv_gpu);         /* 0.34.0: GPU class + boot LFB */
    drvman_register(&drv_uvc);         /* 0.29.0: webcam class visible */
    /* 0.19.0 module manifests: validate dependencies once, at load.
     * A dep names a module that must be registered by now (layer deps
     * like "blkdev" are satisfied by the subsystem being linked in -
     * those are checked as registered-builtin names, not attachments). */
    for (unsigned i = 0; i < nreg; i++) {
        const char *dep = registry[i]->mod_deps;
        if (!dep)
            continue;
        char need[32];
        unsigned k = 0;
        for (const char *p = dep; ; p++) {
            if (*p == ',' || *p == 0) {
                need[k] = 0;
                bool found = false;
                for (unsigned j = 0; j < nreg; j++)
                    if (registry[j]->name &&
                        !strcmp(registry[j]->name, need))
                        found = true;
                if (!found && strcmp(need, "blkdev") != 0)
                    kprintf("[drv] module %s: missing dependency '%s'\n",
                            registry[i]->name, need);
                k = 0;
                if (*p == 0)
                    break;
            } else if (k + 1 < sizeof(need) && *p != ' ') {
                need[k++] = *p;
            }
            if (*p == 0)
                break;
        }
    }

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
