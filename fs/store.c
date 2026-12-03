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
#include "kernel/string.h"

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
    if (!on_disk || tfsd_fresh_format())
        seed_static();                   /* fresh backend: seed files     */
    refresh_sysinfo();                   /* regenerated on every boot     */
}

bool store_format(void) {
    if (!on_disk)
        return false;                /* ramfs backend: nothing to format */
    if (!tfsd_format())
        return false;
    seed_static();                   /* fresh store gets the seed files  */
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
