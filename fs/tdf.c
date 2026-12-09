/* fs/tdf.c - TDF v0.1 partition table engine, per-disk (see tdf.h).
 *
 * On-disk format = tdf/tdf_tool.py (the spec). All integers little-endian.
 *
 * Header (512 B, LBA 1; backup = last LBA of the table's disk):
 *   +0   "TAVRIXTD"      +8  u16 major(0) u16 minor(1)  +12 u32 hdr size
 *   +16  u32 flags(0)    +20 disk GUID[16]
 *   +36  u64 total LBAs  +44 u32 sector size (512)   +48 u32 entry count
 *   +52  u32 entry size  +56 u32 primary dir LBA     +64 u32 dir sectors
 *   +68  u64 backup dir LBA   +76 u64 backup header LBA
 *   +84  u64 first usable     +92 u64 last usable    +100 u64 generation
 *   +108 u32 header CRC32C (field zeroed while hashing)
 *   +112 u32 directory CRC32C (all 64 KiB)    +116.. reserved, zero
 * Entry (128 B): +0 type UUID, +16 unique UUID, +32 u64 first LBA,
 *   +40 u64 last LBA (inclusive), +48 u64 attributes, +56 name[64] UTF-8,
 *   +120 u32 entry CRC32C (field zeroed while hashing), +124 reserved.
 *
 * The engine keeps one context per block device (dev 0 = boot disk).
 * Both copies are read at probe; the valid one with the higher
 * generation wins. Every mutation bumps the generation and rewrites
 * the BACKUP copy first, then the primary (each sector written, read
 * back and compared), so a crash can never leave the disk without one
 * intact table. Partition starts are 1 MiB aligned, sizes round to one
 * 4K block, partitions may never overlap (the old nested USERARC-inside-
 * TFS cohabitation of TDF1 no longer exists).
 */
#include "tdf.h"
#include "tfsd.h"
#include "../drivers/driver.h"
#include "../cpu/spinlock.h"
#include "../ipc/uuid.h"
#include "../kernel/string.h"
#include "../kernel/kprintf.h"

/* ---- CRC-32C (Castagnoli), reflected 0x82F63B78 ---- */
static uint32_t crc32c_tab[256];
static bool     crc32c_ready;

static void crc32c_init(void) {
    if (crc32c_ready)
        return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ ((c & 1u) ? 0x82F63B78u : 0u);
        crc32c_tab[i] = c;
    }
    crc32c_ready = true;
}

