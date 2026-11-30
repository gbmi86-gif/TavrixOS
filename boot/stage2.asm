; boot/stage2.asm - TavrixOS second stage bootloader (max 4 KiB)
;
; Responsibilities:
;   1. collect the E820 memory map at 0x6000
;   2. query the boot drive geometry (int 13h AH=48h) to learn the
;      media block size (512 for hdd, 2048 for cdrom) and detect media type
;   3. fill the bootinfo structure at 0x7000 (see include/bootinfo.h)
;   4. enable A20 and switch to "unreal" mode (real mode with 4 GB
;      data segment limits) to copy the kernel above 1 MiB
;   5. load the kernel image from the fixed kernel region on the media
;      (byte offset 0x2000000 = 32 MiB = LBA 0x10000 on 512-byte media,
;      LBA 16384 on 2048-byte cdrom) to physical 0x100000 using LBA
;      reads in 64 KiB chunks
;   6. build 4-level page tables:
;        - identity map of the first 8 MiB (PML4[0])
;        - higher-half kernel map 0xFFFFFFFF80000000 -> phys 0..64MB (PML4[511])
;   7. enter 64-bit long mode and jump to the kernel entry at
;      0xFFFFFFFF80100000 with RDI = bootinfo physical address
;
; Memory usage below 1 MiB:
;   0x1000..0x1FFF PML4          0x2000..0x2FFF PDPT (kernel high)
;   0x3000..0x3FFF PDPT (low id) 0x4000..0x4FFF PD (kernel high)
;   0x5000..0x5FFF PD (low id)   0x6000..0x6BFF E820 buffer (128x24)
;   0x7000..0x71FF bootinfo      0x7D00 stack top (grows down)
;   0x7C00 stage1 (transient)    0x7E00..0x8DFF this code
;   0x9080 drive params buffer   0x10000..0x1FFFF kernel read buffer
;
; Disk region map (raw HDD image, 512-byte LBAs):
;   LBA 0            stage1 MBR (512 B)
;   LBA 1..8         stage2 (4 KiB)
;   LBA 9..0xFFFF    bootloader/BIOS compatibility zone - never touched
;                    (future boot modules, a backup stage2 mirror, or an
;                     embedded GRUB/GPT layer all live here; the kernel
;                     can never overlap them by construction)
;   LBA 0x10000      kernel image region (byte 32 MiB), consumed in
;                    64 KiB slice reads; space above the kernel is free
; On cdrom media the same byte offset resolves to ISO LBA 16384 via the
; live block size reported by int 13h AH=48h.
;
; Assembled with: nasm -f bin -DKERNEL_SIZE=<bytes> stage2.asm -o stage2.bin

org 0x7E00
bits 16

%ifndef KERNEL_SIZE
%error "KERNEL_SIZE must be defined (nasm -DKERNEL_SIZE=<kernel image bytes>)"
%endif

; ---- fixed memory constants ------------------------------------------------
PML4_ADDR       equ 0x1000
PDPT_HIGH_ADDR  equ 0x2000
PDPT_LOW_ADDR   equ 0x3000
PD_LFB_ADDR     equ 0x6C00      ; VBE framebuffer PD (512 B zeroed only)
PD_HIGH_ADDR    equ 0x4000
PD_LOW_ADDR     equ 0x5000
MMAP_ADDR       equ 0x6000
BOOTINFO_ADDR   equ 0x7000
STACK_TOP       equ 0x7D00
DPB_ADDR        equ 0x9080
KB_BUF          equ 0x10000
KERNEL_PHYS     equ 0x100000
KERNEL_OFFSET   equ 0x2000000        ; kernel region byte offset: 32 MiB.
                                     ; LBAs 0..0xFFFF stay reserved for the
                                     ; BIOS/bootloader zone (see region map
                                     ; above); the kernel never reads them.
STAGE2_SIZE     equ 4096

; page attribute bits
PAGE_PRESENT    equ 0x01
PAGE_WRITE      equ 0x02
PAGE_HUGE       equ 0x80
PD_ENTRIES      equ 32               ; kernel window: 64 MiB of 2 MiB pages

