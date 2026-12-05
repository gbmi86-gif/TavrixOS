/* scheduler/scheduler.c - weighted fair-share (vruntime) scheduler, SMP.
 *
 * Design goal (per spec): NOT a FIFO queue. Every task owns a weight
 * derived from its nice level and accumulates "virtual runtime"
 * weighted by SCHED_BASE_WEIGHT/weight, so CPU time is distributed
 * proportionally to weight (load sharing) instead of by arrival order.
 * The run queue is kept sorted by vruntime; the head is always the
 * most under-served task. One idle task per CPU (max nice) hlt()s.
 *
 * SMP model:
 *  - one global run queue behind rq_lock (fairness = natural load sharing)
 *  - per-CPU "current" (g_current), CPU index = position in the MADT list
 *  - each core's LAPIC timer drives sched_tick for that core
 *  - the outgoing task is marked THREAD_SWITCHING (invisible to pickers)
 *    before the rq lock is dropped; whoever it displaced requeues it right
 *    after switch_ctx, guaranteeing ksp is saved before the task is pickable
 *  - switch_ctx returns on the INCOMING stack, so schedule() re-enables
 *    interrupts there: every thread resumes with IF=1
 */
#include "scheduler.h"
#include "../arch/x86-64/context.h"
#include "../memory/page.h"
#include "../process/process.h"

/* boot/kernel PML4 (seeded at sched_init) - home space for tasks that
   have no private address space */
static uint64_t g_kernel_pml4;
#include "time/timer.h"
#include "cpu/cpu.h"
#include "cpu/spinlock.h"
#include "memory/heap.h"
#include "smp/smp.h"
#include "apic/apic.h"
#include "time/timer.h"
#include "kernel/string.h"
#include "kernel/kernel.h"
#include "kprintf.h"
#include "../gdt/gdt.h"

#define SCHED_CPU_MAX 16

/* idle body: park the CPU until the next interrupt (the master tick's
 * broadcast IPI at TIMER_FREQ_HZ wakes every parked core) */
static void idle_body(void *arg) {
    (void)arg;
    for (;;) {
        sti();
        hlt();
    }
}

static tcb_t    *rq_head;                    /* min-vruntime first */
static spinlock_t rq_lock = SPINLOCK_INIT;
static tcb_t    *g_current[SCHED_CPU_MAX];   /* per-CPU running task */
static tcb_t    *g_last_out[SCHED_CPU_MAX];  /* task this core displaced */
static tcb_t    *idle_tcb[SCHED_CPU_MAX];    /* one idle task per CPU   */
static uint64_t g_busy_ticks[SCHED_CPU_MAX]; /* per-core non-idle service */
static tcb_t    *main_tcb;                   /* boot context, at start  */
static uint64_t  preempts, yields;

static uint32_t cpu_idx(void) {
    uint32_t c = smp_cpu_index();
    return c < SCHED_CPU_MAX ? c : 0;
}

uint32_t sched_weight_of(int nice) {
    if (nice < -5) nice = -5;
    if (nice > 5)  nice = 5;
    uint32_t w = SCHED_BASE_WEIGHT;
    for (int i = 0; i < nice; i++)  w = w * 4 / 5;
    for (int i = 0; i > nice; i--)  w = w * 5 / 4;
    return w;
}

/* rq_insert/rq_pop_head REQUIRE rq_lock held */
static void rq_insert(tcb_t *t) {
    t->state = THREAD_READY;
    tcb_t **pp = &rq_head;
    tcb_t *prev = 0;
    while (*pp && (*pp)->vruntime <= t->vruntime) {
        prev = *pp;
        pp = &(*pp)->rq_next;
    }
    t->rq_next = *pp;
    t->rq_prev = prev;
    if (*pp)
        (*pp)->rq_prev = t;
    *pp = t;
}

static tcb_t *rq_pop_head(void) {
    tcb_t *t = rq_head;
    if (t) {
        rq_head = t->rq_next;
        if (rq_head)
            rq_head->rq_prev = 0;
        t->rq_next = t->rq_prev = 0;
    }
    return t;
}

