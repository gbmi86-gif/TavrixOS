/* font.h - 8x16 bitmap font for the graphics backend */
#ifndef TAVRIX_FONT_H
#define TAVRIX_FONT_H

#include <stdint.h>

/* 224 glyphs, chars 32..255 (ASCII + box drawing). bit7 = leftmost. */
extern const uint8_t gfx_font[224][16];

#endif /* TAVRIX_FONT_H */
