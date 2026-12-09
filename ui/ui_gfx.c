/* ui/ui_gfx.c - linear framebuffer renderer for the text-mode UI layout.
 *
 * stage2 sets a VBE linear framebuffer mode and maps it into the early
 * page tables at 0xFFFFFFFFC0000000 (two 2 MiB pages). The 80x25 text
 * grid is drawn centered with the 8x16 bitmap font - every ui_cell maps
 * to one glyph cell, so the splash/desktop/terminal code renders
 * unchanged in graphics mode. Without a framebuffer (VBE absent or
 * declined) the standard VGA text backend is used, exactly as before.
 */
#include "ui_gfx.h"
#include "font.h"
#include "kernel/string.h"

#include <stddef.h>

#define FB_VIRT  0xFFFFFFFFBF400000ull   /* stage2 early map (PD_HIGH[510]) */
#define FB_WINDOW (12u * 1024 * 1024)    /* PD_HIGH[506..511]           */
#define GLYPH_W  8
#define GLYPH_H  16
#define COLS     80
#define ROWS     25

static bool     gfx_ok;
static uint32_t *fb;
static uint32_t  fb_w, fb_h, fb_pitch;   /* pitch in bytes              */
static unsigned  ox, oy;                 /* text grid origin in pixels  */

/* shadow of every drawn cell: the mouse cursor recomputes its
 * background pixels from here, so overlaying/moving the cursor never
 * leaves stale pixels even when the UI redraws under it */
static uint8_t   sh_attr[ROWS * COLS];
static char      sh_ch[ROWS * COLS];
static uint8_t   bg_attr;                /* attribute of the last fill  */

/* classic VGA 16-color palette. The linear framebuffer is little-endian
 * BGRX: byte0=blue, byte1=green, byte2=red, byte3=unused - so a pixel is
 * composed as 0xFF<<24 | red<<16 | green<<8 | blue. */
static const uint32_t palette[16] = {
    0xFF000000, 0xFF0000AA, 0xFF00AA00, 0xFF00AAAA,
    0xFFAA0000, 0xFFAA00AA, 0xFFAA5500, 0xFFAAAAAA,
    0xFF555555, 0xFF5555FF, 0xFF55FF55, 0xFF55FFFF,
    0xFFFF5555, 0xFFFF55FF, 0xFFFFFF55, 0xFFFFFFFF
};

void ui_gfx_init(uint32_t fb_phys, uint32_t w, uint32_t h, uint32_t pitch) {
    if (!fb_phys || w < COLS * GLYPH_W || h < ROWS * GLYPH_H || !pitch)
        return;                          /* keep the text backend       */
    uint64_t off = fb_phys & 0x1FFFFFu;   /* stage2 maps 2 MiB aligned   */
    if (off + (uint64_t)pitch * h > FB_WINDOW)
        return;                          /* would overrun the early map */
    fb_w = w;
    fb_h = h;
    fb_pitch = pitch;
    fb = (uint32_t *)(uintptr_t)(FB_VIRT + off);
    ox = (w - COLS * GLYPH_W) / 2;
    oy = (h - ROWS * GLYPH_H) / 2;
    gfx_ok = true;
}

bool ui_gfx_active(void) {
    return gfx_ok;
}

void gfx_cell(unsigned r, unsigned c, uint8_t attr, char ch) {
    if (!gfx_ok || r >= ROWS || c >= COLS)
        return;
    sh_attr[r * COLS + c] = attr;
    sh_ch[r * COLS + c] = ch;
    uint32_t fgc = palette[attr & 0x0F];
    uint32_t bgc = palette[(attr >> 4) & 0x0F];
    unsigned gi = (unsigned char)ch;
    if (gi < 32 || gi > 255)
        gi = '?';
    gi -= 32;
    const uint8_t *g = gfx_font[gi];
    unsigned px = ox + c * GLYPH_W;
    unsigned py = oy + r * GLYPH_H;
    for (unsigned row = 0; row < GLYPH_H; row++) {
        uint32_t *line = (uint32_t *)((uint8_t *)fb + (py + row) * fb_pitch);
        uint8_t bits = g[row];
        for (unsigned col = 0; col < GLYPH_W; col++)
            line[px + col] = (bits & (0x80u >> col)) ? fgc : bgc;
    }
}

