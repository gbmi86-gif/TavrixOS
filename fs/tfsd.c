/* fs/tfsd.c - TFSD: TavrixOS durable filesystem (signature "1HrL").
 *
 * Bring-up rule from the 0.3 debugging saga (BUG-007): the ATA driver
 * only ever sees the static bounce buffer - no heap page is ever handed
 * to a port write, every block is transferred as 8 single-sector
 * commands. On top of that TFSD adds the real filesystem machinery:
 * superblock + mirror (CRC32), 4K blocks, a 256-entry inode table with
 * per-inode CRC32, 264-byte dirents (NAME_MAX 255), 255-char paths, a
 * redo journal (WAL with commit record + mount-time replay) and a
 * derived free-block bitmap (rebuilt from the inode table, so there is
 * no allocator bitmap on disk to corrupt).
 */
#include "fs/tfsd.h"
#include "fs/tdf.h"
#include "fs/ata.h"
#include "drivers/driver.h"
#include "crypto/crc32.h"
#include "time/time.h"
#include "kernel/string.h"
#include "kernel/kprintf.h"
#include "../cpu/spinlock.h"

/* IRQ-safe on purpose: the holder runs disk I/O under this lock. With a
 * plain spin_lock a holder preempted by the timer tick could be starved
 * by a spinner on the same CPU that has interrupts off (syscall context)
 * - a permanent deadlock seen as a hang in tfsd_get (cpu_relax loop on
 * fs_lock, other CPU idle). The ATA lock below was already irqsave. */
static spinlock_t fs_lock;
static bool tfsd_put_impl(const char *path, const void *data, uint32_t len);
static bool tfsd_get_impl(const char *path, void *buf, uint32_t buflen,
                          uint32_t *len_out);
static bool tfsd_stat_impl(const char *path, uint32_t *size, bool *is_dir);
static bool tfsd_size_impl(const char *path, uint32_t *len_out);
static bool tfsd_delete_impl(const char *path);
static bool tfsd_mkdir_impl(const char *path);
static bool tfsd_rmdir_impl(const char *path);
static bool tfsd_list_impl(const char *path, tfsd_ent_t *out, unsigned max,
                           unsigned *count_out);
static uint32_t tfsd_used_bytes_impl(void);
static bool tfsd_remount_impl(void);
static bool tfsd_debug_crash_put_impl(const char *path, const void *data,
                                      uint32_t len);
static bool tfsd_debug_corrupt_inode_impl(const char *path);
/* BUG-023: one coarse lock around every public entry point. Until 0.9
 * all callers came from a single thread; 0.10 made processes flush
 * their fd table on exit (process_close_files -> tfsd_put) while other
 * tasks read/stat concurrently, and the icache/journal state is not
 * safe against that. The ATA layer takes its own lock underneath, so
 * the lock order is fs_lock -> ata lock, one direction only. */

/* ---- geometry (FS-relative 4K blocks; block b = 8 LBAs) ----
 * v2: the region comes from the TDF partition table when the disk
 * carries one; the constants below are the legacy fallback layout and
 * the sizing maximum for the static allocator bitmaps. */
#define TFS_BLOCK        4096u
#define TFS_SPB          8u
#define TFS_START_LBA    0x11000u
#define TFS_TOTAL_LBAS   131072u
#define TFS_TOTAL_BLOCKS_MAX ((TFS_TOTAL_LBAS - TFS_START_LBA) / TFS_SPB)

#define SB_BLOCK         0u
#define SB_MIRROR_BLOCK  1u
#define JRNL_BLOCK       2u
#define JRNL_BLOCKS      32u     /* 1 header + up to 16 payloads        */
#define ITBL_BLOCK       34u
#define ITBL_BLOCKS      8u
#define DATA_BLOCK       42u
#define DATA_BLOCKS_MAX  (TFS_TOTAL_BLOCKS_MAX - DATA_BLOCK)  /* 7638 */

#define TFS_MAGIC        "1HrL"  /* the filesystem signature            */
#define TFS_LABEL        "TFSD"
#define TFS_VERSION      1u
#define TFS_ROOT_INO     1u
#define TFS_INODES       256u
#define TFS_INODE_SIZE   128u
#define TFS_INO_PER_BLK  (TFS_BLOCK / TFS_INODE_SIZE)     /* 32 */
#define TFS_NDIRECT      12u
#define TFS_IND_N        (TFS_BLOCK / 4u)                 /* 1024 */
#define TFS_MODE_REG     1u
#define TFS_MODE_DIR     2u
#define TFS_JMAGIC       "JRNL"
#define TFS_TX_MAX       16u
#define TFS_DIR_ENT      264u    /* ino u32 + nlen u8 + pad + name[256] */
#define TFS_DIR_PER_BLK  15u
/* BUG-059: the entry cap must match the real geometry (12 blocks x 15
 * slots = 180). The old fixed 128 let dir_add grow a directory past
 * dirtmp's capacity, so entries could exist that dir_remove / repair
 * then had to refuse (cnt >= TFS_DIR_CAP). */
#define TFS_DIR_CAP      (TFS_NDIRECT * TFS_DIR_PER_BLK)  /* 180 */
#define TFS_MAX_FILE     ((TFS_NDIRECT + TFS_IND_N) * TFS_BLOCK) /* ~4 MB */

static bool     mounted;
static bool     fresh;
static uint32_t fs_start;
/* runtime geometry - legacy defaults until mount/format applies TDF */
static uint32_t fs_total_blocks = TFS_TOTAL_BLOCKS_MAX;
static uint32_t fs_data_blocks  = DATA_BLOCKS_MAX;
static struct {
    uint32_t free_blocks, inode_used, state, jseq;
} sb;

/* ---- static IO buffers: the ONLY memory ATA ever touches ---- */
static uint8_t  mbuf[512];
static uint8_t  blkbuf[TFS_BLOCK];       /* general block scratch        */
static uint8_t  ibuf[TFS_BLOCK];         /* indirect-block scratch       */
static uint8_t  dstage[TFS_BLOCK];       /* file-data staging            */
static uint8_t  dirimg[TFS_BLOCK];       /* directory-block staging      */
static uint8_t  tx_pay[TFS_TX_MAX][TFS_BLOCK];
static uint32_t tx_lba[TFS_TX_MAX];
static uint32_t tx_n;
static bool     tx_itbl_staged[ITBL_BLOCKS];

static uint8_t  freebmp[DATA_BLOCKS_MAX / 8 + 1];
static uint8_t  protp[DATA_BLOCKS_MAX / 8 + 1];  /* blocks owned by other
                                                    partitions (TDF v2) */

typedef struct {
    uint32_t ino, mode, size, links, mtime, ctime, content_crc;
    uint32_t direct[TFS_NDIRECT];
    uint32_t indirect;
    bool     used;
} tinode_t;
static tinode_t icache[TFS_INODES];
static bool     iblk_dirty[ITBL_BLOCKS];

static bool tx_add(uint32_t block, const uint8_t *img4k);   /* fwd */

typedef struct {
    uint32_t ino;
    uint8_t  nlen;
    char     name[TFS_NAME_MAX];
} tdent_t;
static tdent_t dirtmp[TFS_DIR_CAP];

/* ---- little-endian helpers ---- */
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t blba(uint32_t block) { return fs_start + block * TFS_SPB; }

/* ---- block IO: 8 single-sector commands through mbuf ----
 * BUG-053: central range check - callers used to hand raw block numbers
 * straight through (journal replay targets, inode direct[] refs), and a
 * corrupt value could address anything on the disk. */
static bool bwrite(uint32_t block, const uint8_t *src4k) {
    if (block >= fs_total_blocks)
        return false;
    uint32_t lba = blba(block);
    for (uint32_t i = 0; i < TFS_SPB; i++) {
        memcpy(mbuf, src4k + i * 512u, 512);
        if (!blk_write(lba + i, 1, mbuf))
            return false;
    }
    return true;
}

static bool bread(uint32_t block, uint8_t *dst4k) {
    if (block >= fs_total_blocks)
        return false;                    /* BUG-053: central range check */
    uint32_t lba = blba(block);
    for (uint32_t i = 0; i < TFS_SPB; i++) {
        if (!blk_read(lba + i, 1, mbuf))
            return false;
        memcpy(dst4k + i * 512u, mbuf, 512);
    }
    return true;
}

