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
; Disk region map (raw HDD image, 512-byte LBAs, TDF v0.1 partition map):
;   LBA 0            stage1 MBR (512 B)
;   LBA 1            TDF primary header      (signature "TAVRIXTD", CRC32C)
;   LBA 2..129       TDF primary directory   (512 x 128 B entries, 64 KiB)
;   LBA 130..137     stage2 (4 KiB)
;   LBA 138..2047    reserved bootloader zone (never a partition)
;   LBA 2048..       partitions, 1 MiB aligned. The OS lives in ONE system
;                    partition (type TSP, "drive C") formatted TFSS; the
;                    kernel is an ordinary file inside it. Further
;                    partitions are user data volumes.
;   last 129 LBAs    TDF backup directory + header (used when the primary
;                    copy fails its CRC check)
; Finding the kernel (option B, "boot record"): the TSP partition is
; located through the TDF directory; its first LBA + 1 holds a 512-byte
; TFSS boot record (second copy at first LBA + 9) naming the kernel
; file's first 4K block and byte size (the file is contiguous) and its
; CRC32C. The loaded image is verified against that CRC before the jump.
; On cdrom media there is no TDF: the same byte offset (32 MiB) resolves
; to ISO LBA 16384 via the live block size from int 13h AH=48h.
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
DPB_ADDR        equ 0x9080       ; > stage2 end (0x8E00)
KB_BUF          equ 0x10000
KERNEL_PHYS     equ 0x100000
KERNEL_OFFSET   equ 0x2000000        ; kernel region byte offset: 32 MiB.
                                     ; LBAs 0..0xFFFF stay reserved for the
                                     ; BIOS/bootloader zone (see region map
                                     ; above); the kernel never reads them.
STAGE2_SIZE     equ 4096
CHUNK_BYTES     equ 16384            ; kernel read/verify unit (32 sectors)
MAX_CHUNKS      equ 120              ; per-chunk CRC table size in the record
CHUNK_TAB       equ 0xF000 + 28      ; record copy kept at 0x0F00:0 (linear)

; TSP (system partition) type UUID 8f5d3d10-5a76-4e11-9000-000000000001 (canonical
; byte order, read as little-endian dwords)
KERNEL_UUID0    equ 0x103D5D8F
KERNEL_UUID1    equ 0x114E765A
KERNEL_UUID2    equ 0x00000090
KERNEL_UUID3    equ 0x01000000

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

    ; REAL-HARDWARE FIX: never enable paging/LME while CS is still the stale
    ; real-mode cache. QEMU tolerates it, real silicon does not reliably.
    ; Canonical path: real -> 32-bit protected (far jump reloads CS from the
    ; 0x18 code descriptor) -> long mode (far jump to 0x08).
    cli                              ; BIOS int13h may have re-enabled IF
    lgdt [gdtdesc]                   ; re-arm OUR GDT (VBE 4F02 swaps GDTR);
                                     ; DS is a base-0 real segment here
    mov eax, cr0
    or  eax, 1                       ; CR0.PE
    mov cr0, eax
    jmp 0x18:pm_entry                ; serialising far jump -> 32-bit CS

bits 32
pm_entry:
    mov ax, 0x10                     ; flat data selector for every segment
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, STACK_TOP
    mov eax, PML4_ADDR
    mov cr3, eax                     ; page table root
    mov eax, cr4
    or  eax, 1 << 5                  ; CR4.PAE
    mov cr4, eax
    mov ecx, 0xC0000080              ; IA32_EFER
    rdmsr
    or  eax, 1 << 8                  ; EFER.LME
    wrmsr
    mov eax, cr0
    or  eax, 0x80000000              ; CR0.PG (PE already set)
    mov cr0, eax
    jmp 0x08:lm_entry                ; enter 64-bit mode

bits 16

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
    mov bx, 0x0007                   ; page 0, light grey: in a VBE/graphics
                                     ; mode BL IS the colour - a stale 0
                                     ; made messages black = invisible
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
    mov bx, 0x0007                   ; colour (graphics modes), see puts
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
    mov [vbe_list0_off], ax
    mov ax, [es:di+16]              ; mode list segment
    mov [vbe_list0_seg], ax
    mov byte [vbe_pass], 0          ; pass 0: exactly 1024x768
                                    ; pass 1: >= 800x600
                                    ; pass 2: >= 640x480 (fallback)
