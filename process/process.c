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
    kprintf("[process] id name session group threads status\n");
    for (process_t *p = procs; p; p = p->next)
        kprintf("[process] %llu %-10s %llu %llu %u %s\n",
                (unsigned long long)p->id, p->name,
                (unsigned long long)p->session_id,
                (unsigned long long)p->group_id,
                p->thread_count,
                p->status ? "killed" : "running");
}
