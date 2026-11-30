/* fs/ramfs.h - tiny in-memory filesystem (kernel heap backed) */
#ifndef TAVRIX_FS_RAMFS_H
#define TAVRIX_FS_RAMFS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define RAMFS_MAX_FILES 16
#define RAMFS_NAME_MAX  20            /* includes NUL                  */
#define RAMFS_MAX_BYTES (64u * 1024u) /* total content capacity        */

/* read-only directory view for ls/list */
typedef struct {
    char     name[RAMFS_NAME_MAX];
    uint32_t size;
} ramfs_ent_t;

void          ramfs_init(void);
/* create or overwrite a file (data copied into a heap block).
 * false on: bad name, no free slot, or over the global byte cap. */
bool          ramfs_put(const char *name, const void *data, uint32_t len);
bool          ramfs_delete(const char *name);
/* direct pointer into the file block (valid until the next put/delete) */
const uint8_t *ramfs_get(const char *name, uint32_t *len_out);
unsigned      ramfs_count(void);
/* copy the i-th used entry (slot order) into *out; false when out of
 * range - safe view: no struct aliasing, the heap pointer stays private */
bool          ramfs_at(unsigned idx, ramfs_ent_t *out);
uint32_t      ramfs_used_bytes(void);

#endif /* TAVRIX_FS_RAMFS_H */