.pass:
    mov ax, [vbe_list0_off]
    mov [vbe_list_off], ax
    mov ax, [vbe_list0_seg]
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
    cmp bx, 0xFFFF                  ; list terminator -> next pass
    je .nextpass
    cmp bx, 0x0100                  ; real VBE modes only (>= 100h)
    jb .scan
    mov cx, bx
    mov di, VBE_MODE_BUF
    mov ax, 0x4F01                  ; get mode info
    int 0x10
    cmp ax, 0x004F
    jne .scan

    mov ax, [es:di+0]               ; supported | graphics | LFB: ALL three
    and ax, 0x0091                  ; (a plain TEST passed on ANY bit)
    cmp ax, 0x0091
    jne .scan
    cmp byte [es:di+25], 32         ; 32 bpp
    jb .scan
    cmp byte [es:di+35], 16         ; blue field at bit 16 = BGR layout:
    je  .scan                       ; the canvas writes xRGB, skip it
    movzx eax, word [es:di+18]      ; width
    movzx edx, word [es:di+20]      ; height
    cmp byte [vbe_pass], 0
    jne .pass_not0
    cmp eax, 1024
    jne .scan
    cmp edx, 768
    jne .scan
    jmp .size_ok
.pass_not0:
    cmp byte [vbe_pass], 1
    jne .pass2
    cmp eax, 800
    jb .scan
    cmp edx, 600
    jb .scan
    jmp .size_ok
.pass2:
    cmp eax, 640
    jb .scan
    cmp edx, 480
    jb .scan
.size_ok:
    movzx eax, word [es:di+16]      ; pitch * height must fit the 12 MiB
    movzx edx, word [es:di+20]      ; early LFB window (6 PD entries) even
    mul edx                         ; when the LFB is not 2 MiB aligned
    cmp eax, 0x800000               ; <= 8 MiB (1920x1080x32 = 8.3 MB ok)
    ja .scan
    cmp dword [es:di+40], 0         ; needs a real LFB address
    je .scan

    mov bx, cx
    or bx, 0x4000                   ; LFB bit
    mov ax, 0x4F02                  ; set the mode
    int 0x10
    cmp ax, 0x004F
    jne .scan_after_fail            ; this mode failed: keep looking
    jmp .set_ok
.scan_after_fail:
    xor ax, ax
    mov es, ax
    jmp .scan
.set_ok:
    xor ax, ax
    mov es, ax
    mov dword [BOOTINFO_ADDR+56], 1
    movzx eax, word [es:di+18]      ; width
    mov [BOOTINFO_ADDR+60], eax
    movzx eax, word [es:di+20]      ; height
    mov [BOOTINFO_ADDR+64], eax
    movzx eax, word [es:di+16]      ; pitch
    mov [BOOTINFO_ADDR+68], eax
    mov eax, [es:di+40]             ; linear framebuffer physical
    mov [BOOTINFO_ADDR+72], eax
    mov dword [BOOTINFO_ADDR+76], 0
    ret
.nextpass:
    inc byte [vbe_pass]
    cmp byte [vbe_pass], 3
    jb  .pass
.done:
    ret

vbe_list0_seg: dw 0
vbe_list0_off: dw 0
vbe_pass:      db 0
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
    mov eax, [kernel_size]
    mov [BOOTINFO_ADDR+24], eax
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
    movzx eax, word [block_size]
    mov ecx, eax
    cmp dword [media_type], BOOT_MEDIA_HDD
    jne .legacy_lba
    ; HDD: the kernel partition comes from the TDF v0.1 directory
    cmp ecx, 512
    jne .tdf_fail                    ; TDF LBAs are 512-byte logical sectors
    call tdf_locate                  ; the TSP partition (system drive)
    jc  .tdf_fail
    call tfss_boot_record            ; kernel LBA/size/CRC32C from TFSS
    jc  .tdf_fail
    mov ecx, 512                     ; (the helpers clobber ECX)
    mov word [dap2+4], 0             ; tdf_read retargeted the shared DAP:
    mov word [dap2+6], KB_BUF >> 4   ; put the kernel read buffer back
    jmp .lba_ready
.legacy_lba:
    ; optical media: initial LBA = KERNEL_OFFSET / block_size
    mov eax, KERNEL_OFFSET
    xor edx, edx
    div ecx
    mov [cur_lba], eax