/* write one 512B sector with readback verification (metadata only).
 * BUG-049: snapshot the expected bytes first - sb_write_both passes
 * mbuf itself as src, so comparing against src after the readback used
 * to compare mbuf with itself (the verify was a no-op) and a mismatch
 * still returned true. */
static bool wsec_verify(uint32_t lba, const uint8_t *src) {
    uint8_t expect[512];
    memcpy(expect, src, 512);
    memcpy(mbuf, expect, 512);
    if (!blk_write(lba, 1, mbuf))
        return false;
    if (!blk_read(lba, 1, mbuf))
        return false;
    if (memcmp(mbuf, expect, 512) != 0) {
        kprintf("[tfsd] verify: sector %u readback mismatch\n", lba);
        return false;
    }
    return true;
}

/* ---- superblock ---- */
/* explicit-geometry encoder: tfsd_resize writes the SB pair with the NEW
 * totals while the live statics still carry the old ones */
static void sb_encode_geom(uint8_t *s, uint32_t total, uint32_t data) {
    memset(s, 0, 512);
    memcpy(s, TFS_MAGIC, 4);
    memcpy(s + 4, TFS_LABEL, 4);
    wr32(s + 8,  TFS_VERSION);
    wr32(s + 12, TFS_BLOCK);
    wr32(s + 16, total);
    wr32(s + 20, sb.free_blocks);
    wr32(s + 24, TFS_INODES);
    wr32(s + 28, sb.inode_used);
    wr32(s + 32, JRNL_BLOCK);
    wr32(s + 36, JRNL_BLOCKS);
    wr32(s + 40, ITBL_BLOCK);
    wr32(s + 44, ITBL_BLOCKS);
    wr32(s + 48, DATA_BLOCK);
    wr32(s + 52, data);
    wr32(s + 56, TFS_ROOT_INO);
    wr32(s + 60, sb.state);
    wr32(s + 64, sb.jseq);
    wr32(s + 508, crc32(s, 508));
}

static void sb_encode(uint8_t *s) {
    sb_encode_geom(s, fs_total_blocks, fs_data_blocks);
}

static bool sb_decode(const uint8_t *s) {
    if (memcmp(s, TFS_MAGIC, 4) != 0 || memcmp(s + 4, TFS_LABEL, 4) != 0)
        return false;
    if (rd32(s + 8) != TFS_VERSION || rd32(s + 12) != TFS_BLOCK)
        return false;
    if (rd32(s + 16) != fs_total_blocks || rd32(s + 24) != TFS_INODES)
        return false;
    if (rd32(s + 32) != JRNL_BLOCK || rd32(s + 36) != JRNL_BLOCKS ||
        rd32(s + 40) != ITBL_BLOCK || rd32(s + 44) != ITBL_BLOCKS ||
        rd32(s + 48) != DATA_BLOCK || rd32(s + 52) != fs_data_blocks ||
        rd32(s + 56) != TFS_ROOT_INO)
        return false;
    if (crc32(s, 508) != rd32(s + 508))
        return false;
    sb.free_blocks = rd32(s + 20);
    sb.inode_used  = rd32(s + 28);
    sb.state       = rd32(s + 60);
    sb.jseq        = rd32(s + 64);
    return true;
}

static bool sb_write_both(void) {
    sb_encode(mbuf);
    if (!wsec_verify(blba(SB_BLOCK), mbuf))
        return false;
    return wsec_verify(blba(SB_MIRROR_BLOCK), mbuf);
}

/* ---- inodes ---- */
static void ino_encode(const tinode_t *in, uint8_t *p) {
    memset(p, 0, TFS_INODE_SIZE);
    if (!in->used)
        return;                          /* zeroed slot = free inode      */
    memcpy(p, "INOD", 4);
    wr32(p + 4,  in->ino);
    wr32(p + 8,  in->mode);
    wr32(p + 12, in->size);
    wr32(p + 16, in->links);
    wr32(p + 20, in->mtime);
    wr32(p + 24, in->ctime);
    wr32(p + 28, in->content_crc);
    for (uint32_t i = 0; i < TFS_NDIRECT; i++)
        wr32(p + 32 + i * 4u, in->direct[i]);
    wr32(p + 80, in->indirect);
    wr32(p + 124, crc32(p, 124));
}

static bool ino_decode(const uint8_t *p, tinode_t *out) {
    memset(out, 0, sizeof(*out));
    if (memcmp(p, "INOD", 4) != 0)
        return false;                    /* never written = free          */
    if (crc32(p, 124) != rd32(p + 124))
        return false;                    /* corrupt = quarantine          */
    out->ino        = rd32(p + 4);
    out->mode       = rd32(p + 8);
    out->size       = rd32(p + 12);
    out->links      = rd32(p + 16);
    out->mtime      = rd32(p + 20);
    out->ctime      = rd32(p + 24);
    out->content_crc = rd32(p + 28);
    for (uint32_t i = 0; i < TFS_NDIRECT; i++)
        out->direct[i] = rd32(p + 32 + i * 4u);
    out->indirect = rd32(p + 80);
    out->used     = true;
    return true;
}

static uint32_t itbl_block_of(uint32_t ino) {
    return ITBL_BLOCK + ino / TFS_INO_PER_BLK;
}

static bool stage_itbl_block(uint32_t ino) {
    if (tx_n >= TFS_TX_MAX)
        return false;
    uint32_t b = itbl_block_of(ino) - ITBL_BLOCK;
    if (tx_itbl_staged[b])
        return true;
    uint8_t *img = tx_pay[tx_n];         /* encode straight into the slot */
    for (uint32_t k = 0; k < TFS_INO_PER_BLK; k++)
        ino_encode(&icache[b * TFS_INO_PER_BLK + k], img + k * TFS_INODE_SIZE);
    if (!tx_add(ITBL_BLOCK + b, img))
        return false;
    tx_itbl_staged[b] = true;
    return true;
}

/* ---- journal (redo WAL) ---- */
/* header block: "JRNL", seq, nentries, commit, crc(lbas), lbas[16],
 * crc(payload i) at +84, crc(header 0..148) at +148 (BUG-058) */
static bool journal_write_header(uint32_t seq, uint32_t n, bool commit) {
    uint8_t hdr[512];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, TFS_JMAGIC, 4);
    wr32(hdr + 4, seq);
    wr32(hdr + 8, n);
    wr32(hdr + 12, commit ? 1u : 0u);
    wr32(hdr + 16, crc32(tx_lba, n * 4u));
    for (uint32_t i = 0; i < n && i < TFS_TX_MAX; i++)
        wr32(hdr + 20 + i * 4u, tx_lba[i]);
    /* BUG-058: the old header protected only the target list - a torn
     * payload write used to be replayed as trusted garbage */
    for (uint32_t i = 0; i < n && i < TFS_TX_MAX; i++)
        wr32(hdr + 84 + i * 4u, crc32(tx_pay[i], TFS_BLOCK));
    wr32(hdr + 148, crc32(hdr, 148));
    return wsec_verify(blba(JRNL_BLOCK), hdr);
}

static bool journal_write_payloads(uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        if (!bwrite(JRNL_BLOCK + 1u + i, tx_pay[i]))
            return false;
    return true;
}

/* BUG-053: the journal may only ever target inode-table or data-region
 * blocks - replaying into the boot area / superblock is rejected */
static bool tx_target_ok(uint32_t b) {
    return (b >= ITBL_BLOCK && b < ITBL_BLOCK + ITBL_BLOCKS) ||
           (b >= DATA_BLOCK && b < fs_total_blocks);
}

