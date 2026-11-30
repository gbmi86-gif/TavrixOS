/* io/interrupts.h - legacy 8259 PIC management and IRQ dispatch table */
#ifndef TAVRIX_IO_INTERRUPTS_H
#define TAVRIX_IO_INTERRUPTS_H

#include <stdint.h>

#define PIC1_CMD   0x20
#define PIC1_DATA  0x21
#define PIC2_CMD   0xA0
#define PIC2_DATA  0xA1
#define PIC_EOI    0x20

#define IRQ_BASE   32            /* remapped vectors 0x20..0x2F */
#define IRQ_COUNT  16

typedef void (*irq_handler_t)(void);

void pic_remap(int base1, int base2);
void pic_send_eoi(int irq);
void irq_set_mask(int irq);
void irq_clear_mask(int irq);
void irq_register(int irq, irq_handler_t h);   /* NULL = unregister */
void irq_disable_all(void);
void interrupts_init(void);                    /* remap + mask + stubs */
void irq_dispatch(int vector);                 /* called from idt/idt.c */

/* keyboard hook (io/io.c implements it, IRQ1 calls it) */
void kbd_irq_handler(void);

#endif /* TAVRIX_IO_INTERRUPTS_H */