.lba_ready:
    ; blocks per chunk: 63 sectors is the lowest common int13h extended-read
    ; cap across real BIOSes (AMI/Award historically stop at 63 even though
    ; the DAP field allows 127); two chunked reads still move the kernel fast
    mov eax, CHUNK_BYTES             ; 16 KiB per read (see above); small
                                     ; reads are the safest on USB BIOSes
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
    cmp dword [media_type], BOOT_MEDIA_HDD
    jne .chunk
    call check_load_area             ; advisory: is 0x100000.. free RAM?
.chunk:
    mov al, '*'
    call putc_serial
    mov ebp, [kernel_size]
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
    mov ax, [dap2+2]                 ; BIOS reports the blocks it really moved
    test ax, ax
    jz  .cnt_ok                      ; 0 = this BIOS does not update the field
    cmp ax, [blocks]
    jb  .short_read                  ; fewer than asked: never trust it
.cnt_ok:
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

    ; per-chunk CRC32C (record v2): catches a bad read right where it
    ; happens, re-reads the chunk, and names it on failure
    cmp dword [media_type], BOOT_MEDIA_HDD
    jne .adv
    cmp byte [have_chunks], 0
    je  .adv
    mov esi, KERNEL_PHYS
    add esi, [copied]
    mov ecx, [chunk_len]
    call crc32c_mem
    mov ebx, [copied]
    shr ebx, 14                      ; chunk index (16 KiB units)
    mov edx, [ebx*4 + CHUNK_TAB]
    mov [bad_idx], ebx
    mov [bad_got], eax
    mov [bad_exp], edx
    cmp eax, edx
    jne .retry
.adv:
    mov byte [retries], 0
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
    cmp dword [media_type], BOOT_MEDIA_HDD
    jne .ret
    call verify_kernel               ; the image must match the record
    jc  .crc_fail
.ret:
    ret
.crc_fail:
    xor bx, bx
    mov ds, bx
    mov si, msg_crcfail
    call puts
    mov si, msg_exp
    call puts
    mov eax, [kernel_crc]
    call print_hex32
    mov si, msg_got
    call puts
    mov eax, [bad_got]
    call print_hex32
    mov si, msg_crlf
    call puts
    jmp .halt
.short_read:
    mov dword [bad_got], 0           ; 0/0 = short transfer, not a CRC miss
    mov dword [bad_exp], 0
.retry:
    xor bx, bx
    mov ds, bx
    inc byte [retries]
    cmp byte [retries], 4
    jae .chunk_fail
    mov ax, 0x0E7E                   ; '~' on screen: a chunk is re-read
    mov bx, 0x0007
    int 0x10
    jmp .chunk
.chunk_fail:
    mov si, msg_chunk1
    call puts
    mov eax, [bad_idx]
    call print_dec
    mov si, msg_exp
    call puts
    mov eax, [bad_exp]
    call print_hex32
    mov si, msg_got
    call puts
    mov eax, [bad_got]
    call print_hex32
    mov si, msg_crlf
    call puts
    jmp .halt
.tdf_fail:
    xor bx, bx
    mov ds, bx
    mov si, msg_tdffail
    call puts
    jmp .halt
.read_error:
    xor bx, bx
    mov ds, bx
    mov si, msg_readfail
    call puts
.halt:
    hlt
    jmp .halt

; ---- TDF v0.1 partition lookup ---------------------------------------------
; Finds the first directory entry whose type UUID is TSP (the system
; partition) and returns its first LBA in EAX ([tdf_first]/[tdf_last]). Everything is verified before it is trusted:
;   header : signature, version 0.1, geometry fields, CRC32C
;   dir    : 64 KiB CRC32C against the header
;   entry  : CRC32C, 32-bit LBAs, inside the usable range
; The primary copy (LBA 1 / 2..129) is tried first, then the backup copy
; at the end of the disk. Drive: 512-byte logical sectors (checked by
; the caller). Clobbers everything except SS:SP.
;
; Buffers: header sector at 0x0F00:0 (linear 0xF000), directory at
; 0x1000:0 (linear 0x10000, 64 KiB = KB_BUF, free until the kernel copy).
TDF_HDR_SEG     equ 0x0F00
TDF_DIR_SEG     equ 0x1000
TDF_ENTRIES     equ 512
TDF_DIR_SECTORS equ 128

