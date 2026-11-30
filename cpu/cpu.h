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

/* C-side helpers */
static inline void cli(void) { __asm__ volatile("cli"); }
static inline void sti(void) { __asm__ volatile("sti"); }
static inline void hlt(void) { __asm__ volatile("hlt"); }

typedef struct {
    char     vendor[13];
    uint8_t  family, model, stepping;
    uint32_t cores;                 /* logical processors */
    uint32_t cache_line;            /* CLFLUSH line size */
    bool     sse, sse2, sse3, ssse3, sse41, sse42;
    bool     avx, avx2;
    bool     x2apic, rdrand, lm64, invariant_tsc;
} cpu_info_t;

void cpu_init(void);                 /* fill cpu_info via CPUID */
const cpu_info_t *cpu_info(void);
const char *cpu_features_str(void);  /* compact feature summary */

#endif /* TAVRIX_CPU_CPU_H */
