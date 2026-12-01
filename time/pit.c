/* time/pit.c - elapsed time from the LIVE PIT channel 0 counter.
 *
 * Pattern adopted from the other.zip prototype's pit.c: the classic
 * ports (0x40/0x43), the latch-count command and the 1193182 Hz base
 * frequency. Rewritten for TavrixOS so it never disturbs the kernel's
 * own tick source: timer.c runs ch0 as a 1 kHz rate generator; this
 * module only issues the latch command (which freezes a copy of the
 * count without changing the mode) and accounts for reloads against
 * the divisor to measure elapsed ticks.
 *
 * Arithmetic note (bug found by the timer selftest): prev/cur are kept
 * as plain uint32, so "prev - cur" wraps at 2^32, not 2^16 - the first
 * reload made the delta jump by ~4 billion and the wait ended instantly
 * at ~370 real ms. Deltas are therefore taken as signed ints and reloads
 * are resolved against the known divisor.
 */
#include "pit.h"
#include "timer.h"
#include "../io/io.h"
#include "../cpu/cpu.h"
#include "../kernel/kprintf.h"

#define PIT_CH0   0x40
#define PIT_CMD   0x43
#define PIT_BASE  1193182u               /* the prototype's constant    */

/* latch ch0 (out port 0x43, command 0x00 = count latch command, no
 * mode bits: the counter keeps running, only the latched copy stops)
 * and read the 16-bit latched count */
uint32_t pit_count_now(void) {
    /* NO latch command: QEMU's TCG i8254 keeps serving the same frozen
       snapshot after a latch, so we read the live count directly. The
       lo/hi pair can straddle a reload - pit_ticks_between clamps that. */
    uint32_t lo = inb(PIT_CH0);
    uint32_t hi = inb(PIT_CH0);
    return lo | (hi << 8);
}

/* real ticks elapsed between two latch reads (ch0 counts DOWN and
 * reloads at div-1; a read gap spans at most one reload) */
uint64_t pit_ticks_between(uint32_t prev, uint32_t cur) {
    int32_t diff = (int32_t)prev - (int32_t)cur;
    if (diff < 0)                        /* passed 0 and reloaded       */
        diff = (int32_t)prev + (int32_t)timer_pit_divisor()
             - (int32_t)cur;
    if (diff < 0 || diff > (int32_t)timer_pit_divisor())
        diff = 0;                        /* ambiguous wrap coincidence */
    return (uint64_t)diff;
}

bool pit_wait_ms(uint32_t ms) {
    uint32_t div = timer_pit_divisor();
    if (div == 0 || ms == 0 || ms > 1000)
        return false;
    uint64_t need = ((uint64_t)PIT_BASE * ms) / 1000;   /* target ticks */
    uint32_t prev = pit_count_now();
    uint64_t elapsed = 0;
    uint32_t iters = 0;
    while (elapsed < need && iters < 2000000) {
        uint32_t cur = pit_count_now();
        elapsed += pit_ticks_between(prev, cur);
        prev = cur;
        iters++;
        cpu_relax();
    }
    return elapsed >= need;
}