/* replay a committed transaction that never reached its final blocks */
static bool journal_replay(void) {
    if (!bread(JRNL_BLOCK, blkbuf))
        return false;
    if (memcmp(blkbuf, TFS_JMAGIC, 4) != 0)
        return true;                     /* empty journal                 */
    uint32_t seq = rd32(blkbuf + 4);
    uint32_t n   = rd32(blkbuf + 8);
    uint32_t com = rd32(blkbuf + 12);
    uint32_t crc = rd32(blkbuf + 16);
    if (crc32(blkbuf, 148) != rd32(blkbuf + 148))
        return true;                     /* torn / legacy header - ignore */
    if (n == 0 || n > TFS_TX_MAX)
        return true;
    if (crc != crc32(blkbuf + 20, n * 4u))
        return true;                     /* torn header - ignore          */
    if (!com)
        return true;                     /* never committed - discard     */
    if (seq != sb.jseq + 1)
        return true;                     /* already checkpointed          */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t target = rd32(blkbuf + 20 + i * 4u);
        if (!tx_target_ok(target)) {
            kprintf("[tfsd] journal: illegal target %u - kept for retry\n",
                    target);
            return false;                /* BUG-053: never write OOB      */
        }
        if (!bread(JRNL_BLOCK + 1u + i, ibuf))
            return false;
        if (crc32(ibuf, TFS_BLOCK) != rd32(blkbuf + 84 + i * 4u)) {
            kprintf("[tfsd] journal: payload %u CRC mismatch - kept\n", i);
            return false;                /* BUG-058: torn payload         */
        }
        if (!bwrite(target, ibuf))
            return false;
    }
    sb.jseq = seq;
    sb.state = 0;
    if (!sb_write_both())
        return false;
    kprintf("[tfsd] journal: replayed tx seq %u (%u block(s))\n", seq, n);
    return true;
}

/* ---- transaction engine (redo WAL) ---- */
static bool tx_add(uint32_t block, const uint8_t *img4k) {
    if (tx_n >= TFS_TX_MAX)
        return false;
    if (!tx_target_ok(block)) {          /* BUG-053: reject at staging too */
        kprintf("[tfsd] tx: reject block %u\n", block);
        return false;
    }
    tx_lba[tx_n] = block;
    memcpy(tx_pay[tx_n], img4k, TFS_BLOCK);
    tx_n++;
    return true;
}

static void tx_reset(void) {
    tx_n = 0;
    memset(tx_itbl_staged, 0, sizeof(tx_itbl_staged));
}

/* commit the staged transaction: journal header (commit=0) -> payloads
 * -> commit record -> apply to final blocks -> checkpoint the sb.
 * apply=false stops right after the commit record (crash simulation:
 * the mount-time replay must redo exactly these blocks) */
static bool tx_flush(bool apply) {
    uint32_t n = tx_n;
    if (n == 0)
        return true;
    sb.state = 1;
    if (!sb_write_both() ||
        !journal_write_header(sb.jseq + 1, n, false) ||
        !journal_write_payloads(n) ||
        !journal_write_header(sb.jseq + 1, n, true)) {
        tx_n = 0;
        return false;
    }
    tx_n = 0;
    memset(tx_itbl_staged, 0, sizeof(tx_itbl_staged));
    if (!apply)
        return true;
    /* BUG-051: only checkpoint a fully applied transaction. The old code
     * advanced jseq and cleared state even when a destination write
     * failed, making the partially applied tx unrecoverable; now the
     * journal is kept (state stays 1) so the next mount replays every
     * block of it. */
    for (uint32_t i = 0; i < n; i++)
        if (!bwrite(tx_lba[i], tx_pay[i])) {
            kprintf("[tfsd] tx: apply failed on block %u - journal kept\n",
                    tx_lba[i]);
            return false;
        }
    sb.jseq++;
    sb.state = 0;
    return sb_write_both();
}

/* ---- derived free-block bitmap (never stored on disk) ---- */
static void bmp_mark(uint32_t rel) {
    freebmp[rel >> 3] &= (uint8_t)~(1u << (rel & 7));
}
static void bmp_free(uint32_t rel) {
    freebmp[rel >> 3] |= (uint8_t)(1u << (rel & 7));
}
static int32_t bmp_alloc(void) {
    for (uint32_t i = 0; i < fs_data_blocks; i++)
        if (freebmp[i >> 3] & (1u << (i & 7))) {
            bmp_mark(i);
            return (int32_t)i;
        }
    return -1;
}

static uint32_t inode_nblocks(const tinode_t *in) {
    return in->mode == TFS_MODE_REG
               ? (in->size + TFS_BLOCK - 1) / TFS_BLOCK
               : in->size / TFS_BLOCK;
}

/* walk every data block an inode references (bitmap build / free).
 * BUG-053: direct refs used to be marked with no range check at all -
 * direct[n] < DATA_BLOCK underflowed the subtraction and wrote outside
 * freebmp (memory corruption); garbage refs now fail the walk. */
static bool inode_walk_blocks(tinode_t *in, bool mark) {
    uint32_t nb = inode_nblocks(in);
    bool indirect_loaded = false;
    for (uint32_t n = 0; n < nb; n++) {
        if (n < TFS_NDIRECT) {
            uint32_t bno = in->direct[n];
            if (bno < DATA_BLOCK || bno >= fs_total_blocks)
                return false;
            if (mark)
                bmp_mark(bno - DATA_BLOCK);
            else
                bmp_free(bno - DATA_BLOCK);
            continue;
        }
        if (n == TFS_NDIRECT) {
            if (in->indirect < DATA_BLOCK || in->indirect >= fs_total_blocks)
                return false;
            if (mark)
                bmp_mark(in->indirect - DATA_BLOCK);
            else
                bmp_free(in->indirect - DATA_BLOCK);
            if (!bread(in->indirect, ibuf))
                return false;
            indirect_loaded = true;
        }
        if (!indirect_loaded)
            return false;
        uint32_t bno = rd32(ibuf + (n - TFS_NDIRECT) * 4u);
        if (bno < DATA_BLOCK || bno >= fs_total_blocks)
            return false;
        if (mark)
            bmp_mark(bno - DATA_BLOCK);
        else
            bmp_free(bno - DATA_BLOCK);
    }
    return true;
}

/* BUG-055: a walk failure used to be ignored here - blocks skipped by a
 * failed indirect read stayed "free" in the bitmap and could be handed
 * out twice; the caller (mount) now refuses to continue on failure.
 * v2: blocks owned by OTHER TDF partitions (the ring-3 archive inside
 * the TFS range) are forced used so the allocator can never hand them
 * to a file. */
static bool bitmap_rebuild(void) {
    memset(freebmp, 0xFF, sizeof(freebmp));
    for (uint32_t i = 0; i < TFS_INODES; i++)
        if (icache[i].used)
            if (!inode_walk_blocks(&icache[i], true)) {
                kprintf("[tfsd] bitmap: walk failed on inode %u\n", i);
                return false;
            }
    for (uint32_t i = 0; i < fs_data_blocks; i++)
        if (protp[i >> 3] & (1u << (i & 7)))
            freebmp[i >> 3] &= (uint8_t)~(1u << (i & 7));
    uint32_t free_cnt = 0;
    for (uint32_t i = 0; i < fs_data_blocks; i++)
        if (freebmp[i >> 3] & (1u << (i & 7)))
            free_cnt++;
    sb.free_blocks = free_cnt;
    return true;
}

/* v2 geometry: legacy constants, overridden by the TDF partition table
 * when the disk carries one; data blocks overlapped by other partitions
 * are permanently protected in the allocator bitmap */
/* true only when the geometry comes from a valid TDF table that has a
 * TFSS (TSP) partition. Zero trust: a disk without one is not ours and is
 * NEVER mounted, auto-formatted or written - the old legacy fixed-offset
 * fallback could "find" 4 blank sectors inside a foreign disk (e.g. the
 * internal Windows disk when booting from USB) and format them. */
