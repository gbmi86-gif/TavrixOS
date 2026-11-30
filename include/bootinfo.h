/* bootinfo.h - Shared handoff structure between the BIOS bootloader
 * (boot/stage2.asm) and the TavrixOS kernel. Written by stage2 at
 * physical address 0x7000 before the kernel entry point is jumped to.
 * The kernel copies it into its own memory on startup.
 */
#ifndef TAVRIX_BOOTINFO_H
#define TAVRIX_BOOTINFO_H

#include <stdint.h>

/* ASCII "TVRX" stored little-endian (T=0x54 V=0x56 R=0x52 X=0x58) */
#define BOOTINFO_MAGIC    0x58525654u
#define BOOTINFO_ADDR     0x7000u      /* phys addr of bootinfo_t   */
#define BOOTINFO_MM_ADDR  0x6000u      /* phys addr of memmap array */
#define BOOTINFO_MM_MAX   128u         /* max E820 entries          */

#define BOOT_MEDIA_HDD    0u
#define BOOT_MEDIA_CDROM  1u

/* One E820 memory map entry (24 bytes, matches bios e820 layout padded) */
typedef struct {
    uint64_t base;    /* physical start address */
    uint64_t length;  /* region length in bytes  */
    uint32_t type;    /* 1=usable 2=reserved 3=ACPI reclaim 4=NVS 5=bad */
    uint32_t acpi;    /* ACPI 3.0 extended flags (if present) */
} bootinfo_memmap_t;

/* Handoff structure - offsets are mirrored by equ directives in stage2.asm */
typedef struct {
    uint32_t magic;         /* +0  BOOTINFO_MAGIC */
    uint32_t memmap_count;  /* +4  number of E820 entries */
    uint64_t memmap_addr;   /* +8  physical address of bootinfo_memmap_t[] */
    uint64_t kernel_phys;   /* +16 physical address of kernel image */
    uint64_t kernel_size;   /* +24 bytes of kernel image loaded from disk */
    uint64_t pml4_phys;     /* +32 physical address of boot page table root */
    uint32_t block_size;    /* +40 int13h block size: 512 (hdd) or 2048 (cd) */
    uint32_t boot_drive;    /* +44 DL register at boot */
    uint32_t media_type;    /* +48 BOOT_MEDIA_* */
    uint32_t reserved;      /* +52 padding, keep struct 8-byte aligned */
    /* VBE linear framebuffer (all zero when text mode is kept) */
    uint32_t fb_present;    /* +56 1 if a VBE LFB mode was set        */
    uint32_t fb_width;      /* +60 pixels                             */
    uint32_t fb_height;     /* +64 pixels                             */
    uint32_t fb_pitch;      /* +68 bytes per scanline                 */
    uint64_t fb_phys;       /* +72 LFB physical address               */
} bootinfo_t;               /* +80 total */

#endif /* TAVRIX_BOOTINFO_H */