; tdf_read: EAX = LBA (low dword), CX = sector count, BX = buffer segment
; (offset 0). CF=1 on failure after 3 attempts with a controller reset.
tdf_read:
    xor dx, dx
    mov ds, dx                       ; BIOS + our variables want real DS
    mov es, dx
    mov [dap2+2], cx
    mov word [dap2+4], 0
    mov [dap2+6], bx
    mov [dap2+8], eax
    mov dword [dap2+12], 0
    mov byte [tdf_tries], 3
.again:
    mov si, dap2
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jnc .ok
    xor ax, ax                       ; reset disk system, then retry
    mov dl, [boot_drive]
    int 0x13
    dec byte [tdf_tries]
    jnz .again
    stc
    ret
.ok:
    clc
    ret

; crc32c_update: running CRC in EAX over CX bytes at FS:SI (reflected
; CRC-32C, polynomial 0x82F63B78). Init (0xFFFFFFFF) and final xor are
; the caller's job so a CRC can be fed in several pieces.
crc32c_update:
    push dx
.byte:
    xor al, [fs:si]
    inc si
    mov dx, 8
.bit:
    shr eax, 1
    jnc .nx
    xor eax, 0x82F63B78
.nx:
    dec dx
    jnz .bit
    loop .byte
    pop dx
    ret

; crc32c_zero4: feed four zero bytes (the CRC field itself) into EAX
crc32c_zero4:
    push fs
    push si
    push cx
    xor cx, cx
    mov fs, cx
    mov si, tdf_zero4
    mov cx, 4
    call crc32c_update
    pop cx
    pop si
    pop fs
    ret

; tdf_try_copy: validate ONE copy. In: [tdf_hdr_lba] (header LBA).
; Out: CF=0 and EAX = kernel first LBA, or CF=1 (copy unusable).
; Sets [tdf_total] from a valid header.
tdf_try_copy:
    mov eax, [tdf_hdr_lba]
    mov cx, 1
    mov bx, TDF_HDR_SEG
    call tdf_read
    jc  .bad
    mov ax, TDF_HDR_SEG
    mov fs, ax
    cmp dword [fs:0], 0x52564154     ; "TAVR"
    jne .bad
    cmp dword [fs:4], 0x44545849     ; "IXTD"
    jne .bad
    cmp word [fs:8], 0               ; version major 0
    jne .bad
    cmp word [fs:10], 1              ; version minor 1
    jne .bad
    cmp dword [fs:12], 512           ; header size
    jne .bad
    cmp dword [fs:16], 0             ; flags
    jne .bad
    cmp dword [fs:40], 0             ; total LBAs: high dword must be 0
    jne .bad
    cmp dword [fs:44], 512           ; sector size
    jne .bad
    cmp dword [fs:48], TDF_ENTRIES
    jne .bad
    cmp dword [fs:52], 128           ; entry size
    jne .bad
    cmp dword [fs:56], 2             ; primary directory LBA
    jne .bad
    cmp dword [fs:64], TDF_DIR_SECTORS
    jne .bad
    ; header CRC32C: bytes 0..107, four zero bytes, bytes 112..511
    mov eax, 0xFFFFFFFF
    xor si, si
    mov cx, 108
    call crc32c_update
    call crc32c_zero4
    mov bx, TDF_HDR_SEG              ; (BX, not AX: EAX holds the CRC)
    mov fs, bx
    mov si, 112
    mov cx, 400
    call crc32c_update
    not eax
    mov bx, TDF_HDR_SEG
    mov fs, bx
    cmp eax, [fs:108]
    jne .bad
    mov eax, [fs:36]                 ; total LBAs of THIS table
    mov [tdf_total], eax
    cmp eax, 2048 + 129 + 1          ; room for metadata + usable space
    jbe .bad
    cmp dword [tdf_hdr_lba], 1       ; the backup header must be the very
    je  .primary_hdr                 ; last sector of the table's disk
    inc dword [tdf_hdr_lba]          ; (total == header LBA + 1)
    cmp eax, [tdf_hdr_lba]
    pushf
    dec dword [tdf_hdr_lba]
    popf
    jne .bad
