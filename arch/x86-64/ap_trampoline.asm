; arch/x86-64/ap_trampoline.asm - secondary-core startup blob.
; Copied verbatim to physical page 0x6000 by smp/smp.c and entered by the
; SIPI with vector 0x06 (CS=0x0600, IP=0). Every internal reference uses
; an absolute address inside 0x6000..0x6FFF, so the blob must stay under
; 0x100 bytes and never be linked with relocations.
;
; Fixed offset map (must match smp/smp.c):
;   0x060 u64 ap_main entry      0x068 u64 AP stack top
;   0x070 u64 BSP CR3            0x080 u32 lgdt pseudo-descriptor
;   0x090 GDT (null, code64 0x08, data 0x10)    0x0B0 64-bit entry

bits 16
section .rodata.tramp

%define TRAMP_BASE  0x6000
%define OFF_ENTRY   0x060
%define OFF_STACK   0x068
%define OFF_CR3     0x070
%define OFF_GDTDESC 0x080
%define OFF_GDT     0x090
%define OFF_LONG    0x0B0

global ap_trampoline_start
global ap_trampoline_end

ap_trampoline_start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax                      ; flat 0-based data access
    lgdt [TRAMP_BASE + OFF_GDTDESC]
    mov eax, [TRAMP_BASE + OFF_CR3] ; reuse the BSP page tables
    mov cr3, eax
    mov eax, cr4
    or  eax, 1 << 5                 ; PAE
    mov cr4, eax
    mov ecx, 0xC0000080             ; IA32_EFER
    rdmsr
    or  eax, 1 << 8                 ; LME
    wrmsr
    mov eax, cr0
    or  eax, 0x80000001             ; CR0.PG | CR0.PE
    mov cr0, eax
    jmp dword 0x08:TRAMP_BASE + OFF_LONG

times OFF_ENTRY  - ($ - ap_trampoline_start) db 0
entry_slot: dq 0
times OFF_STACK  - ($ - ap_trampoline_start) db 0
stack_slot: dq 0
times OFF_CR3    - ($ - ap_trampoline_start) db 0
cr3_slot:   dq 0
times OFF_GDTDESC- ($ - ap_trampoline_start) db 0
gdtdesc_slot: dq 0                   ; C writes u32: limit | base24<<16
times OFF_GDT    - ($ - ap_trampoline_start) db 0
    dq 0                             ; null
    dq 0x00AF9A000000FFFF            ; 0x08 kernel code, L=1
    dq 0x00CF92000000FFFF            ; 0x10 kernel data
times OFF_LONG   - ($ - ap_trampoline_start) db 0
    bits 64
long_entry:
    mov rsp, [TRAMP_BASE + OFF_STACK]
    mov rax, [TRAMP_BASE + OFF_ENTRY]
    call rax                         ; ap_main() - never returns
.hang:
    hlt
    jmp .hang

ap_trampoline_end:
