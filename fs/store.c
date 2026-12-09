/* fs/store.c - unified file store over TFSD/ramfs.
 *
 * The shell and tests talk to one API; the backend is picked once at
 * boot: TFSD on the ATA disk when a disk answers (a durable, journaled
 * filesystem - paths persist across reboots), otherwise the in-memory
 * ramfs (flat names, volatile). Seeding happens only on a freshly
 * formatted TFSD or in ramfs fallback; "sysinfo" is regenerated on
 * every boot on whichever backend is active.
 */
#include "fs/store.h"
#include "fs/tfsd.h"
#include "fs/ramfs.h"
#include "user/pgv_icons.h"      /* 0.32.0: seeded icon blobs */
#include "kernel/string.h"
#include "kernel/kprintf.h"
#include "kernel/kernel.h"   /* TAVRIX_VERSION */

static bool on_disk;

static unsigned sf_app(char *b, unsigned o, unsigned cap, const char *s) {
    while (*s && o + 1 < cap)
        b[o++] = *s++;
    return o;
}

static bool put(const char *path, const char *text) {
    return store_put(path, text, (uint32_t)strlen(text));
}

static void seed_static(void) {
    put("readme.txt",
        "TFSD - the TavrixOS durable filesystem\n"
        "--------------------------------------\n"
        "signature : 1HrL\n"
        "design    : 4K blocks, 256 inodes (12 direct + 1 indirect),\n"
        "            CRC32 on superblock/inodes, redo journal (WAL)\n"
        "            with commit record + mount-time replay, 255-char\n"
        "            paths, directories as dirent files\n"
        "capacity  : ~30 MB of data blocks on the 64 MB image\n"
        "try       : mkdir docs / write docs/a.txt hello / ls docs\n");
    put("demo.txt",
        "demo file for ls/cat/write/rm\n");
    if (store_mkdir("docs"))
        put("docs/about.txt",
            "subdirectories work: this file lives in /docs\n");
    /* 0.32.0: sample PGV icons from the Hoobi PGV project - the whole
       icon chain reads these: libpgv.lbt decodes them for the desktop
       and for ring-3 icondemo */
    {
        for (unsigned i = 0; i < PGV_ICON_COUNT; i++) {
            char path[24];
            unsigned k = 0;
            for (; pgv_icons[i].name[k] && k < 16; k++)
                path[k] = pgv_icons[i].name[k];
            path[k++] = '.';
            path[k++] = 'p';
            path[k++] = 'g';
            path[k++] = 'v';
            path[k] = 0;
            store_put(path, pgv_icons[i].data, pgv_icons[i].len);
        }
    }
}

/* 0.33.0: the windows-style drive layout on TFSS - system folders
   in the root like a Windows drive: C:\operation (system + driver),
   C:\program (one folder per app), C:\user (the users tree). */
static void seed_layout(void) {
    static const char *dirs[10] = {
        "operation", "operation/system", "operation/driver",
        "program", "program/clock", "program/libapp",
        "program/libapp2", "program/icondemo",
        "users", "users/tavrix"          /* C:\user -> the users tree   */
    };
    static const struct { const char *path, *text; } files[7] = {
        { "operation/system/version.txt",
          "TavrixOS " TAVRIX_VERSION "\n"
          "kernel: independent of the boot loader, high memory\n"
          "fs: TFSS (tfsd) - journaled WAL, CRC32, 255-char names\n"
          "boot map: TDF partitions (not MBR/GPT)\n"
          "C: = ONE TFSS partition, user-sized (default ~10 GiB)\n" },
        { "operation/system/about.txt",
          "operation holds the system side of the drive:\n"
          "  system - kernel metadata and versions\n"
          "  driver - the driver registry summary\n" },
        { "operation/driver/drivers.txt",
          "drivers attached at boot:\n"
          "  ata0 (block), e1000 (net), ps2 keyboard, ps2 mouse,\n"
          "  bochs dispi (gem video), uvc (claims nothing), ramfs\n" },
        { "program/clock/about.txt",
          "clock - ring-3 monotonic clock demo\n" },
        { "program/libapp/about.txt",
          "libapp - links libfmt.lbt through SYS_LBT\n" },
        { "program/libapp2/about.txt",
          "libapp2 - second instance of the libfmt-linked app\n" },
        { "program/icondemo/about.txt",
          "icondemo - renders the desktop icons through libpgv\n"
          "containers: clock.taex, libapp.taex, icondemo.taex\n" },
    };
    for (unsigned i = 0; i < 10; i++)
        if (!store_mkdir(dirs[i]))
            kprintf("[tfsd] seed: mkdir %s -> EEXIST/FAIL\n",
                    dirs[i]);
    for (unsigned i = 0; i < 7; i++)
        if (!store_put(files[i].path, files[i].text,
                       (uint32_t)strlen(files[i].text)))
            kprintf("[tfsd] seed: put %s -> FAIL\n", files[i].path);
}

