/* threads/threads.h - kernel threads (TCBs) for the fair-share scheduler */
#ifndef TAVRIX_THREADS_H
#define TAVRIX_THREADS_H

#include <stdint.h>
#include <stddef.h>
#include "memory/slab.h"

#define THREAD_NAME_MAX 24
#define THREAD_STACK_SIZE (16 * 1024)

typedef enum {
    THREAD_CREATED,      /* built but not enqueued yet   */
    THREAD_READY,        /* in the run queue             */
    THREAD_RUNNING,      /* currently on the CPU         */
    THREAD_SWITCHING,    /* mid switch_ctx: ksp not yet saved, unpickable */
    THREAD_SLEEPING,     /* waiting on a timer           */
    THREAD_DEAD
} thread_state_t;

typedef struct tcb {
    uint64_t          ksp;               /* kernel stack pointer (switch_ctx) */
    uint64_t          id;
    char              name[THREAD_NAME_MAX];
    thread_state_t    state;
    int32_t           nice;              /* -5..+5 -> weight 1024/1.25^n */
    uint32_t          weight;
    uint64_t          vruntime;          /* ns-equivalent service time   */
    uint32_t          vr_rem;            /* BUG-070: banked fraction of
                                             vruntime (1024ths of a tick)
                                             so sub-tick weights carry    */
    uint64_t          cpu_time;          /* raw ticks served             */
    void            (*fn)(void *);
    void             *arg;
    uint8_t          *stack;             /* heap allocated               */
    size_t            stack_size;
    uint64_t          wake_at;           /* sleep deadline (ms)          */
    struct process   *owner;             /* owning process (may be null) */
    uint64_t          mailbox;           /* pmitc mailbox handle         */
    struct tcb       *rq_next;           /* scheduler run-queue links    */
    struct tcb       *rq_prev;
    struct tcb       *sl_next;           /* global thread list           */
    int8_t            cpu_pin;           /* -1 any core; 0 = BSP only    */
} tcb_t;

extern slab_cache_t g_tcb_cache;
extern struct tcb *g_thread_list;    /* all threads ever created */

void    threads_init(void);
tcb_t  *thread_create(const char *name, void (*fn)(void *), void *arg, int nice);
tcb_t  *thread_create_user(const char *name, uint64_t entry_va,
                           uint64_t ustack_top, int nice); /* CPL-3 task */
tcb_t  *thread_create_user_fork(const char *name, const void *frame);
/* fork child: full register copy of the parent's syscall frame, rax
 * forced to 0 ("I am the child"); frame = const isr_frame_t*          */
void    thread_launch(tcb_t *t);     /* enqueue into the scheduler      */
void    thread_sleep_ms(uint32_t ms);/* must be called in-thread        */
void    thread_exit(void) __attribute__((noreturn));
void    thread_entry_trampoline_c(void); /* called from context.asm     */
tcb_t  *thread_by_id(uint64_t id);
/* 0.30.0: bounded snapshot of the live thread table for the task
 * manager (tmr.tosr) - copies under the list lock, skips DEAD threads */
typedef struct {
    uint64_t   id, vruntime, cpu_time;
    char       name[24];
    const char *state;
    int32_t    nice;
    uint32_t   weight;
} thread_info_t;
unsigned threads_snapshot(thread_info_t *out, unsigned max);

/* 0.31.0: End Task - 0 ok, <0 refused (-1 unknown, -2 self,
   -3 kernel-owned, -4 dead, -5 running elsewhere) */
int      thread_terminate(uint64_t tid);

uint64_t thread_count(void);
void    thread_dump(void);               /* table via kprintf          */

const char *thread_state_name(thread_state_t s);

#endif /* TAVRIX_THREADS_H */