static bool sched_is_idle(const tcb_t *t) {
    for (uint32_t c = 0; c < SCHED_CPU_MAX; c++)
        if (t == idle_tcb[c])
            return true;
    return false;
}

/* first runnable non-idle task (rq_lock held): parked idles must not
 * drive the vruntime clamp or the preemption decision - their vruntime
 * grows unboundedly while they sit, and a new task clamped up to it
 * would never preempt an idle-current core (BUG-065 follow-up) */
static tcb_t *rq_first_real(void) {
    for (tcb_t *t = rq_head; t; t = t->rq_next)
        if (!sched_is_idle(t))
            return t;
    return 0;
}

void sched_init(void) {
    g_kernel_pml4 = page_current_pml4();   /* boot/kernel space */
    rq_head = 0;
    uint32_t cpus = smp_cpu_count();
    if (cpus > SCHED_CPU_MAX)
        cpus = SCHED_CPU_MAX;
    for (uint32_t c = 0; c < cpus; c++) {
        idle_tcb[c] = thread_create("idle", idle_body, 0, 5);
        if (!idle_tcb[c])
            kernel_panic("sched_init: no idle thread");
        /* BUG-065: an idle task never migrates - its core must always
           be able to park in it, at exit time in particular */
        idle_tcb[c]->cpu_pin = (int8_t)c;
        rq_insert(idle_tcb[c]);
    }
}

void sched_add(tcb_t *t) {
    if (!t)
        return;
    bool kick = false;
    uint64_t fl = spin_lock_irqsave(&rq_lock);
    /* BUG-029: THREAD_SWITCHING must NOT be insertable. A switching task
       is exclusively owned by its own sched_finish_switch() adoption;
       letting a racing wake enqueue it here produced two queue entries
       for one TCB -> two cores switching the same ksp -> corrupt
       contexts (rip=0x3). READY/RUNNING/DEAD are not insertable either. */
    if (t->state != THREAD_CREATED && t->state != THREAD_SLEEPING) {
        spin_unlock_irqrestore(&rq_lock, fl);
        return;                    /* SWITCHING/READY/RUNNING/DEAD: not insertable */
    }
    /* fresh tasks must not monopolize: seed at the served frontier -
       measured over REAL tasks, never over parked idles (BUG-065) */
    tcb_t *frontier = rq_first_real();
    if (frontier && t->vruntime < frontier->vruntime)
        t->vruntime = frontier->vruntime;
    rq_insert(t);
    /* wake another core: its idle task only yields the CPU on its next
       tick otherwise; the IPI makes the pickup immediate */
    if (smp_cpu_count() > 1 && t->nice != 5)
        kick = true;
    spin_unlock_irqrestore(&rq_lock, fl);
    if (kick)
        smp_ipi_broadcast_others();
}

/* 0.31.0: unlink a thread from the run queue (End Task path). The
   caller marks the TCB DEAD afterwards; a woken DEAD thread is ignored
   by sched_wake, so a sleeping strand needs no queue surgery. */
bool sched_remove(tcb_t *t) {
    if (!t)
        return false;
    uint64_t fl = spin_lock_irqsave(&rq_lock);
    tcb_t **pp = &rq_head;
    bool found = false;
    while (*pp) {
        if (*pp == t) {
            *pp = t->rq_next;
            if (t->rq_next)
                t->rq_next->rq_prev = t->rq_prev;
            if (t->rq_prev)
                t->rq_prev->rq_next = t->rq_next;
            t->rq_next = t->rq_prev = 0;
            found = true;
            break;
        }
        pp = &(*pp)->rq_next;
    }
    spin_unlock_irqrestore(&rq_lock, fl);
    return found;
}

void sched_wake(tcb_t *t) {
    if (t && t->state == THREAD_SLEEPING)
        sched_add(t);
}

tcb_t *sched_current(void) { return g_current[cpu_idx()]; }

