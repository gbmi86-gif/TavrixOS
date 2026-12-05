/* user/libpgv.c - the PGV loader/renderer book (spec v1.4, wire 0x0103).
 *
 * Ported from the Hoobi PGV project's hardened viewer
 * (pgv_viewer_corrected.c): the bounds-checked parse cursor, the
 * integer-overflow guards, the canvas/dash/depth caps and the even-odd
 * scanline filler all carry over - what changes is the host layer.
 * FILE* I/O and zlib are gone (v1 decodes uncompressed vector
 * sections; the project's own sample icons are all comp=0), stdio
 * logging is gone (the book is silent), and chmml allocation is
 * replaced by the caller's bump arena: every object's temporaries are
 * marked before and rewound after, so a render cannot leak or touch
 * the kernel heap. Coordinates scale uniformly from the file canvas
 * to the caller's framebuffer through the same affine path the object
 * transforms use, so gradients, dashes and strokes scale with it.
 */
#include "libpgv.h"
#include "pgv_font_8x16.h"

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t  s32;
typedef uint64_t u64;
typedef int64_t  s64;

/* ---- private memset/memcpy: the book links in both layers, so it
   must not pull kernel or userland libc symbols ---- */
static void pgv_memset(void *d, u8 v, u32 n) {
    u8 *w = (u8 *)d;
    while (n--)
        *w++ = v;
}
static void pgv_memcpy(void *d, const void *s, u32 n) {
    u8 *w = (u8 *)d;
    const u8 *r = (const u8 *)s;
    while (n--)
        *w++ = *r++;
}

/* ---- freestanding float helpers (x87; no libm) ---- */
static u8 pgv_finite(float x) {
    union { float f; u32 u; } v;
    v.f = x;
    return (u8)((v.u & 0x7f800000u) != 0x7f800000u);
}
static float pgv_fabsf(float x) { return x < 0.0f ? -x : x; }
static float pgv_floorf(float x) {
    s32 i = (s32)x;
    if (x < 0.0f && (float)i != x)
        i--;
    return (float)i;
}
static float pgv_ceilf(float x) {
    s32 i = (s32)x;
    if (x > 0.0f && (float)i != x)
        i++;
    return (float)i;
}
static float pgv_sqrtf(float x) {
    if (x <= 0.0f)
        return 0.0f;
    union { float f; u32 u; } v;
    v.f = x;
    v.u = (1u << 29) + ((v.u - (1u << 23)) >> 1);  /* rough 1/sqrt seed  */
    float r = v.f;
    for (int i = 0; i < 2; i++)                    /* Newton refinement  */
        r = 0.5f * (r + x / r);
    return r;
}
#define PGV_PI      3.14159265f
#define PGV_TWO_PI  6.28318530f
static float pgv_sin(float a) {
    while (a > PGV_PI)
        a -= PGV_TWO_PI;
    while (a < -PGV_PI)
        a += PGV_TWO_PI;
    float a2 = a * a;
    return a * (1.0f - a2 / 6.0f + a2 * a2 / 120.0f -
                a2 * a2 * a2 / 5040.0f);
}
static float pgv_cos(float a) {
    while (a > PGV_PI)
        a -= PGV_TWO_PI;
    while (a < -PGV_PI)
        a += PGV_TWO_PI;
    float a2 = a * a;
    return 1.0f - a2 / 2.0f + a2 * a2 / 24.0f -
           a2 * a2 * a2 / 720.0f;
}

