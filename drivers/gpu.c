/* drivers/gpu.c - basic native GPU driver (see gpu.h for the scope). */
#include "gpu.h"
#include "driver.h"
#include "io/io.h"
#include "kernel/kernel.h"
#include "kernel/kprintf.h"
#include "kernel/string.h"
#include "cpu/spinlock.h"

#define PCI_CONF_ADDR 0xCF8
#define PCI_CONF_DATA 0xCFC
#define PCI_CMD       0x04
#define CMD_IO        0x0001u
#define CMD_MEM       0x0002u

static gpu_info_t adapters[GPU_MAX];
static unsigned   nadapters;
static bool       probed;

/* bus-aware config cycle (pci.c only walks bus 0) */
static uint32_t cfg_r(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    outl(PCI_CONF_ADDR, 0x80000000u | ((uint32_t)bus << 16) |
                        ((uint32_t)dev << 11) | ((uint32_t)fn << 8) |
                        (off & 0xFCu));
    return inl(PCI_CONF_DATA);
}

static void cfg_w(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off,
                  uint32_t v) {
    outl(PCI_CONF_ADDR, 0x80000000u | ((uint32_t)bus << 16) |
                        ((uint32_t)dev << 11) | ((uint32_t)fn << 8) |
                        (off & 0xFCu));
    outl(PCI_CONF_DATA, v);
}

static const char *vendor_name(uint16_t vid) {
    switch (vid) {
    case 0x8086: return "Intel";
    case 0x1002: return "AMD/ATI";
    case 0x10DE: return "NVIDIA";
    case 0x1234: return "QEMU/Bochs";
    case 0x1AF4: return "virtio";
    case 0x1B36: return "Red Hat (QXL)";
    case 0x15AD: return "VMware";
    case 0x80EE: return "VirtualBox";
    case 0x1414: return "Microsoft (Hyper-V)";
    case 0x1013: return "Cirrus Logic";
    case 0x1A03: return "ASPEED";
    case 0x102B: return "Matrox";
    case 0x5333: return "S3";
    case 0x1106: return "VIA";
    default:     return "unknown";
    }
}

static const char *family_of(uint16_t vid, uint16_t did) {
    switch (vid) {
    case 0x1234: case 0x1AF4: case 0x1B36: case 0x15AD:
    case 0x80EE: case 0x1414: case 0x1013:
        return "virtual";
    case 0x1A03:
        return "bmc";
    default:
        (void)did;
        return "hardware";
    }
}

/* size one BAR block; decode is disabled by the caller. Returns the
 * number of BAR slots consumed (2 for a 64-bit BAR). */
static unsigned size_bar(uint8_t b, uint8_t d, uint8_t f, unsigned idx,
                         gpu_bar_t *out) {
    uint8_t off = (uint8_t)(0x10 + idx * 4);
    uint32_t orig = cfg_r(b, d, f, off);
    memset(out, 0, sizeof(*out));
    if (orig & 1u) {                               /* I/O space BAR */
        cfg_w(b, d, f, off, 0xFFFFFFFFu);
        uint32_t v = cfg_r(b, d, f, off);
        cfg_w(b, d, f, off, orig);
        uint32_t mask = v & 0xFFFFFFFCu;
        if (mask) {
            out->io = true;
            out->base = orig & 0xFFFFFFFCu;
            out->size = (uint32_t)(~mask + 1u) & 0xFFFFu;  /* 16-bit space */
        }
        return 1;
    }
    unsigned type = (orig >> 1) & 3u;
    out->prefetch = (orig & 8u) != 0;
    cfg_w(b, d, f, off, 0xFFFFFFFFu);
    uint32_t lo = cfg_r(b, d, f, off);
    cfg_w(b, d, f, off, orig);
    if (type == 2u && idx < GPU_BARS - 1) {        /* 64-bit memory BAR */
        uint8_t off2 = (uint8_t)(off + 4);
        uint32_t origh = cfg_r(b, d, f, off2);
        cfg_w(b, d, f, off2, 0xFFFFFFFFu);
        uint32_t hi = cfg_r(b, d, f, off2);
        cfg_w(b, d, f, off2, origh);
        uint64_t mask = ((uint64_t)hi << 32) | (lo & 0xFFFFFFF0u);
        if (lo & 0xFFFFFFF0u || hi) {
            out->is64 = true;
            out->base = ((uint64_t)origh << 32) | (orig & 0xFFFFFFF0u);
            out->size = ~mask + 1u;
        }
        return 2;
    }
    uint32_t mask = lo & 0xFFFFFFF0u;              /* 32-bit memory BAR */
    if (mask) {
        out->base = orig & 0xFFFFFFF0u;
        out->size = (uint32_t)(~mask + 1u);
    }
    return 1;
}

