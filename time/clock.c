/* time/clock.c - source selection + the uniform read path. */
#include "clock.h"
#include "hpet.h"
#include "timer.h"
#include "../kernel/kprintf.h"

static bool have_hpet;

bool clock_init(void) {
    have_hpet = hpet_ok();             /* hpet_init ran during boot     */
    kprintf("[clock] source %s - monotonic %s\n", clock_source(),
            have_hpet ? "64-bit HPET counter"
                      : "LAPIC tick counter (ms resolution)");
    return true;
}

uint64_t clock_now_ns(void) {
    if (have_hpet)
        return hpet_ns();              /* real 100 MHz counter          */
    return timer_ms() * 1000000ull;    /* fallback: ticks -> ns         */
}

const char *clock_source(void) {
    return have_hpet ? "hpet" : "lapic-ms";
}

bool clock_date(rtc_time_t *out) {
    if (!out)
        return false;
    return time_read_rtc(out);         /* CMOS RTC is the wall clock    */
}