/* CRC-32 (IEEE, matches the file footer and the kernel's crc32()) */
static u32 pgv_crc32(const u8 *d, u32 n) {
    u32 c = 0xFFFFFFFFu;
    for (u32 i = 0; i < n; i++) {
        c ^= d[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}

/* ---- file constants (spec v1.4) ---- */
#define PGV_MAX_DIM     4096u
#define PGV_HDR_MIN     56u
#define PGV_MAX_DEPTH   4u     /* kernel/ring-3 stacks, not the spec's 32 */

#define F_HAS_RASTER  0x01
#define F_HAS_VECTOR  0x02
#define F_COMP_VECTOR 0x08
#define F_HAS_METADATA 0x01

typedef struct { u32 w, h; u8 *px; } FB;
typedef struct { const u8 *d; u32 sz; } BUF;
typedef struct { BUF b; u32 p; } P;

typedef struct {
    PGV_Arena *ar;
    FB         fb;
    float      sx;               /* canvas -> destination scale       */
    u16        ver;
    u32        objects_done;
    u8         err;              /* sticky PGV_ERR_*                  */
} Ctx;

typedef struct {
    u8    ft;                    /* fill type 0 solid,1 linear,2 radial */
    u8    f1[4], f2[4], s[4];
    float gx1, gy1, gx2, gy2, grad_r;
    float sw;
    u8    dash;
    float aff[6];
} Style;

/* ---- parse cursor: every read bounds-checked (carried over) ---- */
static u16 r16(const u8 *p) { return (u16)(p[0] | ((u16)p[1] << 8)); }
static u32 r32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}
static float rf32(const u8 *p) {
    union { float f; u32 u; } c;
    c.u = r32(p);
    return c.f;
}
static u8  pu8(P *p) {
    if ((u64)p->p + 1 > (u64)p->b.sz) { p->p = p->b.sz; return 0; }
    return p->b.d[p->p++];
}
static u16 pu16(P *p) {
    if ((u64)p->p + 2 > (u64)p->b.sz) { p->p = p->b.sz; return 0; }
    u16 v = r16(&p->b.d[p->p]);
    p->p += 2;
    return v;
}
static u32 pu32(P *p) {
    if ((u64)p->p + 4 > (u64)p->b.sz) { p->p = p->b.sz; return 0; }
    u32 v = r32(&p->b.d[p->p]);
    p->p += 4;
    return v;
}
static float pf32(P *p) {
    if ((u64)p->p + 4 > (u64)p->b.sz) { p->p = p->b.sz; return 0.0f; }
    float v = rf32(&p->b.d[p->p]);
    p->p += 4;
    return v;
}
static void pbytes(P *p, void *out, u32 n) {
    if ((u64)p->p + (u64)n > (u64)p->b.sz) {
        pgv_memset(out, 0, n);
        p->p = p->b.sz;
        return;
    }
    pgv_memcpy(out, &p->b.d[p->p], n);
    p->p += n;
}

/* ---- arena: bump take + per-object rewind ---- */
static void *ar_take(Ctx *c, u32 n) {
    n = (n + 7u) & ~7u;
    if (!c->ar)
        return 0;
    if ((u32)(c->ar->end - c->ar->cur) < n) {
        c->err = PGV_ERR_ARENA;        /* sticky: caller sees it too     */
        return 0;
    }
    void *q = c->ar->cur;
    c->ar->cur += n;
    return q;
}

/* ---- raster primitives on the caller's framebuffer ---- */
static void fb_set(FB *fb, s32 x, s32 y, u8 r, u8 g, u8 b, u8 a) {
    if (x < 0 || y < 0 || x >= (s32)fb->w || y >= (s32)fb->h)
        return;
    u8 *q = &fb->px[((u32)y * fb->w + (u32)x) * 4];
    if (a == 255) {
        q[0] = r; q[1] = g; q[2] = b; q[3] = a;
    } else {
        u32 ia = 255u - a;
        q[0] = (u8)((r * a + q[0] * ia) / 255);
        q[1] = (u8)((g * a + q[1] * ia) / 255);
        q[2] = (u8)((b * a + q[2] * ia) / 255);
        q[3] = (u8)(a + q[3] * ia / 255);
    }
}
static void fb_fill(FB *fb, s32 x, s32 y, s32 w, s32 h,
                    u8 r, u8 g, u8 b, u8 a) {
    if (w <= 0 || h <= 0)
        return;
    for (s32 j = y; j < y + h; j++)
        for (s32 i = x; i < x + w; i++)
            fb_set(fb, i, j, r, g, b, a);
}
static void fb_line(Ctx *c, s32 x0, s32 y0, s32 x1, s32 y1,
                    u8 r, u8 g, u8 b, u8 a) {
    (void)c;
    s64 dxs = (s64)x1 - (s64)x0, dys = (s64)y1 - (s64)y0;
    if (dxs > 1000000 || dxs < -1000000 || dys > 1000000 ||
        dys < -1000000)
        return;                        /* corrupted coords: no megaloop  */
    s32 dx = (s32)pgv_fabsf((float)dxs), dy = (s32)pgv_fabsf((float)dys);
    s32 sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx - dy;
    for (;;) {
        fb_set(&c->fb, x0, y0, r, g, b, a);
        if (x0 == x1 && y0 == y1)
            break;
        s32 e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx)  { err += dx; y0 += sy; }
    }
}
static void fb_circ(Ctx *c, s32 cx, s32 cy, s32 rad,
                    u8 r, u8 g, u8 b, u8 a, s32 fill) {
    if (rad < 0 || rad > 8192)         /* carried-over O(rad^2) cap      */
        return;
    s32 x = 0, y = rad, d = 3 - 2 * rad;
    while (y >= x) {
        if (fill) {
            for (s32 i = cx - x; i <= cx + x; i++) {
                fb_set(&c->fb, i, cy + y, r, g, b, a);
                fb_set(&c->fb, i, cy - y, r, g, b, a);
            }
            for (s32 i = cx - y; i <= cx + y; i++) {
                fb_set(&c->fb, i, cy + x, r, g, b, a);
                fb_set(&c->fb, i, cy - x, r, g, b, a);
            }
        } else {
            fb_set(&c->fb, cx + x, cy + y, r, g, b, a);
            fb_set(&c->fb, cx - x, cy + y, r, g, b, a);
            fb_set(&c->fb, cx + x, cy - y, r, g, b, a);
            fb_set(&c->fb, cx - x, cy - y, r, g, b, a);
            fb_set(&c->fb, cx + y, cy + x, r, g, b, a);
            fb_set(&c->fb, cx - y, cy + x, r, g, b, a);
            fb_set(&c->fb, cx + y, cy - x, r, g, b, a);
            fb_set(&c->fb, cx - y, cy - x, r, g, b, a);
        }
        x++;
        if (d > 0) { y--; d += 4 * (x - y) + 10; }
        else         d += 4 * x + 6;
    }
}
static void fb_char(Ctx *c, s32 x, s32 y, char ch, s32 scale,
                    u8 r, u8 g, u8 b, u8 a) {
    const u8 *glyph = font_8x16[(u8)ch];
    for (s32 row = 0; row < 16; row++) {
        u8 bits = glyph[row];
        for (s32 col = 0; col < 8; col++) {
            if (!(bits & (0x80 >> col)))
                continue;
            if (scale <= 1)
                fb_set(&c->fb, x + col, y + row, r, g, b, a);
            else
                for (s32 sy = 0; sy < scale; sy++)
                    for (s32 sx = 0; sx < scale; sx++)
                        fb_set(&c->fb, x + col * scale + sx,
                               y + row * scale + sy, r, g, b, a);
        }
    }
}
static void fb_str(Ctx *c, s32 x, s32 y, const char *s, s32 scale,
                   u8 r, u8 g, u8 b, u8 a) {
    s32 cx = x;
    while (*s) {
        fb_char(c, cx, y, *s, scale, r, g, b, a);
        cx += 8 * scale;
        s++;
    }
}
static void fb_line_styled(Ctx *c, s32 x0, s32 y0, s32 x1, s32 y1,
                           u8 r, u8 g, u8 b, u8 a, u8 dash) {
    if (dash == 0) {
        fb_line(c, x0, y0, x1, y1, r, g, b, a);
        return;
    }
    s64 dxs = (s64)x1 - (s64)x0, dys = (s64)y1 - (s64)y0;
    if (dxs > 1000000 || dxs < -1000000 || dys > 1000000 ||
        dys < -1000000)
        return;
    s32 dx = (s32)pgv_fabsf((float)dxs), dy = (s32)pgv_fabsf((float)dys);
    s32 sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx - dy;
    s32 on_len = (dash == 2) ? 1 : 6, off_len = (dash == 2) ? 3 : 5;
    s32 cnt = 0, on = 1;
    for (;;) {
        if (on)
            fb_set(&c->fb, x0, y0, r, g, b, a);
        if (++cnt >= (on ? on_len : off_len)) { cnt = 0; on = !on; }
        if (x0 == x1 && y0 == y1)
            break;
        s32 e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx)  { err += dx; y0 += sy; }
    }
}
static void lerp_color(const u8 *c1, const u8 *c2, float t, u8 *out) {
    for (s32 i = 0; i < 4; i++)
        out[i] = (u8)(c1[i] + (c2[i] - c1[i]) * t);
}

