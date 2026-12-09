; boot/stage1.asm - TavrixOS BIOS boot sector (exactly 512 bytes)
;
; Responsibilities:
;   - set up real mode segments/stack
;   - detect the boot media block size (int 13h AH=48h):
;       HDD (512B sectors): read stage2 from LBA 130 into 0x7E00
;           (LBA 1..129 hold the TDF v0.1 header + directory)
;       CD  (2048B sectors): El Torito already loaded the whole loader
;           blob (stage1+stage2) contiguously into 0x7C00, so stage2 is
;           already at 0x7E00 - skip the read and jump
;   - load stage2 (8 sectors = 4 KiB) to 0x7E00 via BIOS extended read
;     (int 13h AH=42h, LBA addressing)
;   - jump to stage2, handing over DL (boot drive number)
;
; Disk layout contract (TDF v0.1): LBA 0 stage1, LBA 1..129 TDF header +
; directory, LBA 130..137 stage2, LBA 138..2047 reserved bootloader zone;
; partitions start at LBA 2048. The kernel is found through the TDF
; directory (type TAVRIX_KERNEL) - see boot/stage2.asm.
;
; Assembled flat (nasm -f bin). Loaded by BIOS at 0x7C00.

STAGE1_BASE        equ 0x7C00
STAGE2_LOAD        equ 0x7E00
STAGE2_LBA         equ 130            ; TDF v0.1: LBA 1..129 = header + directory
STAGE2_SECTORS     equ 8
MEDIA_BLOCK_CD     equ 2048

org STAGE1_BASE
bits 16

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, STAGE1_BASE          ; stack grows down below the code
    mov [boot_drive], dl         ; BIOS passes boot drive in DL

    mov si, msg_hello
    call puts
    mov al, '1'                  ; serial trace: stage1 running
    call putc_serial

    ; --- stage2 is either already in RAM (CD) or must be read (HDD) ---
    call detect_media
    mov al, 'H'                  ; trace: media type seen by stage1
    cmp byte [is_cd], 0
    je .hdd_path
    mov al, 'D'
    call putc_serial
    jmp .have_stage2             ; El Torito blob already covers 0x7E00
.hdd_path:
    call putc_serial
    mov si, dap
    mov ah, 0x42                 ; extended read
    mov dl, [boot_drive]
    int 0x13
    jc  .disk_error
.have_stage2:
    mov al, 'r'                  ; trace: stage2 in place at 0x7E00
    call putc_serial

    ; --- hand off to stage2 ---
    mov dl, [boot_drive]         ; stage2 re-saves it
    jmp 0:STAGE2_LOAD

.disk_error:
    mov si, msg_error
    call puts
.halt:
    hlt
    jmp .halt

; putc_serial: raw COM1 output - boot trace without a VGA console
putc_serial:
    push dx
    push ax
    mov dx, 0x3FD                ; LSR
.wait:
    in al, dx
    test al, 0x20
    jz .wait
    pop ax
    mov dx, 0x3F8
    out dx, al
    pop dx
    ret

; puts: print NUL-terminated string at DS:SI via BIOS teletype
puts:
    lodsb
    or al, al
    jz .done
    mov ah, 0x0E
    int 0x10
    jmp puts
.done:
    ret

; detect_media: int 13h AH=48h -> bytes per sector. A 2048-byte media is
; an optical disc: El Torito already loaded the whole loader blob
; (stage1+stage2) contiguously into 0x7C00, so stage2 sits ready at
; 0x7E00 and no re-read is needed. Anything else (512B HDD, or a BIOS
; without AH=48h) uses the disk layout and reads stage2 from LBA 1.
detect_media:
    mov byte [is_cd], 0
    mov word [dap+8], STAGE2_LBA ; default: HDD layout (LBA 130 fits a word)
    mov word [dpb], 30           ; result buffer size
    mov si, dpb
    mov ah, 0x48                 ; read drive parameters
    mov dl, [boot_drive]
    int 0x13
    jc  .fin
    mov ax, [dpb+24]             ; bytes per sector field
    cmp ax, MEDIA_BLOCK_CD
    jne .fin
    mov byte [is_cd], 1
.fin:
    ret

msg_hello: db "TavrixOS stage1 booting", 13, 10, 0
msg_error: db "stage1: disk read error", 13, 10, 0

boot_drive: db 0
is_cd:     db 0

; drive parameter buffer for the AH=48h media query
align 4
dpb: times 34 db 0

; Disk Address Packet for int 13h AH=42h
align 8
dap:
    db 0x10, 0                   ; size, reserved
    dw STAGE2_SECTORS            ; sectors to read
    dw STAGE2_LOAD               ; buffer offset
    dw 0                         ; buffer segment
    dq STAGE2_LBA                ; starting LBA

; pad out to the partition-table area, leave it empty (whole-disk image),
; then the mandatory boot signature
times 510-($-$$) db 0
dw 0xAA55