static bool fs_geometry_apply(void) {
    fs_start = TFS_START_LBA;
    fs_total_blocks = TFS_TOTAL_BLOCKS_MAX;
    fs_data_blocks = DATA_BLOCKS_MAX;
    memset(protp, 0, sizeof(protp));
    if (!tdf_load()) {
        kprintf("[tfsd] disk has no valid TDF table - not a TavrixOS disk, "
                "refusing to touch it\n");
        return false;
    }
    const tdf_part_t *p = tdf_find(TDF_P_TFS);
    if (!p) {
        kprintf("[tfsd] TDF: no TFSS (TSP) partition - refusing to touch "
                "this disk\n");
        return false;
    }
    fs_start = p->start_lba;
    fs_total_blocks = p->size_lbas / TFS_SPB;
    fs_data_blocks = fs_total_blocks - DATA_BLOCK;
    uint32_t prot = 0;
    for (unsigned i = 0; i < tdf_part_count(); i++) {
        const tdf_part_t *q = tdf_part(i);
        if (q->type == TDF_P_TFS)
            continue;
        uint64_t s = q->start_lba, e = s + q->size_lbas;
        uint64_t fs_end = (uint64_t)fs_start + fs_total_blocks * TFS_SPB;
        if (e <= fs_start || s >= fs_end)
            continue;
        uint64_t b0 = (s < fs_start ? fs_start : s) - fs_start;
        uint64_t b1 = (e > fs_end ? fs_end : e) - fs_start;
        b0 /= TFS_SPB;
        b1 = (b1 + TFS_SPB - 1) / TFS_SPB;
        for (uint32_t b = (uint32_t)b0; b < b1; b++) {
            if (b < DATA_BLOCK || b >= fs_total_blocks)
                continue;
            uint32_t rel = b - DATA_BLOCK;
            protp[rel >> 3] |= (uint8_t)(1u << (rel & 7));
            prot++;
        }
    }
    kprintf("[tfsd] TDF: TFS at LBA %u (%u block(s), %u reserved for "
            "other partitions)\n", fs_start, fs_total_blocks, prot);
    return true;
}

/* ---- directory helpers (dirs stay direct-only: <= 12 blocks) ---- */
static bool dir_lookup(uint32_t dir_ino, const char *name,
                       uint32_t *ino_out) {
    tinode_t *d = &icache[dir_ino];
    if (!d->used || d->mode != TFS_MODE_DIR)
        return false;
    uint32_t nb = d->size / TFS_BLOCK;
    size_t nl = strlen(name);
    for (uint32_t idx = 0; idx < nb; idx++) {
        if (!bread(d->direct[idx], blkbuf))
            return false;
        for (uint32_t slot = 0; slot < TFS_DIR_PER_BLK; slot++) {
            const uint8_t *e = blkbuf + slot * TFS_DIR_ENT;
            uint8_t nlen = e[4];
            if (nlen == nl && memcmp(e + 8, name, nl) == 0) {
                *ino_out = rd32(e);
                return true;
            }
        }
    }
    return false;
}

static uint32_t dir_count(uint32_t dir_ino) {
    tinode_t *d = &icache[dir_ino];
    uint32_t nb = d->size / TFS_BLOCK, cnt = 0;
    for (uint32_t idx = 0; idx < nb; idx++) {
        if (!bread(d->direct[idx], blkbuf))
            return 0;
        for (uint32_t slot = 0; slot < TFS_DIR_PER_BLK; slot++)
            if (blkbuf[slot * TFS_DIR_ENT + 4])
                cnt++;
    }
    return cnt;
}

/* add an entry: reuse a free slot or append a block; stages the changed
 * block into the current tx and updates the parent inode in cache */
static bool dir_add(uint32_t dir_ino, const char *name, uint32_t child) {
    tinode_t *d = &icache[dir_ino];
    size_t nl = strlen(name);
    uint32_t nb = d->size / TFS_BLOCK;
    for (uint32_t idx = 0; idx < nb; idx++) {
        if (!bread(d->direct[idx], dirimg))
            return false;
        for (uint32_t slot = 0; slot < TFS_DIR_PER_BLK; slot++) {
            uint8_t *e = dirimg + slot * TFS_DIR_ENT;
            if (e[4])
                continue;
            wr32(e, child);
            e[4] = (uint8_t)nl;
            e[5] = e[6] = e[7] = 0;
            memcpy(e + 8, name, nl + 1);
            return tx_add(d->direct[idx], dirimg);
        }
    }
    if (nb >= TFS_NDIRECT)               /* dir full (v1: direct-only)   */
        return false;
    int32_t rel = bmp_alloc();
    if (rel < 0)
        return false;
    uint32_t bno = DATA_BLOCK + (uint32_t)rel;
    memset(dirimg, 0, TFS_BLOCK);
    wr32(dirimg, child);
    dirimg[4] = (uint8_t)nl;
    memcpy(dirimg + 8, name, nl + 1);
    d->direct[nb] = bno;
    d->size += TFS_BLOCK;
    iblk_dirty[dir_ino / TFS_INO_PER_BLK] = true;
    return tx_add(bno, dirimg);
}

/* remove an entry: rebuild the directory without `name`, freeing the
 * surplus blocks; stages the new images into the current tx */
static bool dir_remove(uint32_t dir_ino, const char *name) {
    tinode_t *d = &icache[dir_ino];
    uint32_t nb = d->size / TFS_BLOCK;
    uint32_t oldb[TFS_NDIRECT];
    uint32_t cnt = 0;
    bool found = false;
    size_t nl = strlen(name);
    for (uint32_t idx = 0; idx < nb; idx++) {
        oldb[idx] = d->direct[idx];
        if (!bread(oldb[idx], blkbuf))
            return false;
        for (uint32_t slot = 0; slot < TFS_DIR_PER_BLK; slot++) {
            const uint8_t *e = blkbuf + slot * TFS_DIR_ENT;
            uint8_t nlen = e[4];
            if (!nlen)
                continue;
            if (!found && nlen == nl && memcmp(e + 8, name, nl) == 0) {
                found = true;
                continue;
            }
            if (cnt >= TFS_DIR_CAP)
                return false;
            dirtmp[cnt].ino = rd32(e);
            dirtmp[cnt].nlen = nlen;
            memcpy(dirtmp[cnt].name, e + 8, nlen);
            dirtmp[cnt].name[nlen] = 0;
            cnt++;
        }
    }
    if (!found)
        return false;
    uint32_t newnb = (cnt + TFS_DIR_PER_BLK - 1) / TFS_DIR_PER_BLK;
    for (uint32_t idx = 0; idx < newnb; idx++) {
        memset(blkbuf, 0, TFS_BLOCK);
        for (uint32_t k = 0; k < TFS_DIR_PER_BLK; k++) {
            uint32_t ei = idx * TFS_DIR_PER_BLK + k;
            if (ei >= cnt)
                break;
            uint8_t *e = blkbuf + k * TFS_DIR_ENT;
            wr32(e, dirtmp[ei].ino);
            e[4] = dirtmp[ei].nlen;
            memcpy(e + 8, dirtmp[ei].name, dirtmp[ei].nlen);
        }
        if (!tx_add(oldb[idx], blkbuf))
            return false;
        d->direct[idx] = oldb[idx];
    }
    for (uint32_t idx = newnb; idx < nb; idx++) {
        bmp_free(d->direct[idx] - DATA_BLOCK);
        d->direct[idx] = 0;
    }
    d->size = newnb * TFS_BLOCK;
    iblk_dirty[dir_ino / TFS_INO_PER_BLK] = true;
    return true;
}

/* mount-time repair: a quarantined inode may leave a dirent pointing
 * at its slot; the slot must not be reused while referenced, so every
 * directory is scanned and dangling entries are dropped (fsck-lite).
 * runs after journal recovery - the rewrite now goes through the
 * transaction engine (BUG-057) instead of raw bwrite, so a crash mid
 * repair cannot leave a half-rewritten directory. */