static void refresh_sysinfo(void) {
    char buf[400];
    unsigned o = 0;
    o = sf_app(buf, o, sizeof(buf), "fs      : TFSD (1HrL), journaled\n");
    o = sf_app(buf, o, sizeof(buf), "backend : ");
    o = sf_app(buf, o, sizeof(buf), store_backend());
    o = sf_app(buf, o, sizeof(buf), "\n");
    put("sysinfo", buf);
}

void store_init(void) {
    on_disk = tfsd_mount();
    /* seed on a fresh backend OR on the first boot of a pre-built volume
       (mkimage ships the system drive with only kernel + userarc inside).
       "sysinfo" is rewritten at the end of every boot, so its absence
       means no boot has completed on this volume yet. */
    uint32_t probe_len = 0;
    if (!on_disk || tfsd_fresh_format() ||
        !tfsd_size("sysinfo", &probe_len))
        seed_static();
    seed_layout();                       /* 0.33.0: drive layout, always */
    refresh_sysinfo();                   /* regenerated on every boot     */
}

bool store_format(void) {
    if (!on_disk)
        return false;                /* ramfs backend: nothing to format */
    if (!tfsd_format())
        return false;
    seed_static();                   /* fresh store gets the seed files  */
    seed_layout();                   /* 0.33.0: drive layout, always     */
    refresh_sysinfo();
    return true;
}

const char *store_backend(void) {
    return on_disk ? "tfsd (disk)" : "ramfs (volatile)";
}

bool store_disk(void) { return on_disk; }

bool store_put(const char *path, const void *data, uint32_t len) {
    if (on_disk)
        return tfsd_put(path, data, len);
    return ramfs_put(path, data, len);   /* ramfs rejects '/' in names    */
}

bool store_get(const char *path, void *buf, uint32_t buflen,
               uint32_t *len_out) {
    if (on_disk)
        return tfsd_get(path, buf, buflen, len_out);
    const uint8_t *d = ramfs_get(path, len_out);
    if (!d)
        return false;
    if (!buf || buflen < *len_out)
        return false;
    memcpy(buf, d, *len_out);
    return true;
}

bool store_stat(const char *path, uint32_t *size, bool *is_dir) {
    if (on_disk)
        return tfsd_stat(path, size, is_dir);
    uint32_t n;
    const uint8_t *d = ramfs_get(path, &n);
    if (!d)
        return false;
    if (size)
        *size = n;
    if (is_dir)
        *is_dir = false;
    return true;
}

bool store_size(const char *path, uint32_t *len_out) {
    uint32_t sz;
    bool dir;
    if (on_disk)
        return tfsd_size(path, len_out);
    if (!store_stat(path, &sz, &dir) || dir)
        return false;
    *len_out = sz;
    return true;
}

bool store_delete(const char *path) {
    if (on_disk)
        return tfsd_delete(path);
    return ramfs_delete(path);
}

bool store_mkdir(const char *path) {
    return on_disk && tfsd_mkdir(path);
}

bool store_rmdir(const char *path) {
    return on_disk && tfsd_rmdir(path);
}

unsigned store_count(void) {
    return on_disk ? tfsd_dir_entries("") : ramfs_count();
}