/* affine transform + uniform canvas scale, with the carried-over
   NaN/Inf/huge clamp so a crafted matrix cannot reach pixel loops */
static void tx_apply(Ctx *c, const float *aff, float x, float y,
                     float *ox, float *oy) {
    float rx = aff[0] * x + aff[1] * y + aff[2];
    float ry = aff[3] * x + aff[4] * y + aff[5];
    if (!pgv_finite(rx) || rx > 1.0e6f || rx < -1.0e6f)
        rx = 0.0f;
    if (!pgv_finite(ry) || ry > 1.0e6f || ry < -1.0e6f)
        ry = 0.0f;
    *ox = rx * c->sx;
    *oy = ry * c->sx;
}

/* even-odd scanline fill with solid/linear/radial gradients (carried
   over from the viewer, including the span clip fix) */
static void poly_fill(Ctx *c, const float *xs, const float *ys, s32 n,
                      const Style *st) {
    FB *fb = &c->fb;
    if (n < 3)
        return;
    float ymin = ys[0], ymax = ys[0];
    for (s32 i = 1; i < n; i++) {
        if (ys[i] < ymin) ymin = ys[i];
        if (ys[i] > ymax) ymax = ys[i];
    }
    s32 y0 = (s32)pgv_floorf(ymin), y1 = (s32)pgv_ceilf(ymax);
    if (y0 < 0) y0 = 0;
    if (y1 >= (s32)fb->h) y1 = (s32)fb->h - 1;
    float dgx = st->gx2 - st->gx1, dgy = st->gy2 - st->gy1;
    float glen2 = dgx * dgx + dgy * dgy;
    if (glen2 < 1e-6f)
        glen2 = 1e-6f;
    for (s32 y = y0; y <= y1; y++) {
        float yc = (float)y + 0.5f;
        float xints[256];
        s32 nx = 0;
        for (s32 i = 0; i < n; i++) {
            float ax = xs[i], ay = ys[i];
            float bx = xs[(i + 1) % n], by = ys[(i + 1) % n];
            if ((ay <= yc && by > yc) || (by <= yc && ay > yc)) {
                float t = (yc - ay) / (by - ay);
                if (nx < 256)
                    xints[nx++] = ax + t * (bx - ax);
            }
        }
        for (s32 i = 1; i < nx; i++) {
            float k = xints[i];
            s32 j = i - 1;
            while (j >= 0 && xints[j] > k) {
                xints[j + 1] = xints[j];
                j--;
            }
            xints[j + 1] = k;
        }
        for (s32 i = 0; i + 1 < nx; i += 2) {
            s32 sx0 = (s32)pgv_ceilf(xints[i] - 0.5f);
            s32 sx1 = (s32)pgv_floorf(xints[i + 1] - 0.5f);
            if (sx0 < 0) sx0 = 0;
            if (sx1 >= (s32)fb->w) sx1 = (s32)fb->w - 1;
            for (s32 x = sx0; x <= sx1; x++) {
                u8 col[4];
                if (st->ft == 0) {
                    col[0] = st->f1[0]; col[1] = st->f1[1];
                    col[2] = st->f1[2]; col[3] = st->f1[3];
                } else if (st->ft == 1) {
                    float px = (float)x + 0.5f;
                    float t = ((px - st->gx1) * dgx +
                               (yc - st->gy1) * dgy) / glen2;
                    if (t < 0) t = 0;
                    if (t > 1) t = 1;
                    lerp_color(st->f1, st->f2, t, col);
                } else {
                    float px = (float)x + 0.5f;
                    float ddx = px - st->gx2, ddy = yc - st->gy2;
                    float t = (st->grad_r > 0)
                                  ? pgv_sqrtf(ddx * ddx + ddy * ddy) /
                                    st->grad_r
                                  : 0.0f;
                    if (t < 0) t = 0;
                    if (t > 1) t = 1;
                    lerp_color(st->f1, st->f2, t, col);
                }
                fb_set(fb, x, y, col[0], col[1], col[2], col[3]);
            }
        }
    }
}