static void repair_remove_dirent(uint32_t dir_ino, uint32_t target) {
    tinode_t *d = &icache[dir_ino];
    uint32_t nb = d->size / TFS_BLOCK;
    uint32_t oldb[TFS_NDIRECT];
    uint32_t cnt = 0;
    bool found = false;
    for (uint32_t idx = 0; idx < nb; idx++) {
        oldb[idx] = d->direct[idx];
        if (!bread(oldb[idx], blkbuf))
            return;
        for (uint32_t slot = 0; slot < TFS_DIR_PER_BLK; slot++) {
            const uint8_t *e = blkbuf + slot * TFS_DIR_ENT;
            uint8_t nlen = e[4];
            if (!nlen)
                continue;
            if (rd32(e) == target) {
                found = true;
                continue;
            }
            if (cnt >= TFS_DIR_CAP)
                return;
            dirtmp[cnt].ino = rd32(e);
            dirtmp[cnt].nlen = nlen;
            memcpy(dirtmp[cnt].name, e + 8, nlen);
            dirtmp[cnt].name[nlen] = 0;
            cnt++;
        }
    }
    if (!found)
        return;
    kprintf("[tfsd] repair: dropping dirent for quarantined inode %u\n",
            target);
    uint32_t newnb = (cnt + TFS_DIR_PER_BLK - 1) / TFS_DIR_PER_BLK;
    tx_reset();
    for (uint32_t idx = 0; idx < newnb; idx++) {
        memset(blkbuf, 0, TFS_BLOCK);
        for (uint32_t k = 0; k < TFS_DIR_PER_BLK; k++) {
            uint32_t ei = idx * TFS_DIR_PER_BLK + k;
            if (ei >= cnt)
                break;
            uint8_t *e = blkbuf + k * TFS_DIR_ENT;
            wr32(e, dirtmp[ei].ino);
            e[4] = dirtmp[ei].nlen;
            memcpy(e + 8, dirtmp[ei].name, dirtmp[ei].nlen);
        }
        if (!tx_add(oldb[idx], blkbuf))
            return;
        d->direct[idx] = oldb[idx];
    }
    for (uint32_t idx = newnb; idx < nb; idx++)
        d->direct[idx] = 0;
    d->size = newnb * TFS_BLOCK;
    if (!stage_itbl_block(dir_ino) || !tx_flush(true))
        kprintf("[tfsd] repair: journal commit failed\n");
}

/* ---- path resolution (PATH_MAX 255, components NAME_MAX 255) ---- */
static bool comp_ok(const char *s, size_t n) {
    if (n == 0 || n > TFS_NAME_MAX - 1)
        return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static bool split_parent(const char *path, uint32_t *parent_out,
                         char *base) {
    size_t len = strlen(path);
    if (len == 0 || len >= TFS_PATH_MAX)
        return false;
    if (path[0] == '/' || path[len - 1] == '/')
        return false;
    uint32_t cur = TFS_ROOT_INO;
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && path[j] != '/')
            j++;
        size_t clen = j - i;
        if (!comp_ok(path + i, clen))
            return false;
        if (j == len) {                  /* final component */
            memcpy(base, path + i, clen);
            base[clen] = 0;
            *parent_out = cur;
            return icache[cur].used &&
                   icache[cur].mode == TFS_MODE_DIR;
        }
        char comp[TFS_NAME_MAX];
        memcpy(comp, path + i, clen);
        comp[clen] = 0;
        uint32_t next;
        if (!dir_lookup(cur, comp, &next))
            return false;
        if (!icache[next].used || icache[next].mode != TFS_MODE_DIR)
            return false;
        cur = next;
        i = j + 1;
    }
    return false;
}

static bool resolve_full(const char *path, uint32_t *ino_out) {
    if (path[0] == 0 || (path[0] == '/' && path[1] == 0)) {
        *ino_out = TFS_ROOT_INO;         /* "" and "/" mean the root      */
        return true;
    }
    uint32_t parent;
    char base[TFS_NAME_MAX];
    if (!split_parent(path, &parent, base))
        return false;
    uint32_t ino;
    if (!dir_lookup(parent, base, &ino))
        return false;
    *ino_out = ino;
    return true;
}

static int32_t ino_alloc(void) {
    for (uint32_t i = 2u; i < TFS_INODES; i++)
        if (!icache[i].used)
            return (int32_t)i;
    return -1;
}

/* ---- core operations ---- */
/* The system drive holds the kernel and the signed user archive as plain
 * files, and the bootloader finds the kernel through a boot record that
 * names its blocks. Rewriting or deleting either file would orphan that
 * record (the next boot halts on the CRC check), so they are immutable
 * through the normal file API; they are replaced only by re-imaging. */
static bool is_system_file(const char *path) {
    while (*path == '/')
        path++;
    return strcmp(path, "operation/system/kernel.bin") == 0 ||
           strcmp(path, "operation/system/userarc.bin") == 0;
}

static bool put_ex(const char *path, const void *data, uint32_t len,
                   bool apply) {
    if (!mounted || !data)
        return false;
    if (len > TFS_MAX_FILE)
        return false;        /* BUG-059: len + TFS_BLOCK - 1 must not wrap */
    uint32_t parent;
    char base[TFS_NAME_MAX];
    if (!split_parent(path, &parent, base))
        return false;
    uint32_t child = 0;
    bool existed = dir_lookup(parent, base, &child);
    if (existed && icache[child].mode == TFS_MODE_DIR)
        return false;                    /* is a directory                */
    if (!existed) {
        int32_t ino = ino_alloc();
        if (ino < 0)
            return false;
        child = (uint32_t)ino;
    }
    tinode_t *in = &icache[child];
    /* BUG-052: overwrite is copy-on-write now. The old code freed the
     * previous blocks up front, so bmp_alloc handed the very same blocks
     * right back and a crash during a multi-tx overwrite mixed old and
     * new content on disk. The old image stays allocated until the new
     * one is fully committed, then it is released. */
    static tinode_t old_in;              /* rollback + free-after-commit  */
    static uint32_t old_indp[TFS_IND_N]; /* old indirect block pointers   */
    static uint8_t  oldind_img[TFS_BLOCK];
    uint32_t old_nb = existed ? inode_nblocks(in) : 0;
    uint32_t old_indp_n = 0;
    if (existed) {
        memcpy(&old_in, in, sizeof(old_in));
        if (old_nb > TFS_NDIRECT) {
            if (!bread(old_in.indirect, oldind_img))
                return false;            /* old file stays untouched      */
            for (uint32_t i = TFS_NDIRECT; i < old_nb; i++)
                old_indp[old_indp_n++] =
                    rd32(oldind_img + (i - TFS_NDIRECT) * 4u);
        }
    }

    uint32_t nb = (len + TFS_BLOCK - 1) / TFS_BLOCK;
    if (nb > TFS_NDIRECT + TFS_IND_N)
        return false;                    /* > ~4 MB (v1 limit)            */
    /* crash-sim must be a single tx: 12 data + dirent + child/parent
     * inode blocks must fit (BUG-054 stages the parent inode too) */
    if (!apply && nb > TFS_TX_MAX - 4u)
        return false;
    static uint32_t indents[TFS_IND_N];
    uint32_t ind_bno = 0;
    if (nb > TFS_NDIRECT) {
        int32_t rel = bmp_alloc();
        if (rel < 0)
            return false;
        ind_bno = DATA_BLOCK + (uint32_t)rel;
        for (uint32_t i = TFS_NDIRECT; i < nb; i++) {
            rel = bmp_alloc();
            if (rel < 0)
                return false;
            indents[i - TFS_NDIRECT] = DATA_BLOCK + (uint32_t)rel;
        }
    }

    /* update the cached inode (before staging its table block) */
    in->used = true;
    in->ino = child;
    in->mode = TFS_MODE_REG;
    in->size = len;
    in->links = 1;
    in->mtime = in->ctime = (uint32_t)(time_unix_now() & 0xFFFFFFFFu);
    in->content_crc = crc32(data, len);
    for (uint32_t i = 0; i < TFS_NDIRECT; i++)
        in->direct[i] = 0;
    in->indirect = ind_bno;
    iblk_dirty[child / TFS_INO_PER_BLK] = true;
    if (!existed)
        sb.inode_used++;

    /* allocate + stage data blocks (data txs capped at 12 entries so
     * the final tx always has room for indirect + dirent + 2 inodes) */
    tx_reset();
    bool ok = true;
    for (uint32_t i = 0; i < nb; i++) {
        int32_t rel = bmp_alloc();
        if (rel < 0) {
            ok = false;
            break;
        }
        uint32_t bno = DATA_BLOCK + (uint32_t)rel;
        if (i < TFS_NDIRECT)
            in->direct[i] = bno;
        else
            indents[i - TFS_NDIRECT] = bno;
        uint32_t off = i * TFS_BLOCK;
        uint32_t chunk = len - off > TFS_BLOCK ? TFS_BLOCK : len - off;
        memset(dstage, 0, TFS_BLOCK);
        memcpy(dstage, (const uint8_t *)data + off, chunk);
        if (apply && tx_n >= 12u && !tx_flush(apply)) {
            ok = false;
            break;
        }
        if (!tx_add(bno, dstage)) {
            ok = false;
            break;
        }
    }
    if (ok && ind_bno) {
        memset(ibuf, 0, TFS_BLOCK);
        for (uint32_t i = TFS_NDIRECT; i < nb; i++)
            wr32(ibuf + (i - TFS_NDIRECT) * 4u, indents[i - TFS_NDIRECT]);
        ok = tx_add(ind_bno, ibuf);
    }
    if (ok && !existed)
        ok = dir_add(parent, base, child);   /* overwrite keeps dirent  */
    if (ok)
        ok = stage_itbl_block(child);
    if (ok && !existed)
        ok = stage_itbl_block(parent);   /* BUG-054: dir_add may grow it  */
    if (ok)
        ok = tx_flush(apply);
    if (ok && apply && existed) {
        /* commit done - release the overwritten blocks (BUG-052) */
        for (uint32_t i = 0; i < old_nb; i++) {
            uint32_t b = i < TFS_NDIRECT ? old_in.direct[i]
                                         : old_indp[i - TFS_NDIRECT];
            if (b >= DATA_BLOCK && b < fs_total_blocks)
                bmp_free(b - DATA_BLOCK);
        }
        if (old_nb > TFS_NDIRECT && old_in.indirect >= DATA_BLOCK &&
            old_in.indirect < fs_total_blocks)
            bmp_free(old_in.indirect - DATA_BLOCK);
    }
    if (!ok) {
        tx_n = 0;
        /* roll the cache back to the last committed state: reads after
         * a failed put keep serving the old file, not staged blocks */
        if (existed)
            memcpy(in, &old_in, sizeof(*in));
        else {
            memset(in, 0, sizeof(*in));
            sb.inode_used--;
        }
        iblk_dirty[child / TFS_INO_PER_BLK] = true;
    }
    return ok;
}

bool tfsd_put(const char *path, const void *data, uint32_t len) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_put_impl(path, data, len);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_put_impl(const char *path, const void *data, uint32_t len) {
    if (is_system_file(path)) {
        kprintf("[tfsd] put: '%s' is a protected system file\n", path);
        return false;
    }
    return put_ex(path, data, len, true);
}

bool tfsd_get(const char *path, void *buf, uint32_t buflen,
              uint32_t *len_out) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_get_impl(path, buf, buflen, len_out);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_get_impl(const char *path, void *buf, uint32_t buflen,
              uint32_t *len_out) {
    if (len_out)
        *len_out = 0;
    if (!mounted || !buf)
        return false;
    uint32_t ino;
    if (!resolve_full(path, &ino))
        return false;
    tinode_t *in = &icache[ino];
    if (!in->used || in->mode != TFS_MODE_REG)
        return false;
    if (len_out)
        *len_out = in->size;
    if (buflen < in->size)
        return false;
    uint32_t nb = inode_nblocks(in);
    uint32_t done = 0;
    bool indirect_loaded = false;
    for (uint32_t i = 0; i < nb; i++) {
        uint32_t bno;
        if (i < TFS_NDIRECT) {
            bno = in->direct[i];
        } else {
            if (!indirect_loaded && !bread(in->indirect, ibuf))
                return false;
            indirect_loaded = true;
            bno = rd32(ibuf + (i - TFS_NDIRECT) * 4u);
        }
        if (!bread(bno, blkbuf))
            return false;
        uint32_t chunk = in->size - done > TFS_BLOCK
                         ? TFS_BLOCK : in->size - done;
        memcpy((uint8_t *)buf + done, blkbuf, chunk);
        done += chunk;
    }
    if (crc32(buf, in->size) != in->content_crc) {
        kprintf("[tfsd] crc mismatch on '%s'\n", path);
        return false;
    }
    return true;
}

bool tfsd_stat(const char *path, uint32_t *size, bool *is_dir) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_stat_impl(path, size, is_dir);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_stat_impl(const char *path, uint32_t *size, bool *is_dir) {
    if (!mounted || !size || !is_dir)
        return false;
    uint32_t ino;
    if (!resolve_full(path, &ino))
        return false;
    *size = icache[ino].size;
    *is_dir = icache[ino].mode == TFS_MODE_DIR;
    return true;
}

bool tfsd_size(const char *path, uint32_t *len_out) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_size_impl(path, len_out);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_size_impl(const char *path, uint32_t *len_out) {
    uint32_t sz;
    bool dir;
    if (!tfsd_stat_impl(path, &sz, &dir) || dir)
        return false;
    *len_out = sz;
    return true;
}

bool tfsd_delete(const char *path) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_delete_impl(path);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_delete_impl(const char *path) {
    if (!mounted)
        return false;
    if (is_system_file(path)) {
        kprintf("[tfsd] delete: '%s' is a protected system file\n", path);
        return false;
    }
    uint32_t parent;
    char base[TFS_NAME_MAX];
    if (!split_parent(path, &parent, base))
        return false;
    uint32_t child;
    if (!dir_lookup(parent, base, &child))
        return false;
    tinode_t *in = &icache[child];
    if (!in->used || in->mode != TFS_MODE_REG)
        return false;                    /* directories go via rmdir      */
    tx_reset();
    if (inode_nblocks(in) > 0)
        inode_walk_blocks(in, false);
    if (!dir_remove(parent, base)) {
        tx_n = 0;
        return false;
    }
    memset(in, 0, sizeof(*in));
    iblk_dirty[child / TFS_INO_PER_BLK] = true;
    sb.inode_used--;
    /* BUG-054: dir_remove may shrink the parent (size/direct[]) - its
     * inode block must be journaled too, not just the child's */
    if (!stage_itbl_block(child) || !stage_itbl_block(parent)) {
        tx_n = 0;
        return false;
    }
    return tx_flush(true);
}

bool tfsd_mkdir(const char *path) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_mkdir_impl(path);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_mkdir_impl(const char *path) {
    if (!mounted)
        return false;
    uint32_t parent;
    char base[TFS_NAME_MAX];
    if (!split_parent(path, &parent, base))
        return false;
    uint32_t existing;
    if (dir_lookup(parent, base, &existing))
        return false;                    /* already exists                */
    int32_t ino = ino_alloc();
    if (ino < 0)
        return false;
    tinode_t *in = &icache[ino];
    memset(in, 0, sizeof(*in));
    in->used = true;
    in->ino = (uint32_t)ino;
    in->mode = TFS_MODE_DIR;
    in->size = 0;                        /* empty dir: no data block yet  */
    in->links = 1;
    in->mtime = in->ctime = (uint32_t)(time_unix_now() & 0xFFFFFFFFu);
    sb.inode_used++;
    iblk_dirty[ino / TFS_INO_PER_BLK] = true;
    tx_reset();
    bool ok = dir_add(parent, base, (uint32_t)ino) &&
              stage_itbl_block((uint32_t)ino) &&
              stage_itbl_block(parent) &&
              tx_flush(true);
    if (!ok)
        tx_n = 0;
    return ok;
}

bool tfsd_rmdir(const char *path) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_rmdir_impl(path);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_rmdir_impl(const char *path) {
    if (!mounted)
        return false;
    uint32_t parent;
    char base[TFS_NAME_MAX];
    if (!split_parent(path, &parent, base))
        return false;
    uint32_t child;
    if (!dir_lookup(parent, base, &child))
        return false;
    tinode_t *in = &icache[child];
    if (!in->used || in->mode != TFS_MODE_DIR)
        return false;
    if (dir_count(child) != 0)
        return false;                    /* not empty                     */
    tx_reset();
    if (!dir_remove(parent, base)) {
        tx_n = 0;
        return false;
    }
    memset(in, 0, sizeof(*in));
    iblk_dirty[child / TFS_INO_PER_BLK] = true;
    sb.inode_used--;
    if (!stage_itbl_block(child) || !stage_itbl_block(parent)) {
        tx_n = 0;
        return false;
    }
    return tx_flush(true);
}

