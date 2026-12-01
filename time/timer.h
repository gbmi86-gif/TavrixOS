/* time/timer.h - PIT tick source, tick-driven timers and sleeps */
#ifndef TAVRIX_TIMER_H
#define TAVRIX_TIMER_H

#include <stdint.h>
#include <stdbool.h>

#define TIMER_FREQ_HZ 1000u      /* PIT interrupt rate */

typedef void (*timer_cb_t)(void *arg);
typedef uint32_t timer_id_t;

void       timer_init(void);              /* program PIT + hook IRQ0   */
uint64_t   timer_ticks(void);             /* raw tick counter          */
uint64_t   timer_ms(void);                /* milliseconds since boot   */
uint64_t   timer_us_approx(void);
uint32_t   timer_irq0_count(uint32_t cpu);/* diagnostic: IRQ0s per core */
uint32_t   timer_pit_divisor(void);     /* live ch0 reload value (pit.c) */

timer_id_t timer_add_periodic(uint32_t period_ms, timer_cb_t cb, void *arg);
timer_id_t timer_add_oneshot(uint32_t delay_ms, timer_cb_t cb, void *arg);
bool       timer_cancel(timer_id_t id);

/* scheduler glue (time/timer.c calls these when IRQ0 fires) */
void timer_set_tick_handler(void (*fn)(void));
void timer_irq_handler(void);            /* registered on IRQ0        */

#endif /* TAVRIX_TIMER_H */
