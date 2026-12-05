/* threads/threads.c - kernel thread creation/teardown.
 * A fresh TCB gets a heap stack whose initial frame mirrors what
 * switch_ctx pops: [r15][r14][r13][r12][rbx][rbp][ret=thread_start].
 */
#include "threads.h"
#include "../process/process.h"
#include "../gdt/gdt.h"
#include "scheduler/scheduler.h"
#include "memory/heap.h"
#include "time/timer.h"
#include "cpu/cpu.h"
#include "cpu/spinlock.h"
#include "kernel/string.h"
#include "kernel/kernel.h"
#include "../arch/x86-64/context.h"
#include "../idt/idt.h"
#include "kprintf.h"

slab_cache_t g_tcb_cache;
tcb_t *g_thread_list = 0;
static uint64_t next_tid = 1;
static spinlock_t list_lock = SPINLOCK_INIT;   /* g_thread_list + next_tid */

void threads_init(void) {
    slab_create(&g_tcb_cache, "tcb", sizeof(tcb_t));
    g_thread_list = 0;
}

const char *thread_state_name(thread_state_t s) {
    switch (s) {
    case THREAD_CREATED:  return "created";
    case THREAD_READY:    return "ready";
    case THREAD_RUNNING:  return "running";
    case THREAD_SWITCHING: return "switch";
    case THREAD_SLEEPING: return "sleeping";
    case THREAD_DEAD:     return "dead";
    }
    return "?";
}

tcb_t *thread_create(const char *name, void (*fn)(void *), void *arg, int nice) {
    tcb_t *t = slab_alloc(&g_tcb_cache);
    if (!t)
        return 0;
    memset(t, 0, sizeof(*t));
    strncpy(t->name, name, THREAD_NAME_MAX - 1);
    uint64_t fl = spin_lock_irqsave(&list_lock);
    t->id      = next_tid++;
    t->fn      = fn;
    t->arg     = arg;
    t->nice    = nice;
    t->cpu_pin = -1;                 /* kernel threads run anywhere */
    t->weight  = sched_weight_of(nice);
    t->state   = THREAD_CREATED;
    t->stack_size = THREAD_STACK_SIZE;
    t->sl_next = g_thread_list;
    g_thread_list = t;
    spin_unlock_irqrestore(&list_lock, fl);

    if (fn) {                       /* fn == 0: boot-context thread (main/idle) */
        t->stack = kmalloc(t->stack_size);
        if (!t->stack) {
            slab_free(&g_tcb_cache, t);
            return 0;
        }
        /* must mirror switch_ctx (arch/x86-64/context.asm): it pops
         * r15,r14,r13,r12,rbx,rbp from ksp+0..40 and returns to [ksp+48] */
        uint64_t *sp = (uint64_t *)(((uint64_t)t->stack + t->stack_size) & ~0xFull);
        sp -= 7;
        sp[0] = 0;                  /* r15 */
        sp[1] = 0;                  /* r14 */
        sp[2] = 0;                  /* r13 */
        sp[3] = 0;                  /* r12 */
        sp[4] = 0;                  /* rbx */
        sp[5] = 0;                  /* rbp */
        sp[6] = (uint64_t)(uintptr_t)thread_start;   /* ret target */
        t->ksp = (uint64_t)(uintptr_t)sp;
    }
    return t;
}