/* read the common style tail (fill/stroke/gradient/dash/affine);
   gradient geometry and stroke width scale with the canvas */
static void style_read(Ctx *c, P *p, Style *st) {
    st->ft = pu8(p);
    pbytes(p, st->f1, 4);
    pbytes(p, st->f2, 4);
    st->gx1 = pf32(p) * c->sx;
    st->gy1 = pf32(p) * c->sx;
    st->gx2 = pf32(p) * c->sx;
    st->gy2 = pf32(p) * c->sx;
    st->grad_r = pf32(p) * c->sx;
    pbytes(p, st->s, 4);
    st->sw = pf32(p) * c->sx;
    st->dash = pu8(p);
    for (s32 i = 0; i < 6; i++)
        st->aff[i] = pf32(p);
}

/* v1.0 legacy type-code remap (carried over) */
static u8 remap_v10(u8 t) {
    switch (t) {
    case 0x01: return 0x01;
    case 0x02: return 0x10;
    case 0x03: return 0x20;
    case 0x04: return 0x21;
    case 0x05: return 0x30;
    default:   return t;
    }
}

/* bezier evaluation (carried over) */
static void eval_quad(float t, float p0x, float p0y, float p1x,
                      float p1y, float p2x, float p2y, float *ox,
                      float *oy) {
    float u = 1.0f - t;
    *ox = u * u * p0x + 2 * u * t * p1x + t * t * p2x;
    *oy = u * u * p0y + 2 * u * t * p1y + t * t * p2y;
}
static void eval_cubic(float t, float p0x, float p0y, float p1x,
                       float p1y, float p2x, float p2y, float p3x,
                       float p3y, float *ox, float *oy) {
    float u = 1.0f - t;
    *ox = u * u * u * p0x + 3 * u * u * t * p1x +
          3 * u * t * t * p2x + t * t * t * p3x;
    *oy = u * u * u * p0y + 3 * u * u * t * p1y +
          3 * u * t * t * p2y + t * t * t * p3y;
}

