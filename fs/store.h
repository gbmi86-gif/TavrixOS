/* fs/store.h - unified file store: TFSD on disk, ramfs fallback */
#ifndef TAVRIX_FS_STORE_H
#define TAVRIX_FS_STORE_H

#include <stdint.h>
#include <stdbool.h>

#define STORE_PATH_MAX 256             /* 255-char paths + NUL           */

typedef struct {
    char     name[STORE_PATH_MAX];
    uint32_t size;
    bool     is_dir;
} store_ent_t;

/* mount TFSD on the disk (fresh-format+seed when needed) or fall back
 * to the in-memory ramfs; never fails - worst case is volatile store */
void store_init(void);
/* v2: explicitly re-create the filesystem and reseed it (the shell
 * asks via SYS_FS_FORMAT). false on the ramfs backend - nothing to
 * format there. */
bool store_format(void);

const char *store_backend(void);       /* "tfsd (disk)" | "ramfs"        */
bool        store_disk(void);          /* true = persistent backend      */

/* paths are slash-separated from the store root: "docs/readme.txt" */
bool        store_put(const char *path, const void *data, uint32_t len);
bool        store_get(const char *path, void *buf, uint32_t buflen,
                      uint32_t *len_out);
bool        store_size(const char *path, uint32_t *len_out);
bool        store_stat(const char *path, uint32_t *size, bool *is_dir);
bool        store_delete(const char *path);
bool        store_mkdir(const char *path);
bool        store_rmdir(const char *path);
unsigned    store_count(void);         /* entries in the root            */
bool        store_list(const char *path, store_ent_t *out, unsigned max,
                       unsigned *n_out);
uint32_t    store_used_bytes(void);

/* ---- 0.25.0: trash bin ----
 * store_trash moves a file into the "trash" directory (quarantine);
 * store_restore puts it back at the root, store_trash_purge empties
 * the bin for good. Directory paths are refused - files only. */
bool        store_trash(const char *path);
bool        store_restore(const char *name);
bool        store_trash_list(store_ent_t *out, unsigned max,
                             unsigned *n_out);
bool        store_trash_purge(void);
unsigned    store_trash_count(void);

#endif /* TAVRIX_FS_STORE_H */