static void adapter_fill(gpu_info_t *g, uint8_t b, uint8_t d, uint8_t f,
                         uint32_t idreg) {
    memset(g, 0, sizeof(*g));
    g->bus = b; g->dev = d; g->fn = f;
    g->vid = (uint16_t)(idreg & 0xFFFFu);
    g->did = (uint16_t)(idreg >> 16);
    uint32_t cr = cfg_r(b, d, f, 0x08);
    g->rev = (uint8_t)(cr & 0xFFu);
    g->classcode = cr >> 8;
    uint32_t ss = cfg_r(b, d, f, 0x2C);
    g->subvid = (uint16_t)(ss & 0xFFFFu);
    g->subdid = (uint16_t)(ss >> 16);
    g->vendor = vendor_name(g->vid);
    g->family = family_of(g->vid, g->did);
    g->fb_bar = -1;

    /* BAR sizing needs decode OFF; keep that window tiny and
     * interrupt-free (the boot display may be scanning out of this
     * very device). Header type 0 only: 6 BARs. */
    uint8_t htype = (uint8_t)((cfg_r(b, d, f, 0x0C) >> 16) & 0x7Fu);
    if (htype != 0)
        return;
    uint64_t fl = irq_save();
    uint32_t cmd = cfg_r(b, d, f, PCI_CMD);
    cfg_w(b, d, f, PCI_CMD, (cmd & 0xFFFF0000u) | (cmd & ~(CMD_IO | CMD_MEM | 4u)
                                                  & 0xFFFFu));
    for (unsigned i = 0; i < GPU_BARS;)
        i += size_bar(b, d, f, i, &g->bar[i]);
    cfg_w(b, d, f, PCI_CMD, cmd);
    irq_restore(fl);
}

bool gpu_boot_fb(uint64_t *phys, uint32_t *w, uint32_t *h, uint32_t *pitch) {
    if (!g_bootinfo.fb_present || g_bootinfo.fb_width < 640 ||
        g_bootinfo.fb_height < 400 ||
        g_bootinfo.fb_pitch < g_bootinfo.fb_width * 4u || !g_bootinfo.fb_phys)
        return false;
    if (phys)  *phys = g_bootinfo.fb_phys;
    if (w)     *w = g_bootinfo.fb_width;
    if (h)     *h = g_bootinfo.fb_height;
    if (pitch) *pitch = g_bootinfo.fb_pitch;
    return true;
}

