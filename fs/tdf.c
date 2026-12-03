/* fs/tdf.c - TDF partition table engine, per-disk (see tdf.h).
 *
 * Header layout (512 bytes, little-endian):
 *   +0   magic "TDF1"        +4   version        +8   sector size
 *   +12  disk size (LBAs)    +16  serial[16]     +32  entry count
 *   +36  entries[12] x 32B (type, flags, start, size, label[16])
 *   +508 CRC32 over bytes 0..508
 *
 * v2.1 disk management: the engine holds one table context per block
 * device (dev 0 = boot disk). Every mutation rebuilds the 512B header
 * and rewrites that disk's LBA 9 with a fresh CRC (write + readback
 * verify, like every other TFSD metadata write). The boot disk keeps
 * the exact policies of 0.20.2; data disks additionally allow resizing
 * their (unmounted) partitions with an overlap check. New partitions
 * are created first-fit above the KERNEL partition, 4K-aligned.
 */
#include "tdf.h"
#include "tfsd.h"
#include "../drivers/driver.h"
#include "../crypto/crc32.h"
#include "../kernel/string.h"
#include "../kernel/kprintf.h"

typedef struct {
    uint32_t    dev;                 /* blk device index              */
    bool        probed;
    unsigned    nparts;
    uint32_t    disk_lbas;           /* 0 = no usable TDF on the disk */
    char        serial[16];
    tdf_part_t  parts[TDF_MAX_PARTS];
} tdf_tab_t;

static tdf_tab_t tabs[4];            /* room for every blk device     */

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

static const char *tab_name(const tdf_tab_t *t) {
    const char *n = blk_name(t->dev);
    return n ? n : "?";
}

static bool tab_system_type(uint32_t type) {
    return type == TDF_P_BOOT || type == TDF_P_KERNEL ||
           type == TDF_P_USERARC;
}

/* decode one 512B header into the tab; false on any rejection */
static bool tab_decode(tdf_tab_t *t, const uint8_t *sec) {
    if (memcmp(sec, TDF_MAGIC, 4) != 0)
        return false;                    /* no TDF - legacy layout        */
    if (rd32(sec + 4) != TDF_VERSION || rd32(sec + 8) != 512u) {
        kprintf("[tdf] %s: unsupported header (version %u, sector %u)\n",
                tab_name(t), rd32(sec + 4), rd32(sec + 8));
        return false;
    }
    if (crc32(sec, 508) != rd32(sec + 508)) {
        kprintf("[tdf] %s: header CRC mismatch\n", tab_name(t));
        return false;
    }
    uint32_t n = rd32(sec + 32);
    if (n > TDF_MAX_PARTS) {
        kprintf("[tdf] %s: %u partitions exceeds the header cap\n",
                tab_name(t), n);
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = sec + 36 + i * 32u;
        tdf_part_t *p = &t->parts[i];
        p->type      = rd32(e);
        p->flags     = rd32(e + 4);
        p->start_lba = rd32(e + 8);
        p->size_lbas = rd32(e + 12);
        memcpy(p->label, e + 16, 16);
        p->label[15] = 0;
        for (int k = 14; k >= 0 && p->label[k] == ' '; k--)
            p->label[k] = 0;         /* mkimage pads labels with spaces */
        if (p->size_lbas == 0 ||
            p->start_lba + p->size_lbas > rd32(sec + 12)) {
            kprintf("[tdf] %s: partition %u out of range - header "
                    "rejected\n", tab_name(t), i);
            return false;
        }
    }
    t->nparts = n;
    memcpy(t->serial, sec + 16, 16);
    t->serial[15] = 0;
    t->disk_lbas = rd32(sec + 12);
    return true;
}

/* probe: read + validate this device's header once (idempotent).
 * returns 0 when the device has no usable TDF. */
static tdf_tab_t *tab_get(uint32_t dev) {
    if (dev >= sizeof(tabs) / sizeof(tabs[0]) || dev >= blk_count())
        return 0;
    tdf_tab_t *t = &tabs[dev];
    if (t->probed)
        return t->disk_lbas ? t : 0;
    t->dev = dev;
    t->probed = true;
    uint8_t sec[512];
    if (!blk_read_at(dev, TDF_LBA, 1, sec))
        return 0;
    if (!tab_decode(t, sec))
        return 0;
    if (dev == 0)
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
    crc32_init();
    return tab_get(0) != 0;
}