unsigned tfsd_dir_entries(const char *path) {
    /* BUG-060: this was the one public entry point running without
     * fs_lock while other tasks mutate the icache/dirents */
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    unsigned r = 0;
    if (mounted) {
        uint32_t ino;
        if (resolve_full(path, &ino) &&
            icache[ino].mode == TFS_MODE_DIR)
            r = dir_count(ino);
    }
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

bool tfsd_list(const char *path, tfsd_ent_t *out, unsigned max,
                unsigned *count_out) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_list_impl(path, out, max, count_out);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_list_impl(const char *path, tfsd_ent_t *out, unsigned max,
               unsigned *n_out) {
    if (n_out)
        *n_out = 0;
    if (!mounted || !out)
        return false;
    uint32_t ino;
    if (!resolve_full(path, &ino))
        return false;
    tinode_t *d = &icache[ino];
    if (!d->used || d->mode != TFS_MODE_DIR)
        return false;
    uint32_t nb = d->size / TFS_BLOCK, n = 0;
    for (uint32_t idx = 0; idx < nb && n < max; idx++) {
        if (!bread(d->direct[idx], blkbuf))
            return false;
        for (uint32_t slot = 0; slot < TFS_DIR_PER_BLK && n < max; slot++) {
            const uint8_t *e = blkbuf + slot * TFS_DIR_ENT;
            uint8_t nlen = e[4];
            if (!nlen)
                continue;
            tfsd_ent_t *o = &out[n++];
            memset(o->name, 0, TFS_NAME_MAX);
            memcpy(o->name, e + 8, nlen);   /* nlen <= 255 by dirent fmt */
            uint32_t ce = rd32(e);
            o->size = icache[ce].used ? icache[ce].size : 0;
            o->is_dir = icache[ce].used &&
                        icache[ce].mode == TFS_MODE_DIR;
        }
    }
    if (n_out)
        *n_out = n;
    return true;
}

uint32_t tfsd_used_bytes(void) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    uint32_t r = tfsd_used_bytes_impl();
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static uint32_t tfsd_used_bytes_impl(void) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < TFS_INODES; i++)
        if (icache[i].used && icache[i].mode == TFS_MODE_REG)
            sum += icache[i].size;
    return sum;
}

bool tfsd_mounted(void) { return mounted; }
bool tfsd_fresh_format(void) { return mounted && fresh; }
uint32_t tfsd_fs_start_lba(void) { return mounted ? fs_start : 0; }

/* v2.1 disk manager: resize the MOUNTED TFS partition. The label must
 * match the partition's TDF entry. Shrink refuses while any referenced
 * data block sits beyond the new size; grow refuses ranges claimed by
 * data partitions (nested system partitions like USERARC are tolerated
 * and get allocator protection again via the remount). The superblock
 * pair is rewritten with the new geometry, the TDF entry is committed,
 * and a full remount re-derives allocator state from the new layout. */
bool tfsd_resize(const char *label, uint32_t size_lbas) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool ok = false;
    if (!mounted || !blk_count() || !label) {
        kprintf("[tfsd] resize: not mounted\n");
        goto out;
    }
    int idx = -1;
    for (unsigned i = 0; i < tdf_part_count(); i++) {
        const tdf_part_t *q = tdf_part(i);
        if (q->type == TDF_P_TFS && q->start_lba == fs_start &&
            strcmp(q->label, label) == 0)
            idx = (int)i;
    }
    if (idx < 0) {
        kprintf("[tfsd] resize: no TFS entry '%s' at the mount point "
                "(fs_start=%u, mounted=%u)\n", label, fs_start, mounted);
        for (unsigned i = 0; i < tdf_part_count(); i++) {
            const tdf_part_t *q = tdf_part(i);
            kprintf("[tfsd] resize: entry %u: type %u start %u '%s'\n",
                    i, q->type, q->start_lba, q->label);
        }
        goto out;
    }
    const tdf_part_t *p = tdf_part((unsigned)idx);
    uint32_t cur_lbas = p->size_lbas;
    size_lbas = size_lbas / TFS_SPB * TFS_SPB;
    if (size_lbas == cur_lbas) {
        kprintf("[tfsd] resize: %s already %u LBA(s)\n", label, cur_lbas);
        ok = true;
        goto out;
    }
    if (size_lbas < 1024) {
        kprintf("[tfsd] resize: minimum 1024 LBA(s)\n");
        goto out;
    }
    uint32_t new_total = size_lbas / TFS_SPB;
    uint32_t new_data = new_total - DATA_BLOCK;
    if (new_data < fs_data_blocks) {
        /* shrink: every referenced data block must survive the cut */
        uint32_t hi = 0;
        bool walk_ok = true;
        for (uint32_t i = 0; i < TFS_INODES && walk_ok; i++) {
            tinode_t *in = &icache[i];
            if (!in->used || in->mode != TFS_MODE_REG)
                continue;
            uint32_t nb = inode_nblocks(in);
            for (uint32_t n = 0; n < nb && n < TFS_NDIRECT; n++)
                if (in->direct[n] >= DATA_BLOCK &&
                    in->direct[n] - DATA_BLOCK + 1u > hi)
                    hi = in->direct[n] - DATA_BLOCK + 1u;
            if (nb > TFS_NDIRECT) {
                if (in->indirect < DATA_BLOCK || !bread(in->indirect, ibuf)) {
                    walk_ok = false;     /* conservative: refuse to cut  */
                    break;
                }
                for (uint32_t n = TFS_NDIRECT; n < nb; n++) {
                    uint32_t bno = rd32(ibuf + (n - TFS_NDIRECT) * 4u);
                    if (bno >= DATA_BLOCK && bno - DATA_BLOCK + 1u > hi)
                        hi = bno - DATA_BLOCK + 1u;
                }
            }
        }
        if (!walk_ok) {
            kprintf("[tfsd] resize: cannot verify data extent\n");
            goto out;
        }
        if (hi > new_data) {
            kprintf("[tfsd] resize: data reaches block %u, new size "
                    "holds %u - move or delete files first\n",
                    hi, new_data);
            goto out;
        }
    } else if (new_data > fs_data_blocks) {
        /* grow: data partitions never nest - refuse their ranges */
        uint64_t new_end = (uint64_t)fs_start + size_lbas;
        for (unsigned i = 0; i < tdf_part_count(); i++) {
            const tdf_part_t *q = tdf_part(i);
            if ((int)i == idx)
                continue;
            uint64_t s = q->start_lba, e = s + q->size_lbas;
            if (q->type > TDF_P_USERARC && fs_start < e && s < new_end) {
                kprintf("[tfsd] resize: growth collides with '%s'\n",
                        q->label);
                goto out;
            }
        }
    }
    {
        uint8_t sbuf[512];
        sb_encode_geom(sbuf, new_total, new_data);
        memcpy(mbuf, sbuf, 512);
        if (!wsec_verify(blba(SB_BLOCK), mbuf) ||
            !wsec_verify(blba(SB_MIRROR_BLOCK), mbuf)) {
            kprintf("[tfsd] resize: superblock rewrite failed\n");
            goto out;
        }
    }
    if (!tdf_entry_set_size((unsigned)idx, size_lbas)) {
        kprintf("[tfsd] resize: TDF commit failed\n");
        goto out;
    }
    mounted = false;                     /* re-derive everything: allocator,
                                            partition protection, SB cache */
    fresh = false;
    ok = tfsd_mount() && mounted;
    kprintf("[tfsd] resize: %s -> %u LBA(s): %s\n", label, size_lbas,
            ok ? "ok" : "remount failed");
out:
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return ok;
}

