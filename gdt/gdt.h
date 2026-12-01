/* gdt/gdt.h - kernel GDT with user segments and a TSS slot */
#ifndef TAVRIX_GDT_GDT_H
#define TAVRIX_GDT_GDT_H

#include <stdint.h>

/* selector values (gdt/gdt.c layout) */
#define GDT_KERNEL_CODE 0x08
#define GDT_KERNEL_DATA 0x10
#define GDT_USER_CODE   0x18
#define GDT_USER_DATA   0x20
#define GDT_TSS         0x28

void gdt_init(void);                 /* BSP: cpu 0 */
void gdt_init_cpu(uint32_t cpu);     /* BUG-030: per-CPU GDT+TSS, runs ON that core */
void gdt_set_kernel_stack(uint64_t rsp0); /* per-task ring3 entry stack  */
extern void gdt_load(const void *gdtr);   /* arch/x86-64/gdt.asm */
extern void tss_load(uint16_t sel);

#endif /* TAVRIX_GDT_GDT_H */
