/* user/uload.c - loads the embedded userland programs (ring 3).
 *
 * The image carries a user archive at byte offset 48 MiB (LBA 0x18000
 * on 512-byte media, built by scripts/mkimage.py):
 *   sector 0 : header   - magic "TVRA", version 2, program count
 *   sector 1 : directory - 36-byte entries: name[16], size u32,
 *                          entry VA u64, payload offset (sectors) u32
 *   sector 2+: payloads, one flat binary per program
 * Programs are linked at 0x10000000 + i * 0x100000 by the build; the
 * archive carries the authoritative entry VA. Each program gets a
 * 16 KiB user stack at 0x11000000 + i * 0x100000, its own process
 * and a BSP-pinned ring-3 thread.
 */
#include "../fs/tfsd.h"
#include "uload.h"
#include "../fs/ata.h"
#include "../fs/tdf.h"
#include "../crypto/ed25519.h"
#include "../crypto/tfsec.h"
#include "../memory/pmm.h"
#include "../memory/vmm.h"
#include "../memory/page.h"
#include "../process/process.h"
#include "../threads/threads.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"
#include "../video/video.h"

#define USER_IMG_LBA     0x18000ull      /* legacy fallback: byte 48 MiB   */
#define ULOAD_SECTORS    64              /* 32 KiB archive cap - the
                                              shell grew past 15 sectors
                                              with the disk-management
                                              commands (0.20.4)          */
#define ULOAD_MAGIC      0x41525654u     /* "TVRA" little-endian           */
#define ULOAD_VERSION    2
#define ULOAD_MAX_PROGS  9
#define STACK_BASE       0x11000000ull
#define STACK_STRIDE     0x100000ull
#define STACK_PAGES      4               /* 16 KiB per program             */

typedef struct {
    uint32_t magic, version, count, reserved;
} uload_hdr_t;                            /* 16 bytes, sector 0 */

/* MUST stay 36 bytes on disk: the u64 field would otherwise force 8-byte
   alignment (sizeof 40) and desynchronize the parser from mkimage.py,
   which writes a dense 36-byte stride - BUG-013 */
typedef struct __attribute__((packed)) {
    char     name[16];
    uint32_t size;
    uint64_t entry;
    uint32_t off_sectors;                 /* from archive start */
    uint32_t memsz;                       /* memory image incl. bss
                                             (v2.1: was reserved-0)     */
} uload_ent_t;                            /* 36 bytes, sector 1 */

static uint8_t img[ULOAD_SECTORS * 512];
static bool img_loaded;

/* ---- 0.22.0 security path, instalment 2: USERARC ed25519 gate ----
 * The last sector of the USERARC reservation carries a sig record
 * (scripts/sign_userarc.py, stamped by mkimage.py):
 *   0:4 magic "TVSG" | 4 ver u32 | 8 archive_len u32 | 12 sig_len u32
 *   16 sig[64] over the first 32768 archive bytes | 80 pub[32]
 *   508 crc32(record[:508])
 * Trust anchor: the pubkey below is baked in - a record carrying a
 * DIFFERENT pubkey is refused, so a forged image cannot self-sign.
 * Present + bad record  -> ring-3 exec REFUSED (tamper detection).
 * No record at all      -> legacy image: allowed, loud [sec] warning. */
#define SIG_RESERVE_SECTORS 4095u      /* last sector of 0x1000 reservation */
#define TFSC_RESERVE_SECTORS 4080u     /* 0.25.0: 8-sector TFSC window      */
#define SIG_MAGIC_TVSG      0x47535654u /* "TVSG" little-endian            */

/* TDF v0.1 / drive-C layout: the archive is an ordinary TFSS file,
 * operation/system/userarc.bin = archive (64 sectors) + TFSC table
 * (8 sectors) + TVSG record (1 sector). When the file is absent (legacy
 * raw-partition images) the old raw-LBA reservation is read instead. */
#define USERFILE_PATH   "operation/system/userarc.bin"
#define UF_SECTORS      (ULOAD_SECTORS + TFSEC_TABLE_SECT + 1)
static uint8_t  uf[UF_SECTORS * 512];
static bool     uf_mode;
static uint32_t sig_rel  = SIG_RESERVE_SECTORS;
static uint32_t tfsc_rel = TFSC_RESERVE_SECTORS;

