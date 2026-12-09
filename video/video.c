/* video/video.c - bochs dispi LFB mode + 32bpp pixel canvas for Gem.
 *
 * The QEMU stdvga (PCI 1234:1111) exposes the Bochs SVGA II register
 * window at ports 0x1CE (index) / 0x1CF (data) and the linear frame
 * buffer on PCI bar0. Setting a mode from the kernel avoids every BIOS
 * VBE quirk stage2 had to fight: we choose the resolution, map the LFB
 * into the PML4[401] window and own the pitch (virt_width * 4).
 *
 * Text rendering reuses ui/font.c: gfx_font[224][16], chars 32..255,
 * bit7 = leftmost pixel, 16 bytes per glyph (8x16).
 */
#include "video.h"
#include "boot_logo.h"
#include "../io/io.h"
#include "../drivers/driver.h"
#include "../drivers/gpu.h"
#include "../memory/page.h"
#include "../kernel/kernel.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"
#include "../ui/font.h"

#include <stddef.h>

/* ---- bochs dispi registers ---- */
#define DISPI_INDEX      0x01CE
#define DISPI_DATA       0x01CF
#define DISPI_ID         0x00
#define DISPI_XRES       0x01
#define DISPI_YRES       0x02
#define DISPI_BPP        0x03
#define DISPI_ENABLE     0x04
#define DISPI_BANK       0x05
#define DISPI_VIRT_W     0x06
#define DISPI_VIRT_H     0x07
#define DISPI_X_OFF      0x08
#define DISPI_Y_OFF      0x09
#define DISPI_DISABLED   0x00
#define DISPI_ENABLED    0x01
#define DISPI_LFB        0x40
#define DISPI_NOCLEARMEM 0x80

/* PML4[401]: next free slot (heap=384, copy=400) */
#define LFB_VA_BASE  0xffffcc0000000000ull
#define LFB_MAP_BYTES (4u * 1024 * 1024)   /* covers up to 1024x768x32  */

/* x86 PTE cache bits: the LFB is device memory, map it uncached (UC) -
 * correct on every CPU without per-core PAT programming */
#define PAGE_PWT 0x008u
#define PAGE_PCD 0x010u

static bool     dispi_ok;                  /* ID register answered      */
static bool     lfb_ok;                    /* bootloader VBE LFB usable */
static bool     lfb_mapped;                /* its pages are mapped      */
static uint64_t lfb_base;                  /* generic LFB (phys)        */
static uint32_t lfb_w, lfb_h, lfb_pitch;   /* generic LFB geometry      */
static bool     gem_on;                    /* graphics mode is live     */
static uint32_t lfb_phys;
static uint32_t fb_w, fb_h, fb_pitch;
static uint32_t *fb;

static inline void dispi_write(uint16_t idx, uint16_t val) {
    outw(DISPI_INDEX, idx);
    outw(DISPI_DATA, val);
}

static inline uint16_t dispi_read(uint16_t idx) {
    outw(DISPI_INDEX, idx);
    return inw(DISPI_DATA);
}

void video_probe(void) {
    if (dispi_ok || lfb_ok)
        return;
    /* the VGA card from the PCI scan: class 03xxxx */
    device_t *vga = 0;
    for (unsigned i = 0; i < devmgr_count(); i++) {
        device_t *d = devmgr_at(i);
        if (d && (d->classcode >> 16) == 0x03) {
            vga = d;
            break;
        }
    }
    /* dispi is only trusted on the real Bochs/QEMU stdvga (1234:1111,
     * BAR0 = LFB). Other adapters may merely echo the legacy ports with
     * a different BAR layout (VMware SVGA: BAR0 is an I/O port range) -
     * treating BAR0 as framebuffer there writes to the wrong address. */
    if (vga && vga->bar0 && vga->vid == 0x1234 && vga->did == 0x1111) {
        uint16_t id = dispi_read(DISPI_ID);
        if (id >= 0xB0C0) {                /* Bochs SVGA II signature   */
            lfb_phys = vga->bar0;
            dispi_ok = true;
            kprintf("[video] bochs dispi id=%04x lfb=%08x - Gem capable\n",
                    id, lfb_phys);
            return;
        }
        kprintf("[video] dispi absent (id=%04x)\n", id);
    }
    /* any other GPU (real hardware): draw through the linear framebuffer
     * the BIOS/bootloader already programmed (VBE) - vendor neutral. The
     * resolution is whatever stage2 selected; Gem lays out from
     * video_width()/video_height(). */
    gpu_probe();
    if (gpu_boot_fb(&lfb_base, &lfb_w, &lfb_h, &lfb_pitch)) {
        const gpu_info_t *g = gpu_boot_adapter();
        lfb_ok = true;
        lfb_phys = (uint32_t)lfb_base;
        kprintf("[video] generic LFB %ux%u pitch %u at %llx (%s) - Gem "
                "capable\n", lfb_w, lfb_h, lfb_pitch,
                (unsigned long long)lfb_base,
                g ? g->vendor : "unknown adapter");
        return;
    }
    kprintf("[video] no dispi and no bootloader framebuffer - Gem "
            "unavailable\n");
}

