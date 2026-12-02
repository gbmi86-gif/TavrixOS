/* time/clock.h - one uniform time API over the available sources.
 *
 * Monotonic time prefers the ACPI HPET (64-bit counter, no rollover on
 * any realistic uptime); without one it degrades to the LAPIC/PIT tick
 * counter in milliseconds. Wall clock is the CMOS RTC. Every consumer
 * (kernel services, ring-3 via SYS_CLOCK) asks HERE, never a source
 * directly - the chipset pattern from the prototype codebase.
 */
#ifndef TAVRIX_TIME_CLOCK_H
#define TAVRIX_TIME_CLOCK_H

#include <stdint.h>
#include <stdbool.h>
#include "time.h"

bool     clock_init(void);        /* pick the source, log once         */
uint64_t clock_now_ns(void);      /* monotonic nanoseconds since boot  */
const char *clock_source(void);   /* "hpet" or "lapic-ms"              */
bool     clock_date(rtc_time_t *out);   /* wall clock via the RTC     */

#endif /* TAVRIX_TIME_CLOCK_H */
