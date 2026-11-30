; arch/x86-64/gdt.asm - GDT load and segment reload helpers
;
; gdt_load(rdi = pointer to a 10-byte GDTR struct built by gdt/gdt.c):
;   loads the descriptor table, reloads all data segment registers and
;   performs a far return through the new 64-bit code segment so CS is
;   reloaded too.

bits 64
section .text

global gdt_load
global tss_load

gdt_load:
    lgdt [rdi]
    mov ax, 0x10             ; kernel data selector (gdt.c layout)
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    push qword 0x08          ; kernel code selector
    lea rax, [rel .reload]
    push rax
    retfq                    ; far return reloads CS with L=1
.reload:
    ret

; tss_load(di = TSS selector): task register load. The C prototype is
; tss_load(uint16_t sel), so per the SysV ABI the selector arrives in RDI -
; reading it from AX pulled leftover garbage (the lretq return address of
; gdt_load) and `ltr` raised #GP on every boot.
tss_load:
    ltr di
    ret
