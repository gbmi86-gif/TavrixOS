/* user/user.ld.tmpl - ring-3 program layout.
 * 269484032 is replaced with a decimal VA by the build (one 1 MiB slot
 * per program: 0x10000000 + i * 0x100000) - keep it in sync with
 * scripts/mkimage.py USER_BASE.
 *
 * PHDRS splits text (R-X) from data (RW-) so no LOAD segment carries
 * RWX flags together - modern ld warns about such segments.
 */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
PHDRS {
    text PT_LOAD FLAGS(5);   /* R-X */
    data PT_LOAD FLAGS(6);   /* RW- */
}
SECTIONS {
    . = 269484032;
    /* NO page gap between text and data: the loader (uload) maps
     * ceil(flat-binary-size) pages and .bss is NOBITS - a page-aligned
     * gap would push .bss onto an unmapped page (BUG-014). The PHDRS
     * split alone keeps the ld RWX warning away. */
    /* BUG-042: the uload loader starts execution at the base (entry is
     * reported as base by convention), so _start must be the FIRST text
     * bytes - a program whose stubs are emitted before _start (several
     * call sites defeat gcc's static-elimination, pingdemo did exactly
     * that) jumped into a helper instead. .text.first pins it. */
    .text   : { KEEP(*(.text.first)) *(.text*) } :text
    .rodata : { *(.rodata*) }        :text
    .data   : { *(.data*) }          :data
    .bss    : { *(.bss*) *(COMMON) } :data
    /DISCARD/ : { *(.eh_frame*) *(.comment*) *(.note*) }
}
