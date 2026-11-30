/* memory/heap.h - kernel heap (kmalloc family) */
#ifndef TAVRIX_HEAP_H
#define TAVRIX_HEAP_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

void heap_init(void);

void *kmalloc(size_t size);          /* 16-byte aligned */
void *kcalloc(size_t n, size_t size);
void *krealloc(void *ptr, size_t size);
void  kfree(void *ptr);

typedef struct {
    size_t total, used;              /* bytes */
    size_t allocs, frees;
} heap_stats_t;
void heap_stats(heap_stats_t *out);

#endif /* TAVRIX_HEAP_H */
