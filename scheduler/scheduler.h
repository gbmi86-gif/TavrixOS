/* scheduler/scheduler.h - weighted fair-share run queue */
#ifndef TAVRIX_SCHEDULER_H
#define TAVRIX_SCHEDULER_H

#include "threads/threads.h"
#include "idt/idt.h"

/* scheduler weight model: nice -5..+5 maps to weight 1024 * 1.25^-nice
 * vruntime += delta_ticks * BASE_WEIGHT / weight  -> fairness, not FIFO */
#define SCHED_BASE_WEIGHT 1024u

/* SMP tick model: ONE master tick source (the migrated LAPIC timer on the
 * BSP) broadcasts SCHED_IPI_VECTOR to every secondary core, so all cores
 * run sched_tick() in lockstep at TIMER_FREQ_HZ. Per-core LAPIC timers
 * are not used: QEMU TCG delivers their expiries erratically. */
#define SCHED_IPI_VECTOR 0x50

void    sched_init(void);            /* create idle threads, seed state  */
void    sched_add(tcb_t *t);         /* enqueue a READY thread          */
void    sched_tick(void);            /* called from IRQ0 timer tick     */
void    sched_yield(void);
void    sched_sleep_blocked(uint32_t ms); /* BUG-029: atomic sleep+handoff */
void    sched_start(void);           /* park boot context as "main"     */
void    sched_ap_enter(void);        /* secondary core joins the queue  */
extern volatile int          sched_ap_release;
extern volatile unsigned int sched_ap_joined;
void    sched_ap_release_open(void); /* main opens the join gate        */
void    sched_finish_switch(void);   /* every switch_ctx resume: unlock+adopt */
void    sched_ipi_handler(isr_frame_t *f); /* broadcast tick: EOI + sched_tick */
uint32_t sched_ipi_count(uint32_t cpu);   /* diagnostic: IPIs per core */
uint32_t sched_busy_ticks(uint32_t cpu);  /* diagnostic: ticks busy (non-idle) */
void    sched_die(void);             /* current thread exits            */
tcb_t  *sched_current(void);
tcb_t  *sched_idle(void);
void    sched_wake(tcb_t *t);        /* move SLEEPING->READY            */
bool    sched_remove(tcb_t *t);      /* 0.31.0: unlink a READY thread   */
void    sched_switch_as(tcb_t *t);   /* load the task's address space  */
uint32_t sched_weight_of(int nice);
uint64_t sched_total_weight(void);
uint64_t sched_runnable(void);
void    sched_stats(uint64_t *preempts, uint64_t *yields);

#endif /* TAVRIX_SCHEDULER_H */