bool store_list(const char *path, store_ent_t *out, unsigned max,
                unsigned *n_out) {
    if (on_disk) {
        tfsd_ent_t ents[32];
        unsigned n = 0;
        if (max > 32)
            max = 32;
        if (!tfsd_list(path, ents, max, &n))
            return false;
        for (unsigned i = 0; i < n; i++) {
            strcpy(out[i].name, ents[i].name);
            out[i].size = ents[i].size;
            out[i].is_dir = ents[i].is_dir;
        }
        if (n_out)
            *n_out = n;
        return true;
    }
    /* ramfs fallback: flat listing */
    unsigned rn = ramfs_count();
    if (rn > max)
        rn = max;
    for (unsigned i = 0; i < rn; i++) {
        ramfs_ent_t e;
        if (!ramfs_at(i, &e))
            return false;
        strcpy(out[i].name, e.name);
        out[i].size = e.size;
        out[i].is_dir = false;
    }
    if (n_out)
        *n_out = rn;
    return true;
}

uint32_t store_used_bytes(void) {
    return on_disk ? tfsd_used_bytes() : ramfs_used_bytes();
}

/* ---- 0.25.0: trash bin -------------------------------------------------
 * Deletes used to vanish on the spot; the agreed trash_bin quarantines
 * them under "trash/" so the shell can list, restore or purge. Files
 * only (a directory would need recursive moves); the payload copies
 * through a bounded buffer - trash is for the store's small files. */
#define STORE_TRASH_DIR   "trash"
#define STORE_TRASH_CAP   3072u         /* quarantine buffer bound       */

static bool trash_dir_ready(void) {
    uint32_t size = 0;
    bool is_dir = false;
    if (store_stat(STORE_TRASH_DIR, &size, &is_dir) && is_dir)
        return true;
    return store_mkdir(STORE_TRASH_DIR);
}

/* last path component, bounded */
static void trash_base(const char *path, char *out, unsigned cap) {
    const char *p = path;
    for (const char *s = path; *s; s++)
        if (*s == '/')
            p = s + 1;
    unsigned i = 0;
    for (; i + 1 < cap && p[i]; i++)
        out[i] = p[i];
    out[i] = 0;
}

bool store_trash(const char *path) {
    uint32_t len = 0;
    if (!path || !*path || !store_size(path, &len))
        return false;                  /* missing path, or a directory  */
    if (len > STORE_TRASH_CAP)
        return false;
    static uint8_t buf[STORE_TRASH_CAP];
    uint32_t got = 0;
    if (!store_get(path, buf, len, &got) || got != len)
        return false;
    if (!trash_dir_ready())
        return false;
    char base[64], dst[STORE_PATH_MAX];
    trash_base(path, base, sizeof(base));
    unsigned o = sf_app(dst, 0, sizeof(dst), STORE_TRASH_DIR "/");
    o = sf_app(dst, o, sizeof(dst), base);
    dst[o] = 0;
    if (!store_put(dst, buf, len))
        return false;
    return store_delete(path);
}

bool store_restore(const char *name) {
    uint32_t len = 0;
    char src[STORE_PATH_MAX], dst[STORE_PATH_MAX];
    if (!name || !*name)
        return false;
    unsigned o = sf_app(src, 0, sizeof(src), STORE_TRASH_DIR "/");
    o = sf_app(src, o, sizeof(src), name);
    src[o] = 0;
    if (!store_size(src, &len) || len > STORE_TRASH_CAP)
        return false;
    static uint8_t buf[STORE_TRASH_CAP];
    uint32_t got = 0;
    if (!store_get(src, buf, len, &got) || got != len)
        return false;
    trash_base(name, dst, sizeof(dst));
    if (!store_put(dst, buf, len))
        return false;
    return store_delete(src);
}

bool store_trash_list(store_ent_t *out, unsigned max, unsigned *n_out) {
    return store_list(STORE_TRASH_DIR, out, max, n_out);
}

bool store_trash_purge(void) {
    store_ent_t ents[32];
    unsigned n = 0;
    if (!store_trash_list(ents, 32, &n))
        return false;
    bool all = true;
    for (unsigned i = 0; i < n; i++) {
        char p[STORE_PATH_MAX];
        unsigned o = sf_app(p, 0, sizeof(p), STORE_TRASH_DIR "/");
        o = sf_app(p, o, sizeof(p), ents[i].name);
        p[o] = 0;
        if (!store_delete(p))
            all = false;
    }
    return all;
}

unsigned store_trash_count(void) {
    unsigned n = 0;
    store_ent_t ents[32];
    if (!store_trash_list(ents, 32, &n))
        return 0;
    return n;
}