static void charge(tcb_t *t, uint64_t delta_ticks) {
    if (!t || !delta_ticks)
        return;
    t->cpu_time += delta_ticks;
    /* BUG-070: the per-tick CEILING flattened every weight above the
     * base - ceil(1024/3125) = 1 per tick for w=3125 exactly as for
     * w=1024, so the heavy strand never pulled ahead in vruntime and
     * the queue alternated it with the base strand: the fairness test
     * measured 45%/43% for nice -5/0 (model 69%/22%) and the threads
     * dump showed vruntime == cpu_time for both. The fraction now
     * banks in vr_rem (units: 1024ths of a tick) and converts to whole
     * ticks as soon as it can; a heavy weight still gains nothing on a
     * single tick but is guaranteed to gain within a few, which is the
     * old ceiling's job - without ever rounding the rate up to 1.0. */
    uint64_t acc = delta_ticks * SCHED_BASE_WEIGHT + t->vr_rem;
    t->vruntime += acc / t->weight;
    t->vr_rem = (uint32_t)(acc % t->weight);
}

/* pick the most under-served task and switch to it. Never returns on
 * the current stack until this task is scheduled again.
 *
 * Lock discipline: rq_lock is HELD ACROSS switch_ctx. Every resume path
 * (schedule()'s tail, schedule_dead()'s tail, fresh threads inside the
 * trampoline) must call sched_finish_switch() to release the inherited
 * lock and requeue the task this core displaced - its ksp is guaranteed
 * saved by then, so it becomes pickable safely. */
/* BUG-028: one pin-respecting pick for BOTH schedule() and
   schedule_dead(). schedule_dead used to pop the head blind, so an AP
   (whose trampoline GDT carries no TSS) could adopt a BSP-pinned
   ring-3 task right after joining mid-tests: sched_switch_as installed
   the task's user AS on the AP and gdt_set_kernel_stack scribbled on a
   TSS-less GDT - the next kernel entry jumped into garbage (rip=0x3,
   cs=8, IF=0, cr3=<fork parent's AS>). Caller holds rq_lock. */
static tcb_t *rq_pick_for(uint32_t cpu) {
    tcb_t *next = 0;
    tcb_t *pinned = 0, *pin_tail = 0;
    tcb_t *cand;
    while ((cand = rq_pop_head()) != 0) {
        if (cand->cpu_pin >= 0 && (uint32_t)cand->cpu_pin != cpu) {
            /* pinned to another core (ring-3 tasks ride the BSP: the AP
               trampoline GDT carries no TSS yet) - stash and keep looking */
            if (pin_tail)
                pin_tail->rq_next = cand;
            else
                pinned = cand;
            pin_tail = cand;
            continue;
        }
        next = cand;
        break;
    }
    /* BUG-026: rq_insert overwrites cand->rq_next, so the stash link
       must be read BEFORE re-inserting - the old loop read the chain
       through the clobbered field and silently orphaned every stashed
       task after the first (READY, owned by no queue, never runs
       again: the shell never ate its injected line, a fork parent
       never exited). */
    for (cand = pinned; cand; ) {
        tcb_t *stash_next = cand->rq_next;   /* stash link, pre-clobber */
        rq_insert(cand);               /* back into the queue, still READY */
        cand = stash_next;
    }
    return next;
}

static void schedule(void) {
    uint32_t cpu = cpu_idx();
    uint64_t fl = spin_lock_irqsave(&rq_lock);
    tcb_t *next = rq_pick_for(cpu);
    if (!next) {
        /* legitimate under SMP: every idle task is running on its own CPU
           and nothing is ready (the tick's preempt check can race into
           this). Keep the current task instead of panicking. */
        spin_unlock_irqrestore(&rq_lock, fl);
        return;
    }
    tcb_t *prev = g_current[cpu];
    if (next == prev) {
        spin_unlock_irqrestore(&rq_lock, fl);
        return;                     /* alone: keep running */
    }
    if (prev && prev->state == THREAD_RUNNING)
        prev->state = THREAD_SWITCHING;    /* invisible until adopted */
    g_current[cpu] = next;
    g_last_out[cpu] = prev;
    next->state = THREAD_RUNNING;
    sched_switch_as(next);           /* private AS for user tasks */
    switch_ctx(prev ? &prev->ksp : 0, next->ksp);   /* rq_lock held */

    sched_finish_switch();          /* on THIS task's next resume */
}

