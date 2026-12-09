/* fs/tdf.h - TDF: TavrixOS Disk Format v0.1 (partition map).
 *
 * TDF replaces MBR/GPT. It is the BOOTLOADER's partition map and is
 * independent of the kernel and of the OS filesystem (TFSS). The spec
 * is the Python prototype tdf/tdf_tool.py - this file and fs/tdf.c
 * implement exactly that on-disk format:
 *
 *   LBA 0          stage1 (BIOS boot sector, not part of TDF)
 *   LBA 1          primary header, 512 B, signature "TAVRIXTD", CRC32C
 *   LBA 2..129     primary directory: 512 entries x 128 B = 64 KiB
 *   LBA 130..2047  bootloader zone (stage2 at 130..137), never a partition
 *   LBA 2048..     partitions, starts 1 MiB aligned (64-bit LBAs on disk)
 *   last 129 LBAs  backup directory + backup header (same generation)
 *
 * The kernel reads the table at mount, uses the higher-generation valid
 * copy, and every mutation rewrites BOTH copies (backup first, so a
 * crash always leaves one intact copy). Partition type is a UUID on
 * disk; tdf_part_t.type below is the kernel's small-integer view of it.
 * LBAs are narrowed to 32 bits in memory (disks up to 2 TiB); a table
 * that needs more is rejected.
 */
#ifndef TAVRIX_FS_TDF_H
#define TAVRIX_FS_TDF_H

#include <stdint.h>
#include <stdbool.h>

#define TDF_MAGIC       "TAVRIXTD"
#define TDF_HDR_LBA     1u            /* primary header                 */
#define TDF_LBA         TDF_HDR_LBA   /* historical name (tests)        */
#define TDF_DIR_LBA     2u            /* primary directory, 128 sectors */
#define TDF_DIR_SECTORS 128u
#define TDF_ENTRIES     512u
#define TDF_ENTRY_SIZE  128u
#define TDF_FIRST_USABLE 2048u
#define TDF_BACKUP_SECTORS 129u       /* directory + header at the end  */
#define TDF_MAX_PARTS   12u           /* kernel-side cap (in-memory)    */

#define TDF_P_BOOT      1u            /* legacy name, no on-disk entry  */
#define TDF_P_KERNEL    2u            /* TAVRIX_KERNEL  (flat image)    */
#define TDF_P_USERARC   3u            /* TAVRIX_USERARC (TVRA archive)  */
#define TDF_P_TFS       4u            /* TSP: the TFSS filesystem       */
#define TDF_P_DATA      5u            /* TAVRIX_DATA (user volume)      */
#define TDF_P_OTHER     6u            /* any other UUID, preserved      */

/* The C: drive model: ONE TFSS partition per install - the whole
 * drive the user sized at install time (default ~10 GiB), formatted
 * TFSS and holding operation/ + program/ + users/ inside it. There
 * are no per-folder partitions; the test images use a small disk
 * (64 MB) so the data partition there is scaled down accordingly. */
#define TDF_DATA_DEFAULT_LBA 20971520ull    /* ~10 GiB at 512 B/sector */

#define TDF_F_RDONLY    1u            /* partition flags: bit 0         */
#define TDF_ALIGN       8u            /* sizes round to one 4K block    */
#define TDF_START_ALIGN 2048u         /* partition starts: 1 MiB        */

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint32_t start_lba;
    uint32_t size_lbas;
    char     label[16];
} tdf_part_t;                         /* 32 bytes, dense header stride */

/* probe + validate the header once (idempotent; false = no TDF) */
bool tdf_load(void);
unsigned tdf_part_count(void);        /* 0 when no valid TDF           */
const tdf_part_t *tdf_part(unsigned i);
const tdf_part_t *tdf_find(uint32_t type);   /* first of a type or NULL */

/* v2.1 disk manager: the table is writable. Every mutation rebuilds
 * header + directory and rewrites both copies with fresh CRC32C
 * (tdf_commit). Resizing the MOUNTED TFS partition must go through
 * tfsd_resize - the superblock and the table entry have to change
 * together, and the allocator state is re-derived afterwards. */
bool tdf_create(const char *label, uint32_t size_lbas);
     /* first-fit TDF_P_DATA partition, 4K-aligned, >= 1024 LBAs */
bool tdf_delete(const char *label);
     /* refuses system partitions (BOOT/KERNEL/USERARC) and the
        currently mounted TFS */
bool tdf_entry_set_size(unsigned idx, uint32_t size_lbas);
     /* resize one entry + commit (tfsd_resize validates first) */
bool tdf_commit(void);                /* rewrite the header sector     */

/* v2.1 disk management: one table per block device. dev indexes the
 * block-device list (0 = boot disk, 1 = first data disk, ...); all the
 * boot-disk policies carry over, and data disks may additionally
 * resize their unmounted partitions with an overlap check. */
bool     tdf_tab_valid(unsigned dev);   /* probed + valid TDF          */
uint32_t tdf_tab_lbas(unsigned dev);    /* disk size from the header*/
unsigned tdf_tab_parts(unsigned dev);
const tdf_part_t *tdf_tab_part(unsigned dev, unsigned i);
bool     tdf_tab_create(unsigned dev, const char *label,
                        uint32_t size_lbas);
bool     tdf_tab_delete(unsigned dev, const char *label);
bool     tdf_tab_resize(unsigned dev, const char *label,
                        uint32_t size_lbas);
bool     tdf_tab_commit(unsigned dev);

/* choose the disk that carries the TFSS (TSP) system partition, make it
 * the default block device; returns its index (0 when none) */
unsigned tdf_select_boot_disk(void);

/* Re-read BOTH on-disk copies of dev's table straight from the media
 * (the cache is bypassed) and look up `label`. Returns how many valid
 * copies (0..2) contain it with the same size; the size and part-count outputs get
 * the values from the first valid copy. Used by the self tests to prove
 * a commit really reached the disk. */
unsigned tdf_tab_disk_probe(unsigned dev, const char *label,
                            uint32_t *size_lbas, unsigned *nparts);
#endif
