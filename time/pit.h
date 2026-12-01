/* time/pit.h - elapsed-time helper over the LIVE PIT channel 0.
 * Pattern adopted from the other.zip prototype's pit.c (ports, mode
 * bits, divisor math), reshaped for TavrixOS: the PIT is already the
 * kernel's fallback tick source (time/timer.c programs ch0 as a rate
 * generator), so this module never reprograms it - it latches and
 * polls the running counter with wrap accounting against the known
 * divisor, giving an independent time source for cross-checks. */
#ifndef TAVRIX_PIT_H
#define TAVRIX_PIT_H

#include <stdint.h>
#include <stdbool.h>

/* busy-wait ~ms using only the live ch0 counter (no IRQ, no IRQ storm,
 * no reprogramming; caps at 1000 ms because each poll adds port IO) */
bool pit_wait_ms(uint32_t ms);

/* the current latched ch0 count (16-bit, counts down from divisor-1) -
 * lets callers build HPET-bounded cross-checks without busy-waiting */
uint32_t pit_count_now(void);

/* real ch0 ticks elapsed between two latch reads (handles the reload) */
uint64_t pit_ticks_between(uint32_t prev, uint32_t cur);

#endif /* TAVRIX_PIT_H */
