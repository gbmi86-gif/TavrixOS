/* idt/idt.h - interrupt descriptor table + exception dispatch */
#ifndef TAVRIX_IDT_IDT_H
#define TAVRIX_IDT_IDT_H

#include <stdint.h>

/* CPU exception vectors 0..31, remapped IRQs 32..47 */
#define IRQ_VECTOR_BASE 32

/* Register frame pushed by arch/x86-64/isr.asm; isr_dispatch() receives it */
typedef struct isr_frame {
    uint64_t es, ds;
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss;
} isr_frame_t;

typedef void (*int_handler_t)(isr_frame_t *f);

void idt_init(void);                 /* build 256-gate IDT + load */
void idt_ap_attach(void);            /* AP side: load shared IDT into its IDTR */
extern void idt_load(const void *idtr);   /* arch/x86-64/idt.asm */
void isr_dispatch(isr_frame_t *f);   /* called from isr.asm */

/* register a handler for any vector (exceptions or IRQs); NULL removes */
void idt_register_handler(int vector, int_handler_t h);

extern const void *const isr_stub_table[48]; /* from isr.asm */

#endif /* TAVRIX_IDT_IDT_H */