unsigned tdf_part_count(void) {
    const tdf_tab_t *t = tab_get(0);
    return t ? t->nparts : 0;
}

const tdf_part_t *tdf_part(unsigned i) {
    const tdf_tab_t *t = tab_get(0);
    return t && i < t->nparts ? &t->parts[i] : 0;
}

const tdf_part_t *tdf_find(uint32_t type) {
    const tdf_tab_t *t = tab_get(0);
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

/* encode the live table and rewrite the disk's LBA 9 (verify) */
static bool tab_commit(tdf_tab_t *t) {
    uint8_t sec[512], back[512];
    memset(sec, 0, sizeof(sec));
    memcpy(sec, TDF_MAGIC, 4);
    wr32(sec + 4, TDF_VERSION);
    wr32(sec + 8, 512);
    wr32(sec + 12, t->disk_lbas);
    memcpy(sec + 16, t->serial, 16);
    wr32(sec + 32, t->nparts);
    for (unsigned i = 0; i < t->nparts; i++) {
        uint8_t *e = sec + 36 + i * 32u;
        wr32(e, t->parts[i].type);
        wr32(e + 4, t->parts[i].flags);
        wr32(e + 8, t->parts[i].start_lba);
        wr32(e + 12, t->parts[i].size_lbas);
        memcpy(e + 16, t->parts[i].label, 16);
    }
    wr32(sec + 508, crc32(sec, 508));
    if (!blk_write_at(t->dev, TDF_LBA, 1, sec) ||
        !blk_read_at(t->dev, TDF_LBA, 1, back) ||
        memcmp(back, sec, 512) != 0) {
        kprintf("[tdf] %s: commit: verify failed on LBA %u\n",
                tab_name(t), TDF_LBA);
        return false;
    }
    kprintf("[tdf] %scommitted: %u partition(s)\n",
            t->dev == 0 ? "" : tab_name(t), t->nparts);
    return true;
}

/* first fit above the KERNEL partition (boot zone stays pristine),
 * aligned to one 4K block; false when nothing that big is free */
static bool tab_gap_find(const tdf_tab_t *t, uint32_t need,
                         uint32_t *start_out) {
    uint32_t s = TDF_LBA + 1;
    for (unsigned i = 0; i < t->nparts; i++)
        if (t->parts[i].type == TDF_P_KERNEL) {
            s = t->parts[i].start_lba + t->parts[i].size_lbas;
            break;
        }
    for (;;) {
        s = (s + TDF_ALIGN - 1) / TDF_ALIGN * TDF_ALIGN;
        uint32_t e = s + need;
        if (e > t->disk_lbas)
            return false;
        bool hit = false;
        for (unsigned i = 0; i < t->nparts; i++) {
            uint32_t ps = t->parts[i].start_lba;
            uint32_t pe = ps + t->parts[i].size_lbas;
            if (s < pe && ps < e) {
                s = pe;                  /* resume behind this partition  */
                hit = true;
                break;
            }
        }
        if (!hit) {
            *start_out = s;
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
    const char *dn = t->dev == 0 ? "" : tab_name(t);
    if (t->nparts >= TDF_MAX_PARTS) {
        kprintf("[tdf] %screate: table full (%u)\n", dn, t->nparts);
        return false;
    }
    if (!label || !label[0]) {
        kprintf("[tdf] %screate: label required\n", dn);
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
    memset(p, 0, sizeof(*p));
    p->type = TDF_P_DATA;
    p->start_lba = start;
    p->size_lbas = size_lbas;
    uint32_t nl = 0;
    while (label[nl] && nl < 15) {
        p->label[nl] = label[nl];
        nl++;
    }
    p->label[nl] = 0;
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
    const char *dn = t->dev == 0 ? "" : tab_name(t);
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
    if (t->dev == 0 && p->type == TDF_P_TFS && tfsd_mounted() &&
        p->start_lba == tfsd_fs_start_lba()) {
        kprintf("[tdf] %sdelete: '%s' holds the mounted filesystem\n",
                dn, label);
        return false;
    }
    tdf_part_t save = *p;
    for (unsigned i = (unsigned)idx; i + 1 < t->nparts; i++)
        t->parts[i] = t->parts[i + 1];
    t->nparts--;
    if (!tab_commit(t)) {
        for (unsigned i = t->nparts; i > (unsigned)idx; i--)
            t->parts[i] = t->parts[i - 1];   /* roll back on failure     */
        t->parts[idx] = save;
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
    int idx = tab_find_label(t, label);
    if (idx < 0) {
        kprintf("[tdf] %sresize: '%s' not found\n",
                t->dev == 0 ? "" : tab_name(t), label);
        return false;
    }
    tdf_part_t *p = &t->parts[idx];
    if (tab_system_type(p->type)) {
        kprintf("[tdf] %sresize: '%s' is a system partition\n",
                t->dev == 0 ? "" : tab_name(t), label);
        return false;
    }
    /* the mounted TFS has to move superblock + entry together */
    if (t->dev == 0 && p->type == TDF_P_TFS && tfsd_mounted() &&
        p->start_lba == tfsd_fs_start_lba())
        return tfsd_resize(label, size_lbas);
    size_lbas = size_lbas / TDF_ALIGN * TDF_ALIGN;
    if (size_lbas < 1024) {
        kprintf("[tdf] %sresize: minimum size is 1024 LBA(s)\n",
                t->dev == 0 ? "" : tab_name(t));
        return false;
    }
    if (p->start_lba + size_lbas > t->disk_lbas) {
        kprintf("[tdf] %sresize: past the end of the disk\n",
                t->dev == 0 ? "" : tab_name(t));
        return false;
    }
    /* growing must not collide with a neighbour - except the one
       documented cohabitation: the user archive lives inside the TFS
       reservation's tail (mkimage lays it out that way) */
    for (unsigned i = 0; i < t->nparts; i++) {
        if ((unsigned)i == (unsigned)idx)
            continue;
        uint32_t ps = t->parts[i].start_lba;
        uint32_t pe = ps + t->parts[i].size_lbas;
        bool cohabit = (p->type == TDF_P_TFS &&
                        t->parts[i].type == TDF_P_USERARC) ||
                       (p->type == TDF_P_USERARC &&
                        t->parts[i].type == TDF_P_TFS);
        if (!cohabit && p->start_lba < pe &&
            ps < p->start_lba + size_lbas) {
            kprintf("[tdf] %sresize: '%s' would overlap '%s'\n",
                    t->dev == 0 ? "" : tab_name(t), label,
                    t->parts[i].label);
            return false;
        }
    }
    uint32_t old = p->size_lbas;
    p->size_lbas = size_lbas;
    if (!tab_commit(t)) {
        p->size_lbas = old;              /* roll back on write failure    */
        return false;
    }
    kprintf("[tdf] %sresize: %s -> %u LBA(s): ok\n",
            t->dev == 0 ? "" : tab_name(t), label, size_lbas);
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

/* legacy boot-disk entry resize, kept for tfsd_resize */
bool tdf_entry_set_size(unsigned idx, uint32_t size_lbas) {
    tdf_tab_t *t = tab_get(0);
    if (!t || idx >= t->nparts)
        return false;
    size_lbas = size_lbas / TDF_ALIGN * TDF_ALIGN;
    if (size_lbas == 0 ||
        t->parts[idx].start_lba + size_lbas > t->disk_lbas)
        return false;
    t->parts[idx].size_lbas = size_lbas;
    return tab_commit(t);
}

/* boot-disk wrappers preserved for 0.20.2 callers */
bool tdf_create(const char *label, uint32_t size_lbas) {
    return tdf_tab_create(0, label, size_lbas);
}

bool tdf_delete(const char *label) {
    return tdf_tab_delete(0, label);
}

bool tdf_commit(void) {
    return tdf_tab_commit(0);
}
