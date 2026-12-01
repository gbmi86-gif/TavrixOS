/* gdt/gdt.c - kernel GDT: kernel code/data, user code/data (ring 3,
 * prepared for the future Terminal) and a 16-byte TSS descriptor so
 * ring-3 interrupts can be added without a redesign.
 */
#include "gdt/gdt.h"
#include <stddef.h>

#define GDT_CPU_MAX 8

/* 7 slots per core: null, kcode, kdata, ucode, udata, TSS (slots 5+6).
 * BUG-030: one shared TSS meant ring-3 tasks could only ever run on the
 * core that owned it - and every thread is created cpu_pin=-1, so an AP
 * adopting a user task had NO valid rsp0: the first int 0x80 from ring 3
 * pushed its frame wherever the stale descriptor pointed and the kernel
 * jumped into garbage (rip=0x3, cs=8, IF=0, cr3=<task's AS>).
 * Each core now loads its own GDT with its own TSS. */
static uint64_t gdt[GDT_CPU_MAX][7];

typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) gdtr_t;

static gdtr_t gdtr[GDT_CPU_MAX];

/* defined in kernel/kernel.c (top of the kernel boot stack) */
extern uint8_t *kernel_stack_top;

/* TSS: only RSP0 matters (kernel stack used for interrupts from ring 3) */
typedef struct {
    uint32_t reserved0;
    uint64_t rsp0, rsp1, rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint32_t reserved2;
    uint16_t reserved3;
    uint16_t io_bitmap_offset;
} __attribute__((packed)) tss_t;

static tss_t tss[GDT_CPU_MAX];

/* smp/smp.c: this core's position in the MADT CPU list (0 pre-ACPI) */
extern uint32_t smp_cpu_index(void);

void gdt_set_kernel_stack(uint64_t rsp0) {
    uint32_t c = smp_cpu_index();       /* ring 3 -> 0 stack switch target */
    if (c < GDT_CPU_MAX)
        tss[c].rsp0 = rsp0;
}

/* Builds cpu's GDT+TSS and loads them ON the calling core. Selector
 * values are identical across cores (0x08..0x28) so no segment reloads
 * beyond tss_load are needed. */
void gdt_init_cpu(uint32_t cpu) {
    if (cpu >= GDT_CPU_MAX)
        cpu = 0;
    uint64_t *g = gdt[cpu];
    g[0] = 0;
    g[1] = 0x00AF9A000000FFFFULL;   /* 0x08 kernel code, L=1 */
    g[2] = 0x00CF92000000FFFFULL;   /* 0x10 kernel data      */
    g[3] = 0x00AFFA000000FFFFULL;   /* 0x18 user code, DPL3  */
    g[4] = 0x00FFF2000000FFFFULL;   /* 0x20 user data, DPL3  */

    tss_t *ts = &tss[cpu];
    uint64_t tb = (uint64_t)(uintptr_t)ts;
    uint64_t tl = (uint64_t)(sizeof(tss_t) - 1);

    if (cpu == 0)
        ts->rsp0 = (uint64_t)(uintptr_t)kernel_stack_top;
    ts->io_bitmap_offset = sizeof(tss_t);

    /* 16-byte long-mode system descriptor (correct byte layout):
     * q0 = limit[0..15] | base[0..15]<<16 | base[16..23]<<32
     *      | access<<40 | base[24..31]<<56
     * q1 = base[32..63]; access 0x89 = present, 64-bit TSS available */
    g[5] = (tl & 0xFFFF)
           | ((tb & 0xFFFF) << 16)
           | (((tb >> 16) & 0xFF) << 32)
           | (0x89ULL << 40)
           | (((tb >> 24) & 0xFF) << 56);
    g[6] = tb >> 32;

    gdtr[cpu].limit = (uint16_t)(sizeof(gdt[cpu]) - 1);
    gdtr[cpu].base  = (uint64_t)(uintptr_t)g;

    gdt_load(&gdtr[cpu]);
    tss_load(GDT_TSS);
}

void gdt_init(void) {
    gdt_init_cpu(0);
}