static const uint8_t trusted_pub[32] = {
    0xca, 0x8a, 0x5a, 0x99, 0x8c, 0xac, 0xe1, 0xa3,
    0xa8, 0xbc, 0xf4, 0x5c, 0xf1, 0xb0, 0x81, 0x12,
    0x16, 0x63, 0xd2, 0xd4, 0xd3, 0x15, 0xe4, 0x6a,
    0x37, 0x7c, 0x91, 0xa7, 0x86, 0xf1, 0xe0, 0x84,
};

static uint8_t sig_rec[512];
static bool sig_present, sig_ok;

/* pure check (selftest-callable): anchor compare + ed25519 verify */
static bool sig_check(const uint8_t *msg, uint32_t len,
                      const uint8_t *sig, const uint8_t *pub) {
    if (memcmp(pub, trusted_pub, 32) != 0)
        return false;                  /* pubkey is not our anchor     */
    return ed25519_verify(pub, msg, len, sig);
}

bool uload_sig_selftest(bool tamper) {
    if (!uload_available() || !sig_present)
        return false;
    static uint8_t tmp[ULOAD_SECTORS * 512];
    memcpy(tmp, img, sizeof(tmp));
    if (tamper)
        tmp[512] ^= 0x40;              /* flip one directory byte      */
    bool ok = sig_check(tmp, ULOAD_SECTORS * 512, sig_rec + 16,
                        sig_rec + 80);
    return tamper ? !ok : ok;
}

/* ---- 0.25.0 security instalment 3: per-binary TFSC gate ----
 * The whole-archive TVSG record refuses ANY tampered archive, but it
 * cannot say WHICH binary went bad. The TFSC table (8 sectors at
 * USERARC LBA 4080, stamped by sign_userarc.stamp_tfsc_bytes) carries
 * one ed25519 signature per program over its exact payload bytes, so
 * the loader refuses a single binary on its own signature and the log
 * names it. Absent table = pre-0.25 image: legacy allowed, loud note. */
static uint8_t tfsc_buf[TFSEC_TABLE_SECT * 512];
static bool    tfsc_present;

bool uload_tfsec_selftest(bool tamper) {
    if (!uload_available() || !tfsc_present || !tfsec_count())
        return false;
    static uint8_t tmp[ULOAD_SECTORS * 512];
    memcpy(tmp, img, sizeof(tmp));
    const tfsec_rec_t *r0 = tfsec_rec(0);
    if (tamper)
        tmp[r0->off] ^= 0x80;          /* flip one payload byte of #0
                                           (off is a BYTE offset)       */
    bool all_ok = true, r0_ok = true;
    for (unsigned i = 0; i < tfsec_count(); i++) {
        bool ok = tfsec_rec_ok(tfsec_rec(i), tmp, ULOAD_SECTORS * 512,
                               trusted_pub);
        all_ok = all_ok && ok;
        if (i == 0)
            r0_ok = ok;
    }
    return tamper ? !r0_ok : all_ok;
}

/* v2: the archive location comes from the TDF partition table when the
 * disk carries one; the 48 MiB constant is only the legacy fallback */
static uint64_t user_img_lba(void) {
    const tdf_part_t *p = tdf_find(TDF_P_USERARC);
    return p ? p->start_lba : USER_IMG_LBA;
}

/* read `n` sectors at archive-relative sector `rel` from whichever
 * source this boot settled on */
static bool userarc_read(uint32_t rel, uint32_t n, void *dst) {
    if (uf_mode) {
        if (rel + n > UF_SECTORS)
            return false;
        memcpy(dst, uf + (size_t)rel * 512, (size_t)n * 512);
        return true;
    }
    return ata_active() && ata_read_sectors(user_img_lba() + rel, n, dst);
}

/* try the TFSS file first; false = fall back to the raw reservation */
static void userarc_select_source(void) {
    uint32_t n = 0;
    if (tfsd_mounted() &&
        tfsd_get(USERFILE_PATH, uf, sizeof(uf), &n) &&
        n == sizeof(uf)) {
        uf_mode = true;
        sig_rel = ULOAD_SECTORS + TFSEC_TABLE_SECT;
        tfsc_rel = ULOAD_SECTORS;
        kprintf("[uload] archive from TFSS file %s\n", USERFILE_PATH);
    }
}