static s32 render_object(Ctx *c, P *p, s32 depth) {
    u8 raw_t = pu8(p);
    u16 lid = pu16(p);
    (void)lid;                         /* per-object logs live host-side */
    u32 dsz = pu32(p);
    u64 end64 = (u64)p->p + (u64)dsz;   /* 64-bit: no u32 wrap          */
    if (end64 > p->b.sz)
        return 1;                       /* stop: untrustable stream     */
    u32 end = (u32)end64;
    u8 t = (c->ver <= 0x0101) ? remap_v10(raw_t) : raw_t;
    u8 *mark = c->ar ? c->ar->cur : 0;

    switch (t) {
    case 0x20: {                       /* RECT (rounded, rotatable)    */
        float x = pf32(p), y = pf32(p), ww = pf32(p), hh = pf32(p),
              rx = pf32(p), ry = pf32(p);
        Style st;
        style_read(c, p, &st);
        if (rx < 0) rx = 0;
        if (ry < 0) ry = 0;
        if (ww > 0 && rx > ww / 2) rx = ww / 2;
        if (hh > 0 && ry > hh / 2) ry = hh / 2;
        float lx[128], ly[128], tpx[128], tpy[128];
        s32 npts = 0;
        const s32 K = 8;
        float ccx[4] = { x + rx, x + ww - rx, x + ww - rx, x + rx };
        float ccy[4] = { y + ry, y + ry, y + hh - ry, y + hh - ry };
        float astart[4] = { 180.0f, 270.0f, 0.0f, 90.0f };
        for (s32 ci = 0; ci < 4 && npts < 128; ci++) {
            for (s32 k = 0; k <= K && npts < 128; k++) {
                float ang = (astart[ci] + 90.0f * k / K) * PGV_PI /
                            180.0f;
                lx[npts] = ccx[ci] + rx * pgv_cos(ang);
                ly[npts] = ccy[ci] + ry * pgv_sin(ang);
                npts++;
            }
        }
        for (s32 i = 0; i < npts; i++)
            tx_apply(c, st.aff, lx[i], ly[i], &tpx[i], &tpy[i]);
        if (st.f1[3] > 0 && st.ft <= 2)
            poly_fill(c, tpx, tpy, npts, &st);
        if (st.sw > 0 && st.s[3] > 0) {
            for (s32 i = 0; i < npts; i++) {
                s32 j = (i + 1) % npts;
                fb_line_styled(c, (s32)tpx[i], (s32)tpy[i],
                               (s32)tpx[j], (s32)tpy[j],
                               st.s[0], st.s[1], st.s[2], st.s[3],
                               st.dash);
            }
        }
        break;
    }
    case 0x21: {                       /* CIRCLE                       */
        float cx = pf32(p), cy = pf32(p), rad = pf32(p);
        Style st;
        style_read(c, p, &st);
        float ox, oy, orx, ory;
        tx_apply(c, st.aff, cx, cy, &ox, &oy);
        tx_apply(c, st.aff, cx + rad, cy, &orx, &ory);
        s32 irad = (s32)pgv_sqrtf((orx - ox) * (orx - ox) +
                                  (ory - oy) * (ory - oy));
        if (st.f1[3] > 0) {
            if (st.ft == 0)
                fb_circ(c, (s32)ox, (s32)oy, irad,
                        st.f1[0], st.f1[1], st.f1[2], st.f1[3], 1);
            else {
                const s32 N = 64;
                float px[64], py[64];
                for (s32 i = 0; i < N; i++) {
                    float ang = 2.0f * PGV_PI * i / N;
                    px[i] = ox + irad * pgv_cos(ang);
                    py[i] = oy + irad * pgv_sin(ang);
                }
                poly_fill(c, px, py, N, &st);
            }
        }
        if (st.sw > 0 && st.s[3] > 0) {
            if (st.dash == 0)
                fb_circ(c, (s32)ox, (s32)oy, irad,
                        st.s[0], st.s[1], st.s[2], st.s[3], 0);
            else {
                const s32 N = 64;
                float lxp = ox + irad, lyp = oy;
                for (s32 i = 1; i <= N; i++) {
                    float ang = 2.0f * PGV_PI * i / N;
                    float cxp = ox + irad * pgv_cos(ang);
                    float cyp = oy + irad * pgv_sin(ang);
                    fb_line_styled(c, (s32)lxp, (s32)lyp, (s32)cxp,
                                   (s32)cyp, st.s[0], st.s[1],
                                   st.s[2], st.s[3], st.dash);
                    lxp = cxp;
                    lyp = cyp;
                }
            }
        }
        break;
    }
    case 0x10: {                       /* TEXT                         */
        if (p->p + 4 > end)
            break;
        u16 tlen = pu16(p), flen = pu16(p);
        if ((u64)p->p + tlen > end || (u64)p->p + flen > end)
            break;
        char *txt = (char *)ar_take(c, tlen + 1);
        char *fnt = (char *)ar_take(c, flen + 1);
        if (!txt || !fnt)
            break;
        pbytes(p, txt, tlen);
        txt[tlen] = 0;
        pbytes(p, fnt, flen);
        fnt[flen] = 0;
        float tx = pf32(p), ty = pf32(p), tsize = pf32(p);
        u8 col[4];
        pbytes(p, col, 4);
        Style st;
        for (s32 i = 0; i < 6; i++)
            st.aff[i] = pf32(p);
        float ox, oy;
        tx_apply(c, st.aff, tx, ty, &ox, &oy);
        s32 scale = pgv_finite(tsize)
                        ? (s32)(tsize * c->sx / 16.0f)
                        : 1;
        if (scale < 1) scale = 1;
        if (scale > 64) scale = 64;
        fb_str(c, (s32)ox, (s32)oy, txt, scale,
               col[0], col[1], col[2], col[3]);
        break;
    }
    case 0x01: {                       /* PATH_LINEAR                  */
        u32 npt = pu32(p);
        if (npt < 2 || dsz < npt * 8 + 50 || npt > 100000) {
            p->p = end;
            break;
        }
        float *pts = (float *)ar_take(c, npt * 8u);
        if (!pts)
            break;
        for (u32 j = 0; j < npt; j++) {
            pts[j * 2] = pf32(p);
            pts[j * 2 + 1] = pf32(p);
        }
        u8 closed = pu8(p);
        Style st;
        style_read(c, p, &st);
        float *tp = (float *)ar_take(c, npt * 8u);
        float *xs = (float *)ar_take(c, npt * 4u);
        float *ys = (float *)ar_take(c, npt * 4u);
        if (!tp || !xs || !ys)
            break;
        for (u32 j = 0; j < npt; j++) {
            tx_apply(c, st.aff, pts[j * 2], pts[j * 2 + 1],
                     &tp[j * 2], &tp[j * 2 + 1]);
            xs[j] = tp[j * 2];
            ys[j] = tp[j * 2 + 1];
        }
        if (closed && npt > 2 && st.f1[3] > 0 && st.ft <= 2)
            poly_fill(c, xs, ys, (s32)npt, &st);
        if (st.sw > 0 && st.s[3] > 0) {
            for (u32 j = 0; j < npt - 1; j++)
                fb_line_styled(c, (s32)tp[j * 2], (s32)tp[j * 2 + 1],
                               (s32)tp[(j + 1) * 2],
                               (s32)tp[(j + 1) * 2 + 1],
                               st.s[0], st.s[1], st.s[2], st.s[3],
                               st.dash);
            if (closed && npt > 2)
                fb_line_styled(c, (s32)tp[(npt - 1) * 2],
                               (s32)tp[(npt - 1) * 2 + 1],
                               (s32)tp[0], (s32)tp[1],
                               st.s[0], st.s[1], st.s[2], st.s[3],
                               st.dash);
        }
        break;
    }
    case 0x02: {                       /* PATH_QUADRATIC               */
        u32 nseg = pu32(p);
        if (nseg < 1 || nseg > 100000 ||
            (u64)p->p + (u64)nseg * 24ull > (u64)end)
            break;
        float *pts = (float *)ar_take(c, nseg * 24u);
        if (!pts)
            break;
        for (u32 j = 0; j < nseg; j++)
            for (s32 k = 0; k < 6; k++)
                pts[j * 6 + k] = pf32(p);
        Style st;
        style_read(c, p, &st);
        const s32 STEPS = 16;
        u32 cap = nseg * STEPS + 1;
        float *xs = (float *)ar_take(c, cap * 4u);
        float *ys = (float *)ar_take(c, cap * 4u);
        if (!xs || !ys)
            break;
        u32 npts = 0;
        for (u32 j = 0; j < nseg; j++) {
            float sx = pts[j * 6], sy = pts[j * 6 + 1];
            float cx = pts[j * 6 + 2], cy = pts[j * 6 + 3];
            float ex = pts[j * 6 + 4], ey = pts[j * 6 + 5];
            for (s32 k = (j == 0) ? 0 : 1; k <= STEPS; k++) {
                float t = (float)k / STEPS, lx, ly, ox, oy;
                eval_quad(t, sx, sy, cx, cy, ex, ey, &lx, &ly);
                tx_apply(c, st.aff, lx, ly, &ox, &oy);
                xs[npts] = ox;
                ys[npts] = oy;
                npts++;
            }
        }
        if (st.f1[3] > 0 && st.ft <= 2 && npts >= 3)
            poly_fill(c, xs, ys, (s32)npts, &st);
        if (st.sw > 0 && st.s[3] > 0)
            for (u32 j = 0; j + 1 < npts; j++)
                fb_line_styled(c, (s32)xs[j], (s32)ys[j],
                               (s32)xs[j + 1], (s32)ys[j + 1],
                               st.s[0], st.s[1], st.s[2], st.s[3],
                               st.dash);
        break;
    }
    case 0x03: {                       /* PATH_CUBIC                   */
        u32 nseg = pu32(p);
        if (nseg < 1 || nseg > 100000 ||
            (u64)p->p + (u64)nseg * 32ull > (u64)end)
            break;
        float *pts = (float *)ar_take(c, nseg * 32u);
        if (!pts)
            break;
        for (u32 j = 0; j < nseg; j++)
            for (s32 k = 0; k < 8; k++)
                pts[j * 8 + k] = pf32(p);
        Style st;
        style_read(c, p, &st);
        const s32 STEPS = 16;
        u32 cap = nseg * STEPS + 1;
        float *xs = (float *)ar_take(c, cap * 4u);
        float *ys = (float *)ar_take(c, cap * 4u);
        if (!xs || !ys)
            break;
        u32 npts = 0;
        for (u32 j = 0; j < nseg; j++) {
            float p0x = pts[j * 8], p0y = pts[j * 8 + 1];
            float p1x = pts[j * 8 + 2], p1y = pts[j * 8 + 3];
            float p2x = pts[j * 8 + 4], p2y = pts[j * 8 + 5];
            float p3x = pts[j * 8 + 6], p3y = pts[j * 8 + 7];
            for (s32 k = (j == 0) ? 0 : 1; k <= STEPS; k++) {
                float t = (float)k / STEPS, lx, ly, ox, oy;
                eval_cubic(t, p0x, p0y, p1x, p1y, p2x, p2y, p3x, p3y,
                           &lx, &ly);
                tx_apply(c, st.aff, lx, ly, &ox, &oy);
                xs[npts] = ox;
                ys[npts] = oy;
                npts++;
            }
        }
        if (st.f1[3] > 0 && st.ft <= 2 && npts >= 3)
            poly_fill(c, xs, ys, (s32)npts, &st);
        if (st.sw > 0 && st.s[3] > 0)
            for (u32 j = 0; j + 1 < npts; j++)
                fb_line_styled(c, (s32)xs[j], (s32)ys[j],
                               (s32)xs[j + 1], (s32)ys[j + 1],
                               st.s[0], st.s[1], st.s[2], st.s[3],
                               st.dash);
        break;
    }
    case 0x22: {                       /* ELLIPSE                      */
        float cx = pf32(p), cy = pf32(p), rx = pf32(p), ry = pf32(p),
              rot = pf32(p);
        Style st;
        style_read(c, p, &st);
        const s32 N = 64;
        float px[64], py[64];
        float theta = rot * PGV_PI / 180.0f;
        for (s32 i = 0; i < N; i++) {
            float ang = 2.0f * PGV_PI * i / N;
            float lx = rx * pgv_cos(ang), ly = ry * pgv_sin(ang);
            float rx_ = lx * pgv_cos(theta) - ly * pgv_sin(theta);
            float ry_ = lx * pgv_sin(theta) + ly * pgv_cos(theta);
            tx_apply(c, st.aff, cx + rx_, cy + ry_, &px[i], &py[i]);
        }
        if (st.f1[3] > 0 && st.ft <= 2)
            poly_fill(c, px, py, N, &st);
        if (st.sw > 0 && st.s[3] > 0)
            for (s32 i = 0; i < N; i++) {
                s32 j = (i + 1) % N;
                fb_line_styled(c, (s32)px[i], (s32)py[i], (s32)px[j],
                               (s32)py[j], st.s[0], st.s[1], st.s[2],
                               st.s[3], st.dash);
            }
        break;
    }
    case 0x30: {                       /* GROUP (nested children)      */
        if (depth >= (s32)PGV_MAX_DEPTH)
            break;                     /* stack guard, carried over    */
        u32 nmem = pu32(p);
        for (u32 gi = 0; gi < nmem; gi++) {
            if (p->p + 7 > end || p->p + 7 > p->b.sz)
                break;
            if (render_object(c, p, depth + 1))
                break;
        }
        break;
    }
    default:
        p->p = end;                    /* unknown type: skip its frame */
        break;
    }
    p->p = end;                        /* every path: jump the frame   */
    if (c->ar)
        c->ar->cur = mark;             /* rewind the object's scratch  */
    c->objects_done++;
    return 0;
}

