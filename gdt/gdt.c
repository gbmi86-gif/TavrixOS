/* gdt/gdt.c - kernel GDT: kernel code/data, user code/data (ring 3,
 * prepared for the future Terminal) and a 16-byte TSS descriptor so
 * ring-3 interrupts can be added without a redesign.
 */
#include "gdt/gdt.h"
#include <stddef.h>

/* 7 slots: null, kcode, kdata, ucode, udata, TSS (occupies slots 5+6) */
static uint64_t gdt[7];

typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) gdtr_t;

static gdtr_t gdtr;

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

static tss_t tss;

void gdt_set_kernel_stack(uint64_t rsp0) {
    tss.rsp0 = rsp0;                    /* ring 3 -> 0 stack switch target */
}

void gdt_init(void) {
    gdt[0] = 0;
    gdt[1] = 0x00AF9A000000FFFFULL;   /* 0x08 kernel code, L=1 */
    gdt[2] = 0x00CF92000000FFFFULL;   /* 0x10 kernel data      */
    gdt[3] = 0x00AFFA000000FFFFULL;   /* 0x18 user code, DPL3  */
    gdt[4] = 0x00FFF2000000FFFFULL;   /* 0x20 user data, DPL3  */

    uint64_t tb = (uint64_t)(uintptr_t)&tss;
    uint64_t tl = (uint64_t)(sizeof(tss) - 1);

    tss.rsp0 = (uint64_t)(uintptr_t)kernel_stack_top;
    tss.io_bitmap_offset = sizeof(tss);

    /* 16-byte long-mode system descriptor (correct byte layout):
     * q0 = limit[0..15] | base[0..15]<<16 | base[16..23]<<32
     *      | access<<40 | base[24..31]<<56
     * q1 = base[32..63]; access 0x89 = present, 64-bit TSS available */
    gdt[5] = (tl & 0xFFFF)
           | ((tb & 0xFFFF) << 16)
           | (((tb >> 16) & 0xFF) << 32)
           | (0x89ULL << 40)
           | (((tb >> 24) & 0xFF) << 56);
    gdt[6] = tb >> 32;

    gdtr.limit = (uint16_t)(sizeof(gdt) - 1);
    gdtr.base  = (uint64_t)(uintptr_t)gdt;

    gdt_load(&gdtr);
    tss_load(GDT_TSS);
}
