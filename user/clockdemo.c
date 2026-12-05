/* user/clockdemo.c - proves the clock service from ring 3.
 *
 * Reads the monotonic clock twice across a busy span; the second read
 * must be strictly greater. 0.30.0: built on Tavrix_api wrappers.
 */
#include "tavrix_api.h"

__attribute__((section(".text.first"))) void _start(void) {
    long t1 = ta_clock();
    volatile long sink = 0;
    for (long i = 0; i < 20000; i++)
        sink += i;                     /* burn a visible span of time */
    long t2 = ta_clock();
    char msg[96];
    int p = 0;
    const char *pre = "clock from ring 3: monotonic ";
    while (pre[p]) { msg[p] = pre[p]; p++; }
    /* t2-t1 in us (ns/1000), decimal, no libc */
    long d = (t2 - t1) / 1000;
    long elapsed = d;                  /* the digit loop consumes d    */
    char num[24];
    int n = 0;
    if (d <= 0) {
        num[n++] = '0';
    } else {
        char rev[24];
        int r = 0;
        while (d > 0) { rev[r++] = (char)('0' + d % 10); d /= 10; }
        while (r > 0) num[n++] = rev[--r];
    }
    for (int k = 0; k < n && p < 90; k++) msg[p++] = num[k];
    const char *mid = " us elapsed - monotonic ok\n";
    for (int k = 0; mid[k] && p < 92; k++) msg[p++] = mid[k];
    ta_write(1, msg, (unsigned long)p);
    ta_exit(elapsed > 0 ? 0 : 1);      /* clock must move forward    */
}