static uint32_t crc32c_feed(uint32_t crc, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        crc = crc32c_tab[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return crc;
}

static uint32_t crc32c(const uint8_t *p, size_t n) {
    crc32c_init();
    return crc32c_feed(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

/* CRC over a buffer whose 4-byte CRC field at `off` counts as zero */
static uint32_t crc32c_skip(const uint8_t *p, size_t n, size_t off) {
    static const uint8_t zero4[4] = {0, 0, 0, 0};
    crc32c_init();
    uint32_t c = crc32c_feed(0xFFFFFFFFu, p, off);
    c = crc32c_feed(c, zero4, 4);
    c = crc32c_feed(c, p + off + 4, n - off - 4);
    return c ^ 0xFFFFFFFFu;
}

/* ---- little-endian helpers ---- */
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

/* ---- type UUIDs: 8f5d3d10-5a76-4e11-9000-0000000000NN ---- */
static const uint8_t type_prefix[15] = {
    0x8f, 0x5d, 0x3d, 0x10, 0x5a, 0x76, 0x4e, 0x11,
    0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

#define TYPE_N_TSP     1u
#define TYPE_N_DATA    3u
#define TYPE_N_KERNEL  7u
#define TYPE_N_USERARC 8u

static uint32_t type_from_uuid(const uint8_t *u) {
    if (memcmp(u, type_prefix, sizeof(type_prefix)) != 0)
        return TDF_P_OTHER;
    switch (u[15]) {
    case TYPE_N_TSP:     return TDF_P_TFS;
    case TYPE_N_DATA:    return TDF_P_DATA;
    case TYPE_N_KERNEL:  return TDF_P_KERNEL;
    case TYPE_N_USERARC: return TDF_P_USERARC;
    default:             return TDF_P_OTHER;
    }
}

static void uuid_for_data(uint8_t *u) {
    memcpy(u, type_prefix, sizeof(type_prefix));
    u[15] = TYPE_N_DATA;
}

/* ---- tables ---- */
typedef struct {
    uint8_t  type_id[16];
    uint8_t  unique_id[16];
    uint64_t attrs;
    char     name[64];
} tdf_meta_t;

typedef struct {
    uint32_t    dev;                 /* blk device index              */
    bool        probed;
    unsigned    nparts;
    uint32_t    disk_lbas;           /* 0 = no usable TDF on the disk */
    uint64_t    generation;
    uint8_t     guid[16];
    tdf_part_t  parts[TDF_MAX_PARTS];
    tdf_meta_t  meta[TDF_MAX_PARTS];
} tdf_tab_t;

static tdf_tab_t tabs[4];            /* room for every blk device     */
static unsigned  boot_dev;           /* block device holding TavrixOS */

/* scratch: one 64 KiB directory image + a 4 KiB readback block + two
 * candidate tables. All guarded by io_lock (probe and commit only). */
static spinlock_t io_lock;
static uint8_t    dirbuf[TDF_DIR_SECTORS * 512u];
static uint8_t    vbuf[4096];
static uint8_t    hdrbuf[512];
static tdf_tab_t  cand[2];

static const char *tab_name(const tdf_tab_t *t) {
    const char *n = blk_name(t->dev);
    return n ? n : "?";
}

static bool tab_system_type(uint32_t type) {
    return type == TDF_P_BOOT || type == TDF_P_KERNEL ||
           type == TDF_P_USERARC;
}

static uint32_t last_usable_of(uint32_t total) {
    return total - TDF_BACKUP_SECTORS - 1u;     /* inclusive */
}

/* ---- raw IO helpers ---- */
static bool read_sectors(uint32_t dev, uint32_t lba, uint32_t n, uint8_t *buf) {
    for (uint32_t i = 0; i < n; i += 8) {
        uint32_t c = n - i < 8 ? n - i : 8;
        if (!blk_read_at(dev, lba + i, c, buf + i * 512u))
            return false;
    }
    return true;
}

/* write n sectors, reading every 4K chunk back and comparing */
static bool write_sectors_verify(uint32_t dev, uint32_t lba, uint32_t n,
                                 const uint8_t *buf) {
    for (uint32_t i = 0; i < n; i += 8) {
        uint32_t c = n - i < 8 ? n - i : 8;
        if (!blk_write_at(dev, lba + i, c, buf + i * 512u) ||
            !blk_read_at(dev, lba + i, c, vbuf) ||
            memcmp(vbuf, buf + i * 512u, c * 512u) != 0)
            return false;
    }
    return true;
}

/* ---- decode ---- */

/* validate a 512 B header; fills the geometry the caller needs */
static bool hdr_validate(const uint8_t *h, uint32_t *total, uint64_t *gen,
                         uint32_t *dir_crc, const char **why) {
    static const uint8_t zeros[512];
    *why = "bad signature";
    if (memcmp(h, TDF_MAGIC, 8) != 0)
        return false;
    *why = "unsupported version";
    if (rd16(h + 8) != 0 || rd16(h + 10) != 1)
        return false;
    *why = "bad header size/flags";
    if (rd32(h + 12) != 512u || rd32(h + 16) != 0)
        return false;
    *why = "reserved bytes not zero";
    if (memcmp(h + 116, zeros, 512 - 116) != 0)
        return false;
    *why = "header CRC32C mismatch";
    if (crc32c_skip(h, 512, 108) != rd32(h + 108))
        return false;
    *why = "unexpected geometry";
    uint64_t tot = rd64(h + 36);
    if (tot > 0xFFFFFFFFull)
        return false;                /* >2 TiB: not supported in-kernel */
    if (rd32(h + 44) != 512u || rd32(h + 48) != TDF_ENTRIES ||
        rd32(h + 52) != TDF_ENTRY_SIZE || rd32(h + 56) != TDF_DIR_LBA ||
        rd32(h + 64) != TDF_DIR_SECTORS)
        return false;
    if (tot <= TDF_FIRST_USABLE + TDF_BACKUP_SECTORS)
        return false;
    uint32_t t32 = (uint32_t)tot;
    if (rd64(h + 68) != (uint64_t)t32 - 1u - TDF_DIR_SECTORS ||
        rd64(h + 76) != (uint64_t)t32 - 1u ||
        rd64(h + 84) != TDF_FIRST_USABLE ||
        rd64(h + 92) != last_usable_of(t32))
        return false;
    *total = t32;
    *gen = rd64(h + 100);
    *dir_crc = rd32(h + 112);
    *why = "";
    return true;
}

/* decode one copy straight from the media into *out (io_lock held).
 * hdr_lba = 1 for the primary, total-1 for the backup (total taken from
 * `total_hint`, the primary's value or the device size). */
static bool decode_copy(uint32_t dev, bool backup, uint32_t total_hint,
                        tdf_tab_t *out, const char **why) {
    memset(out, 0, sizeof(*out));
    out->dev = dev;
    uint32_t hdr_lba = backup ? total_hint - 1u : TDF_HDR_LBA;
    uint32_t dir_lba = backup ? hdr_lba - TDF_DIR_SECTORS : TDF_DIR_LBA;
    if (backup && total_hint <= TDF_FIRST_USABLE + TDF_BACKUP_SECTORS) {
        *why = "no backup location";
        return false;
    }
    if (!blk_read_at(dev, hdr_lba, 1, hdrbuf)) {
        *why = "header unreadable";
        return false;
    }
    uint32_t total, dcrc;
    uint64_t gen;
    if (!hdr_validate(hdrbuf, &total, &gen, &dcrc, why))
        return false;
    if (backup && total != hdr_lba + 1u) {
        *why = "backup header not at the end of its disk";
        return false;
    }
    if (total > blk_sectors(dev)) {
        *why = "table larger than the disk";
        return false;
    }
    if (!read_sectors(dev, dir_lba, TDF_DIR_SECTORS, dirbuf)) {
        *why = "directory unreadable";
        return false;
    }
    if (crc32c(dirbuf, sizeof(dirbuf)) != dcrc) {
        *why = "directory CRC32C mismatch";
        return false;
    }
    out->disk_lbas = total;
    out->generation = gen;
    memcpy(out->guid, hdrbuf + 20, 16);
    uint32_t first_usable = TDF_FIRST_USABLE, last_usable = last_usable_of(total);

    for (unsigned i = 0; i < TDF_ENTRIES; i++) {
        const uint8_t *e = dirbuf + i * TDF_ENTRY_SIZE;
        bool zero = true;
        for (unsigned k = 0; k < TDF_ENTRY_SIZE; k++)
            if (e[k]) {
                zero = false;
                break;
            }
        if (zero)
            continue;                /* unused slot */
        if (crc32c_skip(e, TDF_ENTRY_SIZE, 120) != rd32(e + 120)) {
            *why = "entry CRC32C mismatch";
            return false;
        }
        if (rd32(e + 124) != 0) {
            *why = "entry reserved field not zero";
            return false;
        }
        uint64_t first = rd64(e + 32), last = rd64(e + 40);
        if (first < first_usable || last > last_usable || first > last ||
            first % TDF_START_ALIGN != 0) {
            *why = "partition outside the usable range or unaligned";
            return false;
        }
        if (out->nparts >= TDF_MAX_PARTS) {
            *why = "more partitions than the kernel cap";
            return false;
        }
        for (unsigned j = 0; j < out->nparts; j++) {
            if (memcmp(out->meta[j].unique_id, e + 16, 16) == 0) {
                *why = "duplicate partition unique ID";
                return false;
            }
            uint64_t ps = out->parts[j].start_lba;
            uint64_t pe = ps + out->parts[j].size_lbas - 1u;
            if (first <= pe && ps <= last) {
                *why = "overlapping partitions";
                return false;
            }
        }
        tdf_part_t *p = &out->parts[out->nparts];
        tdf_meta_t *m = &out->meta[out->nparts];
        p->type = type_from_uuid(e);
        p->flags = (rd64(e + 48) & 2u) ? TDF_F_RDONLY : 0;  /* ATTR_READ_ONLY */
        p->start_lba = (uint32_t)first;
        p->size_lbas = (uint32_t)(last - first + 1u);
        memcpy(m->type_id, e, 16);
        memcpy(m->unique_id, e + 16, 16);
        m->attrs = rd64(e + 48);
        memcpy(m->name, e + 56, 64);
        m->name[63] = 0;
        memset(p->label, 0, sizeof(p->label));
        for (unsigned k = 0; k < 15 && m->name[k]; k++)
            p->label[k] = m->name[k];
        out->nparts++;
    }
    *why = "";
    return true;
}

/* probe: read both copies once (idempotent). 0 = no usable TDF. */
static tdf_tab_t *tab_get(uint32_t dev) {
    if (dev >= sizeof(tabs) / sizeof(tabs[0]) || dev >= blk_count())
        return 0;
    tdf_tab_t *t = &tabs[dev];
    if (t->probed)
        return t->disk_lbas ? t : 0;
    t->dev = dev;
    t->probed = true;

    uint64_t io_fl = spin_lock_irqsave(&io_lock);
    const char *why0 = "", *why1 = "";
    bool v0 = decode_copy(dev, false, 0, &cand[0], &why0);
    uint32_t total_hint = v0 ? cand[0].disk_lbas : blk_sectors(dev);
    bool v1 = decode_copy(dev, true, total_hint, &cand[1], &why1);
    int pick = -1;
    if (v0 && v1)
        pick = cand[1].generation > cand[0].generation ? 1 : 0;
    else if (v0)
        pick = 0;
    else if (v1)
        pick = 1;
    if (pick >= 0) {
        *t = cand[pick];
        t->probed = true;
    }
    spin_unlock_irqrestore(&io_lock, io_fl);

    if (pick < 0) {
        /* signature absent = no TDF at all: stay quiet, legacy layout */
        if (strcmp(why0, "bad signature") != 0)
            kprintf("[tdf] %s: no valid table (primary: %s, backup: %s)\n",
                    tab_name(t), why0, why1);
        t->disk_lbas = 0;
        return 0;
    }
    if (!v0 || !v1)
        kprintf("[tdf] %s: %s copy invalid (%s) - using the %s copy\n",
                tab_name(t), v0 ? "backup" : "primary",
                v0 ? why1 : why0, v0 ? "primary" : "backup");
    else if (cand[0].generation != cand[1].generation)
        kprintf("[tdf] %s: copies differ in generation (%u vs %u) - "
                "using the newer\n", tab_name(t),
                (unsigned)cand[0].generation, (unsigned)cand[1].generation);
    if (dev == boot_dev)
        kprintf("[tdf] partition table: %u entr%s, disk %u LBA(s)\n",
                t->nparts, t->nparts == 1 ? "y" : "ies", t->disk_lbas);
    else
        kprintf("[tdf] %s: partition table: %u entries, disk %u LBA(s)\n",
                tab_name(t), t->nparts, t->disk_lbas);
    for (unsigned i = 0; i < t->nparts; i++)
        kprintf("[tdf]   %u: %-6s start %u size %u%s\n", i,
                t->parts[i].label, t->parts[i].start_lba,
                t->parts[i].size_lbas,
                t->parts[i].flags & TDF_F_RDONLY ? " ro" : "");
    return t;
}

/* ---- boot-disk API (unchanged semantics, thin wrappers) ---- */

bool tdf_load(void) {
    crc32c_init();
    return tab_get(boot_dev) != 0;
}

unsigned tdf_part_count(void) {
    const tdf_tab_t *t = tab_get(boot_dev);
    return t ? t->nparts : 0;
}

const tdf_part_t *tdf_part(unsigned i) {
    const tdf_tab_t *t = tab_get(boot_dev);
    return t && i < t->nparts ? &t->parts[i] : 0;
}

const tdf_part_t *tdf_find(uint32_t type) {
    const tdf_tab_t *t = tab_get(boot_dev);
    if (!t)
        return 0;
    for (unsigned i = 0; i < t->nparts; i++)
        if (t->parts[i].type == type)
            return &t->parts[i];
    return 0;
}

/* ---- per-disk engine ---- */

static int tab_find_label(const tdf_tab_t *t, const char *label) {
    for (unsigned i = 0; i < t->nparts; i++)
        if (strcmp(t->parts[i].label, label) == 0)
            return (int)i;
    return -1;
}

/* encode the live table into dirbuf/hdrbuf (io_lock held) */
static void tab_encode(const tdf_tab_t *t, uint64_t generation) {
    memset(dirbuf, 0, sizeof(dirbuf));
    for (unsigned i = 0; i < t->nparts; i++) {
        uint8_t *e = dirbuf + i * TDF_ENTRY_SIZE;
        const tdf_part_t *p = &t->parts[i];
        const tdf_meta_t *m = &t->meta[i];
        memcpy(e, m->type_id, 16);
        memcpy(e + 16, m->unique_id, 16);
        wr64(e + 32, p->start_lba);
        wr64(e + 40, (uint64_t)p->start_lba + p->size_lbas - 1u);
        wr64(e + 48, m->attrs);
        memcpy(e + 56, m->name, 64);
        wr32(e + 120, crc32c_skip(e, TDF_ENTRY_SIZE, 120));
    }
    uint32_t total = t->disk_lbas;
    memset(hdrbuf, 0, sizeof(hdrbuf));
    memcpy(hdrbuf, TDF_MAGIC, 8);
    wr16(hdrbuf + 8, 0);
    wr16(hdrbuf + 10, 1);
    wr32(hdrbuf + 12, 512);
    memcpy(hdrbuf + 20, t->guid, 16);
    wr64(hdrbuf + 36, total);
    wr32(hdrbuf + 44, 512);
    wr32(hdrbuf + 48, TDF_ENTRIES);
    wr32(hdrbuf + 52, TDF_ENTRY_SIZE);
    wr32(hdrbuf + 56, TDF_DIR_LBA);
    wr32(hdrbuf + 64, TDF_DIR_SECTORS);
    wr64(hdrbuf + 68, (uint64_t)total - 1u - TDF_DIR_SECTORS);
    wr64(hdrbuf + 76, (uint64_t)total - 1u);
    wr64(hdrbuf + 84, TDF_FIRST_USABLE);
    wr64(hdrbuf + 92, last_usable_of(total));
    wr64(hdrbuf + 100, generation);
    wr32(hdrbuf + 112, crc32c(dirbuf, sizeof(dirbuf)));
    wr32(hdrbuf + 108, crc32c_skip(hdrbuf, 512, 108));
}

/* write backup first, then primary: a crash in between always leaves
 * one complete, valid copy (the newer one wins at the next probe) */
static bool tab_commit(tdf_tab_t *t) {
    if (!t->disk_lbas || t->disk_lbas > blk_sectors(t->dev)) {
        kprintf("[tdf] %s: commit: table does not fit the disk\n",
                tab_name(t));
        return false;
    }
    uint64_t io_fl = spin_lock_irqsave(&io_lock);
    uint64_t gen = t->generation + 1u;
    tab_encode(t, gen);
    uint32_t total = t->disk_lbas;
    bool ok =
        write_sectors_verify(t->dev, total - 1u - TDF_DIR_SECTORS,
                             TDF_DIR_SECTORS, dirbuf) &&
        write_sectors_verify(t->dev, total - 1u, 1, hdrbuf) &&
        write_sectors_verify(t->dev, TDF_DIR_LBA, TDF_DIR_SECTORS, dirbuf) &&
        write_sectors_verify(t->dev, TDF_HDR_LBA, 1, hdrbuf);
    spin_unlock_irqrestore(&io_lock, io_fl);
    if (!ok) {
        kprintf("[tdf] %s: commit: write/verify failed\n", tab_name(t));
        return false;
    }
    t->generation = gen;
    kprintf("[tdf] %scommitted: %u partition(s), generation %u\n",
            t->dev == boot_dev ? "" : tab_name(t), t->nparts, (unsigned)gen);
    return true;
}

/* first fit inside the usable area, 1 MiB aligned start; false when
 * nothing that big is free */
static bool tab_gap_find(const tdf_tab_t *t, uint32_t need,
                         uint32_t *start_out) {
    uint64_t last_usable = last_usable_of(t->disk_lbas);
    uint64_t s = TDF_FIRST_USABLE;
    for (;;) {
        s = (s + TDF_START_ALIGN - 1) / TDF_START_ALIGN * TDF_START_ALIGN;
        uint64_t e = s + need - 1u;                /* inclusive end */
        if (e > last_usable)
            return false;
        bool hit = false;
        for (unsigned i = 0; i < t->nparts; i++) {
            uint64_t ps = t->parts[i].start_lba;
            uint64_t pe = ps + t->parts[i].size_lbas - 1u;
            if (s <= pe && ps <= e) {
                s = pe + 1u;                       /* resume behind it */
                hit = true;
                break;
            }
        }
        if (!hit) {
            *start_out = (uint32_t)s;
            return true;
        }
    }
}

bool tdf_tab_create(unsigned dev, const char *label, uint32_t size_lbas) {
    tdf_tab_t *t = tab_get(dev);
    if (!t) {
        kprintf("[tdf] create: no TDF table on disk %u\n", dev);
        return false;
    }
    const char *dn = t->dev == boot_dev ? "" : tab_name(t);
    if (t->nparts >= TDF_MAX_PARTS) {
        kprintf("[tdf] %screate: table full (%u)\n", dn, t->nparts);
        return false;
    }
    if (!label || !label[0]) {
        kprintf("[tdf] %screate: label required\n", dn);
        return false;
    }
    if (strlen(label) > 15) {
        kprintf("[tdf] %screate: label longer than 15 characters\n", dn);
        return false;
    }
    if (tab_find_label(t, label) >= 0) {
        kprintf("[tdf] %screate: '%s' already exists\n", dn, label);
        return false;
    }
    size_lbas = (size_lbas + TDF_ALIGN - 1) / TDF_ALIGN * TDF_ALIGN;
    if (size_lbas < 1024) {              /* 512 KB minimum                */
        kprintf("[tdf] %screate: minimum size is 1024 LBA(s)\n", dn);
        return false;
    }
    uint32_t start;
    if (!tab_gap_find(t, size_lbas, &start)) {
        kprintf("[tdf] %screate: no %u-LBA gap free (shrink first?)\n",
                dn, size_lbas);
        return false;
    }
    tdf_part_t *p = &t->parts[t->nparts];
    tdf_meta_t *m = &t->meta[t->nparts];
    memset(p, 0, sizeof(*p));
    memset(m, 0, sizeof(*m));
    p->type = TDF_P_DATA;
    p->start_lba = start;
    p->size_lbas = size_lbas;
    strcpy(p->label, label);
    strcpy(m->name, label);
    uuid_for_data(m->type_id);
    uuid_t u;
    uuid_generate(&u);
    memcpy(m->unique_id, u.b, 16);
    m->attrs = 0;
    t->nparts++;
    if (!tab_commit(t)) {
        t->nparts--;                     /* roll back on write failure    */
        return false;
    }
    kprintf("[tdf] %screate: %s start %u size %u LBA(s)\n", dn, p->label,
            start, size_lbas);
    return true;
}

bool tdf_tab_delete(unsigned dev, const char *label) {
    tdf_tab_t *t = tab_get(dev);
    if (!t) {
        kprintf("[tdf] delete: no TDF table on disk %u\n", dev);
        return false;
    }
    const char *dn = t->dev == boot_dev ? "" : tab_name(t);
    int idx = tab_find_label(t, label);
    if (idx < 0) {
        kprintf("[tdf] %sdelete: '%s' not found\n", dn, label);
        return false;
    }
    tdf_part_t *p = &t->parts[idx];
    if (tab_system_type(p->type)) {
        kprintf("[tdf] %sdelete: '%s' is a system partition\n", dn, label);
        return false;
    }
    /* the mounted filesystem lives on the boot disk only */
    if (t->dev == boot_dev && p->type == TDF_P_TFS && tfsd_mounted() &&
        p->start_lba == tfsd_fs_start_lba()) {
        kprintf("[tdf] %sdelete: '%s' holds the mounted filesystem\n",
                dn, label);
        return false;
    }
    tdf_part_t save = *p;
    tdf_meta_t msave = t->meta[idx];
    for (unsigned i = (unsigned)idx; i + 1 < t->nparts; i++) {
        t->parts[i] = t->parts[i + 1];
        t->meta[i] = t->meta[i + 1];
    }
    t->nparts--;
    if (!tab_commit(t)) {
        for (unsigned i = t->nparts; i > (unsigned)idx; i--) {
            t->parts[i] = t->parts[i - 1];   /* roll back on failure     */
            t->meta[i] = t->meta[i - 1];
        }
        t->parts[idx] = save;
        t->meta[idx] = msave;
        t->nparts++;
        return false;
    }
    kprintf("[tdf] %sdelete: %s removed\n", dn, label);
    return true;
}

bool tdf_tab_resize(unsigned dev, const char *label, uint32_t size_lbas) {
    tdf_tab_t *t = tab_get(dev);
    if (!t) {
        kprintf("[tdf] resize: no TDF table on disk %u\n", dev);
        return false;
    }
    const char *dn = t->dev == boot_dev ? "" : tab_name(t);
    int idx = tab_find_label(t, label);
    if (idx < 0) {
        kprintf("[tdf] %sresize: '%s' not found\n", dn, label);
        return false;
    }
    tdf_part_t *p = &t->parts[idx];
    if (tab_system_type(p->type)) {
        kprintf("[tdf] %sresize: '%s' is a system partition\n", dn, label);
        return false;
    }
    /* the mounted TFS has to move superblock + entry together */
    if (t->dev == boot_dev && p->type == TDF_P_TFS && tfsd_mounted() &&
        p->start_lba == tfsd_fs_start_lba())
        return tfsd_resize(label, size_lbas);
    size_lbas = size_lbas / TDF_ALIGN * TDF_ALIGN;
    if (size_lbas < 1024) {
        kprintf("[tdf] %sresize: minimum size is 1024 LBA(s)\n", dn);
        return false;
    }
    if ((uint64_t)p->start_lba + size_lbas - 1u >
        last_usable_of(t->disk_lbas)) {
        kprintf("[tdf] %sresize: past the end of the usable area\n", dn);
        return false;
    }
    /* partitions never overlap in TDF v0.1 - no cohabitation exception */
    for (unsigned i = 0; i < t->nparts; i++) {
        if ((int)i == idx)
            continue;
        uint64_t ps = t->parts[i].start_lba;
        uint64_t pe = ps + t->parts[i].size_lbas - 1u;
        uint64_t ne = (uint64_t)p->start_lba + size_lbas - 1u;
        if (p->start_lba <= pe && ps <= ne) {
            kprintf("[tdf] %sresize: '%s' would overlap '%s'\n", dn,
                    label, t->parts[i].label);
            return false;
        }
    }
    uint32_t old = p->size_lbas;
    p->size_lbas = size_lbas;
    if (!tab_commit(t)) {
        p->size_lbas = old;              /* roll back on write failure    */
        return false;
    }
    kprintf("[tdf] %sresize: %s -> %u LBA(s): ok\n", dn, label, size_lbas);
    return true;
}

bool tdf_tab_commit(unsigned dev) {
    tdf_tab_t *t = tab_get(dev);
    return t ? tab_commit(t) : false;
}

/* ---- per-disk readers (diskman + ring 3) ---- */

bool tdf_tab_valid(unsigned dev)   { return tab_get(dev) != 0; }
uint32_t tdf_tab_lbas(unsigned dev) {
    const tdf_tab_t *t = tab_get(dev);
    return t ? t->disk_lbas : 0;
}
unsigned tdf_tab_parts(unsigned dev) {
    const tdf_tab_t *t = tab_get(dev);
    return t ? t->nparts : 0;
}
const tdf_part_t *tdf_tab_part(unsigned dev, unsigned i) {
    const tdf_tab_t *t = tab_get(dev);
    return t && i < t->nparts ? &t->parts[i] : 0;
}

/* straight-from-media check of both copies (see tdf.h) */
unsigned tdf_tab_disk_probe(unsigned dev, const char *label,
                            uint32_t *size_lbas, unsigned *nparts) {
    if (dev >= blk_count())
        return 0;
    crc32c_init();
    unsigned found = 0;
    uint32_t size0 = 0;
    uint64_t io_fl = spin_lock_irqsave(&io_lock);
    const char *why;
    bool v0 = decode_copy(dev, false, 0, &cand[0], &why);
    uint32_t hint = v0 ? cand[0].disk_lbas : blk_sectors(dev);
    bool v1 = decode_copy(dev, true, hint, &cand[1], &why);
    for (int c = 0; c < 2; c++) {
        if (!(c == 0 ? v0 : v1))
            continue;
        int idx = tab_find_label(&cand[c], label);
        if (idx < 0)
            continue;
        uint32_t sz = cand[c].parts[idx].size_lbas;
        if (!found) {
            size0 = sz;
            if (size_lbas)
                *size_lbas = sz;
            if (nparts)
                *nparts = cand[c].nparts;
            found = 1;
        } else if (sz == size0) {
            found++;
        }
    }
    spin_unlock_irqrestore(&io_lock, io_fl);
    return found;
}

/* legacy boot-disk entry resize, kept for tfsd_resize */
bool tdf_entry_set_size(unsigned idx, uint32_t size_lbas) {
    tdf_tab_t *t = tab_get(boot_dev);
    if (!t || idx >= t->nparts)
        return false;
    size_lbas = size_lbas / TDF_ALIGN * TDF_ALIGN;
    if (size_lbas == 0 ||
        (uint64_t)t->parts[idx].start_lba + size_lbas - 1u >
            last_usable_of(t->disk_lbas))
        return false;
    uint32_t old = t->parts[idx].size_lbas;
    t->parts[idx].size_lbas = size_lbas;
    if (!tab_commit(t)) {
        t->parts[idx].size_lbas = old;
        return false;
    }
    return true;
}

/* boot-disk wrappers preserved for 0.20.2 callers */
bool tdf_create(const char *label, uint32_t size_lbas) {
    return tdf_tab_create(boot_dev, label, size_lbas);
}

bool tdf_delete(const char *label) {
    return tdf_tab_delete(boot_dev, label);
}

bool tdf_commit(void) {
    return tdf_tab_commit(boot_dev);
}

/* Pick the disk TavrixOS lives on: the first block device whose TDF table
 * carries a TFSS (TSP) partition, and make it the default block device.
 * On a machine that boots from USB the visible disk 0 may be a foreign
 * internal disk; it is only ever READ here (LBA 1 + the backup header). */
unsigned tdf_select_boot_disk(void) {
    unsigned n = blk_count();
    for (unsigned d = 0; d < n && d < sizeof(tabs) / sizeof(tabs[0]); d++) {
        tdf_tab_t *t = tab_get(d);
        if (!t)
            continue;
        for (unsigned i = 0; i < t->nparts; i++) {
            if (t->parts[i].type != TDF_P_TFS)
                continue;
            boot_dev = d;
            if (d != 0)
                blk_default(d);
            kprintf("[tdf] TavrixOS system disk: %s (index %u)\n",
                    tab_name(t), d);
            return d;
        }
    }
    kprintf("[tdf] no disk with a TavrixOS system partition found\n");
    return 0;
}