bool uload_available(void) {
    /* the archive is immutable once on disk: read it once and keep it
       (BUG-019 - every spawn used to re-read 16 KiB from ATA, racing
       tfsd journal flushes under SMP) */
    if (img_loaded)
        return true;
    userarc_select_source();
    if (!userarc_read(0, ULOAD_SECTORS, img))
        return false;
    uload_hdr_t *h = (uload_hdr_t *)img;
    if (h->magic != ULOAD_MAGIC || h->version != ULOAD_VERSION ||
        h->count == 0 || h->count > ULOAD_MAX_PROGS)
        return false;

    /* 0.22.0: verify the signature record BEFORE anything from this
     * archive ever runs - the archive is cached (BUG-019), so this
     * check runs exactly once per boot */
    sig_present = sig_ok = false;
    if (userarc_read(sig_rel, 1, sig_rec) &&
        *(uint32_t *)sig_rec == SIG_MAGIC_TVSG) {
        sig_present = true;
        uint32_t alen = *(uint32_t *)(sig_rec + 8);
        uint32_t slen = *(uint32_t *)(sig_rec + 12);
        sig_ok = alen == ULOAD_SECTORS * 512 && slen == 64 &&
                 sig_check(img, alen, sig_rec + 16, sig_rec + 80);
        kprintf("[sec] userarc: ed25519 record %s (%u B archive)\n",
                sig_ok ? "OK" : "BAD", alen);
        if (!sig_ok)
            kprintf("[sec] userarc: signature mismatch - ring-3 exec "
                    "REFUSED (tampered archive or wrong key)\n");
    } else {
        kprintf("[sec] userarc: no signature record (legacy image) - "
                "exec allowed, re-run mkimage.py to sign\n");
    }

    /* 0.25.0: per-binary TFSC table - the archive gate stays, this one
     * names the guilty binary on its own signature */
    tfsc_present = false;
    if (userarc_read(tfsc_rel, TFSEC_TABLE_SECT, tfsc_buf) &&
        *(uint32_t *)tfsc_buf == TFSEC_MAGIC) {
        tfsc_present = tfsec_init(tfsc_buf, sizeof(tfsc_buf),
                                  img, ULOAD_SECTORS * 512, trusted_pub);
        if (!tfsc_present)
            kprintf("[tfsec] table present but malformed - ignoring "
                    "(archive sig still gates)\n");
    } else
        kprintf("[tfsec] no per-binary table (pre-0.25 image) - archive "
                "sig still gates\n");

    img_loaded = true;
    return true;
}

/* 0.30.0: map a flat payload into a fresh private address space and
 * start it in ring 3. payload is `size` bytes linked at `entry` (the
 * code is built -fno-pic, so it must land at its link base); memsz may
 * exceed size for bss. slot picks the stack stride and, for the boot
 * archive, the splash share. Returns false on any refusal. */
static bool uload_start_payload(const char *name, const uint8_t *payload,
                                uint32_t size, uint64_t entry,
                                uint32_t memsz, uint32_t slot,
                                bool splash, int splash_i, int splash_n) {
    if (!name || !payload || size == 0 || size > 64 * 1024u ||
        memsz > 128 * 1024u)
        return false;
    if (entry < 0x10000000ull || entry + memsz > 0x11000000ull)
        return false;                  /* link bases live below the
                                          0x11000000 stack region        */
    process_t *pr = process_create_user(name, 0);
    if (!pr)
        return false;
    uint32_t mem = memsz > size ? memsz : size;
    uint32_t pages = (mem + 4095) / 4096;
    for (uint32_t p = 0; p < pages; p++) {
        uint64_t fr = pmm_alloc();
        if (!fr)
            return false;
        /* BUG-066: the copy window's leaf PTE is shared across address
         * spaces (PML4[400]) - stage with the window lock held, per
         * page, interrupts off (see the archive path for the history) */
        uint64_t wl = spin_lock_irqsave(&page_window_lock);
        if (!page_map(PAGE_COPY_VA, fr, PAGE_PRESENT | PAGE_WRITE)) {
            spin_unlock_irqrestore(&page_window_lock, wl);
            pmm_free(fr);
            return false;
        }
        uint32_t n = size > p * 4096 ? size - p * 4096 : 0;
        if (n > 4096)
            n = 4096;
        uint8_t *w = (uint8_t *)(uintptr_t)PAGE_COPY_VA;
        if (n)
            memcpy(w, payload + p * 4096, n);
        for (uint32_t z = n; z < 4096; z++)
            w[z] = 0;                  /* payload tail + bss is zeroed */
        page_unmap(PAGE_COPY_VA);
        spin_unlock_irqrestore(&page_window_lock, wl);
        if (!page_map_into(pr->pml4_phys, entry + p * 4096ull, fr,
                           PAGE_PRESENT | PAGE_WRITE | PAGE_USER)) {
            pmm_free(fr);
            return false;
        }
    }
    uint64_t stack_lo = STACK_BASE + slot * STACK_STRIDE;
    for (uint32_t p = 0; p < STACK_PAGES; p++) {
        uint64_t fr = pmm_alloc();
        if (!fr)
            return false;
        if (!page_map_into(pr->pml4_phys, stack_lo + p * 4096ull, fr,
                           PAGE_PRESENT | PAGE_WRITE | PAGE_USER)) {
            pmm_free(fr);
            return false;
        }
    }
    tcb_t *t = thread_create_user(name, entry,
                                  stack_lo + STACK_PAGES * 4096ull, 0);
    if (!t) {
        process_kill(pr);
        return false;
    }
    process_attach_thread(pr, t);
    thread_launch(t);
    kprintf("[user] %s: %u B loaded at %p (entry %p, private AS %x), ring-3 started\n",
            name, (unsigned)size,
            (void *)(uintptr_t)entry, (void *)(uintptr_t)entry,
            (unsigned)pr->pml4_phys);
    if (splash)
        video_boot_splash(12 + 28 * splash_i /
                          (splash_n ? splash_n : 1), "loading OS");
    return true;
}

