/* memory/slab.h - object caches on top of the kernel heap */
#ifndef TAVRIX_SLAB_H
#define TAVRIX_SLAB_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SLAB_NAME_MAX 24

typedef struct slab_cache {
    char     name[SLAB_NAME_MAX];
    size_t   obj_size;
    size_t   objs_per_slab;
    void    *free_list;          /* chain of free objects          */
    uint32_t active_slabs;
    uint32_t allocs, frees;
} slab_cache_t;

void slab_init(void);
void slab_create(slab_cache_t *c, const char *name, size_t obj_size);
void *slab_alloc(slab_cache_t *c);
void slab_free(slab_cache_t *c, void *obj);
void slab_shrink(slab_cache_t *c);   /* release fully-idle slabs (0 here) */

#endif /* TAVRIX_SLAB_H */
