/* cpu/cpu.c - CPU detection (vendor, family/model, feature bits, brand
 * string) plus per-core hardware state (SIMD saving, EFER.NXE).
 * The asm primitives live in arch/x86-64/cpu.asm.
 *
 * Portability fix, found while adopting the cpu skeleton's staged-detection
 * pattern: the extended CPUID space (0x80000001 LM/NX/..., 0x80000002..4
 * brand) must be probed by calling CPUID(0x80000000) itself - leaf 0's
 * standard max does NOT bound it on all vendors (Intel reports a small
 * standard max there, so the old `max_leaf >= 0x80000000` gate skipped
 * the whole extended block on Intel iron; it only ever worked on the AMD
 * models that report 0x80000008 from leaf 0). */
#include "cpu/cpu.h"
#include "kernel/string.h"

static cpu_info_t info;
static uint32_t   s_eax1[4];           /* leaf 1    snapshot             */
static uint32_t   s_eax7[4];           /* leaf 7.0  snapshot             */
static uint32_t   s_ext1[4];           /* 0x80000001 snapshot            */
static bool       s_have7;

#define MSR_EFER 0xC0000080u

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
        memcpy(s_eax1, r, sizeof(s_eax1));
        info.family     = (uint8_t)(((r[0] >> 8) & 0x0F) + ((r[0] >> 20) & 0xFF));
        info.model      = (uint8_t)(((r[0] >> 4) & 0x0F) | ((r[0] >> 12) & 0xF0));
        info.stepping   = (uint8_t)(r[0] & 0x0F);
        info.cache_line = (r[1] >> 8) & 0xFF;
        info.fpu        = (r[3] >> 0)  & 1;
        info.sep        = (r[3] >> 11) & 1;
        info.msr        = (r[3] >> 5)  & 1;
        info.mce        = (r[3] >> 7)  & 1;
        info.mca        = (r[3] >> 14) & 1;
        info.fxsr       = (r[3] >> 24) & 1;
        info.sse        = (r[3] >> 25) & 1;
        info.sse2       = (r[3] >> 26) & 1;
        info.sse3       = (r[2] >> 0)  & 1;
        info.ssse3      = (r[2] >> 9)  & 1;
        info.sse41      = (r[2] >> 19) & 1;
        info.sse42      = (r[2] >> 20) & 1;
        info.xsave      = (r[2] >> 26) & 1;
        info.osxsave    = (r[2] >> 27) & 1;
        info.x2apic     = (r[2] >> 21) & 1;
        info.avx        = (r[2] >> 28) & 1;
        info.rdrand     = (r[2] >> 30) & 1;
    }
    if (max_leaf >= 7) {
        cpu_cpuid(7, 0, r);
        memcpy(s_eax7, r, sizeof(s_eax7));
        s_have7 = true;
        info.avx2 = (r[1] >> 5) & 1;
    }

    /* extended space: probe 0x80000000 directly (see the header comment) */
    cpu_cpuid(0x80000000u, 0, r);
    uint32_t max_ext = r[0];
    if (max_ext >= 0x80000001u) {
        cpu_cpuid(0x80000001u, 0, r);
        memcpy(s_ext1, r, sizeof(s_ext1));
        info.lm64          = (r[3] >> 29) & 1;
        info.nx            = (r[3] >> 20) & 1;
        info.invariant_tsc = (r[3] >> 8) & 1;
    }
    if (max_ext >= 0x80000004u) {       /* brand string, 3 leaves       */
        uint32_t *b = (uint32_t *)info.brand;
        cpu_cpuid(0x80000002u, 0, b);
        cpu_cpuid(0x80000003u, 0, b + 4);
        cpu_cpuid(0x80000004u, 0, b + 8);
        info.brand[48] = 0;
        /* trim the leading blanks some vendors left-pad the brand with */
        char *p = info.brand;
        while (*p == ' ')
            p++;
        if (p != info.brand)
            memmove(info.brand, p, strlen(p) + 1);
    } else {
        memcpy(info.brand, "unknown", 8);
    }

    if (max_leaf >= 1) {
        cpu_cpuid(1, 0, r);
        info.cores = ((r[1] >> 16) & 0xFF);   /* logical CPUs */
        if (!info.cores)
            info.cores = 1;                   /* some models leave it zero */
    }
}

const cpu_info_t *cpu_info(void) { return &info; }

bool cpu_has(uint32_t leaf, uint32_t subleaf, uint8_t reg, uint8_t bit) {
    if (reg > 3 || bit >= 32)
        return false;
    const uint32_t *r;
    if (leaf == 1 && subleaf == 0)
        r = s_eax1;
    else if (leaf == 7 && subleaf == 0 && s_have7)
        r = s_eax7;
    else if (leaf == 0x80000001u && subleaf == 0)
        r = s_ext1;
    else
        return false;                   /* leaf not probed at init       */
    return (r[reg] >> bit) & 1;
}

/* ---- per-core hardware state (read-modify-write, idempotent) ---- */

uint32_t cpu_enable_simd(void) {
    if (!info.fpu || !info.fxsr || !info.sse || !info.sse2)
        return 0;                       /* cannot enable xsave'd state   */
    uint64_t cr0 = cpu_read_cr0();
    cr0 &= ~(1ull << 2);                /* EM off                        */
    cr0 |=  (1ull << 1);                /* MP on                         */
    cpu_write_cr0(cr0);
    uint64_t cr4 = cpu_read_cr4();
    cr4 |= (1ull << 9) | (1ull << 10);  /* OSFXSR + OSXMMEXCPT           */
    cpu_write_cr4(cr4);
    uint32_t on = 1;
    if (info.xsave && info.osxsave && info.avx) {
        cr4 = cpu_read_cr4();
        cr4 |= (1ull << 18);            /* OSXSAVE before XSETBV         */
        cpu_write_cr4(cr4);
        cpu_xsetbv(0, 0x7);             /* XCR0: x87 + SSE + AVX state   */
        on |= 2;
    }
    return on;
}

bool cpu_enable_nx(void) {
    if (!info.nx)
        return false;
    uint64_t efer = cpu_rdmsr(MSR_EFER);
    if (efer & (1ull << 11))
        return true;                    /* NXE already on                */
    cpu_wrmsr(MSR_EFER, efer | (1ull << 11));
    return true;
}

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
