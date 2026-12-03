; arch/x86-64/cpu.asm - low-level CPU primitives used by cpu/cpu.c

bits 64
section .text

global cpu_halt
global cpu_relax
global cpu_cpuid
global cpu_rdmsr
global cpu_wrmsr
global cpu_read_flags
global cpu_inv_page
global cpu_read_cr3
global cpu_write_cr3
global cpu_read_cr2
global cpu_read_cr0
global cpu_write_cr0
global cpu_read_cr4
global cpu_write_cr4
global cpu_xsetbv

; cpu_halt: CLI + HALT loop (never returns)
cpu_halt:
    cli
.halt:
    hlt
    jmp .halt

; cpu_relax: PAUSE for spin loops
cpu_relax:
    pause
    ret

; cpu_cpuid(rdi = leaf, rsi = subleaf, rdx = uint32 out[4])
; cpuid destroys RAX/EBX/ECX/RDX - and RDX carries the out[] pointer per
; the SysV ABI, so it must be stashed across the instruction. Found via
; -d int: the kernel triple-faulted on the FIRST cpuid writing to the
; vendor-string bytes that cpuid had just left in RDX.
cpu_cpuid:
    push rbx
    push rdx                 ; save out[] pointer
    mov eax, edi
    mov ecx, esi
    cpuid
    mov r10d, edx            ; keep EDX output before RDX is restored
    pop rdx
    mov [rdx + 0], eax
    mov [rdx + 4], ebx
    mov [rdx + 8], ecx
    mov [rdx + 12], r10d
    pop rbx
    ret

; cpu_rdmsr(rdi = msr index) -> rax 64-bit value
cpu_rdmsr:
    rdmsr                        ; EDX:EAX
    shl rdx, 32
    or  rax, rdx
    ret

; cpu_wrmsr(rdi = msr index, rsi = 64-bit value)
cpu_wrmsr:
    mov eax, esi
    shr rsi, 32
    mov edx, esi
    wrmsr
    ret

; cpu_read_flags -> rax = RFLAGS
cpu_read_flags:
    pushfq
    pop rax
    ret

; cpu_inv_page(rdi = virtual address)
cpu_inv_page:
    invlpg [rdi]
    ret

; cpu_read_cr3 -> rax
cpu_read_cr3:
    mov rax, cr3
    ret

; cpu_write_cr3(rdi = new CR3 value)
cpu_write_cr3:
    mov cr3, rdi
    ret

; cpu_read_cr2 -> rax (faulting address of a page fault)
cpu_read_cr2:
    mov rax, cr2
    ret

; cpu_read_cr0 -> rax
cpu_read_cr0:
    mov rax, cr0
    ret

; cpu_write_cr0(rdi = value)
cpu_write_cr0:
    mov cr0, rdi
    ret

; cpu_read_cr4 -> rax
cpu_read_cr4:
    mov rax, cr4
    ret

; cpu_write_cr4(rdi = value)
cpu_write_cr4:
    mov cr4, rdi
    ret

; cpu_xsetbv(rdi = xcr index, rsi = 64-bit value)
; requires CR4.OSXSAVE, set by the caller after the feature check
cpu_xsetbv:
    mov eax, esi
    shr rsi, 32
    mov edx, esi
    mov ecx, edi
    xsetbv
    ret