/* load + launch archive program i (dir entry index) */
static bool uload_spawn_at(uint32_t i) {
    if (!uload_available())
        return false;
    if (sig_present && !sig_ok) {
        kprintf("[sec] userarc: spawn %u refused - bad signature\n", i);
        return false;                  /* tampered archive never runs  */
    }
    uload_hdr_t *h = (uload_hdr_t *)img;
    if (i >= h->count)
        return false;
    {
        uload_ent_t *e = (uload_ent_t *)(img + 512 + i * sizeof(uload_ent_t));
        if (e->off_sectors >= ULOAD_SECTORS ||
            e->size == 0 || e->size > 31 * 512u ||
            e->memsz > 128 * 1024u ||      /* sanity bound on bss      */
            e->off_sectors * 512ull + e->size > sizeof(img))
            return false;
        uint32_t mem = e->memsz > e->size ? e->memsz : e->size;
        e->name[15] = 0;                  /* bounded print */

        /* 0.25.0: per-binary gate - the TFSC record for THIS program
         * must verify against its own payload bytes */
        if (tfsc_present && !tfsec_binary_ok(e->name)) {
            kprintf("[tfsec] '%s' REFUSED - binary signature mismatch\n",
                    e->name);
            return false;
        }

        /* every ring-3 program now runs in a PRIVATE address space -
         * 0.30.0: the mapping body lives in uload_start_payload so the
         * .taex container loader launches programs without duplicating
         * the page-window dance */
        if (!uload_start_payload(e->name, img + e->off_sectors * 512,
                                 e->size, e->entry, mem, i, true, (int)i,
                                 (int)h->count))
            return false;
    }
    return true;
}

bool uload_start(void) {
    if (!uload_available())
        return false;
    uload_hdr_t *h = (uload_hdr_t *)img;
    for (uint32_t i = 0; i < h->count; i++)
        if (!uload_spawn_at(i))
            return false;
    return true;
}

bool uload_spawn(const char *name) {
    if (!uload_available())
        return false;
    uload_hdr_t *h = (uload_hdr_t *)img;
    for (uint32_t i = 0; i < h->count; i++) {
        uload_ent_t *e = (uload_ent_t *)(img + 512 + i * sizeof(uload_ent_t));
        if (strncmp(e->name, name, 16) == 0)
            return uload_spawn_at(i);
    }
    return false;                       /* not in the archive */
}

/* 0.30.0: .taex container support - launch a payload buffer at its
 * link base (entry) in a private address space; slot 10.. picks a
 * stack stride clear of the boot archive */
bool uload_exec_buf(const char *name, const void *buf, uint32_t size,
                    uint64_t entry, uint32_t slot) {
    return uload_start_payload(name, buf, size, entry, size, slot,
                               false, 0, 0);
}

/* 0.30.0: bytes of one signed-archive program, for tools that wrap a
 * verified payload into a container (the .taex self test does) */
const uint8_t *uload_program_bytes(const char *name, uint32_t *size,
                                   uint64_t *entry) {
    if (!uload_available() || !name)
        return 0;
    uload_hdr_t *h = (uload_hdr_t *)img;
    for (uint32_t i = 0; i < h->count; i++) {
        uload_ent_t *e =
            (uload_ent_t *)(img + 512 + i * sizeof(uload_ent_t));
        if (strncmp(e->name, name, 16) == 0) {
            if (size)
                *size = e->size;
            if (entry)
                *entry = e->entry;
            return img + e->off_sectors * 512;
        }
    }
    return 0;
}
