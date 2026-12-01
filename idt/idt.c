/* idt/idt.c - 256-gate IDT: exception names, panic on CPU faults,
 * IRQ forwarding to io/interrupts.c and per-vector handler registry.
 */
#include "idt/idt.h"
#include "../memory/page.h"
#include "io/interrupts.h"
#include "kprintf.h"
#include "kernel/kernel.h"
#include "cpu/cpu.h"
#include "../threads/threads.h"
#include "../scheduler/scheduler.h"
#include "io/io.h"

typedef struct {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;      /* P | DPL | S=0 | gate type */
    uint16_t offset_mid;     /* offset bits 31:16          */
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed)) idt_entry_t;

typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) idtr_t;

static idt_entry_t idt[256];
static idtr_t      idtr;
static int_handler_t vec_handlers[256];

extern const void isr_stub_sched;          /* arch/x86-64/isr.asm */
extern const void isr_stub_syscall;        /* arch/x86-64/isr.asm: int 0x80 */

static void set_gate(int i, void *handler) {
    uint64_t addr = (uint64_t)(uintptr_t)handler;
    idt[i].offset_low  = (uint16_t)(addr & 0xFFFF);
    idt[i].selector    = 0x08;                 /* kernel code */
    idt[i].ist         = 0;
    idt[i].type_attr   = 0x8E;                 /* P=1 DPL=0 interrupt gate */
    idt[i].offset_mid  = (uint16_t)((addr >> 16) & 0xFFFF);
    idt[i].offset_high = (uint32_t)((addr >> 32) & 0xFFFFFFFF);
    idt[i].zero        = 0;
}

static const char *exc_names[32] = {
    "divide error", "debug", "non-maskable interrupt", "breakpoint",
    "overflow", "bound range", "invalid opcode", "device not available",
    "double fault", "coproc segment", "invalid TSS", "segment not present",
    "stack fault", "general protection fault", "page fault", "?",
    "x87 floating point", "alignment check", "machine check", "SIMD fp",
    "virtualization", "control protection", "?", "?", "?", "?", "?", "?",
    "hv exception", "vmm communication", "security exception", "?"
};

void idt_register_handler(int vector, int_handler_t h) {
    if (vector >= 0 && vector < 256)
        vec_handlers[vector] = h;
}

void idt_init(void) {
    for (int i = 0; i < 256; i++) {
        void *stub = 0;
        if (i < 48)
            stub = (void *)(uintptr_t)isr_stub_table[i];
        if (i == 0x50)
            stub = (void *)(uintptr_t)&isr_stub_sched;  /* SMP tick IPI */
        if (i == 0x80)
            stub = (void *)(uintptr_t)&isr_stub_syscall;/* ring-3 syscall */
        if (!stub)
            stub = (void *)(uintptr_t)isr_stub_table[0]; /* safe no-op gate */
        set_gate(i, stub);
        vec_handlers[i] = 0;
        if (i == 0x80)
            idt[i].type_attr = 0xEE;   /* P | DPL3 | interrupt gate */
    }
    idtr.limit = (uint16_t)(sizeof(idt) - 1);
    idtr.base  = (uint64_t)(uintptr_t)idt;
    idt_load(&idtr);
}

/* run on an AP: point ITS IDTR at the shared kernel IDT - every CPU has
 * its own IDTR register and the SMP trampoline loads only a GDT, so an AP
 * that enables interrupts without this triple-faults on the first tick */
void idt_ap_attach(void) {
    idt_load(&idtr);
}

/* master exception/IRQ dispatcher invoked by every isr stub */
void isr_dispatch(isr_frame_t *f) {
    uint64_t vec = f->vector;

    if (vec >= IRQ_VECTOR_BASE && vec < IRQ_VECTOR_BASE + IRQ_COUNT) {
        irq_dispatch((int)vec);
        return;
    }

    /* a module may own this exception (e.g. page fault in VMM) */
    int_handler_t h = vec_handlers[vec];
    if (h) {
        h(f);
        return;
    }

    /* unhandled CPU exception -> panic */
    if (vec == 3) {                       /* int3 breakpoint: log and go on */
        kprintf("[idt] int3 at %p\n", (void *)(uintptr_t)f->rip);
        return;
    }
    if (vec < 32) {
        {   /* fault triage: name the boot stage the CPU died in */
            extern const char *apic_stage_get(void);
            kprintf("[idt] apic stage at fault: %s\n", apic_stage_get());
        }
        kprintf("[idt] exception %llu (%s) err=%llu rip=%p rsp=%p cr2=%p cr3=%x\n",
                (unsigned long long)vec,
                exc_names[vec],
                (unsigned long long)f->error_code,
                (void *)(uintptr_t)f->rip,
                (void *)(uintptr_t)f->rsp,
                (void *)(uintptr_t)cpu_read_cr2(),
                (unsigned)page_current_pml4());
        /* frame forensics: a cs/ss outside kernel code or a garbage rflags
         * means the interrupt frame itself was corrupted before the fault */
        kprintf("[idt] frame cs=%llx ss=%llx rflags=%llx ds=%llx es=%llx\n",
                (unsigned long long)f->cs, (unsigned long long)f->ss,
                (unsigned long long)f->rflags,
                (unsigned long long)f->ds, (unsigned long long)f->es);
        {   /* BUG-029 forensics: name the running TCB so a corrupt
             * context is traceable to its owner and stack allocation */
            extern tcb_t *sched_current(void);
            tcb_t *curt = sched_current();
            if (curt)
                kprintf("[idt] current tcb=%s id=%llu ksp=%p stack=[%p,%p)\n",
                        curt->name, (unsigned long long)curt->id,
                        (void *)(uintptr_t)curt->ksp,
                        (void *)(uintptr_t)curt->stack,
                        (void *)(uintptr_t)(curt->stack + curt->stack_size));
        }
        {   /* raw stack window at the frame: return chain of the fault;
             * covers the high-kernel image AND the heap window where the
             * thread kernel stacks live (0xffffc00000000000 + 32 MB) */
            uint64_t sp = f->rsp & ~(uint64_t)7;
            if ((sp >= 0xFFFFFFFF80000000ull && sp < 0xFFFFFFFF81000000ull) ||
                (sp >= 0xffffc00000000000ull && sp < 0xffffc00200000000ull)) {
                const volatile uint64_t *q = (const volatile uint64_t *)sp;
                kprintf("[idt] stack@rsp:");
                for (int i = 0; i < 8; i++)
                    kprintf(" %llx", (unsigned long long)q[i]);
                kprintf("\n");
            }
        }
    }
    kernel_panic("unhandled exception");
}
