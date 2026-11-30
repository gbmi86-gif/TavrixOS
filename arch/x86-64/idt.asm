; arch/x86-64/idt.asm - IDT register load helper
bits 64
section .text

global idt_load

; idt_load(rdi = pointer to the 10-byte IDTR struct built by idt/idt.c)
idt_load:
    lidt [rdi]
    ret
