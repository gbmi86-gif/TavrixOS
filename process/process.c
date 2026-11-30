/* process/process.c - process objects: a TCB owner + private PML4 root
 * (kernel maps are pre-copied; user mappings land per-process later).
 */
#include "threads/threads.h"
#include "process.h"
#include "memory/page.h"
#include "memory/heap.h"
#include "memory/slab.h"
#include "kernel/string.h"
#include "kernel/kernel.h"
#include "kprintf.h"

static slab_cache_t g_proc_cache;
static process_t   *procs;
static uint64_t     next_pid;

void process_init(void) {
    slab_create(&g_proc_cache, "process", sizeof(process_t));
    procs = 0;
    next_pid = 1;
}

process_t *process_create(const char *name) {
    process_t *p = slab_alloc(&g_proc_cache);
    if (!p)
        return 0;
    memset(p, 0, sizeof(*p));
    strncpy(p->name, name, PROCESS_NAME_MAX - 1);
    p->id = next_pid++;
    /* fresh address space with the kernel halves already mapped */
    p->pml4_phys = page_new_pml4();
    if (!p->pml4_phys) {
        slab_free(&g_proc_cache, p);
        return 0;
    }
    p->next = procs;
    procs = p;
    return p;
}

/* ring-3 process: replaces the shared-low PML4 with a genuinely private
 * one (PML4[0] fresh and empty) - the caller then maps program/stack
 * pages into it with page_map_into() */
process_t *process_create_user(const char *name, process_t *parent) {
    process_t *p = process_create(name);
    if (!p)
        return 0;
    uint64_t priv = page_new_pml4_user();
    if (!priv) {
        p->status = 1;                     /* dead, will not be pickable */
        return 0;
    }
    page_free_pml4(p->pml4_phys);          /* the shared-low root        */
    p->pml4_phys = priv;
    p->user_as   = 1;
    p->parent    = parent;
    return p;
}

void process_exit(process_t *p, long code) {
    if (!p)
        return;
    p->exited    = 1;
    p->exit_code = code;
}

process_t *process_get_child(uint64_t id, process_t *parent) {
    if (!parent)
        return 0;
    for (process_t *p = procs; p; p = p->next)
        if (p->id == id && p->parent == parent)
            return p;
    return 0;
}

process_t *process_list(void) {
    return procs;
}

void process_kill(process_t *p) {
    if (p)
        p->status = 1;
}

process_t *process_get(uint64_t id) {
    for (process_t *p = procs; p; p = p->next)
        if (p->id == id)
            return p;
    return 0;
}

uint64_t process_count(void) {
    uint64_t n = 0;
    for (process_t *p = procs; p; p = p->next)
        if (!p->status)
            n++;
    return n;
}

void process_attach_thread(process_t *p, struct tcb *t) {
    if (!p || !t)
        return;
    t->owner = p;
    p->thread_count++;
}

void process_dump(void) {
    kprintf("[process] id name as pml4 threads status\n");
    for (process_t *p = procs; p; p = p->next)
        kprintf("[process] %llu %-12s %s %x %u %s\n",
                (unsigned long long)p->id, p->name,
                p->user_as ? "private" : "shared ",
                (unsigned)p->pml4_phys,
                p->thread_count,
                p->status ? "killed" :
                    (p->exited ? "exited" : "running"));
}