/* every switch_ctx resume lands here once: release the inherited rq_lock
 * and requeue the displaced task (per-cpu g_last_out) */
/* address-space rule (0.9): ring-3 tasks run in their owner's private
 * PML4; every other task runs in the boot/kernel space. One CR3 write
 * per switch at most. Called with the run-queue lock held. */
void sched_switch_as(tcb_t *next) {
    uint64_t want = g_kernel_pml4;
    if (next->owner && next->owner->user_as && next->owner->pml4_phys)
        want = next->owner->pml4_phys;
    if (want && want != page_current_pml4())
        page_switch_pml4(want);
}

void sched_finish_switch(void) {
    uint32_t cpu = cpu_idx();
    tcb_t *lo = g_last_out[cpu];
    g_last_out[cpu] = 0;
    if (lo && lo->state == THREAD_SWITCHING)
        rq_insert(lo);              /* rq_lock still held (inherited) */
    spin_unlock(&rq_lock);
    /* arm TSS.rsp0 for THIS task: a ring-3 interrupt must land on its
       own kernel stack or two user tasks would corrupt each other */
    {
        tcb_t *cur = g_current[cpu];
        if (cur && cur->stack)
            gdt_set_kernel_stack((uint64_t)(uintptr_t)cur->stack +
                                 cur->stack_size);
    }
    sti();                          /* threads always resume with IF=1 */
}

void sched_tick(void) {
    uint32_t myc = cpu_idx();
    tcb_t *cur = g_current[myc];
    if (!cur)
        return;
    charge(cur, 1);
    if (cur != idle_tcb[myc])
        g_busy_ticks[myc]++;       /* per-core busy accounting (owner-only) */

    /* wake expired sleepers (single owner scan, N is tiny) */
    for (tcb_t *t = g_thread_list; t; t = t->sl_next)
        if (t->state == THREAD_SLEEPING && timer_ms() >= t->wake_at)
            sched_wake(t);

    uint64_t fl = spin_lock_irqsave(&rq_lock);
    tcb_t *real = rq_first_real();
    spin_unlock_irqrestore(&rq_lock, fl);
    /* BUG-065 follow-up: an idle-current core preempts whenever ANY
       real task is ready (its own vruntime is meaningless); a working
       core still preempts on the weighted vruntime comparison, measured
       against real tasks only */
    bool preempt_now = cur == idle_tcb[myc] ? real != 0
                       : real && real->vruntime < cur->vruntime;
    if (preempt_now) {
        __atomic_fetch_add(&preempts, 1, __ATOMIC_RELAXED);
        schedule();
    }
}

void sched_yield(void) {
    if (g_current[cpu_idx()] && rq_head) {
        __atomic_fetch_add(&yields, 1, __ATOMIC_RELAXED);
        schedule();
    }
}

/* BUG-066 (0.20.9): the AP join must be GATED, not raced. main sits
 * READY on the run queue from sched_start() while its live context is
 * still on the BSP - its TCB context is the virgin thread_create
 * trampoline over a kfree'd stack until the FIRST switch-out saves the
 * boot context. An AP entering the pool before that block can pick
 * main, jump into the trampoline over freed stack memory, and wedge
 * holding rq_lock (switch_ctx runs with the lock held and only the
 * adopter releases it) - every tick on every core then spins on the
 * lock: total silence, no panic, heartbeats frozen mid-phase-2 - the
 * user's three 0.20.8 boots. main now opens this gate itself after its
 * first real block (tests_finish sleeps first), and the parked APs
 * spin here with their tick IPIs still flowing until it does. */
volatile int          sched_ap_release;      /* set once by main       */
volatile unsigned int sched_ap_joined;       /* count of joined APs    */

void sched_ap_release_open(void) {
    __atomic_store_n(&sched_ap_release, 1, __ATOMIC_SEQ_CST);
}

/* a secondary core joins the fairness queue here (called via the smp hook);
 * the AP's park stack is abandoned - it has no TCB and is never resumed */
