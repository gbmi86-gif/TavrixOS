; arch/x86-64/entry.asm - kernel entry point (higher half)
;
; Reached from boot/stage2.asm via `jmp rax` to 0xFFFFFFFF80100000 with
; RDI = physical address of bootinfo (0x7000, still identity-mapped).
; Zeroes .bss (not included in the flat kernel image), switches to the
; kernel stack and calls kmain.

bits 64
section .text.boot

global _start
extern kmain
extern __bss_start
extern __bss_end
extern kernel_stack_top

_start:
    cli
    mov dx, 0x3F8                    ; raw 'K' to COM1: proves the kernel
    mov al, 'K'                      ; actually starts executing
    out dx, al
    ; screen-visible proof (blue block right of stage2's green one): needs
    ; no stack, no .bss. fb fields come straight from bootinfo at 0x7000.
    cmp dword [0x7000 + 56], 0
    je .nomark
    mov edi, [0x7000 + 72]
    and edi, 0x1FFFFF
    mov rsi, 0xFFFFFFFFBF400000
    add rdi, rsi
    add rdi, 40 * 4
    mov r8d, [0x7000 + 68]
    mov edx, 16
.mrow:
    mov rsi, rdi
    mov ecx, 32
    mov eax, 0x000000FF
    rep stosd
    mov rdi, rsi
    add rdi, r8
    dec edx
    jnz .mrow
.nomark:
    lea rdi, [rel __bss_start]
    lea rcx, [rel __bss_end]
    sub rcx, rdi
    shr rcx, 3                   ; bss is 8-byte aligned (linker script)
    xor rax, rax
.zero_bss:
    mov [rdi], rax
    add rdi, 8
    dec rcx
    jnz .zero_bss

    lea rax, [rel kernel_stack_top]
    mov rsp, [rax]
    xor rbp, rbp

    mov edi, 0x7000              ; bootinfo_t* (physical, low identity map)
    call kmain

.halt:
    hlt
    jmp .halt