tcb_t *thread_create_user(const char *name, uint64_t entry_va,
                          uint64_t ustack_top, int nice) {
    tcb_t *t = slab_alloc(&g_tcb_cache);
    if (!t)
        return 0;
    memset(t, 0, sizeof(*t));
    strncpy(t->name, name, THREAD_NAME_MAX - 1);
    uint64_t fl = spin_lock_irqsave(&list_lock);
    t->id      = next_tid++;
    t->nice    = nice;
    t->weight  = sched_weight_of(nice);
    t->state   = THREAD_CREATED;
    t->stack_size = THREAD_STACK_SIZE;
    t->cpu_pin = 0;                  /* APs carry no TSS: ring 3 is BSP-only */
    t->sl_next = g_thread_list;
    g_thread_list = t;
    spin_unlock_irqrestore(&list_lock, fl);

    t->stack = kmalloc(t->stack_size);
    if (!t->stack) {
        slab_free(&g_tcb_cache, t);
        return 0;
    }
    /* ring-3 entry frame (mirror switch_ctx + iretq): switch_ctx pops the
     * six callee-saved slots, "returns" into user_iret_trampoline - which
     * releases the inherited run-queue lock - and iretq enters CPL 3 */
    uint64_t *sp = (uint64_t *)(((uint64_t)t->stack + t->stack_size) & ~0xFull);
    sp -= 12;
    sp[0]  = 0;                                   /* r15 */
    sp[1]  = 0;                                   /* r14 */
    sp[2]  = 0;                                   /* r13 */
    sp[3]  = 0;                                   /* r12 */
    sp[4]  = 0;                                   /* rbx */
    sp[5]  = 0;                                   /* rbp */
    sp[6]  = (uint64_t)(uintptr_t)user_iret_trampoline;
    sp[7]  = entry_va;                            /* rip  */
    sp[8]  = GDT_USER_CODE | 3;                   /* cs (CPL 3) */
    sp[9]  = 0x202;                               /* rflags: IF=1 */
    sp[10] = ustack_top;                          /* user rsp */
    sp[11] = GDT_USER_DATA | 3;                   /* ss */
    t->ksp = (uint64_t)(uintptr_t)sp;
    return t;
}

tcb_t *thread_create_user_fork(const char *name, const void *vframe) {
    const isr_frame_t *f = vframe;
    tcb_t *t = slab_alloc(&g_tcb_cache);
    if (!t)
        return 0;
    memset(t, 0, sizeof(*t));
    strncpy(t->name, name, THREAD_NAME_MAX - 1);
    uint64_t fl = spin_lock_irqsave(&list_lock);
    t->id      = next_tid++;
    t->nice    = 0;
    t->weight  = sched_weight_of(0);
    t->state   = THREAD_CREATED;
    t->stack_size = THREAD_STACK_SIZE;
    t->cpu_pin = 0;                  /* ring 3 is BSP-only */
    t->sl_next = g_thread_list;
    g_thread_list = t;
    spin_unlock_irqrestore(&list_lock, fl);

    t->stack = kmalloc(t->stack_size);
    if (!t->stack) {
        slab_free(&g_tcb_cache, t);
        return 0;
    }
    /* mirror switch_ctx + user_iret_full_trampoline: six callee-saved
     * slots, return into the full trampoline, then the volatile GPRs
     * (rax = 0: fork's child return value), then the iret frame */
    uint64_t *sp = (uint64_t *)(((uint64_t)t->stack + t->stack_size) & ~0xFull);
    sp -= 6 + 1 + 9 + 5;
    sp[0]  = f->r15;
    sp[1]  = f->r14;
    sp[2]  = f->r13;
    sp[3]  = f->r12;
    sp[4]  = f->rbx;
    sp[5]  = f->rbp;
    sp[6]  = (uint64_t)(uintptr_t)user_iret_full_trampoline;
    sp[7]  = 0;                      /* rax: child sees fork() == 0     */
    sp[8]  = f->rdi;
    sp[9]  = f->rsi;
    sp[10] = f->rdx;
    sp[11] = f->rcx;
    sp[12] = f->r8;
    sp[13] = f->r9;
    sp[14] = f->r10;
    sp[15] = f->r11;
    sp[16] = f->rip;                 /* back in userland, after int 0x80 */
    sp[17] = f->cs;
    sp[18] = f->rflags;
    sp[19] = f->rsp;
    sp[20] = f->ss;
    t->ksp = (uint64_t)(uintptr_t)sp;
    return t;
}

/* first resume of a ring-3 task lands here from user_iret_trampoline:
 * schedule() held the run-queue lock across switch_ctx, so releasing it
 * before iretq is mandatory (sched_finish_switch also arms TSS.rsp0) */
void user_ring3_bootstrap_c(void) {
    sched_finish_switch();
}

void thread_launch(tcb_t *t) { sched_add(t); }