void sched_ap_enter(void) {
    while (!__atomic_load_n(&sched_ap_release, __ATOMIC_ACQUIRE))
        cpu_relax();               /* gate: main has not blocked yet    */
    uint32_t cpu = cpu_idx();
    g_current[cpu] = 0;
    g_last_out[cpu] = 0;
    kprintf("[sched] cpu %u joined the scheduler\n", cpu);
    __atomic_fetch_add(&sched_ap_joined, 1, __ATOMIC_SEQ_CST);
    /* BUG-030 companion: with per-AP TSS the AP adopts ring-3 tasks for
       real. schedule() may still return with nothing runnable - park
       instead of spinning hot or falling back into the caller's park
       loop (which would re-run this hook on every tick IPI). */
    for (;;) {
        if (!sched_runnable()) {
            sti();
            hlt();
            continue;
        }
        schedule();
    }
}

static volatile uint32_t ipi_per_cpu[SCHED_CPU_MAX];   /* diagnostic */

uint32_t sched_busy_ticks(uint32_t cpu) {
    return cpu < SCHED_CPU_MAX ? (uint32_t)g_busy_ticks[cpu] : 0;
}

uint32_t sched_ipi_count(uint32_t cpu) {
    return cpu < SCHED_CPU_MAX
        ? __atomic_load_n(&ipi_per_cpu[cpu], __ATOMIC_RELAXED) : 0;
}

/* the broadcast tick from the master core: run THIS core's scheduler tick */
void sched_ipi_handler(isr_frame_t *f) {
    (void)f;
    uint32_t c = cpu_idx();
    if (c < SCHED_CPU_MAX)
        __atomic_fetch_add(&ipi_per_cpu[c], 1u, __ATOMIC_RELAXED);
    apic_eoi();
    sched_tick();
}

/* park the boot context as the "main" task and enter the loop */
void sched_start(void) {
    main_tcb = thread_create("main", 0, 0, 0);
    if (!main_tcb)
        kernel_panic("sched_start: no main tcb");
    kfree(main_tcb->stack);
    main_tcb->stack = 0;            /* uses the boot stack            */
    main_tcb->stack_size = 0;
    g_current[0] = main_tcb;
    /* BUG-039: the old flow set main RUNNING and let schedule()'s
     * SWITCHING handoff park the boot context, betting on the adopter's
     * finish_switch to requeue it. One lost adoption on a 2-cpu join -
     * exactly the user's first boot after "[sched] cpu 1 joined" - left
     * main invisible to every picker forever: no phase 2, no verdict,
     * no desktop, a silent black screen while the timer heartbeats kept
     * printing. Insert main READY up front instead: it is on a queue
     * from t0, any core's pick can take it, and schedule() below sees
     * next==prev (frontier-seeded) and keeps the boot context running. */
    main_tcb->state = THREAD_READY;
    uint64_t fl = spin_lock_irqsave(&rq_lock);
    rq_insert(main_tcb);
    spin_unlock_irqrestore(&rq_lock, fl);
    schedule();                     /* next==prev keeps the boot context
                                       running; a tick preemption later
                                       goes through the normal path */
}

/* special exit: do NOT re-queue the caller */
static void schedule_dead(void) {
    uint32_t cpu = cpu_idx();
    uint64_t fl = spin_lock_irqsave(&rq_lock);   /* cli is the point; the
                                                    incoming releases */
    (void)fl;
    tcb_t *prev = g_current[cpu];
    tcb_t *next = rq_pick_for(cpu);
    if (!next) {
        /* BUG-065: the queue can be momentarily empty at exit - all
           other tasks pinned, asleep, or running elsewhere. Park this
           core in its own idle task (pinned, so it is always ours to
           take) instead of panicking. */
        next = idle_tcb[cpu];
        if (!next || next == prev) {
            /* BUG-073 (open, intermittent): the dying task IS this
             * core's idle TCB - some earlier switch left g_current
             * pointing at the idle while a real task's context ran
             * (seen twice on the dev host: "[user] idle exited" with
             * a REAL exit code, then this panic; ~1 in 8 TCG boots).
             * The probes (syscall_handler + the exit line + this one)
             * pin the moment when it fires. Halting the whole machine
             * for a core that can no longer schedule is the wrong
             * trade: park THIS core with ticks flowing (the wake scan
             * and the other core keep working) and let the run finish
             * diagnosable instead of dead. */
            kprintf("[sched] BUG-073: dying tid %u '%s' is the idle - "
                    "parking cpu %u (probes armed)\n",
                    (unsigned)prev->id, prev->name, (unsigned)cpu);
            g_current[cpu] = next;
            g_last_out[cpu] = 0;
            next->state = THREAD_RUNNING;
            sched_switch_as(next);
            switch_ctx(&prev->ksp, next->ksp);   /* rq_lock held */
            sched_finish_switch();
            for (;;) {                   /* parked: ticks keep flowing */
                sti();
                hlt();
            }
        }
    }
    g_current[cpu] = next;
    g_last_out[cpu] = 0;            /* dead task: nothing to adopt */
    next->state = THREAD_RUNNING;
    prev->state = THREAD_DEAD;      /* never requeued, never resumed */
    sched_switch_as(next);          /* adopt the incoming task's AS  */
    switch_ctx(&prev->ksp, next->ksp);   /* rq_lock held */
    sched_finish_switch();          /* never reached (this task is DEAD) */
    for (;;)
        ;
}

