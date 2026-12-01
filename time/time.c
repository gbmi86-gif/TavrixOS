/* time/time.c - CMOS RTC wall clock. Reads BCD date/time with the
 * update-in-progress handshake, converts to unix seconds with the
 * civil-days algorithm, and keeps the boot snapshot for timestamps.
 */
#include "time.h"
#include "timer.h"
#include "io/io.h"
#include "kernel/string.h"

#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

static rtc_time_t boot_time;
static uint64_t   boot_unix;
static bool       time_ready;

static uint8_t cmos_read(uint8_t reg) {
    outb(CMOS_ADDR, reg);
    return inb(CMOS_DATA);
}

static bool rtc_updating(void) {
    outb(CMOS_ADDR, 0x0A);
    return (inb(CMOS_DATA) & 0x80) != 0;
}

static uint8_t bcd(uint8_t v) { return (uint8_t)((v & 0x0F) + (v >> 4) * 10); }

bool time_read_rtc(rtc_time_t *out) {
    /* BUG-031: the UIP wait AND the read-twice-until-stable loop were
     * unbounded. Under slow emulation (TCG) every 12-register read pass
     * can straddle a virtual second boundary, so memcmp never matches
     * and the retry spins forever - the Gem refresh thread hung there
     * after its first tick. Bound BOTH loops: the UIP wait gets a spin
     * budget, the stability retry gets 8 passes and then accepts the
     * last read (a 1s RTC skew beats an infinite loop). */
    for (volatile uint32_t g = 0; rtc_updating() && g < 400000u; g++)
        ;
    rtc_time_t a, b;
    for (int tries = 0; tries < 8; tries++) {
        a.second  = cmos_read(0x00);
        a.minute  = cmos_read(0x02);
        a.hour    = cmos_read(0x04);
        a.day     = cmos_read(0x07);
        a.month   = cmos_read(0x08);
        a.year    = cmos_read(0x09);
        b.second  = cmos_read(0x00);
        b.minute  = cmos_read(0x02);
        b.hour    = cmos_read(0x04);
        b.day     = cmos_read(0x07);
        b.month   = cmos_read(0x08);
        b.year    = cmos_read(0x09);
        if (memcmp(&a, &b, sizeof(a)) == 0)
            break;
    }

    uint8_t regb = cmos_read(0x0B);
    if (!(regb & 0x04)) {                    /* BCD mode */
        a.second = bcd(a.second);
        a.minute = bcd(a.minute);
        a.hour   = (uint8_t)(bcd(a.hour & 0x7F) | (a.hour & 0x80));
        a.day    = bcd(a.day);
        a.month  = bcd(a.month);
        a.year   = bcd(a.year);
    }
    a.hour &= 0x7F;                          /* 12h -> handled loosely */
    a.year += (a.year < 100) ? 2000 : 0;
    *out = a;
    return true;
}

/* days from 1970-01-01 (Howard Hinnant's civil_from_days inverse) */
static uint64_t days_from_civil(uint64_t y, uint64_t m, uint64_t d) {
    y -= m <= 2;
    uint64_t era = y / 400;
    uint64_t yoe = y - era * 400;
    uint64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    uint64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

void time_init(void) {
    time_read_rtc(&boot_time);
    uint64_t days = days_from_civil(boot_time.year, boot_time.month, boot_time.day);
    boot_unix  = days * 86400
               + (uint64_t)boot_time.hour * 3600
               + (uint64_t)boot_time.minute * 60
               + boot_time.second;
    time_ready = true;
}

void time_get(rtc_time_t *out) { *out = boot_time; }

uint64_t time_unix_boot(void) { return boot_unix; }

uint64_t time_unix_now(void) {
    return time_ready ? boot_unix + timer_ms() / 1000 : 0;
}

static char *put2(char *p, uint64_t v) {   /* two-digit field */
    p[0] = (char)('0' + (v / 10) % 10);
    p[1] = (char)('0' + v % 10);
    return p + 2;
}

void time_format(uint64_t ts, char *buf, uint32_t bufsz) {
    /* convert unix seconds back to a civil date */
    uint64_t days = ts / 86400;
    uint64_t secs = ts % 86400;
    days += 719468;
    uint64_t era = days / 146097;
    uint64_t doe = days - era * 146097;
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint64_t y   = yoe + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp  = (5 * doy + 2) / 153;
    uint64_t d   = doy - (153 * mp + 2) / 5 + 1;
    uint64_t m   = mp + (mp < 10 ? 3 : -9);
    y += m <= 2;

    char *p = buf;
    uint64_t yv = y;
    char yb[20];
    int i = 0;
    if (yv == 0)
        yb[i++] = '0';
    while (yv) {
        yb[i++] = (char)('0' + yv % 10);
        yv /= 10;
    }
    while (i > 0 && (uint32_t)(p - buf) < bufsz - 1)
        *p++ = yb[--i];
    if ((uint32_t)(p - buf) < bufsz - 1) *p++ = '-';
    if ((uint32_t)(p - buf) < bufsz - 1) p = put2(p, m);
    if ((uint32_t)(p - buf) < bufsz - 1) *p++ = '-';
    if ((uint32_t)(p - buf) < bufsz - 1) p = put2(p, d);
    if ((uint32_t)(p - buf) < bufsz - 1) *p++ = ' ';
    if ((uint32_t)(p - buf) < bufsz - 1) p = put2(p, secs / 3600);
    if ((uint32_t)(p - buf) < bufsz - 1) *p++ = ':';
    if ((uint32_t)(p - buf) < bufsz - 1) p = put2(p, (secs / 60) % 60);
    if ((uint32_t)(p - buf) < bufsz - 1) *p++ = ':';
    if ((uint32_t)(p - buf) < bufsz - 1) p = put2(p, secs % 60);
    *p = 0;
}