; bootinfo.h constants
BOOTINFO_MAGIC  equ 0x58525654       ; "TVRX" little-endian
BOOT_MEDIA_HDD  equ 0
BOOT_MEDIA_CD   equ 1

; ---- entry -----------------------------------------------------------------
stage2_entry:
    mov al, '@'
    call putc_serial
    cli                              ; interrupts stay off until the kernel
    mov [boot_drive], dl             ; has its own IDT and PIC setup
    mov esp, STACK_TOP               ; full 32-bit clear: high bits are BIOS garbage
    mov si, msg_s2
    call puts
    mov al, '2'
    call trace

    call detect_mem
    mov al, 'm'
    call trace
    call query_drive
    mov al, 'q'
    call trace
    call vbe_probe                  ; optional LFB mode (fields +56..+79)
    call write_bootinfo
    mov al, 'b'
    call trace

    mov si, msg_mem
    call puts
    mov eax, [mmap_count]
    call print_dec
    mov si, msg_crlf
    call puts

    call enable_a20
    call go_unreal
    call verify_a20                  ; CF=1 -> the 1 MiB wrap still happens
    jnc .a20_ok
    call a20_kbc                     ; legacy 8042 gate fallback
    call verify_a20
    jnc .a20_ok
    ; the gate could not be opened: every access above 1 MiB wraps and the
    ; kernel copy would silently corrupt low memory - refuse to continue
    mov si, msg_a20fail
    call puts
    mov al, 'A'
    call trace
.a20_hang:
    hlt
    jmp .a20_hang