/* BUG-029: block the current task atomically. thread_sleep_ms used to
 * set SLEEPING WITHOUT the run-queue lock: a tick on another core could
 * see SLEEPING with wake_at already expired and enqueue this task while
 * it was still running here and its ksp was not yet saved. Two cores
 * then ran the same TCB, concurrently saving/loading one ksp - the
 * saved context came back as garbage (rip=0x3, cs=8, IF=0, cr3=<fork
 * parent's AS>: the waitpid pollers sleep every 5 ms and were the
 * most exposed). State mark, pick and stack handoff now happen under
 * one rq_lock hold, so no wake can slip in before the ksp is stored. */
void sched_sleep_blocked(uint32_t ms) {
    uint32_t cpu = cpu_idx();
    tcb_t *t = g_current[cpu];
    if (!t)
        return;
    uint64_t fl = spin_lock_irqsave(&rq_lock);
    t->wake_at = timer_ms() + ms;
    t->state = THREAD_SLEEPING;
    tcb_t *next = rq_pick_for(cpu);
    if (!next || next == t) {
        /* nothing else runnable: keep the CPU; the caller's poll loop
           re-checks its condition, so an un-slept pass is harmless */
        t->state = THREAD_RUNNING;
        spin_unlock_irqrestore(&rq_lock, fl);
        return;
    }
    g_current[cpu] = next;
    g_last_out[cpu] = 0;            /* sleeping task is never adopted */
    next->state = THREAD_RUNNING;
    sched_switch_as(next);          /* private AS for user tasks */
    switch_ctx(&t->ksp, next->ksp); /* rq_lock held; ksp saved atomically */
    sched_finish_switch();          /* releases the inherited lock, IF=1 */
}

void sched_die(void) { schedule_dead(); }

uint64_t sched_total_weight(void) {
    uint64_t w = 0;
    uint64_t fl = spin_lock_irqsave(&rq_lock);
    for (tcb_t *t = g_thread_list; t; t = t->sl_next)
        if (t->state == THREAD_READY || t->state == THREAD_RUNNING)
            w += t->weight;
    spin_unlock_irqrestore(&rq_lock, fl);
    return w;
}

uint64_t sched_runnable(void) {
    uint64_t n = 0;
    uint64_t fl = spin_lock_irqsave(&rq_lock);
    for (tcb_t *t = g_thread_list; t; t = t->sl_next)
        if (t->state == THREAD_READY || t->state == THREAD_RUNNING)
            n++;
    spin_unlock_irqrestore(&rq_lock, fl);
    return n;
}

void sched_stats(uint64_t *out_preempts, uint64_t *out_yields) {
    if (out_preempts)
        *out_preempts = __atomic_load_n(&preempts, __ATOMIC_RELAXED);
    if (out_yields)
        *out_yields = __atomic_load_n(&yields, __ATOMIC_RELAXED);
}

/* the idle body never runs as a function; idle is a normal task whose
 * fn != 0 and whose body hlt()s */
tcb_t *sched_idle(void) { return idle_tcb[cpu_idx()]; }
