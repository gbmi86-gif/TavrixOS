/* crypto/ed25519.c - Ed25519 over Curve25519, pure 64-bit integer
 * arithmetic (no FP), tuned for clarity over speed:
 *   - field: 5x51-bit limbs, unsigned __int128 products
 *   - inversion / sqrt: square-and-multiply ladders (no magic constants)
 *   - points: extended coordinates (X:Y:Z:T), unified add formulas
 *   - scalars: bit-by-bit modular reduction (L = 2^252 + 27742317...)
 * Curve: a = -1, d = -121665/121666 (computed at init, not hardcoded).
 */
#include "ed25519.h"
#include "sha512.h"
#include "kernel/string.h"

typedef struct { uint64_t v[5]; } fe;      /* radix 2^51 */
typedef struct { fe X, Y, Z, T; } ge_p3;

#define FE_MASK ((1ull << 51) - 1)

/* group order L = 2^252 + 27742317777372353535851937790883648493 (LE words) */
static const uint64_t L_WORDS[4] = {
    0x5812631A5CF5D3EDull, 0x14DEF9DEA2F79CD6ull, 0x0000000000000000ull, 1ull << 60
};
/* (p-5)/8 = 2^252-3 and p-2 exponents as LE byte arrays */
static const uint8_t EXP_INV[32] = {           /* p - 2 */
    0xeb,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x7f
};
static const uint8_t EXP_SQRT_M1[32] = {       /* 2^253 - 5 = (p-1)/4 */
    0xfb,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x1f
};

static const uint8_t EXP_P5_8[32] = {          /* (p-5)/8 = 2^252-3 */
    0xfd,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x0f
};

static fe fe_pow_exp(fe x, const uint8_t *exp, int bits);
static bool fe_equal_fe(fe a, fe b);

/* ---------------- 64-bit little-endian helpers ---------------- */

static uint64_t le64(const uint8_t *p) {
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
}