.primary_hdr:
    ; directory LBA: primary = 2, backup = header LBA - 128
    mov eax, 2
    cmp dword [tdf_hdr_lba], 1
    je  .dirlba
    mov eax, [tdf_hdr_lba]
    sub eax, TDF_DIR_SECTORS
.dirlba:
    mov [tdf_dir_lba], eax
    ; read the 64 KiB directory in four 32-sector chunks
    mov word [tdf_chunk], 0
.chunk:
    movzx edx, word [tdf_chunk]
    mov eax, edx
    shl eax, 5                       ; * 32 sectors
    add eax, [tdf_dir_lba]
    mov bx, dx
    shl bx, 10                       ; * 0x400 paragraphs (16 KiB)
    add bx, TDF_DIR_SEG
    mov cx, 32
    call tdf_read
    jc  .bad
    inc word [tdf_chunk]
    cmp word [tdf_chunk], 4
    jb  .chunk
    ; directory CRC32C over all 64 KiB (two 32 KiB halves, one segment each)
    mov eax, 0xFFFFFFFF
    mov bx, TDF_DIR_SEG
    mov fs, bx
    xor si, si
    mov cx, 0x8000
    call crc32c_update
    mov bx, TDF_DIR_SEG + 0x800
    mov fs, bx
    xor si, si
    mov cx, 0x8000
    call crc32c_update
    not eax
    mov bx, TDF_HDR_SEG
    mov fs, bx
    cmp eax, [fs:112]
    jne .bad
    ; scan the 512 entries for the kernel type UUID
    mov word [tdf_idx], 0
    mov bx, TDF_DIR_SEG
.scan:
    mov fs, bx
    cmp dword [fs:0],  KERNEL_UUID0
    jne .next
    cmp dword [fs:4],  KERNEL_UUID1
    jne .next
    cmp dword [fs:8],  KERNEL_UUID2
    jne .next
    cmp dword [fs:12], KERNEL_UUID3
    jne .next
    ; candidate: verify the entry CRC32C (bytes 0..119, zero4, 124..127)
    mov eax, [fs:32]                 ; first LBA (low)
    mov [tdf_first], eax
    mov eax, [fs:40]                 ; last LBA (low)
    mov [tdf_last], eax
    cmp dword [fs:36], 0             ; first LBA high dword
    jne .bad
    cmp dword [fs:44], 0             ; last LBA high dword
    jne .bad
    mov eax, 0xFFFFFFFF
    xor si, si
    mov cx, 120
    call crc32c_update
    call crc32c_zero4
    mov si, 124
    mov cx, 4
    call crc32c_update
    not eax
    cmp eax, [fs:120]
    jne .bad
    ; geometry sanity: inside the usable range, big enough for the kernel
    mov eax, [tdf_first]
    cmp eax, 2048
    jb  .bad
    mov ecx, [tdf_last]
    cmp ecx, eax
    jb  .bad
    mov edx, [tdf_total]
    sub edx, 130                     ; last usable LBA = total - 130
    cmp ecx, edx
    ja  .bad
    clc
    ret
.next:
    add bx, 8                        ; 128-byte entry = 8 paragraphs
    inc word [tdf_idx]
    cmp word [tdf_idx], TDF_ENTRIES
    jb  .scan
.bad:
    stc
    ret

tdf_locate:
    mov dword [tdf_total], 0
    mov dword [tdf_hdr_lba], 1       ; primary copy first
    call tdf_try_copy
    jnc .done
    ; backup copy: its header is the LAST sector of the table's disk. The
    ; primary may be unreadable, so fall back to the BIOS disk size.
    mov eax, [tdf_total]
    test eax, eax
    jnz .have_total
    xor ax, ax
    mov ds, ax
    cmp dword [DPB_ADDR+20], 0       ; BIOS total sectors, high dword
    jne .fail
    mov eax, [DPB_ADDR+16]           ; BIOS total sectors, low dword
.have_total:
    cmp eax, 2048 + 129 + 1
    jbe .fail
    dec eax
    mov [tdf_hdr_lba], eax
    call tdf_try_copy
    jnc .done
.fail:
    stc
.done:
    pushf
    xor bx, bx
    mov ds, bx
    mov es, bx
    popf
    ret

