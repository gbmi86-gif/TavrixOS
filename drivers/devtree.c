/* drivers/devtree.c - hardware tree dump for the shell `drivers` cmd.
 * Renders line by line through the caller's emitter so the output
 * goes wherever the caller wants: ui_term_print (VGA console) from the
 * shell, or the serial log during tests.
 */
#include "driver.h"
#include "kernel/kprintf.h"
#include "kernel/string.h"

static const char *cls_name(drv_class_t c) {
    switch (c) {
    case DCLASS_BRIDGE:  return "bridge";
    case DCLASS_STORAGE: return "storage";
    case DCLASS_BLOCK:   return "block";
    case DCLASS_NET:     return "net";
    case DCLASS_DISPLAY: return "display";
    case DCLASS_CHAR:    return "char";
    case DCLASS_USB:     return "usb";
    default:             return "other";
    }
}

static void line(void (*emit)(const char *), const char *fmt, ...) {
    char buf[160];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsprintf(buf, sizeof(buf), fmt, ap);
    __builtin_va_end(ap);
    emit(buf);
}

void devtree_dump(void (*emit)(const char *)) {
    line(emit, "hardware");
    line(emit, "  pci/");
    for (unsigned i = 0; i < devmgr_count(); i++) {
        device_t *d = devmgr_at(i);
        if (d->bus != BUS_PCI)
            continue;
        line(emit, "    %02x:%02x.%u %04x:%04x cl %06x  [%s]",
             d->slot, 0, d->func, d->vid, d->did, d->classcode,
             d->drv ? d->drv->name : "none");
    }
    line(emit, "  isa/");
    for (unsigned i = 0; i < devmgr_count(); i++) {
        device_t *d = devmgr_at(i);
        if (d->bus != BUS_LEGACY)
            continue;
        line(emit, "    %-5s %-8s %s", d->name,
             d->drv ? cls_name(d->drv->class) : "-",
             d->desc);
    }
    line(emit, "  block devices: %u", blk_count());
    for (unsigned i = 0; i < devmgr_count(); i++) {
        device_t *d = devmgr_at(i);
        if (d->drv && d->drv->class == DCLASS_BLOCK)
            line(emit, "    %s: active=%d driver=%s", d->name,
                 d->active, d->drv->name);
    }
    uint32_t rd, wr;
    blk_stats(&rd, &wr);
    line(emit, "  block io: %u sector read(s), %u written", rd, wr);
    line(emit, "  drivers registered: %u, attached: %u/%u",
         drvman_count(), drvman_attached(), devmgr_count());
}
