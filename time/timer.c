/* time/timer.c - PIT (8253/8254) driver at TIMER_FREQ_HZ plus a small
 * tick-driven timer table. IRQ0 dispatches to the scheduler tick first
 * (via timer_set_tick_handler), then runs expired timer callbacks.
 */
#include "timer.h"
#include "io/interrupts.h"
#include "io/io.h"
#include "cpu/cpu.h"
#include "cpu/spinlock.h"
#include "scheduler/scheduler.h"
#include "smp/smp.h"
#include "apic/apic.h"
#include "kernel/string.h"
#include "kprintf.h"

#define PIT_CH0   0x40
#define PIT_CMD   0x43
#define PIT_BASE  1193182u

#define MAX_TIMERS 32

typedef struct {
    bool       used;
    bool       periodic;
    timer_id_t id;
    uint64_t   deadline;          /* in ms            */
    uint32_t   period_ms;
    timer_cb_t cb;
    void      *arg;
} timer_entry_t;

static timer_entry_t timers[MAX_TIMERS];
static timer_id_t    next_id = 1;
static volatile uint64_t ticks;          /* incremented from every core */
static volatile uint32_t irq0_per_cpu[16];   /* diagnostic: ticks per core */
static spinlock_t table_lock = SPINLOCK_INIT;   /* timer table shared   */
static void (*tick_handler)(void);
static bool timer_ready;

uint32_t timer_pit_divisor(void) {
    return PIT_BASE / TIMER_FREQ_HZ;         /* matches the programmed ch0 */
}

uint32_t timer_irq0_count(uint32_t cpu) {
    return cpu < 16 ? __atomic_load_n(&irq0_per_cpu[cpu], __ATOMIC_RELAXED) : 0;
}

void timer_set_tick_handler(void (*fn)(void)) { tick_handler = fn; }

void timer_irq_handler(void) {
    /* runs on EVERY core (each programs its own LAPIC timer to IRQ0): the
     * tick counter and the timer table are shared state */
    extern uint32_t smp_cpu_index(void);
    uint32_t c = smp_cpu_index();
    if (c < 16)
        __atomic_fetch_add(&irq0_per_cpu[c], 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&ticks, 1, __ATOMIC_RELAXED);
    /* broadcast FIRST: tick_handler may switch the current task away and
       the rest of THIS handler runs only when that task is re-picked - the
       other cores' ticks must never wait on that */
    if (smp_cpu_count() > 1)
        smp_ipi_broadcast();         /* every other core ticks in lockstep */
    if (tick_handler)
        tick_handler();              /* scheduler tick on THIS core; may
                                        switch away - table lock NOT held */
    {   /* heartbeat diagnostic from the master core (independent of main).
         * BUG-063: diag_beat used to be bumped from EVERY core's tick -
         * the racy counter fired the print at arbitrary seconds and made
         * the IRQ-context kprintf far likelier to land on a core that was
         * mid console write (the freeze it exposed is fixed since 0.23.0
         * by the IRQ-safe console lock in io/io.c - BUG-071). Master core
         * only now. */
        if (c == 0) {
            static uint32_t diag_beat;
            diag_beat++;
            if (diag_beat % 1000 == 0 && diag_beat <= 10000) {  /* boot window */
                extern uint32_t sched_ipi_count(uint32_t cpu);
                /* BUG-072: one kprintf call per line - the three-piece
                 * print let a cross-CPU line tear this one apart
                 * mid-row (the 0.22.0 log showed the short-format
                 * tests.c copy interleaving with this one) */
                char lb[160];
                int ln = ksprintf(lb, sizeof(lb),
                                  "[diag] t=%llums ncpu=%u irq0/ipi:",
                                  (unsigned long long)timer_ms(),
                                  smp_cpu_count());
                for (uint32_t cc = 0;
                     cc < 4 && ln > 0 && ln < (int)sizeof(lb) - 1; cc++)
                    ln += ksprintf(lb + ln, sizeof(lb) - (size_t)ln,
                                   " c%u=%u/%u", cc, timer_irq0_count(cc),
                                   sched_ipi_count(cc));
                if (ln > 0 && ln < (int)sizeof(lb) - 1)
                    ksprintf(lb + ln, sizeof(lb) - (size_t)ln, " sent=%u\n",
                             apic_ipi_sends());
                kprintf("%s", lb);
            }
        }
    }
    uint64_t now = __atomic_load_n(&ticks, __ATOMIC_RELAXED);
    /* BUG-040: callbacks used to run under spin_lock_irqsave(&table_lock)
     * - a slow callback (or one touching another lock) froze the master
     * core with IRQs off inside the tick handler. Collect the expired
     * entries under the lock (deadline bookkeeping included), then run
     * them unlocked; a cancel racing between unlock and fire runs the
     * callback once more - harmless, one-shot. */
    timer_entry_t *fire[8];
    uint32_t nfire = 0;
    uint64_t fl = spin_lock_irqsave(&table_lock);
    for (int i = 0; i < MAX_TIMERS && nfire < 8; i++) {
        timer_entry_t *t = &timers[i];
        if (!t->used || now < t->deadline)
            continue;
        if (t->periodic)
            t->deadline = now + t->period_ms;
        else
            t->used = false;
        fire[nfire++] = t;
    }
    spin_unlock_irqrestore(&table_lock, fl);
    for (uint32_t i = 0; i < nfire; i++)
        fire[i]->cb(fire[i]->arg);
}