unsigned gpu_probe(void) {
    if (probed)
        return nadapters;
    probed = true;
    uint64_t fbp = 0;
    bool have_fb = gpu_boot_fb(&fbp, 0, 0, 0);

    for (unsigned bus = 0; bus < 256 && nadapters < GPU_MAX; bus++) {
        for (unsigned dev = 0; dev < 32 && nadapters < GPU_MAX; dev++) {
            uint32_t id0 = cfg_r((uint8_t)bus, (uint8_t)dev, 0, 0x00);
            if ((id0 & 0xFFFFu) == 0xFFFFu)
                continue;
            bool multi = (cfg_r((uint8_t)bus, (uint8_t)dev, 0, 0x0C) &
                          0x00800000u) != 0;
            for (unsigned fn = 0; fn < (multi ? 8u : 1u) &&
                                  nadapters < GPU_MAX; fn++) {
                uint32_t id = cfg_r((uint8_t)bus, (uint8_t)dev,
                                    (uint8_t)fn, 0x00);
                if ((id & 0xFFFFu) == 0xFFFFu)
                    continue;
                uint32_t cc = cfg_r((uint8_t)bus, (uint8_t)dev,
                                    (uint8_t)fn, 0x08) >> 24;
                if (cc != 0x03)                       /* display controller */
                    continue;
                gpu_info_t *g = &adapters[nadapters];
                adapter_fill(g, (uint8_t)bus, (uint8_t)dev, (uint8_t)fn, id);
                if (have_fb) {                        /* who owns the LFB? */
                    for (unsigned i = 0; i < GPU_BARS; i++)
                        if (!g->bar[i].io && g->bar[i].size &&
                            fbp >= g->bar[i].base &&
                            fbp < g->bar[i].base + g->bar[i].size) {
                            g->fb_bar = (int)i;
                            g->boot_vga = true;
                        }
                    if (g->boot_vga) {                /* make sure decode is on */
                        uint32_t cmd = cfg_r(g->bus, g->dev, g->fn, PCI_CMD);
                        if (!(cmd & CMD_MEM))
                            cfg_w(g->bus, g->dev, g->fn, PCI_CMD,
                                  cmd | CMD_MEM);
                    }
                }
                nadapters++;
            }
        }
    }
    for (unsigned i = 0; i < nadapters; i++) {
        const gpu_info_t *g = &adapters[i];
        kprintf("[gpu] %02x:%02x.%u %04x:%04x %s (%s) rev %02x subsys "
                "%04x:%04x%s\n", g->bus, g->dev, g->fn, g->vid, g->did,
                g->vendor, g->family, g->rev, g->subvid, g->subdid,
                g->boot_vga ? " [boot display]" : "");
        for (unsigned k = 0; k < GPU_BARS; k++) {
            const gpu_bar_t *r = &g->bar[k];
            if (!r->size)
                continue;
            kprintf("[gpu]   bar%u %s%s%s base %llx size %llu KiB%s\n", k,
                    r->io ? "io" : "mem", r->is64 ? "64" : "32",
                    r->prefetch ? " pf" : "",
                    (unsigned long long)r->base,
                    (unsigned long long)(r->size >> 10),
                    (int)k == g->fb_bar ? "  <- boot framebuffer" : "");
        }
    }
    if (!nadapters)
        kprintf("[gpu] no PCI display controller found\n");
    return nadapters;
}

unsigned gpu_count(void) {
    gpu_probe();
    return nadapters;
}

const gpu_info_t *gpu_get(unsigned i) {
    gpu_probe();
    return i < nadapters ? &adapters[i] : 0;
}

const gpu_info_t *gpu_boot_adapter(void) {
    gpu_probe();
    for (unsigned i = 0; i < nadapters; i++)
        if (adapters[i].boot_vga)
            return &adapters[i];
    return nadapters == 1 ? &adapters[0] : 0;
}

/* ---- driver framework glue ---- */
static bool gpu_drv_probe(device_t *d) {
    return d->bus == BUS_PCI && (d->classcode >> 16) == 0x03;
}

static bool gpu_drv_start(device_t *d) {
    gpu_probe();
    const gpu_info_t *g = gpu_boot_adapter();
    uint64_t p; uint32_t w, h, pitch;
    if (gpu_boot_fb(&p, &w, &h, &pitch))
        kprintf("[drv] gpu: %s %04x:%04x at %02x:%02x.%u - boot "
                "framebuffer %ux%u pitch %u @ %llx\n",
                g ? g->vendor : "display", d->vid, d->did, 0, d->slot,
                d->func, w, h, pitch, (unsigned long long)p);
    else
        kprintf("[drv] gpu: %04x:%04x - no bootloader framebuffer, "
                "native mode setting only\n", d->vid, d->did);
    return true;
}

driver_t drv_gpu = {
    "gpu", "PCI display controller: probe, BAR sizing, boot framebuffer",
    DCLASS_DISPLAY, BUS_PCI, gpu_drv_probe, gpu_drv_start, 0,
    "0.1.0", 0
};
