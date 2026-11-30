/* memory/heap.c - first-fit free-list kernel heap over a 32 MiB
 * window at KERNEL_HEAP_BASE (PML4[384]). Blocks carry an 8-byte
 * header; adjacent free blocks are coalesced on free().
 */
#include "heap.h"
#include "vmm.h"
#include "page.h"
#include "pmm.h"
#include "cpu/spinlock.h"
#include "kernel/string.h"
#include "kernel/kernel.h"
#include "kprintf.h"

#define HEAP_ALIGN 16u

typedef struct heap_block {
    size_t size;                 /* payload size (header excluded) */
    uint32_t magic;              /* 0x4B4D4148 'HMAK' for sanity   */
    uint32_t used;
    struct heap_block *next;     /* intrusive free-list links      */
    struct heap_block *prev;
} heap_block_t;

#define HEAP_MAGIC 0x4B4D4148u

static heap_block_t *free_list;  /* free blocks, address-ordered  */
static size_t heap_used;
static size_t heap_allocs, heap_frees;
static bool   heap_ready;

void heap_init(void) {
    /* eagerly map the whole heap window (32 MiB) */
    for (uint64_t off = 0; off < KERNEL_HEAP_SIZE; off += 4096) {
        uint64_t va = KERNEL_HEAP_BASE + off;
        if (!page_get_phys(va)) {
            if (!vmm_alloc_at(va, PAGE_WRITE))
                kernel_panic("heap_init: out of frames");
        }
    }
    heap_block_t *first = (heap_block_t *)KERNEL_HEAP_BASE;
    first->size  = KERNEL_HEAP_SIZE - sizeof(heap_block_t);
    first->magic = HEAP_MAGIC;
    first->used  = 0;
    first->next  = 0;
    first->prev  = 0;
    free_list    = first;
    heap_used    = 0;
    heap_allocs  = heap_frees = 0;
    heap_ready   = true;
}

static heap_block_t *block_of(void *ptr) {
    return (heap_block_t *)((uint8_t *)ptr - sizeof(heap_block_t));
}

static void *payload_of(heap_block_t *b) {
    return (uint8_t *)b + sizeof(heap_block_t);
}

/* SMP: the free list and counters are shared state - the heap is mutated
 * from any core once the APs join the scheduler. */
static spinlock_t heap_lock = SPINLOCK_INIT;

void *kmalloc(size_t size) {
    if (!heap_ready || size == 0)
        return 0;
    size = (size + HEAP_ALIGN - 1) & ~(size_t)(HEAP_ALIGN - 1);
    uint64_t fl = spin_lock_irqsave(&heap_lock);

    for (heap_block_t *b = free_list; b; b = b->next) {
        if (b->size < size)
            continue;
        /* split when the remainder can hold a block + payload */
        if (b->size >= size + sizeof(heap_block_t) + HEAP_ALIGN) {
            heap_block_t *rest = (heap_block_t *)((uint8_t *)b +
                sizeof(heap_block_t) + size);
            rest->size  = b->size - size - sizeof(heap_block_t);
            rest->magic = HEAP_MAGIC;
            rest->used  = 0;
            rest->prev  = b;
            rest->next  = b->next;
            if (rest->next)
                rest->next->prev = rest;
            b->next = rest;
            b->size = size;
        }
        /* unlink from free list */
        if (b->prev)
            b->prev->next = b->next;
        else
            free_list = b->next;
        if (b->next)
            b->next->prev = b->prev;
        b->used  = 1;
        b->magic = HEAP_MAGIC;
        heap_used += b->size + sizeof(heap_block_t);
        heap_allocs++;
        spin_unlock_irqrestore(&heap_lock, fl);
        return payload_of(b);
    }
    spin_unlock_irqrestore(&heap_lock, fl);
    return 0;                       /* heap exhausted */
}

void kfree(void *ptr) {
    if (!ptr || !heap_ready)
        return;
    uint64_t fl = spin_lock_irqsave(&heap_lock);
    heap_block_t *b = block_of(ptr);
    if (b->magic != HEAP_MAGIC || !b->used)
        kernel_panic("kfree: corrupt block");

    b->used = 0;
    heap_used -= b->size + sizeof(heap_block_t);
    heap_frees++;

    /* keep the free list address-ordered, coalescing neighbours */
    heap_block_t *prev = 0, *cur = free_list;
    while (cur && cur < b) {
        prev = cur;
        cur = cur->next;
    }
    b->prev = prev;
    b->next = cur;
    if (prev)
        prev->next = b;
    else
        free_list = b;
    if (cur)
        cur->prev = b;

    if (b->next && (uint8_t *)b + sizeof(heap_block_t) + b->size == (uint8_t *)b->next) {
        b->size += sizeof(heap_block_t) + b->next->size;
        b->next = b->next->next;
        if (b->next)
            b->next->prev = b;
    }
    if (prev && (uint8_t *)prev + sizeof(heap_block_t) + prev->size == (uint8_t *)b) {
        prev->size += sizeof(heap_block_t) + b->size;
        prev->next = b->next;
        if (b->next)
            b->next->prev = prev;
    }
    spin_unlock_irqrestore(&heap_lock, fl);
}

void *kcalloc(size_t n, size_t size) {
    size_t total = n * size;
    void *p = kmalloc(total);
    if (p)
        memset(p, 0, total);
    return p;
}

void *krealloc(void *ptr, size_t size) {
    if (!ptr)
        return kmalloc(size);
    if (size == 0) {
        kfree(ptr);
        return 0;
    }
    heap_block_t *b = block_of(ptr);
    void *np = kmalloc(size);
    if (!np)
        return 0;
    size_t old = b->size < size ? b->size : size;
    memcpy(np, ptr, old);
    kfree(ptr);
    return np;
}

void heap_stats(heap_stats_t *out) {
    out->total  = KERNEL_HEAP_SIZE;
    out->used   = heap_used;
    out->allocs = heap_allocs;
    out->frees  = heap_frees;
}