void gfx_fill_all(uint8_t attr) {
    if (!gfx_ok)
        return;
    bg_attr = (attr >> 4) & 0x0F;
    memset(sh_attr, attr, sizeof(sh_attr));
    memset(sh_ch, ' ', sizeof(sh_ch));
    uint32_t bgc = palette[(attr >> 4) & 0x0F];
    for (uint32_t y = 0; y < fb_h; y++) {
        uint32_t *line = (uint32_t *)((uint8_t *)fb + y * fb_pitch);
        for (uint32_t x = 0; x < fb_w; x++)
            line[x] = bgc;
    }
}

/* ---------------- mouse cursor ---------------- */

#define CUR_W 11
#define CUR_H 16

/* classic arrow: 'X' = black outline, '#' = white fill, '.' = see-through */
static const char cur_sprite[CUR_H][CUR_W + 1] = {
    "X..........",
    "XX.........",
    "X#X........",
    "X##X.......",
    "X###X......",
    "X####X.....",
    "X#####X....",
    "X######X...",
    "X#######X..",
    "X########X.",
    "X####XXXXX.",
    "X#X#X......",
    "X#X.X#X....",
    "X#X.X#X....",
    "X....X#X...",
    "......XXX.."
};

/* one pixel of the cell that covers screen pixel (x,y); margins use the
 * background attribute of the last full-screen fill */
static uint32_t cell_pixel(uint32_t x, uint32_t y) {
    if (x < ox || y < oy || x >= ox + COLS * GLYPH_W || y >= oy + ROWS * GLYPH_H)
        return palette[bg_attr];
    unsigned r = (y - oy) / GLYPH_H;
    unsigned c = (x - ox) / GLYPH_W;
    unsigned gr = (y - oy) % GLYPH_H;
    unsigned gc = (x - ox) % GLYPH_W;
    uint8_t attr = sh_attr[r * COLS + c];
    unsigned gi = (unsigned char)sh_ch[r * COLS + c];
    if (gi < 32 || gi > 255)
        gi = '?';
    gi -= 32;
    uint8_t bits = gfx_font[gi][gr];
    return (bits & (0x80u >> gc)) ? palette[attr & 0x0F]
                                  : palette[(attr >> 4) & 0x0F];
}

/* repaint every pixel of a cursor-sized rect from the cell shadow */
static void cursor_bg_redraw(uint32_t px, uint32_t py) {
    for (unsigned r = 0; r < CUR_H; r++) {
        uint32_t *line = (uint32_t *)((uint8_t *)fb + (py + r) * fb_pitch);
        for (unsigned c = 0; c < CUR_W; c++)
            line[px + c] = cell_pixel(px + c, py + r);
    }
}

static int cur_last_px = -1, cur_last_py = -1;

void gfx_cursor_draw(uint32_t px, uint32_t py) {
    if (!gfx_ok)
        return;
    if (px < ox)
        px = ox;
    if (py < oy)
        py = oy;
    if (px + CUR_W > ox + COLS * GLYPH_W)
        px = ox + COLS * GLYPH_W - CUR_W;
    if (py + CUR_H > oy + ROWS * GLYPH_H)
        py = oy + ROWS * GLYPH_H - CUR_H;

    /* moving: wipe the previous rect first, or a stale arrow stays on
     * screen until some full redraw happens to cover it */
    if (cur_last_px >= 0 &&
        ((uint32_t)cur_last_px != px || (uint32_t)cur_last_py != py))
        cursor_bg_redraw((uint32_t)cur_last_px, (uint32_t)cur_last_py);
    cur_last_px = (int)px;
    cur_last_py = (int)py;

    for (unsigned r = 0; r < CUR_H; r++) {
        uint32_t *line = (uint32_t *)((uint8_t *)fb + (py + r) * fb_pitch);
        const char *sp = cur_sprite[r];
        for (unsigned c = 0; c < CUR_W; c++) {
            uint32_t col;
            if (sp[c] == '#')
                col = 0xFFFFFFFF;
            else if (sp[c] == 'X')
                col = 0xFF000000;
            else
                col = cell_pixel(px + c, py + r);
            line[px + c] = col;
        }
    }
}

void gfx_grid_geom(uint32_t *ox_, uint32_t *oy_, uint32_t *w_, uint32_t *h_) {
    if (ox_) *ox_ = ox;
    if (oy_) *oy_ = oy;
    if (w_)  *w_  = COLS * GLYPH_W;
    if (h_)  *h_  = ROWS * GLYPH_H;
}
