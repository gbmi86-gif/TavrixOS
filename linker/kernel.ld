/* TavrixOS kernel linker script.
 * Virtual base: 0xFFFFFFFF80100000 (higher half, -2 GiB canonical).
 * Physical load base: 0x100000 (1 MiB) - matches boot/stage2.asm which
 * copies the flat image there and maps phys 0..64MB into the window.
 * _start (in .text.boot) MUST be the first byte of .text so the flat
 * kernel.bin starts exactly at the entry point. */

OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

KERNEL_VMA = 0xFFFFFFFF80100000;
KERNEL_LMA = 0x100000;

SECTIONS
{
    . = KERNEL_VMA;

    .text : AT(KERNEL_LMA) {
        *(.text.boot)
        *(.text .text.*)
    }

    .rodata : {
        *(.rodata .rodata.*)
    }

    .data : {
        *(.data .data.*)
    }

    .bss (NOLOAD) : ALIGN(8) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(8);
        __bss_end = .;
    }

    _end = .;

    /DISCARD/ : {
        *(.eh_frame .eh_frame.*)
        *(.note .note.*)
        *(.comment .comment.*)
    }
}