; ---- TFSS boot record + kernel verification --------------------------------
; Boot record (512 B) at TSP first LBA + 1, mirror at first LBA + 9
; (4K block 1 of the filesystem): the sectors behind each superblock are
; unused by TFSS, so the record can never collide with filesystem data.
;   +0  "TBR1"  +4 u32 version (1)  +8 u32 first 4K block of the kernel
;   file (FS-relative, the file is stored contiguously)  +12 u32 kernel
;   size in bytes  +16 u32 CRC32C of the kernel bytes  +508 u32 CRC32C of
;   bytes 0..507.
; tfss_boot_record: needs [tdf_first]/[tdf_last] from tdf_locate. Sets
; [cur_lba], [kernel_size], [kernel_crc]. CF=1 when neither copy is valid.
tfss_boot_record:
    mov byte [tbr_try], 0
.try:
    mov eax, [tdf_first]
    add eax, 1
    cmp byte [tbr_try], 0
    je  .rd
    add eax, 8                       ; mirror copy: block 1, sector 1
.rd:
    mov cx, 1
    mov bx, TDF_HDR_SEG
    call tdf_read
    jc  .nextc
    mov bx, TDF_HDR_SEG
    mov fs, bx
    cmp dword [fs:0], 0x31524254     ; "TBR1"
    jne .nextc
    mov eax, [fs:4]
    cmp eax, 1                       ; v1: whole-image CRC only
    je  .ver_ok
    cmp eax, 2                       ; v2: + per-16KiB-chunk CRC table
    jne .nextc
.ver_ok:
    mov eax, 0xFFFFFFFF
    xor si, si
    mov cx, 508
    call crc32c_update
    not eax
    mov bx, TDF_HDR_SEG
    mov fs, bx
    cmp eax, [fs:508]
    jne .nextc
    mov eax, [fs:8]                  ; first kernel block (FS-relative)
    cmp eax, 42                      ; below the TFSS data area = bogus
    jb  .nextc
    cmp eax, 0x10000000
    jae .nextc
    mov ecx, [fs:12]                 ; kernel size
    test ecx, ecx
    jz  .nextc
    cmp ecx, 0x1000000               ; > 16 MiB: not a kernel we can map
    ja  .nextc
    shl eax, 3                       ; block -> sector
    add eax, [tdf_first]
    jc  .nextc
    mov edx, ecx
    add edx, 511
    shr edx, 9                       ; kernel sectors
    add edx, eax
    jc  .nextc
    dec edx                          ; last kernel sector
    cmp edx, [tdf_last]
    ja  .nextc                       ; must stay inside the partition
    mov [cur_lba], eax
    mov [kernel_size], ecx
    mov byte [have_chunks], 0
    cmp dword [fs:4], 2
    jne .nochunks
    cmp dword [fs:20], CHUNK_BYTES   ; table geometry must match this loader
    jne .nextc
    mov eax, ecx
    add eax, CHUNK_BYTES - 1
    shr eax, 14
    cmp eax, [fs:24]                 ; chunk count consistent with the size
    jne .nextc
    cmp eax, MAX_CHUNKS
    ja  .nextc
    mov byte [have_chunks], 1
.nochunks:
    mov ecx, [fs:16]
    mov [kernel_crc], ecx
    clc
    ret
.nextc:
    inc byte [tbr_try]
    cmp byte [tbr_try], 2
    jb  .try
    stc
    ret

; crc32c_mem: ESI = address, ECX = length (flat 32-bit DS) -> EAX = CRC32C
crc32c_mem:
    mov eax, 0xFFFFFFFF
.byte:
    xor al, [esi]
    inc esi
    mov dx, 8
.bit:
    shr eax, 1
    jnc .nx
    xor eax, 0x82F63B78
.nx:
    dec dx
    jnz .bit
    dec ecx
    jnz .byte
    not eax
    ret

; verify_kernel: CRC32C of the whole image copied to KERNEL_PHYS against
; the boot record. CF=1 on mismatch; [bad_got] holds the computed value.
verify_kernel:
    call restore_flat
    mov esi, KERNEL_PHYS
    mov ecx, [kernel_size]
    call crc32c_mem
    mov [bad_got], eax
    xor bx, bx
    mov ds, bx
    cmp eax, [kernel_crc]
    jne .bad
    clc
    ret
.bad:
    stc
    ret

; print_hex32: EAX as 8 hex digits via BIOS teletype
print_hex32:
    mov ecx, 8
.l:
    rol eax, 4
    push eax
    and al, 0x0F
    add al, '0'
    cmp al, '9'
    jbe .p
    add al, 7
