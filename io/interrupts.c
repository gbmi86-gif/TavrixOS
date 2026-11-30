/* io/interrupts.c - 8259 PIC remap/masking and IRQ dispatch table.
 * The PIT (IRQ0) and keyboard (IRQ1) register handlers from their own
 * modules; spurious IRQ7/IRQ15 are detected per the 8259 datasheet.
 */
#include "io/interrupts.h"
#include "io/io.h"
#include "apic/apic.h"
#include "kprintf.h"

static irq_handler_t handlers[IRQ_COUNT];

void pic_remap(int base1, int base2) {
    uint8_t m1 = inb(PIC1_DATA), m2 = inb(PIC2_DATA);

    outb(PIC1_CMD, 0x11); io_wait();      /* ICW1: init, cascade        */
    outb(PIC2_CMD, 0x11); io_wait();
    outb(PIC1_DATA, base1); io_wait();    /* ICW2: vector offsets       */
    outb(PIC2_DATA, base2); io_wait();
    outb(PIC1_DATA, 0x04); io_wait();     /* ICW3: slave on IRQ2        */
    outb(PIC2_DATA, 0x02); io_wait();
    outb(PIC1_DATA, 0x01); io_wait();     /* ICW4: 8086 mode            */
    outb(PIC2_DATA, 0x01); io_wait();
    outb(PIC1_DATA, m1); io_wait();       /* restore masks              */
    outb(PIC2_DATA, m2); io_wait();
}

void pic_send_eoi(int irq) {
    if (irq >= 8)
        outb(PIC2_CMD, PIC_EOI);
    outb(PIC1_CMD, PIC_EOI);
}

void irq_set_mask(int irq) {
    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;
    int bit = irq & 7;
    outb(port, (uint8_t)(inb(port) | (1 << bit)));
}

void irq_clear_mask(int irq) {
    uint16_t port = (irq < 8) ? PIC1_DATA : PIC2_DATA;
    int bit = irq & 7;
    outb(port, (uint8_t)(inb(port) & ~(1 << bit)));
}

void irq_register(int irq, irq_handler_t h) {
    if (irq >= 0 && irq < IRQ_COUNT)
        handlers[irq] = h;
}

void irq_disable_all(void) {
    outb(PIC1_DATA, 0xFF);
    outb(PIC2_DATA, 0xFF);
}

void interrupts_init(void) {
    for (int i = 0; i < IRQ_COUNT; i++)
        handlers[i] = 0;
    pic_remap(IRQ_BASE, IRQ_BASE + 8);
    irq_disable_all();                    /* unmasked one by one on demand */
}

/* called by idt/idt.c for vectors 0x20..0x2F */
void irq_dispatch(int vector) {
    int irq = vector - IRQ_BASE;
    if (irq < 0 || irq >= IRQ_COUNT)
        return;

    /* spurious IRQ detection only applies while the 8259 owns the lines */
    if (!apic_active() && (irq == 7 || irq == 15)) {
        uint16_t port = (irq == 7) ? PIC1_CMD : PIC2_CMD;
        outb(port, 0x0B);                 /* read ISR */
        uint8_t isr = inb(port);
        if (!(isr & (1 << (irq & 7)))) {
            /* spurious: only EOI the master for IRQ15 case */
            if (irq == 15)
                outb(PIC1_CMD, PIC_EOI);
            return;
        }
    }

    /* EOI FIRST: a scheduler tick may switch the current task away, and
       the handler's remainder runs only when that task is re-picked. With
       the vector left in-service, the NEXT same-vector interrupt would
       stay pending forever and the tick stream would wedge. Acknowledge
       up front, then run handler work. */
    apic_eoi();
    pic_send_eoi(irq);

    if (irq == 1)
        kbd_irq_handler();                /* keyboard handled inline */
    irq_handler_t h = handlers[irq];
    if (h)
        h();
}
