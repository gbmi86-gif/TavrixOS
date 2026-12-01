/* process/process.c - process objects: a TCB owner + private PML4 root
 * (kernel maps are pre-copied; user mappings land per-process later).
 */
#include "threads/threads.h"
#include "process.h"
#include "memory/page.h"
#include "../fs/tfsd.h"
#include "memory/heap.h"
#include "memory/slab.h"
#include "kernel/string.h"
#include "kernel/kernel.h"
#include "kprintf.h"
#include "../cpu/spinlock.h"

static slab_cache_t g_proc_cache;
static process_t   *procs;
static uint64_t     next_pid;
static spinlock_t   proc_lock;        /* BUG-027: id alloc + list publish */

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
    /* BUG-027: two concurrent creators (fork gate + uload spawn) used
       to race the unlocked next_pid++ (duplicate pids) and the list
       prepend (a process silently lost from every scan -> waitpid
       waits forever). Lock order: proc_lock -> window_lock -> pmm. */
    uint64_t fl = spin_lock_irqsave(&proc_lock);
    p->id = next_pid++;
    p->next = procs;
    procs = p;
    spin_unlock_irqrestore(&proc_lock, fl);
    /* fresh address space with the kernel halves already mapped */
    p->pml4_phys = page_new_pml4();
    if (!p->pml4_phys) {
        fl = spin_lock_irqsave(&proc_lock);
        procs = p->next;               /* unpublish before freeing */
        spin_unlock_irqrestore(&proc_lock, fl);
        slab_free(&g_proc_cache, p);
        return 0;
    }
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

/* process exit housekeeping: flush write-mode buffers to TFSD and
 * free the read/write buffers - the fd table is private per process,
 * so this cannot disturb any other process's open files */
void process_close_files(process_t *p) {
    if (!p)
        return;
    for (int i = 0; i < UFILE_MAX; i++) {
        ufile_t *u = &p->files[i];
        if (!u->inuse)
            continue;
        if (u->mode == 1 && u->data)
            tfsd_put(u->path, u->data, u->size);
        if (u->data) {
            kfree(u->data);
            u->data = 0;
        }
        u->inuse = 0;
    }
}

/* fork: the child inherits a private COPY of the parent's table
 * (classic fork fd semantics). Buffers are deep-copied so the two
 * sides never share memory; on kmalloc failure the child loses that
 * slot but the parent is untouched. */
void process_dup_files(process_t *dst, process_t *src, uint64_t tid) {
    if (!dst || !src)
        return;
    for (int i = 0; i < UFILE_MAX; i++) {
        ufile_t *du = &dst->files[i];
        ufile_t *su = &src->files[i];
        *du = *su;
        du->owner_tid = tid;
        if (!su->inuse)
            continue;
        du->data = 0;
        if (su->data) {
            du->data = kmalloc(UFILE_CAP);
            if (du->data)
                memcpy(du->data, su->data, UFILE_CAP);
            else
                du->inuse = 0;             /* best effort for the child */
        }
    }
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
