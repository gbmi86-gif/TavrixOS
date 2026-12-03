/* cpu/cpu.h - CPU identification and low-level primitives */
#ifndef TAVRIX_CPU_CPU_H
#define TAVRIX_CPU_CPU_H

#include <stdint.h>
#include <stdbool.h>

/* asm primitives (arch/x86-64/cpu.asm) */
void     cpu_halt(void) __attribute__((noreturn));
void     cpu_relax(void);
void     cpu_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t out[4]);
uint64_t cpu_rdmsr(uint32_t msr);
void     cpu_wrmsr(uint32_t msr, uint64_t value);
uint64_t cpu_read_flags(void);
void     cpu_inv_page(uint64_t vaddr);
uint64_t cpu_read_cr3(void);
void     cpu_write_cr3(uint64_t v);
uint64_t cpu_read_cr2(void);
uint64_t cpu_read_cr0(void);
void     cpu_write_cr0(uint64_t v);
uint64_t cpu_read_cr4(void);
void     cpu_write_cr4(uint64_t v);
void     cpu_xsetbv(uint32_t xcr, uint64_t value);

/* C-side helpers */
/* BUG-061: sti/cli/hlt are compiler barriers too - an interrupt can run
 * arbitrary code between them, so callers must re-read shared state
 * after a hlt() park (the smp ap_hook race hung on exactly this) */
static inline void cli(void) { __asm__ volatile("cli" ::: "memory"); }
static inline void sti(void) { __asm__ volatile("sti" ::: "memory"); }
static inline void hlt(void) { __asm__ volatile("hlt" ::: "memory"); }

typedef struct {
    char     vendor[13];
    char     brand[49];               /* CPUID 0x80000002..4, or "unknown" */
    uint8_t  family, model, stepping;
    uint32_t cores;                 /* logical processors */
    uint32_t cache_line;            /* CLFLUSH line size */
    bool     fpu, fxsr, msr, mce, mca, sep, nx;
    bool     sse, sse2, sse3, ssse3, sse41, sse42;
    bool     avx, avx2, xsave, osxsave;
    bool     x2apic, rdrand, lm64, invariant_tsc;
} cpu_info_t;

void cpu_init(void);                 /* fill cpu_info via CPUID */
const cpu_info_t *cpu_info(void);
const char *cpu_features_str(void);  /* compact feature summary */

/* generic guarded feature query (leaf/subleaf/register/bit against the
 * init-time CPUID snapshots): bounds-checked, unsupported leaves and
 * subleaves report false instead of reading garbage */
bool cpu_has(uint32_t leaf, uint32_t subleaf, uint8_t reg, uint8_t bit);

/* per-core hardware state, called from a thread context with interrupts
 * on. cpu_enable_simd turns on CR0.MP + CR4.OSFXSR/OSXMMEXCPT (and
 * CR4.OSXSAVE + XCR0 x87/SSE/AVX when the cpu supports XSAVE) and
 * returns the enabled mask: bit0 = sse/sse2 state, bit1 = avx state.
 * cpu_enable_nx sets EFER.NXE when the cpu has the NX bit. Both are
 * idempotent read-modify-writes - safe to call on every core. */
uint32_t cpu_enable_simd(void);
bool     cpu_enable_nx(void);

#endif /* TAVRIX_CPU_CPU_H */
