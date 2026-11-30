/* ui/ui_gfx.h - linear framebuffer backend for the text-mode UI */
#ifndef TAVRIX_UI_GFX_H
#define TAVRIX_UI_GFX_H

#include <stdint.h>
#include <stdbool.h>

/* activate the graphics backend (bootinfo fb fields); no-op if invalid */
void ui_gfx_init(uint32_t fb_phys, uint32_t w, uint32_t h, uint32_t pitch);
bool ui_gfx_active(void);
void gfx_cell(unsigned r, unsigned c, uint8_t attr, char ch);
void gfx_fill_all(uint8_t attr);

/* mouse cursor: draws the arrow sprite at screen pixel (px,py), clamped
 * into the text grid; background pixels are recomputed from the cell
 * shadow so the cursor never leaves stale pixels behind. */
void gfx_cursor_draw(uint32_t px, uint32_t py);
/* pixel geometry of the centered 80x25 text grid (for hit-testing) */
void gfx_grid_geom(uint32_t *ox_, uint32_t *oy_, uint32_t *w_, uint32_t *h_);

#endif /* TAVRIX_UI_GFX_H */
