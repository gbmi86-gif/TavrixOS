/* user/libpgv.h - the PGV (Portable Graphics Vector) loader book.
 *
 * Freestanding, no libc / zlib / libm: the PGV codec from the Hoobi
 * PGV project (spec v1.4, wire version 0x0103) adapted for TavrixOS as
 * the second LBT (Linker Book) library. One book, both layers - the
 * kernel maps it into its own address space to render desktop icons,
 * ring-3 programs reach the same code through SYS_LBT (op 1 load,
 * op 2 resolve).
 *
 * Allocation model: the book NEVER allocates globally. Every internal
 * temporary (path point arrays, TEXT strings) comes from a caller
 * provided scratch arena; the rendered RGBA framebuffer is caller
 * provided too. That keeps the code identical in kernel threads and
 * ring-3 programs with no kernel dependency at all.
 *
 * v1 scope (honest limits):
 *   - uncompressed vector sections (comp=0): every sample icon in the
 *     project is uncompressed; comp=1 returns PGV_ERR_COMP for now
 *   - raster/font/metadata sections are parsed for offsets but only
 *     the vector layer is rendered
 *   - canvas is scaled uniformly from its 256x256 (typical) size to
 *     the caller's destination size
 */
#ifndef TAVRIX_USER_LIBPGV_H
#define TAVRIX_USER_LIBPGV_H

#include <stdint.h>

#define PGV_ERR_ARGS   (-1)   /* null buffer/arena/fb                 */
#define PGV_ERR_MAGIC  (-2)   /* not "PGV1" or too short              */
#define PGV_ERR_CANVAS (-3)   /* zero or > 4096 per side              */
#define PGV_ERR_ARENA  (-4)   /* scratch exhausted during render      */
#define PGV_ERR_COMP   (-5)   /* compressed vector section (v2 work)  */
#define PGV_ERR_OBJECT (-6)   /* object frame lies past its buffer    */
#define PGV_ERR_NOVEC  (-7)   /* no vector section in the file        */

/* caller-owned bump allocator; reset cur to base between files */
typedef struct {
    uint8_t *base;
    uint8_t *cur;
    uint8_t *end;
} PGV_Arena;

/* header facts for tools and tests */
typedef struct {
    uint32_t canvas_w, canvas_h;
    uint16_t version;                 /* wire version, e.g. 0x0103    */
    uint16_t dpi;
    uint8_t  flags, flags2;
    uint8_t  vec_comp;                /* 0 = uncompressed (v1 decodes) */
    uint32_t objects;                 /* vector object count          */
    uint8_t  crc_ok;                  /* footer END_PGV1 CRC verified */
} PGV_Info;

/* "PGV1" magic + minimum header size -> 1 ok, 0 refuse */
long pgv_probe(const uint8_t *buf, uint32_t len);

/* parse the 64-byte header; 0 ok, negative PGV_ERR_* */
long pgv_info(const uint8_t *buf, uint32_t len, PGV_Info *out);

/* render the vector layer into dst_rgba (w*h*4, RGBA byte order),
 * uniformly scaled from the file canvas. bg_rgb fills first (0xRRGGBB).
 * returns objects rendered (>= 0) or a negative PGV_ERR_*. opts
 * reserved (pass 0). */
long pgv_render(const uint8_t *buf, uint32_t len, PGV_Arena *arena,
                uint8_t *dst_rgba, uint32_t w, uint32_t h,
                uint32_t bg_rgb, uint32_t opts);

#endif /* TAVRIX_USER_LIBPGV_H */