/* map the generic LFB once (uncached) and publish the geometry */
static bool lfb_enter(void) {
    if (!lfb_mapped) {
        uint64_t phys = lfb_base & ~0xFFFull;
        uint32_t off = (uint32_t)(lfb_base & 0xFFFu);
        uint32_t bytes = (lfb_pitch * lfb_h + off + 4095u) & ~4095u;
        for (uint32_t o = 0; o < bytes; o += 4096)
            if (!page_map(LFB_VA_BASE + o, phys + o,
                          PAGE_PRESENT | PAGE_WRITE | PAGE_PWT | PAGE_PCD)) {
                kprintf("[video] generic LFB: page_map failed at +%u\n", o);
                return false;
            }
        lfb_mapped = true;
    }
    fb_w = lfb_w;
    fb_h = lfb_h;
    fb_pitch = lfb_pitch;
    fb = (uint32_t *)(uintptr_t)(LFB_VA_BASE + (lfb_base & 0xFFFull));
    gem_on = true;
    console_vga_suppress(true);            /* canvas owns the screen    */
    return true;
}

bool video_gem_mode(uint32_t w, uint32_t h) {
    if (!dispi_ok && !lfb_ok)
        video_probe();
    if (lfb_ok) {                          /* fixed native mode: the   */
        (void)w; (void)h;                  /* requested size is ignored */
        bool first = !gem_on;
        if (!lfb_enter())
            return false;
        if (first)
            kprintf("[video] gem mode %ux%ux32 (native LFB, pitch %u) "
                    "mapped at %llx\n", fb_w, fb_h, fb_pitch,
                    (unsigned long long)LFB_VA_BASE);
        return true;
    }
    if (!dispi_ok)
        return false;
    dispi_write(DISPI_ENABLE, DISPI_DISABLED);
    dispi_write(DISPI_XRES, (uint16_t)w);
    dispi_write(DISPI_YRES, (uint16_t)h);
    dispi_write(DISPI_BPP, 32);
    dispi_write(DISPI_VIRT_W, (uint16_t)w);
    dispi_write(DISPI_VIRT_H, (uint16_t)h);
    dispi_write(DISPI_X_OFF, 0);
    dispi_write(DISPI_Y_OFF, 0);
    dispi_write(DISPI_ENABLE,
                (uint16_t)(DISPI_ENABLED | DISPI_LFB | DISPI_NOCLEARMEM));

    /* verify the card took the geometry */
    if (dispi_read(DISPI_XRES) != w || dispi_read(DISPI_YRES) != h ||
        dispi_read(DISPI_BPP) != 32) {
        kprintf("[video] mode %ux%u rejected by dispi\n", w, h);
        return false;
    }
    if (!gem_on) {
        for (uint32_t off = 0; off < LFB_MAP_BYTES; off += 4096)
            if (!page_map(LFB_VA_BASE + off, lfb_phys + off,
                          PAGE_PRESENT | PAGE_WRITE))
                break;
    }
    fb_w = w;
    fb_h = h;
    fb_pitch = w * 4;                      /* virt_width == xres        */
    fb = (uint32_t *)(uintptr_t)LFB_VA_BASE;
    gem_on = true;
    console_vga_suppress(true);            /* canvas owns the screen    */
    kprintf("[video] gem mode %ux%ux32 lfb=%08x mapped at %llx\n",
            w, h, lfb_phys, (unsigned long long)LFB_VA_BASE);
    return true;
}

/* BUG-046: the boot self-test window must never sit black. QEMU keeps the
 * visible plane in the last dispi mode while the text buffer renders nowhere,
 * so the status line goes straight into the LFB (re-asserting the mode after
 * the selftest's disable). No-dispi machines fall back to vga_boot_status. */
void video_status_draw(const char *s) {
    if (!gem_on && !video_gem_mode(640, 480))
        return;
    gfx_rect(0, 0, fb_w, 24, 0x101418);
    gfx_text_on(8, 6, s, 0x8fd3b9, 0x101418);
}

