/* fs/tfsd.h - TFSD: TavrixOS durable filesystem (signature "1HrL")
 *
 * A journaled inode-based filesystem on the ATA disk:
 *   - 4 KiB blocks, LBA-aliased (8 sectors per block)
 *   - superblock + mirrored copy, both CRC32-protected
 *   - inode table (256 inodes x 128B, per-inode CRC32): 12 direct block
 *     pointers + one single-indirect -> files up to ~4 MB
 *   - directories as regular files of 264-byte dirents, NAME_MAX 255,
 *     PATH_MAX 255, resolved component by component
 *   - redo journal (WAL): every mutation is one transaction - journal
 *     header + payload blocks, commit record, then apply; recovery on
 *     mount replays the last committed transaction
 *   - allocator state is derived, not stored: free blocks are computed
 *     from the inode table at mount (no on-disk bitmap to corrupt)
 */
#ifndef TAVRIX_FS_TFSD_H
#define TAVRIX_FS_TFSD_H

#include <stdint.h>
#include <stdbool.h>

#define TFS_PATH_MAX 256                /* 255 chars + NUL               */
#define TFS_NAME_MAX 256                /* component: 255 chars + NUL    */

typedef struct {
    char     name[TFS_NAME_MAX];
    uint32_t size;
    bool     is_dir;
} tfsd_ent_t;

/* mount (or fresh-format) TFSD on the ATA disk */
bool tfsd_mount(void);
bool tfsd_mounted(void);
bool tfsd_fresh_format(void);           /* this boot formatted the disk  */
/* drop all caches and reload from disk - runs journal recovery first */
bool tfsd_remount(void);
/* v2: explicitly re-create the filesystem (metadata wiped, store
 * reseeds via the fresh flag). Mount never erases a non-blank disk on
 * its own any more - fresh filesystems only come from here. */
bool tfsd_format(void);
/* v2.1 disk manager: resize the MOUNTED TFS partition (label must
 * match its TDF entry). Shrink verifies every referenced data block
 * survives; grow refuses ranges claimed by data partitions (nested
 * system partitions are tolerated). Rewrites the superblock pair with
 * the new geometry, commits the TDF entry and remounts. */
bool tfsd_resize(const char *label, uint32_t size_lbas);
uint32_t tfsd_fs_start_lba(void);       /* mount point LBA (0 = none)   */

/* paths are slash-separated from the FS root: "docs/readme.txt" */
bool tfsd_put(const char *path, const void *data, uint32_t len);
bool tfsd_get(const char *path, void *buf, uint32_t buflen,
              uint32_t *len_out);       /* verifies the content CRC32    */
bool tfsd_size(const char *path, uint32_t *len_out);
bool tfsd_stat(const char *path, uint32_t *size, bool *is_dir);
bool tfsd_delete(const char *path);     /* files only                    */
bool tfsd_mkdir(const char *path);
bool tfsd_rmdir(const char *path);      /* empty directories only        */

unsigned tfsd_dir_entries(const char *path);   /* 0 when not a dir       */
bool tfsd_list(const char *path, tfsd_ent_t *out, unsigned max,
               unsigned *n_out);
uint32_t tfsd_used_bytes(void);

/* bring-up helpers (used by the self tests) */
bool tfsd_debug_crash_put(const char *path, const void *data, uint32_t len);
     /* commits the journal transaction but skips applying it, then
        drops all caches and remounts - recovery must replay the tx */
bool tfsd_debug_corrupt_inode(const char *path);
     /* flips one byte inside the file's on-disk inode; a remount must
        detect the CRC mismatch and quarantine the inode */

#endif /* TAVRIX_FS_TFSD_H */
