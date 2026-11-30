; arch/x86-64/isr.asm - IDT interrupt stubs
;
; Generates 48 stubs:
;   isr0..isr31   : CPU exceptions (with fake or real error code)
;   isr32..isr47  : remapped hardware IRQs 0..15 (vector 0x20..0x2F)
; Every stub pushes a vector number on top of the (possibly CPU-pushed)
; error code, saves all general purpose + segment registers and calls the
; C dispatcher isr_dispatch(frame) declared in idt/idt.c.
;
; Stack layout at the dispatcher (struct isr_frame in idt/idt.h):
;   es, ds, r15..rax, vector, error_code, rip, cs, rflags, rsp, ss

bits 64
section .text

extern isr_dispatch

%macro ISR_NOEC 1
isr%1:
    push qword 0                 ; fake error code
    push qword %1                ; vector number
    jmp isr_common
%endmacro

%macro ISR_EC 1
isr%1:
    push qword %1                ; CPU already pushed the error code
    jmp isr_common
%endmacro

; exceptions: error code pushed by CPU on 8,10,11,12,13,14,17,21
%assign v 0
%rep 32
  %if v=8 || v=10 || v=11 || v=12 || v=13 || v=14 || v=17 || v=21
    ISR_EC v
  %else
    ISR_NOEC v
  %endif
%assign v v+1
%endrep

; remapped hardware IRQs (PIC vectors 0x20..0x2F)
%assign v 32
%rep 16
  ISR_NOEC v
%assign v v+1
%endrep

isr_common:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov ax, ds
    push rax
    mov ax, es
    push rax

    cld
    mov rdi, rsp                 ; arg0 = isr_frame_t*
    call isr_dispatch

    pop rax
    mov es, ax
    pop rax
    mov ds, ax
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                  ; discard vector + error code
    iretq

; software IPI stub: the SMP scheduler tick broadcast (SCHED_IPI_VECTOR,
; 0x50) has no CPU- or PIC-pushed error code, so it uses the NOEC form and
; its own exported symbol (the 48-entry table above only covers 0x00..0x2F)
ISR_NOEC 0x50
global isr_stub_sched
isr_stub_sched equ isr0x50

; syscall gate: int 0x80 from ring 3 (userland). Same NOEC shape; the
; IDT entry for vector 0x80 is built with DPL=3 in idt/idt.c.
ISR_NOEC 0x80
global isr_stub_syscall
isr_stub_syscall equ isr0x80

; lookup table consumed by idt/idt.c when building the 256 IDT entries
section .rodata
global isr_stub_table
isr_stub_table:
%assign v 0
%rep 48
    dq isr %+ v
%assign v v+1
%endrep