/* ---- BUG-047: unified boot splash - the user's logo above a real
 * progress bar, driven by real boot milestones:
 *   0-10%  self tests          10-40%  OS/userland load
 *   40-80% desktop creation    80-100% welcome + entering the desktop
 * Progress is monotonic: later out-of-order calls (a runtime uload_spawn
 * of a demo program) never drag the bar backwards. ---- */
static int  splash_pct = -1;
static char splash_last[32];

static void splash_logo_blit(void) {
    uint32_t x = (fb_w - BOOT_LOGO_W) / 2;
    uint32_t y = fb_h * 14 / 100;
    for (uint32_t r = 0; r < BOOT_LOGO_H; r++) {
        uint32_t *row = (uint32_t *)((uint8_t *)fb + (y + r) * fb_pitch);
        for (uint32_t c = 0; c < BOOT_LOGO_W; c++) {
            uint8_t v = boot_logo_at(r * BOOT_LOGO_W + c);
            if (v)
                row[x + c] = boot_logo_pal[v];
        }
    }
}

void video_boot_splash(int pct, const char *label) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (pct < splash_pct)                   /* monotonic boot progress  */
        return;
    if (pct == splash_pct && label &&
        strncmp(label, splash_last, sizeof(splash_last)) == 0)
        return;                             /* same frame, no repaint   */
    if (!gem_on && !video_gem_mode(640, 480))
        return;
    splash_pct = pct;
    strncpy(splash_last, label ? label : "", sizeof(splash_last) - 1);
    splash_last[sizeof(splash_last) - 1] = 0;

    gfx_clear(0x0A0F16);                    /* deep space blue-black    */
    splash_logo_blit();
    uint32_t bw = fb_w * 62 / 100;
    uint32_t bh = fb_h > 600 ? 24 : 20;
    uint32_t bx = (fb_w - bw) / 2;
    uint32_t by = fb_h * 58 / 100;
    gfx_rect(bx, by, bw, bh, gfx_rgb(0x16, 0x22, 0x36));   /* track     */
    uint32_t fw = bw * (uint32_t)pct / 100;
    if (fw)
        gfx_rect(bx, by, fw, bh, gfx_rgb(0x29, 0xAB, 0xE2));
    if (fw > 2 && fw < bw - 2)              /* lighter fill head        */
        gfx_rect(bx + fw - 2, by, 2, bh, gfx_rgb(0x7F, 0xD4, 0xF0));
    gfx_rect(bx, by, bw, 1, gfx_rgb(0x3A, 0x50, 0x6E));    /* border    */
    gfx_rect(bx, by + bh - 1, bw, 1, gfx_rgb(0x3A, 0x50, 0x6E));
    gfx_rect(bx, by, 1, bh, gfx_rgb(0x3A, 0x50, 0x6E));
    gfx_rect(bx + bw - 1, by, 1, bh, gfx_rgb(0x3A, 0x50, 0x6E));
    char line[64];
    ksprintf(line, sizeof(line), "%d%%", pct);
    gfx_text_on(bx + bw - gfx_text_w(line), by - 24, line,
                gfx_rgb(0x7F, 0xD4, 0xF0), gfx_rgb(0x0A, 0x0F, 0x16));
    ksprintf(line, sizeof(line), "%s", label ? label : "");
    gfx_text_on((fb_w - gfx_text_w(line)) / 2, by + bh + 14, line,
                gfx_rgb(0xA7, 0xB4, 0xC8), gfx_rgb(0x0A, 0x0F, 0x16));
    const char *ver = "TavrixOS " TAVRIX_VERSION " - modular kernel";
    gfx_text_on((fb_w - gfx_text_w(ver)) / 2, fb_h - 30, ver,
                gfx_rgb(0x4A, 0x5A, 0x72), gfx_rgb(0x0A, 0x0F, 0x16));
}

/* BUG-046b: the visible plane is usually in the last dispi mode, so a
 * text-only panic fill is invisible; mirror the stop screen onto the LFB. */
void video_panic_screen(const char *msg) {
    if (!gem_on)
        return;
    gfx_clear(0x7f1010);                       /* dark red                */
    char line[96];
    ksprintf(line, sizeof(line), "KERNEL PANIC: %s", msg);
    gfx_text_on(24, 200, line, 0xffffff, 0x7f1010);
    gfx_text_on(24, 232, "system halted - see serial COM1",
                0xe8c0c0, 0x7f1010);
}