void thread_entry_trampoline_c(void) {
    /* fresh threads are switched in while the run-queue lock is held:
       releasing it here is mandatory before any scheduler interaction */
    sched_finish_switch();
    tcb_t *t = sched_current();
    if (!t || !t->fn) {
        /* idle/boot-context bodies park here */
        for (;;) {
            sti();
            hlt();
        }
    }
    t->fn(t->arg);
    thread_exit();
}

void thread_sleep_ms(uint32_t ms) {
    /* BUG-029: the SLEEPING mark must land under the run-queue lock and
     * hand the CPU off before any tick on another core can observe it;
     * see sched_sleep_blocked() in scheduler.c. */
    sched_sleep_blocked(ms);
}

void thread_exit(void) {
    sched_die();
    /* schedule_dead() is meant to switch away for good; a return here means
       the dead thread's stack was somehow resumed - park instead of running
       off the end of a corpse's stack (keeps noreturn honest). */
    for (;;) {
        sti();
        hlt();
    }
}

tcb_t *thread_by_id(uint64_t id) {
    for (tcb_t *t = g_thread_list; t; t = t->sl_next)
        if (t->id == id)
            return t;
    return 0;
}

uint64_t thread_count(void) {
    uint64_t n = 0;
    for (tcb_t *t = g_thread_list; t; t = t->sl_next)
        if (t->state != THREAD_DEAD)
            n++;
    return n;
}

int thread_terminate(uint64_t tid) {
    uint64_t fl = spin_lock_irqsave(&list_lock);
    tcb_t *t = thread_by_id(tid);
    if (!t) {
        spin_unlock_irqrestore(&list_lock, fl);
        return -1;
    }
    if (t == sched_current()) {
        spin_unlock_irqrestore(&list_lock, fl);
        return -2;
    }
    if (!t->owner) {
        spin_unlock_irqrestore(&list_lock, fl);
        return -3;                     /* kernel-owned: never from GUI */
    }
    if (t->state == THREAD_DEAD || t->state == THREAD_RUNNING ||
        t->state == THREAD_SWITCHING) {
        spin_unlock_irqrestore(&list_lock, fl);
        return -5;
    }
    if (t->state == THREAD_READY)
        sched_remove(t);               /* out of the queue first       */
    t->state = THREAD_DEAD;            /* sched_wake ignores DEAD      */
    process_t *pr = t->owner;
    if (pr->thread_count > 0)
        pr->thread_count--;
    if (!pr->thread_count)
        pr->status = 1;
    spin_unlock_irqrestore(&list_lock, fl);
    kprintf("[kill] thread %llu '%s' terminated (End Task)\n",
            (unsigned long long)t->id, t->name);
    return 0;
}

unsigned threads_snapshot(thread_info_t *out, unsigned max) {
    if (!out)
        return 0;
    uint64_t fl = spin_lock_irqsave(&list_lock);
    unsigned n = 0;
    for (tcb_t *t = g_thread_list; t && n < max; t = t->sl_next) {
        if (t->state == THREAD_DEAD)
            continue;
        out[n].id = t->id;
        unsigned k = 0;
        for (; t->name[k] && k < sizeof(out[n].name) - 1; k++)
            out[n].name[k] = t->name[k];
        out[n].name[k] = 0;
        out[n].state = thread_state_name(t->state);
        out[n].nice = t->nice;
        out[n].weight = t->weight;
        out[n].vruntime = t->vruntime;
        out[n].cpu_time = t->cpu_time;
        n++;
    }
    spin_unlock_irqrestore(&list_lock, fl);
    return n;
}

void thread_dump(void) {
    uint64_t fl = spin_lock_irqsave(&list_lock);
    kprintf("[threads] id name state nice weight vruntime cpu_time\n");
    for (tcb_t *t = g_thread_list; t; t = t->sl_next)
        kprintf("[threads] %llu %-10s %-8s %d %u %llu %llu\n",
                (unsigned long long)t->id, t->name,
                thread_state_name(t->state), t->nice,
                (unsigned)t->weight,
                (unsigned long long)t->vruntime,
                (unsigned long long)t->cpu_time);
    spin_unlock_irqrestore(&list_lock, fl);
}