.p:
    mov ah, 0x0E
    mov bx, 0x0007                   ; colour (graphics modes), see puts
    int 0x10
    pop eax
    loop .l
    ret

; check_load_area: advisory only. Looks for an E820 "usable" entry that
; covers [0x100000, 0x100000 + kernel_size). If the BIOS does not list the
; load area as free RAM the loader says so (a likely cause of a corrupted
; image) but still tries - a wrong guess must not brick a working boot.
check_load_area:
    xor bx, bx
    mov ds, bx
    mov cx, [mmap_count]
    mov si, MMAP_ADDR
.e:
    test cx, cx
    jz  .warn
    cmp dword [si+16], 1             ; type 1 = usable RAM
    jne .nx
    cmp dword [si+4], 0              ; base must be below 4 GiB
    jne .nx
    cmp dword [si], 0x100000         ; base <= 1 MiB
    ja  .nx
    cmp dword [si+12], 0             ; length >= 4 GiB: covers everything
    jne .ok
    mov eax, [si]
    add eax, [si+8]                  ; end of the region
    jc  .ok
    mov edx, 0x100000
    add edx, [kernel_size]
    cmp eax, edx
    jae .ok
.nx:
    add si, 24
    dec cx
    jmp .e
.warn:
    mov si, msg_e820warn
    call puts
.ok:
    ret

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

    ; VBE LFB -> 0xFFFFFFFFBF400000 via the six free 2 MiB entries at the
    ; top of PD_HIGH (kernel window = entries 0..31, so 506..511 are free =
    ; 12 MiB). The LFB start is NOT necessarily 2 MiB aligned: the kernel
    ; adds (fb_phys & 0x1FFFFF) to the virtual base.
    cmp dword [BOOTINFO_ADDR+56], 0
    je .nolfb
    mov eax, [BOOTINFO_ADDR+72]      ; LFB physical (32-bit, below 4 GiB)
    and eax, 0xFFE00000              ; 2 MiB align
    or  eax, PAGE_PRESENT | PAGE_WRITE | PAGE_HUGE
    mov edi, PD_HIGH_ADDR + 506*8
    mov ecx, 6
.lfbfill:
    mov [edi], eax
    mov dword [edi+4], 0
    add eax, 0x200000
    add edi, 8
    loop .lfbfill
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
    mov eax, 0x0000FF00              ; green block: stage2 reached long mode
    xor ebx, ebx
    call paint_marker64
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

; paint_marker64: 32x16 px block at the LFB origin (EAX = 0x00RRGGBB colour,
; EBX = x offset in pixels). Screen-visible boot progress for machines with
; no serial port, where BIOS text is gone once long mode is entered.
paint_marker64:
    cmp dword [BOOTINFO_ADDR+56], 0
    je .none
    mov edi, [BOOTINFO_ADDR+72]
    and edi, 0x1FFFFF
    mov rdx, 0xFFFFFFFFBF400000
    add rdi, rdx
    lea rdi, [rdi + rbx*4]
    mov r8d, [BOOTINFO_ADDR+68]      ; pitch
    mov edx, 16
.row:
    push rdi
    mov ecx, 32
    rep stosd
    pop rdi
    add rdi, r8
    dec edx
    jnz .row
.none:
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
msg_tdffail:  db "stage2: TDF/TFSS boot record invalid or no system partition", 13, 10, 0
msg_crcfail:  db "stage2: kernel image CRC32C mismatch", 0
msg_chunk1:   db "stage2: kernel chunk ", 0
msg_exp:      db " exp ", 0
msg_got:      db " got ", 0
msg_e820warn: db "stage2: warning: E820 lacks free RAM at 1 MiB", 13, 10, 0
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
kernel_size: dd KERNEL_SIZE          ; HDD: replaced by the boot record
kernel_crc:  dd 0
have_chunks: db 0
retries:     db 0
bad_idx:     dd 0
bad_exp:     dd 0
bad_got:     dd 0
tbr_try:     db 0
tdf_total:   dd 0
tdf_hdr_lba: dd 0
tdf_dir_lba: dd 0
tdf_first:   dd 0
tdf_last:    dd 0
tdf_chunk:   dw 0
tdf_idx:     dw 0
tdf_tries:   db 0
tdf_zero4:   dd 0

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
