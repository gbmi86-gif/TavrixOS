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
#include "../io/io.h"
#include "../drivers/driver.h"
#include "../memory/page.h"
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

static bool     dispi_ok;                  /* ID register answered      */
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
    if (dispi_ok)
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
    if (!vga || !vga->bar0) {
        kprintf("[video] no VGA device - Gem unavailable\n");
        return;
    }
    uint16_t id = dispi_read(DISPI_ID);
    if (id < 0xB0C0) {                     /* Bochs SVGA II signature   */
        kprintf("[video] dispi absent (id=%04x) - Gem unavailable\n", id);
        return;
    }
    lfb_phys = vga->bar0;
    dispi_ok = true;
    kprintf("[video] bochs dispi id=%04x lfb=%08x - Gem capable\n", id, lfb_phys);
}

bool video_gem_mode(uint32_t w, uint32_t h) {
    if (!dispi_ok)
        video_probe();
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
    kprintf("[video] gem mode %ux%ux32 lfb=%08x mapped at %llx\n",
            w, h, lfb_phys, (unsigned long long)LFB_VA_BASE);
    return true;
}

void video_text_mode(void) {
    if (!gem_on)
        return;
    dispi_write(DISPI_ENABLE, DISPI_DISABLED);
    gem_on = false;
    fb = 0;
    kprintf("[video] dispi disabled - legacy text aperture restored\n");
}

bool     video_active(void)       { return gem_on; }
uint32_t video_width(void)        { return fb_w; }
uint32_t video_height(void)       { return fb_h; }
uint32_t video_pitch(void)        { return fb_pitch; }
uint32_t *video_fb(void)          { return fb; }
uint32_t video_lfb_phys(void)     { return lfb_phys; }

/* ---- self test: probe, mode, pixel roundtrip, disable ---- */
bool video_selftest(void) {
    if (!dispi_ok)
        video_probe();
    if (!dispi_ok)
        return false;
    if (!video_gem_mode(640, 480))
        return false;
    volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)LFB_VA_BASE;
    uint32_t a = gfx_rgb(0x10, 0x20, 0x30), b = gfx_rgb(0xF0, 0xE0, 0xD0);
    p[64] = a;
    p[640 * 240 + 320] = b;
    bool ok = p[64] == a && p[640 * 240 + 320] == b;
    video_text_mode();                     /* back to the quiet text    */
    kprintf("[video] selftest pixel roundtrip %s\n", ok ? "ok" : "FAILED");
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
