/* fs/tdf.h - TDF: TavrixOS Disk format (partition table, v1).
 *
 * One 512-byte header sector at TDF_LBA - the first sector after the
 * 4 KiB stage2 (LBA 1..8), still inside the reserved bootloader/BIOS
 * zone below LBA 0x10000. CRC32-protected, up to 12 partitions of 32
 * bytes each. The kernel reads its geometry from here (filesystem
 * region, ring-3 archive) instead of hardcoded LBAs; media without a
 * valid TDF falls back to the legacy layout compiled into the kernel.
 */
#ifndef TAVRIX_FS_TDF_H
#define TAVRIX_FS_TDF_H

#include <stdint.h>
#include <stdbool.h>

#define TDF_MAGIC       "TDF1"
#define TDF_VERSION     1u
#define TDF_LBA         9u            /* stage1=0, stage2=1..8, TDF=9   */
#define TDF_MAX_PARTS   12u

#define TDF_P_BOOT      1u            /* stage1 + stage2 + header zone  */
#define TDF_P_KERNEL    2u            /* flat kernel image              */
#define TDF_P_USERARC   3u            /* ring-3 program archive (TVRA)  */
#define TDF_P_TFS       4u            /* TFSD data partition            */
#define TDF_P_DATA      5u            /* user-created raw data volume   */

/* The C: drive model: ONE TFSS partition per install - the whole
 * drive the user sized at install time (default ~10 GiB), formatted
 * TFSS and holding operation/ + program/ + users/ inside it. There
 * are no per-folder partitions; the test images use a small disk
 * (50 MB) so the data partition there is scaled down accordingly. */
#define TDF_DATA_DEFAULT_LBA 20971520ull    /* ~10 GiB at 512 B/sector */

#define TDF_F_RDONLY    1u            /* partition flags: bit 0         */
#define TDF_ALIGN       8u            /* partitions align to one 4K blk */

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

/* v2.1 disk manager: the header is writable now. Every mutation
 * rebuilds the 512B header and rewrites LBA 9 with a fresh CRC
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
uint32_t tdf_tab_lbas(unsigned dev);    /* disk size from the header   */
unsigned tdf_tab_parts(unsigned dev);
const tdf_part_t *tdf_tab_part(unsigned dev, unsigned i);
bool     tdf_tab_create(unsigned dev, const char *label,
                        uint32_t size_lbas);
bool     tdf_tab_delete(unsigned dev, const char *label);
bool     tdf_tab_resize(unsigned dev, const char *label,
                        uint32_t size_lbas);
bool     tdf_tab_commit(unsigned dev);
#endif
