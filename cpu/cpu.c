/* cpu/cpu.c - CPU detection (vendor, family/model, feature bits).
 * The asm primitives live in arch/x86-64/cpu.asm.
 */
#include "cpu/cpu.h"
#include "kernel/string.h"

static cpu_info_t info;

void cpu_init(void) {
    uint32_t r[4];
    memset(&info, 0, sizeof(info));

    cpu_cpuid(0, 0, r);
    uint32_t max_leaf = r[0];
    memcpy(info.vendor, &r[1], 4);
    memcpy(info.vendor + 4, &r[3], 4);
    memcpy(info.vendor + 8, &r[2], 4);
    info.vendor[12] = 0;

    if (max_leaf >= 1) {
        cpu_cpuid(1, 0, r);
        info.family     = (uint8_t)(((r[0] >> 8) & 0x0F) + ((r[0] >> 20) & 0xFF));
        info.model      = (uint8_t)(((r[0] >> 4) & 0x0F) | ((r[0] >> 12) & 0xF0));
        info.stepping   = (uint8_t)(r[0] & 0x0F);
        info.cache_line = (r[1] >> 8) & 0xFF;
        info.sse        = (r[3] >> 25) & 1;
        info.sse2       = (r[3] >> 26) & 1;
        info.sse3       = (r[2] >> 0)  & 1;
        info.ssse3      = (r[2] >> 9)  & 1;
        info.sse41      = (r[2] >> 19) & 1;
        info.sse42      = (r[2] >> 20) & 1;
        info.x2apic     = (r[2] >> 21) & 1;
        info.avx        = (r[2] >> 28) & 1;
        info.rdrand     = (r[2] >> 30) & 1;
    }
    if (max_leaf >= 0x80000000u) {
        cpu_cpuid(0x80000000u, 0, r);
        if (r[0] >= 0x80000001u) {
            cpu_cpuid(0x80000001u, 0, r);
            info.lm64          = (r[3] >> 29) & 1;
            info.invariant_tsc = (r[3] >> 8) & 1;
        }
    }
    if (max_leaf >= 7) {
        cpu_cpuid(7, 0, r);
        info.avx2 = (r[1] >> 5) & 1;
    }
    if (max_leaf >= 1) {
        cpu_cpuid(1, 0, r);
        info.cores = ((r[1] >> 16) & 0xFF);   /* logical CPUs */
        if (!info.cores)
            info.cores = 1;                   /* some models leave it zero */
    }
}

const cpu_info_t *cpu_info(void) { return &info; }

const char *cpu_features_str(void) {
    static char buf[128];
    char *p = buf;
    const char *sep = "";
    struct { const char *name; bool on; } fl[] = {
        { "sse", info.sse },       { "sse2", info.sse2 },
        { "sse4.1", info.sse41 },  { "sse4.2", info.sse42 },
        { "avx", info.avx },       { "avx2", info.avx2 },
        { "x2apic", info.x2apic }, { "rdrand", info.rdrand },
        { "inv-tsc", info.invariant_tsc },
    };
    buf[0] = 0;
    for (size_t i = 0; i < sizeof(fl) / sizeof(fl[0]); i++) {
        if (fl[i].on) {
            while (*sep)
                *p++ = *sep++;
            const char *n = fl[i].name;
            while (*n)
                *p++ = *n++;
            sep = " ";
        }
    }
    *p = 0;
    return buf;
}