/* shared header parse: fills the info and returns the parsed facts */
static long pgv_parse_header(const u8 *b, u32 n, PGV_Info *out) {
    if (!out)
        return PGV_ERR_ARGS;
    pgv_memset(out, 0, sizeof(*out));
    if (!b || n < PGV_HDR_MIN || b[0] != 'P' || b[1] != 'G' ||
        b[2] != 'V' || b[3] != '1')
        return PGV_ERR_MAGIC;
    out->version = r16(b + 4);
    out->canvas_w = r32(b + 6);
    out->canvas_h = r32(b + 10);
    out->dpi = r16(b + 14);
    out->flags = b[17];
    out->flags2 = b[18];
    if (out->canvas_w == 0 || out->canvas_h == 0 ||
        out->canvas_w > PGV_MAX_DIM || out->canvas_h > PGV_MAX_DIM)
        return PGV_ERR_CANVAS;
    return 0;
}

long pgv_probe(const uint8_t *buf, uint32_t len) {
    return (buf && len >= 4 && buf[0] == 'P' && buf[1] == 'G' &&
            buf[2] == 'V' && buf[3] == '1')
               ? 1
               : 0;
}

long pgv_info(const uint8_t *buf, uint32_t len, PGV_Info *out) {
    long r = pgv_parse_header(buf, len, out);
    if (r)
        return r;
    u32 voff = r32(buf + 24);
    if ((out->flags & F_HAS_VECTOR) && voff > 0 && voff < len) {
        P p = { { buf, len }, voff };
        out->objects = pu32(&p);
        pu8(&p);                       /* unit                         */
        out->vec_comp = pu8(&p);
    }
    if (len >= 12 &&
        buf[len - 8] == 'E' && buf[len - 7] == 'N' &&
        buf[len - 6] == 'D' && buf[len - 5] == '_' &&
        buf[len - 4] == 'P' && buf[len - 3] == 'G' &&
        buf[len - 2] == 'V' && buf[len - 1] == '1')
        out->crc_ok = (pgv_crc32(buf, len - 12) == r32(buf + len - 12))
                          ? 1
                          : 0;
    return 0;
}