void timer_init(void) {
    memset(timers, 0, sizeof(timers));
    ticks = 0;
    uint32_t divisor = PIT_BASE / TIMER_FREQ_HZ;
    outb(PIT_CMD, 0x36);                     /* ch0, rate generator */
    outb(PIT_CH0, (uint8_t)(divisor & 0xFF));
    outb(PIT_CH0, (uint8_t)(divisor >> 8));
    irq_register(0, timer_irq_handler);
    irq_clear_mask(0);                       /* IRQ0 on */
    timer_ready = true;
}

uint64_t timer_ticks(void) { return __atomic_load_n(&ticks, __ATOMIC_RELAXED); }
uint64_t timer_ms(void)    { return __atomic_load_n(&ticks, __ATOMIC_RELAXED); }

static timer_id_t timer_add_common(uint32_t ms, bool periodic, timer_cb_t cb, void *arg) {
    if (!timer_ready || !cb)
        return 0;
    uint64_t fl = spin_lock_irqsave(&table_lock);
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (timers[i].used)
            continue;
        timers[i].used      = true;
        timers[i].periodic  = periodic;
        timers[i].id        = next_id;
        timers[i].deadline  = __atomic_load_n(&ticks, __ATOMIC_RELAXED) + ms;
        timers[i].period_ms = ms;
        timers[i].cb        = cb;
        timers[i].arg       = arg;
        timer_id_t id = next_id++;
        spin_unlock_irqrestore(&table_lock, fl);
        return id;
    }
    spin_unlock_irqrestore(&table_lock, fl);
    return 0;
}

timer_id_t timer_add_periodic(uint32_t period_ms, timer_cb_t cb, void *arg) {
    return timer_add_common(period_ms, true, cb, arg);
}

timer_id_t timer_add_oneshot(uint32_t delay_ms, timer_cb_t cb, void *arg) {
    return timer_add_common(delay_ms, false, cb, arg);
}

bool timer_cancel(timer_id_t id) {
    uint64_t fl = spin_lock_irqsave(&table_lock);
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (timers[i].used && timers[i].id == id) {
            timers[i].used = false;
            spin_unlock_irqrestore(&table_lock, fl);
            return true;
        }
    }
    spin_unlock_irqrestore(&table_lock, fl);
    return false;
}
