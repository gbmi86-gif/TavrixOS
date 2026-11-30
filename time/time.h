/* time/time.h - wall clock (RTC) and boot time */
#ifndef TAVRIX_TIME_TIME_H
#define TAVRIX_TIME_TIME_H

#include <stdint.h>
#include <stdbool.h>

typedef struct {
    uint16_t year;
    uint8_t  month, day;
    uint8_t  hour, minute, second;
} rtc_time_t;

void     time_init(void);
bool     time_read_rtc(rtc_time_t *out);          /* raw CMOS read    */
void     time_get(rtc_time_t *out);               /* boot snapshot    */
uint64_t time_unix_boot(void);                    /* seconds at boot  */
uint64_t time_unix_now(void);                     /* boot + uptime    */
void     time_format(uint64_t ts, char *buf, uint32_t bufsz);

#endif /* TAVRIX_TIME_TIME_H */
