/* video/video.h - bochs dispi linear-framebuffer video + pixel canvas.
 *
 * Gem v1 drives the QEMU/Bochs SVGA II interface directly from the
 * kernel (ports 0x1CE/0x1CF) instead of leaning on the BIOS VBE path:
 * the kernel owns the mode, the mapping and the pitch, and the PCI
 * scan already located the card (1234:1111, bar0 = LFB).
 */
#ifndef TAVRIX_VIDEO_VIDEO_H
#define TAVRIX_VIDEO_VIDEO_H

#include <stdint.h>
#include <stdbool.h>

/* locate the bochs/stdvga card via the device manager + read the dispi
 * ID register; logs one [video] line. Safe to call repeatedly. */
void    video_probe(void);

/* switch the calling display to a 32bpp linear mode and map the LFB
 * into kernel space (PML4[401] window). Returns false if no dispi. */
bool    video_gem_mode(uint32_t w, uint32_t h);

/* leave graphics mode (disable dispi; the text backend stays dark) */
void    video_text_mode(void);

/* BUG-046: draw the one-line boot status into the LFB (graphics plane) */
void    video_status_draw(const char *s);

/* BUG-047: unified boot splash - logo + progress bar, 0-100, monotonic */
void    video_boot_splash(int pct, const char *label);

/* BUG-046b: mirror the panic stop screen onto the LFB (graphics plane) */
void    video_panic_screen(const char *msg);

bool     video_active(void);
uint32_t video_width(void);
uint32_t video_height(void);
uint32_t video_pitch(void);            /* bytes per scanline            */
uint32_t *video_fb(void);              /* kernel VA of the LFB          */
uint32_t video_lfb_phys(void);

/* phase-1 self test: probe + set 640x480 + pixel roundtrip + disable */
bool    video_selftest(void);

/* ---- pixel canvas (32bpp, xRGB little-endian) ---- */
uint32_t gfx_rgb(uint8_t r, uint8_t g, uint8_t b);
void    gfx_clear(uint32_t color);
void    gfx_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                 uint32_t color);
void    gfx_frame(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  uint32_t color, uint32_t border);
void    gfx_char(uint32_t x, uint32_t y, char ch, uint32_t fg);
void    gfx_text(uint32_t x, uint32_t y, const char *s, uint32_t fg);
void    gfx_text_on(uint32_t x, uint32_t y, const char *s, uint32_t fg,
                    uint32_t bg);      /* solid background under glyphs */
uint32_t gfx_text_w(const char *s);    /* pixels for one line           */

#endif /* TAVRIX_VIDEO_VIDEO_H */
