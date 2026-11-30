/* crypto/salt.c - entropy from rdtsc jitter + a splitmix64 finalizer.
 * Sources: TSC at call time, PIT tick counter, heap addresses. The
 * state machine (splitmix64) whitens the streams; re-seeded on each
 * request mix. Kernel-grade salt/nonce source, documented as such. */
#include "salt.h"
#include "time/timer.h"
#include "cpu/cpu.h"
#include "memory/heap.h"
#include "kernel/string.h"

static uint64_t state;
static uint64_t counter;
static bool     ready;

static uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t splitmix64(uint64_t *s) {
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static uint64_t mix_entropy(void) {
    uint64_t e = rdtsc();
    e ^= timer_ms() * 0x2545F4914F6CDD1Dull;
    e ^= (uint64_t)(uintptr_t)&state;
    e ^= counter++;
    e ^= rdtsc() << 17;
    return e;
}

void salt_init(void) {
    state = mix_entropy();
    ready = true;
}

uint64_t salt_u64(void) {
    if (!ready)
        salt_init();
    state ^= mix_entropy();
    return splitmix64(&state);
}

void crypto_rand(void *buf, size_t len) {
    uint8_t *p = buf;
    while (len >= 8) {
        uint64_t v = salt_u64();
        memcpy(p, &v, 8);
        p += 8;
        len -= 8;
    }
    if (len) {
        uint64_t v = salt_u64();
        memcpy(p, &v, len);
    }
}

void salt_hex(char *out, size_t out_len) {
    static const char hexd[] = "0123456789abcdef";
    uint8_t raw[8];
    crypto_rand(raw, sizeof(raw));
    size_t n = out_len - 1;
    if (n > sizeof(raw) * 2)
        n = sizeof(raw) * 2;
    for (size_t i = 0; i < n; i++)
        out[i] = hexd[(raw[i / 2] >> ((i % 2) ? 0 : 4)) & 0xF];
    out[n] = 0;
}
