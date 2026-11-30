/* memory/slab.c - fixed-size object caches over kmalloc.
 * Each slab is one kmalloc chunk carved into equally sized objects;
 * freed objects are pushed onto a per-cache intrusive free list, so
 * alloc/free are O(1) and never fragment the heap.
 */
#include "slab.h"
#include "heap.h"
#include "cpu/spinlock.h"
#include "kernel/string.h"

#define SLAB_TARGET_BYTES 4096

static slab_cache_t *caches[16];
static int cache_count;

void slab_init(void) { cache_count = 0; }

void slab_create(slab_cache_t *c, const char *name, size_t obj_size) {
    strncpy(c->name, name, SLAB_NAME_MAX - 1);
    c->name[SLAB_NAME_MAX - 1] = 0;
    c->obj_size = (obj_size + 15u) & ~(size_t)15u;
    if (c->obj_size < sizeof(void *))
        c->obj_size = sizeof(void *);
    c->objs_per_slab = SLAB_TARGET_BYTES / c->obj_size;
    if (c->objs_per_slab < 8)
        c->objs_per_slab = 8;
    c->free_list = 0;
    c->active_slabs = 0;
    c->allocs = c->frees = 0;
    if (cache_count < 16)
        caches[cache_count++] = c;
}

static bool slab_new(slab_cache_t *c) {
    uint8_t *mem = kmalloc(c->objs_per_slab * c->obj_size);
    if (!mem)
        return false;
    for (size_t i = 0; i < c->objs_per_slab; i++) {
        void *obj = mem + i * c->obj_size;
        *(void **)obj = c->free_list;
        c->free_list = obj;
    }
    c->active_slabs++;
    return true;
}

/* per-cache free lists are shared once APs join the scheduler */
static spinlock_t slab_lock = SPINLOCK_INIT;

void *slab_alloc(slab_cache_t *c) {
    uint64_t fl = spin_lock_irqsave(&slab_lock);
    if (!c->free_list && !slab_new(c)) {
        spin_unlock_irqrestore(&slab_lock, fl);
        return 0;
    }
    void *obj = c->free_list;
    c->free_list = *(void **)obj;
    c->allocs++;
    spin_unlock_irqrestore(&slab_lock, fl);
    return obj;
}

void slab_free(slab_cache_t *c, void *obj) {
    if (!obj)
        return;
    uint64_t fl = spin_lock_irqsave(&slab_lock);
    *(void **)obj = c->free_list;
    c->free_list = obj;
    c->frees++;
    spin_unlock_irqrestore(&slab_lock, fl);
}

/* objects are returned to the free list but slabs stay mapped; a real
 * shrink pass will come with the object reaper (roadmap) */
void slab_shrink(slab_cache_t *c) { (void)c; }