void video_text_mode(void) {
    if (!gem_on)
        return;
    if (dispi_ok) {
        dispi_write(DISPI_ENABLE, DISPI_DISABLED);
        kprintf("[video] dispi disabled - legacy text aperture restored\n");
    } else {
        /* VBE graphics mode cannot be left without a BIOS call; the
         * canvas just stops drawing */
        kprintf("[video] generic LFB released (VBE mode stays on screen)\n");
    }
    gem_on = false;
    fb = 0;
    console_vga_suppress(false);           /* text console is visible   */
}

bool     video_active(void)       { return gem_on; }
uint32_t video_width(void)        { return fb_w; }
uint32_t video_height(void)       { return fb_h; }
uint32_t video_pitch(void)        { return fb_pitch; }
uint32_t *video_fb(void)          { return fb; }
uint32_t video_lfb_phys(void)     { return lfb_phys; }

/* ---- self test: probe, mode, pixel roundtrip, disable ---- */
bool video_selftest(void) {
    if (!dispi_ok && !lfb_ok)
        video_probe();
    if (!dispi_ok && !lfb_ok)
        return false;
    if (!video_gem_mode(640, 480))
        return false;
    volatile uint32_t *p = fb;
    uint32_t w = fb_w, pw = fb_pitch / 4;
    uint32_t a = gfx_rgb(0x10, 0x20, 0x30), b = gfx_rgb(0xF0, 0xE0, 0xD0);
    uint32_t o1 = p[64], o2 = p[(fb_h / 2) * pw + w / 2];   /* keep screen */
    p[64] = a;
    p[(fb_h / 2) * pw + w / 2] = b;
    bool ok = p[64] == a && p[(fb_h / 2) * pw + w / 2] == b;
    p[64] = o1;
    p[(fb_h / 2) * pw + w / 2] = o2;
    video_text_mode();                     /* back to the quiet text    */
    kprintf("[video] selftest pixel roundtrip %s (%s)\n",
            ok ? "ok" : "FAILED", dispi_ok ? "dispi" : "generic LFB");
    return ok;
}

/* ---- canvas ---- */
uint32_t gfx_rgb(uint8_t r, uint8_t g, uint8_t b) {
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

static inline uint32_t *pixel(uint32_t x, uint32_t y) {
    return (uint32_t *)((uint8_t *)fb + y * fb_pitch + x * 4);
}

void gfx_clear(uint32_t color) {
    if (!gem_on)
        return;
    for (uint32_t y = 0; y < fb_h; y++) {
        uint32_t *row = pixel(0, y);
        for (uint32_t x = 0; x < fb_w; x++)
            row[x] = color;
    }
}

void gfx_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    if (!gem_on)
        return;
    if (x >= fb_w || y >= fb_h)
        return;
    if (x + w > fb_w) w = fb_w - x;
    if (y + h > fb_h) h = fb_h - y;
    for (uint32_t yy = 0; yy < h; yy++) {
        uint32_t *row = pixel(x, y + yy);
        for (uint32_t xx = 0; xx < w; xx++)
            row[xx] = color;
    }
}

void gfx_frame(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
               uint32_t color, uint32_t border) {
    gfx_rect(x, y, w, h, color);
    gfx_rect(x, y, w, 1, border);
    gfx_rect(x, y + h - 1, w, 1, border);
    gfx_rect(x, y, 1, h, border);
    gfx_rect(x + w - 1, y, 1, h, border);
}

void gfx_char(uint32_t x, uint32_t y, char ch, uint32_t fg) {
    uint8_t u = (uint8_t)ch;               /* 128..255 wrap legally      */
    if (!gem_on || u < 32)
        return;
    const uint8_t *glyph = gfx_font[u - 32];
    for (uint32_t r = 0; r < 16; r++) {
        uint8_t bits = glyph[r];
        uint32_t *row = pixel(x, y + r);
        for (uint32_t c = 0; c < 8; c++)
            if (bits & (0x80u >> c))
                row[c] = fg;
    }
}

void gfx_text(uint32_t x, uint32_t y, const char *s, uint32_t fg) {
    while (*s) {
        gfx_char(x, y, *s, fg);
        x += 8;
        s++;
    }
}

void gfx_text_on(uint32_t x, uint32_t y, const char *s, uint32_t fg,
                 uint32_t bg) {
    gfx_rect(x, y, gfx_text_w(s), 16, bg);
    gfx_text(x, y, s, fg);
}

uint32_t gfx_text_w(const char *s) {
    return (uint32_t)strlen(s) * 8;
}