long pgv_render(const uint8_t *buf, uint32_t len, PGV_Arena *arena,
                uint8_t *dst_rgba, uint32_t w, uint32_t h,
                uint32_t bg_rgb, uint32_t opts) {
    (void)opts;
    if (!arena || !arena->base || arena->end < arena->base ||
        !dst_rgba || w == 0 || h == 0 || w > PGV_MAX_DIM ||
        h > PGV_MAX_DIM)
        return PGV_ERR_ARGS;           /* caller contract first         */
    PGV_Info hdr;
    long r = pgv_parse_header(buf, len, &hdr);
    if (r)
        return r;
    if (!(hdr.flags & F_HAS_VECTOR))
        return PGV_ERR_NOVEC;
    u32 voff = r32(buf + 24);
    if (voff == 0 || voff >= len)
        return PGV_ERR_NOVEC;
    P vp = { { buf, len }, voff };
    u32 nobj = pu32(&vp);
    pu8(&vp);                          /* unit                         */
    u8 comp = pu8(&vp);
    vp.p += 2;                         /* reserved                     */
    if (comp != 0)
        return PGV_ERR_COMP;           /* v2: bring a freestanding inflate */

    Ctx c;
    c.ar = arena;
    c.ar->cur = c.ar->base;            /* fresh scratch per file       */
    c.fb.w = w;
    c.fb.h = h;
    c.fb.px = dst_rgba;
    c.sx = (float)w / (float)hdr.canvas_w;
    if (!pgv_finite(c.sx) || c.sx <= 0.0f || c.sx > 64.0f)
        return PGV_ERR_CANVAS;
    c.ver = hdr.version;
    c.objects_done = 0;
    c.err = 0;
    pgv_memset(dst_rgba, 0, w * h * 4);
    fb_fill(&c.fb, 0, 0, (s32)w, (s32)h, (u8)(bg_rgb >> 16),
            (u8)(bg_rgb >> 8), (u8)bg_rgb, 255);

    for (u32 i = 0; i < nobj; i++) {
        if (vp.p + 7 > vp.b.sz)
            break;
        if (render_object(&c, &vp, 0))
            break;                     /* object frame lied: stop      */
        if (c.err)                     /* arena exhaustion: stop       */
            break;
    }
    return c.err ? c.err : (long)c.objects_done;
}