static void le64_put(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* ---------------- field arithmetic ---------------- */

static void fe_carry(fe *r) {
    for (int i = 0; i < 4; i++) {
        r->v[i + 1] += r->v[i] >> 51;
        r->v[i] &= FE_MASK;
    }
    uint64_t c = r->v[4] >> 51;          /* fold 2^255 -> 19 */
    r->v[4] &= FE_MASK;
    r->v[0] += c * 19;
    r->v[1] += r->v[0] >> 51;
    r->v[0] &= FE_MASK;
}

static fe fe_add(fe a, fe b) {
    fe r;
    for (int i = 0; i < 5; i++)
        r.v[i] = a.v[i] + b.v[i];
    fe_carry(&r);
    return r;
}

static fe fe_sub(fe a, fe b) {
    static const uint64_t two_p[5] = {
        (1ull << 52) - 38, (1ull << 52) - 2, (1ull << 52) - 2,
        (1ull << 52) - 2,  (1ull << 52) - 2
    };
    fe r;
    for (int i = 0; i < 5; i++)
        r.v[i] = a.v[i] + two_p[i] - b.v[i];
    fe_carry(&r);
    return r;
}

static fe fe_mul(fe a, fe b) {
    unsigned __int128 b0 = b.v[0], b1 = b.v[1], b2 = b.v[2], b3 = b.v[3], b4 = b.v[4];
    unsigned __int128 t[5];
    t[0] = (unsigned __int128)a.v[0] * b0
         + 19 * ((unsigned __int128)a.v[1] * b4 + (unsigned __int128)a.v[2] * b3
               + (unsigned __int128)a.v[3] * b2 + (unsigned __int128)a.v[4] * b1);
    t[1] = (unsigned __int128)a.v[0] * b1 + (unsigned __int128)a.v[1] * b0
         + 19 * ((unsigned __int128)a.v[2] * b4 + (unsigned __int128)a.v[3] * b3
               + (unsigned __int128)a.v[4] * b2);
    t[2] = (unsigned __int128)a.v[0] * b2 + (unsigned __int128)a.v[1] * b1
         + (unsigned __int128)a.v[2] * b0
         + 19 * ((unsigned __int128)a.v[3] * b4 + (unsigned __int128)a.v[4] * b3);
    t[3] = (unsigned __int128)a.v[0] * b3 + (unsigned __int128)a.v[1] * b2
         + (unsigned __int128)a.v[2] * b1 + (unsigned __int128)a.v[3] * b0
         + 19 * ((unsigned __int128)a.v[4] * b4);
    t[4] = (unsigned __int128)a.v[0] * b4 + (unsigned __int128)a.v[1] * b3
         + (unsigned __int128)a.v[2] * b2 + (unsigned __int128)a.v[3] * b1
         + (unsigned __int128)a.v[4] * b0;

    fe r;
    unsigned __int128 c;
    c = t[0] >> 51; r.v[0] = (uint64_t)t[0] & FE_MASK; t[1] += c;
    c = t[1] >> 51; r.v[1] = (uint64_t)t[1] & FE_MASK; t[2] += c;
    c = t[2] >> 51; r.v[2] = (uint64_t)t[2] & FE_MASK; t[3] += c;
    c = t[3] >> 51; r.v[3] = (uint64_t)t[3] & FE_MASK; t[4] += c;
    c = t[4] >> 51; r.v[4] = (uint64_t)t[4] & FE_MASK;
    r.v[0] += (uint64_t)c * 19;
    r.v[1] += r.v[0] >> 51;
    r.v[0] &= FE_MASK;
    return r;
}

static fe fe_sq(fe a) { return fe_mul(a, a); }

static fe fe_frombytes(const uint8_t s[32]) {
    uint64_t w0 = le64(s), w1 = le64(s + 8), w2 = le64(s + 16), w3 = le64(s + 24);
    w3 &= ~(1ull << 63);                 /* drop the sign bit */
    fe r;
    r.v[0] = w0 & FE_MASK;
    r.v[1] = (w0 >> 51 | w1 << 13) & FE_MASK;
    r.v[2] = (w1 >> 38 | w2 << 26) & FE_MASK;
    r.v[3] = (w2 >> 25 | w3 << 39) & FE_MASK;
    r.v[4] = (w3 >> 12) & FE_MASK;
    return r;
}

/* fully reduce to canonical little-endian bytes */
static void fe_tobytes(uint8_t out[32], fe a) {
    uint64_t t[5];
    memcpy(t, a.v, sizeof(t));
    for (int i = 0; i < 4; i++) {
        t[i + 1] += t[i] >> 51;
        t[i] &= FE_MASK;
    }
    uint64_t q = (t[0] + 19) >> 51;      /* conditional subtract p */
    q = (t[1] + q) >> 51;
    q = (t[2] + q) >> 51;
    q = (t[3] + q) >> 51;
    q = (t[4] + q) >> 51;
    t[0] += 19 * q;
    for (int i = 0; i < 4; i++) {
        t[i + 1] += t[i] >> 51;
        t[i] &= FE_MASK;
    }
    memset(out, 0, 32);
    for (int bit = 0; bit < 255; bit++) {
        int limb = bit / 51, off = bit % 51;
        if ((t[limb] >> off) & 1)
            out[bit >> 3] |= (uint8_t)(1 << (bit & 7));
    }
}

static fe fe_zero(void) { fe r = { { 0, 0, 0, 0, 0 } }; return r; }
static fe fe_one(void)  { fe r = { { 1, 0, 0, 0, 0 } }; return r; }
static fe fe_small(uint64_t x) { fe r = { { x, 0, 0, 0, 0 } }; return r; }
static fe fe_neg(fe a)  { return fe_sub(fe_zero(), a); }

/* x^(p-2) via the byte exponent ladder */
static fe fe_invert(fe z) { return fe_pow_exp(z, EXP_INV, 255); }

/* generic square-and-multiply, MSB first over `bits` low bits */
static fe fe_pow_exp(fe x, const uint8_t *exp, int bits) {
    fe r = fe_one();
    bool started = false;
    for (int i = bits - 1; i >= 0; i--) {
        if (started)
            r = fe_sq(r);
        if ((exp[i >> 3] >> (i & 7)) & 1) {
            if (started)
                r = fe_mul(r, x);
            else {
                r = x;
                started = true;
            }
        }
    }
    return r;
}

static bool fe_iszero(fe a) {
    uint8_t b[32];
    fe_tobytes(b, a);
    static const uint8_t zero[32] = { 0 };
    return memcmp(b, zero, 32) == 0;
}

/* ---------------- curve constants (computed once) ---------------- */

static fe  C_d, C_d2, C_sqrtm1;
static ge_p3 C_base;
static bool C_ready;

static ge_p3 ge_decompress_raw(const uint8_t s[32]);   /* fwd decl */

static void ed25519_constants_init(void) {
    uint8_t buf[32];
    memset(buf, 0, 32);
    buf[0] = 0x41; buf[1] = 0xDB; buf[2] = 0x01;      /* 121665 = 0x1DB41 */
    fe num = fe_frombytes(buf);
    memset(buf, 0, 32);
    buf[0] = 0x42; buf[1] = 0xDB; buf[2] = 0x01;      /* 121666 = 0x1DB42 */
    fe di  = fe_invert(fe_frombytes(buf));
    C_d  = fe_neg(fe_mul(num, di));                   /* d = -121665/121666 */
    C_d2 = fe_add(C_d, C_d);                          /* 2d */

    C_sqrtm1 = fe_pow_exp(fe_small(2), EXP_SQRT_M1, 253);   /* 2^((p-1)/4) */

    /* base point: y = 4/5, x recovered (even parity) */
    fe y = fe_mul(fe_small(4), fe_invert(fe_small(5)));
    fe_tobytes(buf, y);
    C_base = ge_decompress_raw(buf);
    C_ready = true;
}

/* ---------------- group operations (extended coords) ---------------- */

static ge_p3 ge_neutral(void) {
    ge_p3 r;
    r.X = fe_zero();
    r.Y = fe_one();
    r.Z = fe_one();
    r.T = fe_zero();
    return r;
}

/* extended-coordinate addition (derived from the affine law:
 * x3 = E/(D+C), y3 = AB/(D-C) with E = X1Y2+X2Y1, AB = X1X2+Y1Y2,
 * D = Z1Z2, C = d*T1*T2). Verified numerically with random Z. */
static ge_p3 ge_add(ge_p3 p, ge_p3 q) {
    fe A = fe_mul(p.X, q.X);
    fe B = fe_mul(p.Y, q.Y);
    fe C = fe_mul(p.T, fe_mul(C_d, q.T));
    fe D = fe_mul(p.Z, q.Z);
    fe E = fe_add(fe_mul(p.X, q.Y), fe_mul(q.X, p.Y));
    fe F = fe_sub(D, C);
    fe G = fe_add(D, C);
    fe AB = fe_add(A, B);
    ge_p3 r;
    r.X = fe_mul(E, F);
    r.Y = fe_mul(AB, G);
    r.Z = fe_mul(F, G);
    r.T = fe_mul(E, AB);
    return r;
}

/* doubling: the addition law above is unified (handles P == P), so
 * doubling is just P + P through the same verified formula */
static ge_p3 ge_dbl(ge_p3 p) {
    return ge_add(p, p);
}

/* serialize a projective point: y with the x parity bit on top */
static void ge_tobytes(uint8_t out[32], ge_p3 p) {
    fe recip = fe_invert(p.Z);
    fe x = fe_mul(p.X, recip);
    fe y = fe_mul(p.Y, recip);
    fe_tobytes(out, y);
    uint8_t xb[32];
    fe_tobytes(xb, x);
    out[31] |= (uint8_t)((xb[0] & 1) << 7);
}

static bool ge_equal(ge_p3 a, ge_p3 b) {
    uint8_t ab[32], bb[32];
    ge_tobytes(ab, a);
    ge_tobytes(bb, b);
    return memcmp(ab, bb, 32) == 0;
}

/* point decompression; returns identity on failure (caller checks flag) */
static ge_p3 ge_decompress_raw(const uint8_t s[32]) {
    ge_p3 bad;
    bad.X = fe_zero();
    bad.Y = fe_one();
    bad.Z = fe_one();
    bad.T = fe_zero();

    /* canonical encoding: re-encode the y value and compare (sign aside) */
    fe y = fe_frombytes(s);
    uint8_t yb[32];
    fe_tobytes(yb, y);
    for (int i = 0; i < 31; i++)
        if (yb[i] != s[i])
            return bad;
    if ((yb[31] & 0x7F) != (s[31] & 0x7F))
        return bad;
    bool sign = (s[31] >> 7) & 1;

    fe yy = fe_sq(y);
    fe u  = fe_sub(yy, fe_one());
    fe v  = fe_add(fe_mul(C_d, yy), fe_one());
    fe v3 = fe_mul(v, fe_sq(v));
    fe v7 = fe_mul(v3, fe_mul(v3, v));
    fe uv7 = fe_mul(u, v7);

    /* x = u * v^3 * (u * v^7)^((p-5)/8) */
    fe x = fe_mul(fe_mul(u, v3), fe_pow_exp(uv7, EXP_P5_8, 253));

    fe check = fe_mul(v, fe_sq(x));
    if (!fe_equal_fe(check, u)) {
        if (fe_equal_fe(check, fe_neg(u)))
            x = fe_mul(x, C_sqrtm1);
        else
            return bad;                    /* not a curve point */
    }
    if (fe_iszero(x) && sign)
        return bad;                        /* x=0 requires sign bit 0 */

    uint8_t xb[32];
    fe_tobytes(xb, x);
    if (((xb[0] & 1) ? 1 : 0) != sign)
        x = fe_neg(x);

    ge_p3 r;
    r.X = x;
    r.Y = y;
    r.Z = fe_one();
    r.T = fe_mul(x, y);
    return r;
}

static bool fe_equal_fe(fe a, fe b) {
    uint8_t ab[32], bb[32];
    fe_tobytes(ab, a);
    fe_tobytes(bb, b);
    return memcmp(ab, bb, 32) == 0;
}

/* generic scalar multiplication, MSB-first double-and-add ladder */
static ge_p3 ge_scalarmult(const uint8_t scalar[32], ge_p3 p) {
    ge_p3 acc = ge_neutral();
    bool started = false;
    for (int i = 254; i >= 0; i--) {
        if (started)
            acc = ge_dbl(acc);
        if ((scalar[i >> 3] >> (i & 7)) & 1) {
            if (started)
                acc = ge_add(acc, p);
            else {
                acc = p;                 /* first set bit */
                started = true;
            }
        }
    }
    return acc;
}

static ge_p3 ge_scalarmult_base(const uint8_t scalar[32]) {
    return ge_scalarmult(scalar, C_base);
}

/* ---------------- scalar arithmetic mod L (4x64 words) ---------------- */

typedef struct { uint64_t w[4]; } sc_t;

static void sc_from_bytes(sc_t *s, const uint8_t b[32]) {
    s->w[0] = le64(b);
    s->w[1] = le64(b + 8);
    s->w[2] = le64(b + 16);
    s->w[3] = le64(b + 24);
}

static void sc_to_bytes(uint8_t out[32], const sc_t *s) {
    le64_put(out, s->w[0]);
    le64_put(out + 8, s->w[1]);
    le64_put(out + 16, s->w[2]);
    le64_put(out + 24, s->w[3]);
}

/* 0 if a == L-range boundary: returns 1 when a >= L */
static int sc_geq_l(const sc_t *a) {
    for (int i = 3; i >= 0; i--) {
        if (a->w[i] > L_WORDS[i])
            return 1;
        if (a->w[i] < L_WORDS[i])
            return 0;
    }
    return 1;                              /* equal to L */
}

static void sc_sub_l(sc_t *a) {
    uint64_t borrow = 0;
    for (int i = 0; i < 4; i++) {
        unsigned __int128 d = (unsigned __int128)a->w[i] - L_WORDS[i] - borrow;
        a->w[i] = (uint64_t)d;
        borrow = (d >> 64) & 1;
    }
}

static void sc_add(sc_t *a, const sc_t *b) {
    uint64_t carry = 0;
    for (int i = 0; i < 4; i++) {
        unsigned __int128 t = (unsigned __int128)a->w[i] + b->w[i] + carry;
        a->w[i] = (uint64_t)t;
        carry = (uint64_t)(t >> 64);
    }
}

static void sc_shl1_add_bit(sc_t *a, uint64_t bit) {
    for (int i = 3; i > 0; i--)
        a->w[i] = (a->w[i] << 1) | (a->w[i - 1] >> 63);
    a->w[0] = (a->w[0] << 1) | (bit & 1);
}

/* reduce a 512-bit (64-byte LE) value mod L */
static void sc_reduce64(uint8_t out[32], const uint8_t in[64]) {
    sc_t r = { { 0, 0, 0, 0 } };
    for (int i = 511; i >= 0; i--) {
        uint64_t bit = (in[i >> 3] >> (i & 7)) & 1;
        sc_shl1_add_bit(&r, bit);
        if (sc_geq_l(&r))
            sc_sub_l(&r);
    }
    sc_to_bytes(out, &r);
}

/* out = a * b + c (mod L) */
static void sc_muladd(uint8_t out[32], const uint8_t a[32],
                      const uint8_t b[32], const uint8_t c[32]) {
    sc_t acc = { { 0, 0, 0, 0 } };
    sc_t bb;
    sc_from_bytes(&bb, b);
    for (int i = 254; i >= 0; i--) {
        uint64_t bit = (a[i >> 3] >> (i & 7)) & 1;
        sc_shl1_add_bit(&acc, 0);
        if (bit)
            sc_add(&acc, &bb);
        while (sc_geq_l(&acc))
            sc_sub_l(&acc);
    }
    sc_t cc;
    sc_from_bytes(&cc, c);
    sc_add(&acc, &cc);
    while (sc_geq_l(&acc))
        sc_sub_l(&acc);
    sc_to_bytes(out, &acc);
}

/* S < L canonical check */
static bool sc_is_canonical(const uint8_t s[32]) {
    sc_t t;
    sc_from_bytes(&t, s);
    return !sc_geq_l(&t);
}

/* ---------------- public API ---------------- */

void ed25519_public_key(uint8_t pub[ED25519_PUB_SIZE],
                        const uint8_t seed[ED25519_SEED_SIZE]) {
    if (!C_ready)
        ed25519_constants_init();
    uint8_t h[SHA512_DIGEST_SIZE];
    sha512(seed, 32, h);
    uint8_t a[32];
    memcpy(a, h, 32);
    a[0]  &= 248;
    a[31] &= 63;
    a[31] |= 64;
    ge_p3 A = ge_scalarmult_base(a);
    ge_tobytes(pub, A);
}

void ed25519_sign(uint8_t sig[ED25519_SIG_SIZE],
                  const uint8_t seed[ED25519_SEED_SIZE],
                  const void *msg, size_t msg_len) {
    if (!C_ready)
        ed25519_constants_init();

    uint8_t h[SHA512_DIGEST_SIZE];
    sha512(seed, 32, h);
    uint8_t a[32], prefix[32];
    memcpy(a, h, 32);
    memcpy(prefix, h + 32, 32);
    a[0]  &= 248;
    a[31] &= 63;
    a[31] |= 64;

    ge_p3 A = ge_scalarmult_base(a);
    uint8_t pub[32];
    ge_tobytes(pub, A);

    /* r = H(prefix || M) mod L */
    sha512_ctx hc;
    sha512_init(&hc);
    sha512_update(&hc, prefix, 32);
    sha512_update(&hc, msg, msg_len);
    uint8_t rb[SHA512_DIGEST_SIZE];
    sha512_final(&hc, rb);
    uint8_t r[32];
    sc_reduce64(r, rb);

    ge_p3 R = ge_scalarmult_base(r);
    ge_tobytes(sig, R);                    /* first half = R */

    /* k = H(R || A || M) mod L */
    sha512_init(&hc);
    sha512_update(&hc, sig, 32);
    sha512_update(&hc, pub, 32);
    sha512_update(&hc, msg, msg_len);
    sha512_final(&hc, rb);
    uint8_t k[32];
    sc_reduce64(k, rb);

    /* S = (r + k * a) mod L */
    sc_muladd(sig + 32, k, a, r);
}

bool ed25519_verify(const uint8_t pub[ED25519_PUB_SIZE],
                    const void *msg, size_t msg_len,
                    const uint8_t sig[ED25519_SIG_SIZE]) {
    if (!C_ready)
        ed25519_constants_init();

    const uint8_t *Rb = sig;
    const uint8_t *Sb = sig + 32;
    if (!sc_is_canonical(Sb))
        return false;

    ge_p3 A = ge_decompress_raw(pub);
    ge_p3 R = ge_decompress_raw(Rb);
    /* invalid points collapse to identity; detect via re-encoding check */
    uint8_t tmp[32];
    ge_tobytes(tmp, A);
    for (int i = 0; i < 32; i++)
        if (tmp[i] != pub[i])
            return false;
    ge_tobytes(tmp, R);
    for (int i = 0; i < 32; i++)
        if (tmp[i] != Rb[i])
            return false;

    sha512_ctx hc;
    sha512_init(&hc);
    sha512_update(&hc, Rb, 32);
    sha512_update(&hc, pub, 32);
    sha512_update(&hc, msg, msg_len);
    uint8_t rb[SHA512_DIGEST_SIZE];
    sha512_final(&hc, rb);
    uint8_t k[32];
    sc_reduce64(k, rb);

    /* check [S]B == R + [k]A */
    ge_p3 lhs = ge_scalarmult_base(Sb);
    ge_p3 ka  = ge_scalarmult(k, A);
    ge_p3 rhs = ge_add(R, ka);
    return ge_equal(lhs, rhs);
}
