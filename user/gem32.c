/* user/gem32.c - the gem32 icon pack book: codec + pack in one
 * self-contained module. Statics are fine here - a book's data pages
 * are copied per address space, so kernel threads and ring-3 loaders
 * never share them. */
#include "gem32.h"
#include "libpgv.h"
#include "pgv32_icons.h"

static uint8_t  g32_scratch[64 * 1024];
static PGV_Arena g32_arena;

long gem32_count(void) {
    return (long)PGV32_ICON_COUNT;
}

const char *gem32_name(uint32_t idx) {
    if (idx >= PGV32_ICON_COUNT)
        return 0;
    return pgv32_icons[idx].name;
}

long gem32_render_idx(uint32_t idx, uint8_t *dst, uint32_t w,
                      uint32_t h, uint32_t bg) {
    if (idx >= PGV32_ICON_COUNT || !dst || !w || !h || w > 512 ||
        h > 512)
        return -1;
    if (!g32_arena.base) {
        g32_arena.base = g32_scratch;
        g32_arena.cur = g32_scratch;
        g32_arena.end = g32_scratch + sizeof(g32_scratch);
    }
    return pgv_render(pgv32_icons[idx].data, pgv32_icons[idx].len,
                      &g32_arena, dst, w, h, bg, 0);
}
