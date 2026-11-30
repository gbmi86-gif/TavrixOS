/* fs/ramfs.c - tiny in-memory filesystem on the kernel heap.
 *
 * A flat directory of named byte blocks: create/overwrite (put), read
 * (direct pointer into the block), delete, and slot-ordered listing.
 * Content is copied in, so callers may pass stack/scratch buffers. All
 * allocation goes through kmalloc/krealloc/kfree; the whole filesystem
 * is bounded by RAMFS_MAX_FILES slots and RAMFS_MAX_BYTES of content so
 * a runaway shell can never exhaust the heap.
 */
#include "fs/ramfs.h"
#include "memory/heap.h"
#include "kernel/string.h"

typedef struct {
    bool     used;
    char     name[RAMFS_NAME_MAX];
    uint8_t *data;
    uint32_t size;
} ramfs_file_t;

static ramfs_file_t files[RAMFS_MAX_FILES];
static uint32_t used_bytes;

static bool name_ok(const char *name) {
    if (!name || !name[0])
        return false;
    unsigned n = 0;
    for (; name[n]; n++) {
        char c = name[n];
        bool good = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!good)
            return false;
    }
    return n < RAMFS_NAME_MAX;
}

static ramfs_file_t *find(const char *name) {
    for (unsigned i = 0; i < RAMFS_MAX_FILES; i++)
        if (files[i].used && !strcmp(files[i].name, name))
            return &files[i];
    return 0;
}

void ramfs_init(void) {
    for (unsigned i = 0; i < RAMFS_MAX_FILES; i++) {
        if (files[i].used)
            kfree(files[i].data);
        files[i].used = false;
        files[i].data = 0;
        files[i].size = 0;
        files[i].name[0] = 0;
    }
    used_bytes = 0;
}

bool ramfs_put(const char *name, const void *data, uint32_t len) {
    if (!name_ok(name) || len > RAMFS_MAX_BYTES)
        return false;

    ramfs_file_t *f = find(name);
    if (!f) {
        /* overwrite fits regardless of the cap if it shrinks the file */
        if (used_bytes + len > RAMFS_MAX_BYTES)
            return false;
        for (unsigned i = 0; i < RAMFS_MAX_FILES; i++) {
            if (!files[i].used) {
                f = &files[i];
                break;
            }
        }
        if (!f)
            return false;              /* directory full               */
        f->data = (uint8_t *)kmalloc(len ? len : 1);
        if (!f->data)
            return false;
        f->used = true;
        strcpy(f->name, name);
        used_bytes += len;
    } else {
        uint32_t old = f->size;
        if (used_bytes - old + len > RAMFS_MAX_BYTES)
            return false;
        uint8_t *nd = (uint8_t *)krealloc(f->data, len ? len : 1);
        if (!nd)
            return false;
        f->data = nd;
        used_bytes = used_bytes - old + len;
    }
    if (len && data)
        memcpy(f->data, data, len);
    f->size = len;
    return true;
}

bool ramfs_delete(const char *name) {
    ramfs_file_t *f = find(name);
    if (!f)
        return false;
    used_bytes -= f->size;
    kfree(f->data);
    f->data = 0;
    f->size = 0;
    f->name[0] = 0;
    f->used = false;
    return true;
}

const uint8_t *ramfs_get(const char *name, uint32_t *len_out) {
    ramfs_file_t *f = find(name);
    if (!f)
        return 0;
    if (len_out)
        *len_out = f->size;
    return f->data;
}

unsigned ramfs_count(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < RAMFS_MAX_FILES; i++)
        n += files[i].used;
    return n;
}

bool ramfs_at(unsigned idx, ramfs_ent_t *out) {
    if (!out)
        return false;
    unsigned n = 0;
    for (unsigned i = 0; i < RAMFS_MAX_FILES; i++) {
        if (!files[i].used)
            continue;
        if (n++ == idx) {
            strcpy(out->name, files[i].name);
            out->size = files[i].size;
            return true;
        }
    }
    return false;
}

uint32_t ramfs_used_bytes(void) { return used_bytes; }
