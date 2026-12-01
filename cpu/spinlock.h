/* cpu/spinlock.h - minimal SMP spinlocks for kernel data structures.
 * IRQ-save flavour is mandatory for any lock shared between thread and
 * interrupt context (heap, slab, kprintf, timer table, run queue): a tick
 * preemption of a lock holder on the same CPU would otherwise deadlock.
 */
#ifndef TAVRIX_CPU_SPINLOCK_H
#define TAVRIX_CPU_SPINLOCK_H

#include <stdint.h>
#include <stdbool.h>
#include "cpu.h"

typedef volatile uint32_t spinlock_t;

#define SPINLOCK_INIT 0

static inline void spin_lock(spinlock_t *l) {
    for (;;) {
        if (__sync_bool_compare_and_swap(l, 0u, 1u))
            return;
        while (*l)
            cpu_relax();
    }
}

static inline bool spin_trylock(spinlock_t *l) {
    return __sync_bool_compare_and_swap(l, 0u, 1u);
}

static inline void spin_unlock(spinlock_t *l) {
    __atomic_store_n(l, 0u, __ATOMIC_RELEASE);
}

static inline uint64_t spin_lock_irqsave(spinlock_t *l) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spin_lock(l);
    return flags;
}

static inline void spin_unlock_irqrestore(spinlock_t *l, uint64_t flags) {
    spin_unlock(l);
    if (flags & (1ull << 9))          /* IF bit of the saved RFLAGS */
        sti();
}

/* plain interrupt disabling without a lock: for short critical
 * sections that touch CR3 or other per-cpu CPU state (BUG-022) */
static inline uint64_t irq_save(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void irq_restore(uint64_t flags) {
    if (flags & (1ull << 9))          /* IF bit of the saved RFLAGS */
        sti();
}

#endif /* TAVRIX_CPU_SPINLOCK_H */