.a20_ok:
    mov al, 'a'                      ; A20 verified by the wrap test
    call trace
    mov al, 'u'
    call trace
    call load_kernel
    mov al, 'k'
    call trace
    ; ALL BIOS output happens BEFORE setup_pages: SeaBIOS teletype/heap
    ; scratch must not be able to touch the freshly built page tables
    mov si, msg_lm
    call puts
    mov al, 'P'
    call trace
    call setup_pages

    ; enter long mode straight from the 16-bit CS: NASM's bits-16 encodings
    ; stay valid once PE is on (a 16-bit CPL0 code segment), and every 32-bit
    ; register access gets the 66 prefix, so no CS reload is needed.
    cli                              ; BIOS handlers re-enabled IF (int13h);
                                     ; a PIT IRQ while CR0.PE flips on would
                                     ; fault through the real-mode IVT
    mov al, 'A'
    call putc_serial
    ; Re-arm OUR GDT before any protected-mode segment reload: the VBE
    ; 4F02 mode set runs a BIOS protected-mode trampoline that swaps GDTR
    ; to its own GDT and never restores ours. DS still has a base-0 cache
    ; here, so [gdtdesc] resolves to its absolute linear address.
    lgdt [gdtdesc]
    mov eax, cr0
    or  eax, 1                       ; CR0.PE
    mov cr0, eax
    mov al, 'B'
    call putc_serial
    mov bx, 0x10                     ; flat data segments
    mov ds, bx
    mov es, bx
    mov ss, bx
    mov esp, STACK_TOP               ; long-mode push/pop uses full RSP: the
                                     ; high bits must be zero or the kernel
                                     ; stack lands in unmapped memory (#PF)
    mov eax, PML4_ADDR
    mov cr3, eax                     ; page table root
    mov al, 'C'
    call putc_serial
    mov eax, cr4
    or  eax, 1 << 5                  ; CR4.PAE
    mov cr4, eax
    mov al, 'D'
    call putc_serial
    mov ecx, 0xC0000080              ; IA32_EFER
    rdmsr
    or  eax, 1 << 8                  ; EFER.LME
    wrmsr
    mov al, 'E'
    call putc_serial
    mov eax, cr0
    or  eax, 0x80000001              ; CR0.PG | CR0.PE
    mov cr0, eax
    mov al, 'F'
    call putc_serial
    jmp 0x08:lm_entry                ; enter 64-bit mode

; ---- BIOS helpers ----------------------------------------------------------
; putc_serial: raw COM1 output (works even after BIOS calls are risky).
; SERIAL_TRACE=1 re-enables the boot progress chars ([m][q][k]... and the
; stage letters) on COM1; default off so the kernel banner is the FIRST
; serial line on every machine (firmware POST echo still may precede it).
SERIAL_TRACE     equ 0
putc_serial:
%if SERIAL_TRACE
    push dx
    push ax
    mov dx, 0x3FD                  ; LSR
.wait:
    in al, dx
    test al, 0x20
    jz .wait
    pop ax
    mov dx, 0x3F8
    out dx, al
    pop dx
%endif
    ret

; progress marker: single char in AL -> serial
trace:
    push ax
    mov al, '['
    call putc_serial
    pop ax
    call putc_serial
    push ax
    mov al, ']'
    call putc_serial
    pop ax
    ret

; print_hex_byte: low byte of AL as two hex digits (serial)
print_hex_byte:
    push ax
    mov cl, al
    shr cl, 4
    and cl, 0x0F
    call .nib
    mov cl, al
    and cl, 0x0F
    call .nib
    pop ax
    ret
.nib:
    push ax
    mov al, cl
    add al, '0'
    cmp al, '9'
    jbe .pr
    add al, 'A' - '0' - 10
.pr:
    call putc_serial
    pop ax
    ret

; puts: print NUL-terminated string at DS:SI
puts:
    lodsb
    or al, al
    jz .done
    mov ah, 0x0E                     ; BIOS teletype
    int 0x10
    jmp puts
.done:
    ret

; print_dec: print EAX as unsigned decimal
print_dec:
    mov ebx, 10
    xor ecx, ecx
.div:
    xor edx, edx
    div ebx
    push edx
    inc ecx
    test eax, eax
    jnz .div
.pr:
    pop eax
    add al, '0'
    mov ah, 0x0E
    int 0x10
    loop .pr
    ret

; detect_mem: collect E820 entries into MMAP_ADDR (24-byte stride)
detect_mem:
    mov di, MMAP_ADDR
    xor ebx, ebx
    mov [mmap_count], dword 0
.loop:
    mov dword [di+20], 0             ; clear ACPI extended attr
    mov eax, 0xE820
    mov edx, 0x534D4150              ; 'SMAP'
    mov ecx, 24
    int 0x15
    jc .done
    cmp eax, 0x534D4150
    jne .done
    add di, 24
    inc dword [mmap_count]
    test ebx, ebx                    ; continuation value 0 = last entry
    jz .done
    cmp dword [mmap_count], 128
    jb .loop
.done:
    ret

; query_drive: int 13h AH=48h -> bytes per sector, derive media type
query_drive:
    mov word [DPB_ADDR], 30          ; result buffer size
    mov si, DPB_ADDR
    mov ah, 0x48                     ; read drive parameters
    mov dl, [boot_drive]
    int 0x13
    jc .fallback
    movzx eax, word [DPB_ADDR+24]    ; bytes per sector field
    mov [block_size], eax
    cmp eax, 512
    je .ok
    cmp eax, 1024
    je .ok
    cmp eax, 2048
    je .ok
    cmp eax, 4096
    je .ok
.fallback:
    mov dword [block_size], 512
.ok:
    cmp dword [block_size], 2048
    je .cdrom
    mov dword [media_type], BOOT_MEDIA_HDD
    jmp .fin
.cdrom:
    mov dword [media_type], BOOT_MEDIA_CD
.fin:
    ret


; ---- VBE linear framebuffer probe (best effort) ----------------------------
; Sets the first 32bpp >=800x600 LFB mode from the VBE mode list and stores
; the geometry in bootinfo +56..+79 (zeroed = keep text mode). SeaBIOS VBE
; and real laptop BIOSes both implement the standard 4F00/4F01/4F02 calls.
VBE_INFO_BUF    equ 0x7200          ; controller info block (512 B)
VBE_MODE_BUF    equ 0x7400          ; mode info block (256 B)

vbe_probe:
    xor ax, ax
    mov es, ax                      ; buffers live in segment 0
    mov dword [BOOTINFO_ADDR+56], 0
    mov dword [BOOTINFO_ADDR+60], 0
    mov dword [BOOTINFO_ADDR+64], 0
    mov dword [BOOTINFO_ADDR+68], 0
    mov dword [BOOTINFO_ADDR+72], 0
    mov dword [BOOTINFO_ADDR+76], 0
    mov di, VBE_INFO_BUF
    mov ax, 0x4F00                  ; get controller info
    int 0x10
    cmp ax, 0x004F
    jne .done

    cmp word [es:di+4], 0x0200      ; VBE 2.0+ required (LFB support)
    jb .done

    mov ax, [es:di+14]              ; mode list offset
    mov [vbe_list_off], ax
    mov ax, [es:di+16]              ; mode list segment
    mov [vbe_list_seg], ax

.scan:
    mov ax, [vbe_list_seg]
    mov es, ax
    mov si, [vbe_list_off]
    mov bx, [es:si]                 ; far pointer list: read via ES
    inc si
    inc si
    mov [vbe_list_off], si
    xor ax, ax
    mov es, ax
    cmp bx, 0xFFFF                  ; list terminator
    je .done
    mov cx, bx
    mov di, VBE_MODE_BUF
    mov ax, 0x4F01                  ; get mode info
    int 0x10
    cmp ax, 0x004F
    jne .scan

    test word [es:di+0], 0x0091     ; supported | graphics | LFB
    jz .scan
    cmp byte [es:di+25], 32         ; 32 bpp
    jb .scan
    cmp word [es:di+18], 800        ; width >= 800
    jb .scan
    cmp word [es:di+20], 600        ; height >= 600
    jb .scan

    mov bx, cx
    or bx, 0x4000                   ; LFB bit
    mov ax, 0x4F02                  ; set the mode
    int 0x10
    cmp ax, 0x004F
    jne .done

    mov dword [BOOTINFO_ADDR+56], 1
   ; BISECT 7: back to text mode right after the set
    movzx eax, word [es:di+18]      ; width
    mov [BOOTINFO_ADDR+60], eax
    movzx eax, word [es:di+20]      ; height
    mov [BOOTINFO_ADDR+64], eax
    movzx eax, word [es:di+16]      ; pitch
    mov [BOOTINFO_ADDR+68], eax
    mov eax, [es:di+40]             ; linear framebuffer physical
    mov [BOOTINFO_ADDR+72], eax
    mov dword [BOOTINFO_ADDR+76], 0
.done:
    ret

vbe_list_seg: dw 0
vbe_list_off: dw 0

; write_bootinfo: fill the handoff struct consumed by the kernel
write_bootinfo:
    mov dword [BOOTINFO_ADDR+0],  BOOTINFO_MAGIC
    mov eax, [mmap_count]
    mov [BOOTINFO_ADDR+4],  eax
    mov dword [BOOTINFO_ADDR+8],  MMAP_ADDR
    mov dword [BOOTINFO_ADDR+12], 0
    mov dword [BOOTINFO_ADDR+16], KERNEL_PHYS
    mov dword [BOOTINFO_ADDR+20], 0
    mov dword [BOOTINFO_ADDR+24], (KERNEL_SIZE & 0xFFFFFFFF)
    mov dword [BOOTINFO_ADDR+28], 0
    mov dword [BOOTINFO_ADDR+32], PML4_ADDR
    mov dword [BOOTINFO_ADDR+36], 0
    mov eax, [block_size]
    mov [BOOTINFO_ADDR+40], eax
    movzx eax, byte [boot_drive]
    mov [BOOTINFO_ADDR+44], eax
    mov eax, [media_type]
    mov [BOOTINFO_ADDR+48], eax
    mov dword [BOOTINFO_ADDR+52], 0
    ret

; ---- A20 gate: real-hardware chain ------------------------------------------
; QEMU/SeaBIOS opens A20 itself, which is why this gap never showed there.
; On real boards the port 0x92 fast gate is NOT always wired (it is an
; optional legacy feature on modern chipsets), so a verification test is
; mandatory and the 8042 keyboard-controller gate is the last resort.

enable_a20:
    call a20_bios                    ; int15h AX=2401 (no-op when unsupported)
    call a20_fast                    ; port 0x92 fast gate (bit0 never touched)
    ret

a20_bios:
    pushf
    push ax
    mov ax, 0x2401                   ; BIOS "enable A20" service
    int 0x15                         ; CF set / AX unchanged if unsupported
    pop ax
    popf
    ret

a20_fast:
    in  al, 0x92
    or  al, 0x02
    and al, 0xFE                     ; never pulse the fast-reset bit
    out 0x92, al
    ret

a20_kbc:
    ; gate A20 through the 8042: command 0xD1 then data 0xDF; every write
    ; must wait for the input buffer (port 64h bit 1) to drain, with a
    ; bounded loop because a missing controller must not hang the boot
    push ax
    push cx
    xor cx, cx
.wait1:
    in  al, 0x64
    test al, 0x02
    jz .send
    loop .wait1
    jmp .fin
.send:
    mov al, 0xD1
    out 0x64, al
    xor cx, cx
.wait2:
    in  al, 0x64
    test al, 0x02
    jz .data
    loop .wait2
    jmp .fin
.data:
    mov al, 0xDF                     ; A20 on, reset bit off
    out 0x60, al
.fin:
    pop cx
    pop ax
    ret

; verify_a20: requires the flat unreal-mode DS (call after go_unreal).
; Writes a magic dword at phys 0x100000 and checks whether it wrapped onto
; the interrupt vector table at 0x0. CF=1 means the gate is still closed.
; The write happens before load_kernel, so the kernel region is free game.
verify_a20:
    mov esi, [0x00000000]            ; save IVT vector 0 (dword)
    mov edi, 0xDEADBEEF
    a32 mov [0x00100000], edi        ; a32: the flat absolute needs 67 too
    cmp esi, edi
    je .off                          ; vector 0 clobbered -> gate closed
    clc                              ; A20 open (0x100000 holds junk; the
    jmp .fin                         ; kernel load overwrites it anyway)
.off:
    mov [0x00000000], esi            ; restore IVT vector 0
    stc
.fin:
    ret

; restore_flat: re-arm the flat 4GB DS/ES descriptor caches. A BIOS
; interrupt handler restores segments as REAL segments on return, so the
; caches must be rebuilt after every int13h before touching >1MiB memory.
restore_flat:
    lgdt [gdtdesc]
    mov eax, cr0
    or  eax, 1                       ; PE on
    mov cr0, eax
    mov bx, 0x10
    mov ds, bx
    mov es, bx
    and eax, 0xFFFFFFFE              ; PE off, caches keep flat limits
    mov cr0, eax
    ret

; go_unreal: real mode with flat 4 GB DS/ES segment limits
go_unreal:
    lgdt [gdtdesc]
    mov eax, cr0
    or  eax, 1                       ; CR0.PE
    mov cr0, eax
    mov bx, 0x10                     ; flat data selector
    mov ds, bx
    mov es, bx
    and eax, 0xFFFFFFFE              ; back to real mode, cache keeps 4 GB
    mov cr0, eax
    ret

; load_kernel: copy the kernel image from media to KERNEL_PHYS.
; Real-mode BIOS reads go into the low 64 KiB buffer, an unreal-mode
; rep movsd copies them above 1 MiB.
load_kernel:
    mov dword [copied], 0
    ; initial media LBA = KERNEL_OFFSET / block_size
    movzx eax, word [block_size]
    mov ecx, eax
    mov eax, KERNEL_OFFSET
    xor edx, edx
    div ecx
    mov [cur_lba], eax
    ; blocks per chunk: 63 sectors is the lowest common int13h extended-read
    ; cap across real BIOSes (AMI/Award historically stop at 63 even though
    ; the DAP field allows 127); two chunked reads still move the kernel fast
    mov eax, 63 * 512
    xor edx, edx
    div ecx
    mov [blocks_max], eax
    mov dword [dap2+12], 0           ; LBA high dword always 0: the DAP LBA
                                     ; field is 64-bit wide, but the kernel
                                     ; region (start 32 MiB, size < 2 GiB)
                                     ; always ends below sector 2^32, so a
                                     ; 32-bit cur_lba can never overflow
                                     ; and ATA 48-bit LBA (2^48 sectors max)
                                     ; is nowhere near its limit
.chunk:
    mov al, '*'
    call putc_serial
    mov ebp, KERNEL_SIZE
    sub ebp, [copied]
    jz  .done
    mov eax, [blocks_max]
    mul dword [block_size]           ; eax = chunk capacity in bytes
    mov ecx, eax
    mov ebx, ebp
    cmp ebx, ecx
    jbe .have_len
    mov ebx, ecx                     ; request a full chunk
.have_len:
    mov al, '+'
    call putc_serial
    mov [chunk_len], ebx             ; bytes to copy this round
    mov eax, ebx                     ; blocks = ceil(len / block_size)
    add eax, [block_size]
    dec eax
    xor edx, edx
    div dword [block_size]
    mov [blocks], eax

    mov word [dap2+2], ax            ; sector (block) count
    mov eax, [cur_lba]
    mov [dap2+8], eax                ; starting LBA

    xor bx, bx                       ; BIOS needs a real-mode DS
    mov ds, bx
    mov si, dap2
    mov ah, 0x42
    mov dl, [boot_drive]
    mov al, 'i'
    call putc_serial
    int 0x13
    jnc .read_ok
    mov al, 'X'                    ; read failed
    call putc_serial
    jmp .halt
.read_ok:

    call restore_flat                ; BIOS clobbered the flat caches
    mov esi, KB_BUF
    mov edi, KERNEL_PHYS
    add edi, [copied]
    mov ecx, [chunk_len]
    shr ecx, 2
    cld
    ; a32 is REQUIRED here: in bits 16 the string pointer registers stay
    ; 16-bit (SI/DI) unless the 67 address-size prefix is present, so a
    ; bare `rep movsd` truncates ESI/EDI to their low words (0x0000) and
    ; the copy becomes a harmless self-copy inside the interrupt vector
    ; table. The 66 prefix alone only widens the data operand.
    a32 rep movsd
    mov ecx, [chunk_len]
    and ecx, 3
    a32 rep movsb                    ; trailing <4 bytes

    mov eax, [blocks]
    add [cur_lba], eax
    mov eax, [chunk_len]
    add [copied], eax
    mov al, '.'
    call putc_serial
    xor bx, bx
    mov ds, bx
    jmp .chunk
.done:
    ret
.read_error:
    xor bx, bx
    mov ds, bx
    mov si, msg_readfail
    call puts
.halt:
    hlt
    jmp .halt

; setup_pages: identity map 0..8 MiB, kernel window at -2 GiB
setup_pages:
    xor bx, bx
    mov ds, bx                       ; DS=0 (real) for all table writes
    mov es, bx
    mov edi, PML4_ADDR
    mov ecx, (PD_LOW_ADDR + 4096 - PML4_ADDR) / 4
    xor eax, eax
    rep stosd                        ; zero all five page tables
    mov edi, PD_LFB_ADDR             ; + the optional VBE framebuffer PD
    mov ecx, 512 / 4                 ; first 512 B only - bootinfo lives
    rep stosd                        ; at 0x7000, right above this table

    ; PML4[0] -> low PDPT ; PML4[511] -> high PDPT
    mov dword [PML4_ADDR + 0],        PDPT_LOW_ADDR  | PAGE_PRESENT | PAGE_WRITE
    mov dword [PML4_ADDR + 511*8],    PDPT_HIGH_ADDR | PAGE_PRESENT | PAGE_WRITE
    ; PDPT_LOW[0] -> PD_LOW (identity 0..8 MiB via 2 MiB pages)
    mov dword [PDPT_LOW_ADDR + 0],    PD_LOW_ADDR | PAGE_PRESENT | PAGE_WRITE
    ; PDPT_HIGH[510] -> PD_HIGH (window 0xFFFFFFFF80000000..+1 GiB)
    mov dword [PDPT_HIGH_ADDR + 510*8], PD_HIGH_ADDR | PAGE_PRESENT | PAGE_WRITE

    mov edi, PD_LOW_ADDR
    mov eax, PAGE_PRESENT | PAGE_WRITE | PAGE_HUGE
    mov ecx, 4                       ; 0..8 MiB identity
.lowfill:
    mov [edi], eax
    mov dword [edi+4], 0
    add eax, 0x200000
    add edi, 8
    loop .lowfill

    mov edi, PD_HIGH_ADDR
    mov eax, PAGE_PRESENT | PAGE_WRITE | PAGE_HUGE
    mov ecx, PD_ENTRIES              ; kernel window maps phys 0..64 MiB
.highfill:
    mov [edi], eax
    mov dword [edi+4], 0
    add eax, 0x200000
    add edi, 8
    loop .highfill

    ; VBE LFB -> 0xFFFFFFFFBF400000 via two free 2 MiB entries at the top
    ; of PD_HIGH (kernel window covers phys 0..64 MiB = entries 0..31, so
    ; 506/507 are free). No extra PD table needed (4 KB alignment trap).
    cmp dword [BOOTINFO_ADDR+56], 0
    je .nolfb
    mov eax, [BOOTINFO_ADDR+72]      ; LFB physical (32-bit, below 4 GiB)
    and eax, 0xFFE00000              ; 2 MiB align
    or eax, PAGE_PRESENT | PAGE_WRITE | PAGE_HUGE
    mov [PD_HIGH_ADDR + 506*8], eax
    mov dword [PD_HIGH_ADDR + 506*8 + 4], 0
    add eax, 0x200000
    mov [PD_HIGH_ADDR + 507*8], eax
    mov dword [PD_HIGH_ADDR + 507*8 + 4], 0
.nolfb:
    ret

; ---- long mode transition (32-bit code) ------------------------------------
bits 64
lm_entry:
    mov al, 'L'
    call putc64                      ; long mode reached
    mov al, 10
    call putc64                      ; newline
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov rsp, STACK_TOP
    mov edi, BOOTINFO_ADDR           ; kernel argument 0: bootinfo (phys)
    mov rax, 0xFFFFFFFF80100000      ; kernel higher-half entry
    jmp rax

; putc64: 64-bit-native COM1 output. The bits-16-encoded putc cannot be
; called from long mode: 66-prefixed push/pop are 2-byte ops there, so the
; helper's stack fixups corrupt the 8-byte return address.
putc64:
    push rdx
    push rax
    mov dx, 0x3FD
.pw:
    in al, dx
    test al, 0x20
    jz .pw
    pop rax
    mov dx, 0x3F8
    out dx, al
    pop rdx
    ret

halt64:
    cli
.h:
    hlt
    jmp .h

; ---- data ------------------------------------------------------------------
msg_s2:       db "TavrixOS stage2", 13, 10, 0
msg_mem:      db "e820 entries: ", 0
msg_crlf:     db 13, 10, 0
msg_kernel:   db "loading kernel", 13, 10, 0
msg_lm:       db "entering long mode", 13, 10, 0
msg_readfail: db "stage2: read error", 13, 10, 0
msg_a20fail:  db "stage2: A20 gate failed", 13, 10, 0

boot_drive:  db 0
align 4
block_size:  dd 512
media_type:  dd BOOT_MEDIA_HDD
mmap_count:  dd 0
cur_lba:     dd 0
blocks_max:  dd 0
blocks:      dd 0
chunk_len:   dd 0
copied:      dd 0

; Disk Address Packet used for the chunked kernel reads
align 8
dap2:
    db 0x10, 0                       ; size, reserved
    dw 0                             ; +2  block count
    dw 0                             ; +4  buffer offset (0)
    dw 0x1000                        ; +6  buffer segment (0x10000 linear)
    dq 0                             ; +8  LBA

; GDT: null, 64-bit code (0x08), flat data (0x10), 32-bit code (0x18).
; Lives inside the loaded image at a low linear address, base 0 so
; org-relative works.
align 8
gdt:
    dq 0
    dq 0x00AF9A000000FFFF            ; 0x08: long mode code
    dq 0x00CF92000000FFFF            ; 0x10: flat data
    dq 0x00CF9A000000FFFF            ; 0x18: 32-bit protected code
gdt_end:
gdtdesc:
    dw gdt_end - gdt - 1
    dd gdt

; pad to the fixed size (assembler errors out if the code overflows)
times STAGE2_SIZE-($-$$) db 0