bool tfsd_mount(void) {
    if (mounted)
        return true;
    fresh = false;
    crc32_init();
    if (!blk_count())
        return false;
    if (!fs_geometry_apply())            /* TDF + TSP required            */
        return false;

    /* superblock: primary, then mirrored copy */
    bool have_sb = false;
    if (blk_read(blba(SB_BLOCK), 1, mbuf) && sb_decode(mbuf))
        have_sb = true;
    else if (blk_read(blba(SB_MIRROR_BLOCK), 1, mbuf) &&
             sb_decode(mbuf))
        have_sb = true;                  /* mirror wins, primary rebuilt  */
    if (!have_sb) {
        /* BUG-056: only BLANK media is auto-formatted. Blank means the
         * superblocks AND the inode-table/journal areas are entirely
         * zero or FF - a wiped superblock pair on an otherwise intact
         * filesystem must not silently erase the disk (the mount
         * refuses and an explicit format action is required). */
        static const uint32_t probe[4] = { SB_BLOCK, SB_MIRROR_BLOCK,
                                           JRNL_BLOCK, ITBL_BLOCK };
        bool blank = true;
        for (uint32_t s = 0; s < 4 && blank; s++) {
            if (!blk_read(blba(probe[s]), 1, mbuf))
                return false;
            for (uint32_t i = 0; i < 512; i++)
                if (mbuf[i] != 0x00 && mbuf[i] != 0xFF) {
                    blank = false;
                    break;
                }
        }
        if (!blank) {
            kprintf("[tfsd] mount: superblocks damaged, media not blank "
                    "- refusing to format\n");
            return false;
        }
        sb.free_blocks = fs_data_blocks;
        sb.inode_used = 0;
        sb.state = 0;
        sb.jseq = 0;
        memset(blkbuf, 0, TFS_BLOCK);
        for (uint32_t b = 0; b < ITBL_BLOCKS; b++)
            if (!bwrite(ITBL_BLOCK + b, blkbuf))
                return false;
        if (!bwrite(JRNL_BLOCK, blkbuf))
            return false;
        if (!sb_write_both())
            return false;
        fresh = true;
    }

    /* journal recovery before anything else is trusted.
     * BUG-050: a FAILED replay must never fall through to the discard
     * path below - that used to wipe a committed transaction just
     * because one of its blocks could not be read or written this
     * time. Fail the mount instead; state stays 1 so the next mount
     * retries the very same transaction. */
    if (sb.state == 1 && !journal_replay()) {
        kprintf("[tfsd] mount: journal replay failed - kept for retry\n");
        return false;
    }
    if (sb.state == 1) {                 /* uncommitted/torn tx: discard  */
        sb.state = 0;
        sb_write_both();
    }

    /* inode table -> cache (per-inode CRC verified) */
    uint32_t badq[16], nq = 0;
    memset(icache, 0, sizeof(icache));
    memset(iblk_dirty, 0, sizeof(iblk_dirty));
    for (uint32_t b = 0; b < ITBL_BLOCKS; b++) {
        if (!bread(ITBL_BLOCK + b, blkbuf))
            return false;
        for (uint32_t k = 0; k < TFS_INO_PER_BLK; k++) {
            uint32_t ino = b * TFS_INO_PER_BLK + k;
            const uint8_t *p = blkbuf + k * TFS_INODE_SIZE;
            if (!ino_decode(p, &icache[ino])) {
                if (memcmp(p, "INOD", 4) == 0) {
                    kprintf("[tfsd] inode %u: CRC mismatch - quarantined\n",
                            ino);
                    if (nq < 16)
                        badq[nq++] = ino;
                }
                memset(&icache[ino], 0, sizeof(tinode_t));
            }
        }
    }

    /* the root directory must always exist (fresh format or a damaged
     * root inode is recreated here) */
    if (!icache[TFS_ROOT_INO].used) {
        tinode_t *in = &icache[TFS_ROOT_INO];
        memset(in, 0, sizeof(*in));
        in->used = true;
        in->ino = TFS_ROOT_INO;
        in->mode = TFS_MODE_DIR;
        in->size = 0;
        in->links = 1;
        in->mtime = in->ctime =
            (uint32_t)(time_unix_now() & 0xFFFFFFFFu);
        tx_reset();
        if (stage_itbl_block(TFS_ROOT_INO))
            tx_flush(true);
        kprintf("[tfsd] root inode created\n");
    }

    /* fsck-lite: drop dirents left dangling by quarantined inodes so
     * a freed slot can never be aliased by a later allocation */
    for (uint32_t qi = 0; qi < nq; qi++)
        for (uint32_t i = 1u; i < TFS_INODES; i++)
            if (icache[i].used && icache[i].mode == TFS_MODE_DIR)
                repair_remove_dirent(i, badq[qi]);

    /* allocator state is derived, never stored */
    if (!bitmap_rebuild())               /* BUG-055: never mount on a
                                            half-built allocation map   */
        return false;
    uint32_t used = 0;
    for (uint32_t i = 0; i < TFS_INODES; i++)
        if (icache[i].used)
            used++;
    sb.inode_used = used;
    sb_write_both();
    mounted = true;
    kprintf("[tfsd] mounted: %u x 4K blocks (%u data, %u free), "
            "%u inodes (%u used), journal seq %u%s\n",
            fs_total_blocks, fs_data_blocks, sb.free_blocks,
            TFS_INODES, sb.inode_used, sb.jseq,
            fresh ? ", fresh format" : "");
    return true;
}

/* v2: creating a fresh filesystem is explicit now (mount refuses to
 * erase a non-blank disk). Wipes the metadata regions and remounts;
 * the fresh flag is set so the store reseeds. Format is only allowed
 * through this call - the shell asks for it via SYS_FS_FORMAT. */
bool tfsd_format(void) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool ok = false;
    /* the bootable system drive can never be formatted from inside the
       running system (it holds the kernel file) - like Windows' C: */
    uint32_t sys_ino;
    if (mounted && resolve_full("operation/system/kernel.bin", &sys_ino)) {
        kprintf("[tfsd] format: refused - this volume holds the boot "
                "kernel (re-image to reset it)\n");
        spin_unlock_irqrestore(&fs_lock, fs_fl);
        return false;
    }
    mounted = false;                     /* caches die with the format    */
    crc32_init();
    if (blk_count() && fs_geometry_apply()) {
        memset(blkbuf, 0, TFS_BLOCK);
        bool wiped = true;
        for (uint32_t b = 0; b < ITBL_BLOCKS && wiped; b++)
            if (!bwrite(ITBL_BLOCK + b, blkbuf))
                wiped = false;
        if (wiped)
            wiped = bwrite(JRNL_BLOCK, blkbuf);
        if (wiped) {
            sb.free_blocks = fs_data_blocks;
            sb.inode_used = 0;
            sb.state = 0;
            sb.jseq = 0;
            wiped = sb_write_both();
        }
        if (wiped)
            ok = tfsd_mount();           /* clean mount over fresh SB     */
        if (ok)
            fresh = true;                /* the store reseeds on this     */
        kprintf("[tfsd] format: %s\n", ok ? "filesystem re-created"
                                          : "failed");
    }
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return ok;
}

bool tfsd_remount(void) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_remount_impl();
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_remount_impl(void) {
    mounted = false;
    fresh = false;
    return tfsd_mount();
}

/* ---- bring-up helpers ---- */
bool tfsd_debug_crash_put(const char *path, const void *data,
                          uint32_t len) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_debug_crash_put_impl(path, data, len);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_debug_crash_put_impl(const char *path, const void *data,
                          uint32_t len) {
    if (!put_ex(path, data, len, false))
        return false;
    mounted = false;                     /* "power loss" right after the
                                            commit record: caches gone,  */
    fresh = false;
    return tfsd_mount();                 /* recovery must replay it      */
}

bool tfsd_debug_corrupt_inode(const char *path) {
    uint64_t fs_fl = spin_lock_irqsave(&fs_lock);
    bool r = tfsd_debug_corrupt_inode_impl(path);
    spin_unlock_irqrestore(&fs_lock, fs_fl);
    return r;
}

static bool tfsd_debug_corrupt_inode_impl(const char *path) {
    if (!mounted)
        return false;
    uint32_t ino;
    if (!resolve_full(path, &ino))
        return false;
    if (!bread(itbl_block_of(ino), blkbuf))
        return false;
    blkbuf[(ino % TFS_INO_PER_BLK) * TFS_INODE_SIZE + 7] ^= 0xFF;
    if (!bwrite(itbl_block_of(ino), blkbuf))
        return false;
    mounted = false;
    fresh = false;
    return tfsd_mount();                 /* the CRC check quarantines it */
}
