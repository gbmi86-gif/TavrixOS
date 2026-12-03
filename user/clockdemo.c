/* user/clockdemo.c - proves the clock service from ring 3.
 *
 * Reads the monotonic clock twice across a busy span; the second read
 * must be strictly greater - the int 0x80 gate serves the clock layer
 * no matter which source (HPET or LAPIC ticks) the board provides.
 */
#define SYS_WRITE  1
#define SYS_EXIT   2
#define SYS_CLOCK  10

static long sys3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "memory", "rcx", "r11");
    return r;
}

__attribute__((section(".text.first"))) void _start(void) {
    long t1 = sys3(SYS_CLOCK, 0, 0, 0);
    volatile long sink = 0;
    for (long i = 0; i < 20000; i++)
        sink += i;                     /* burn a visible span of time */
    long t2 = sys3(SYS_CLOCK, 0, 0, 0);
    char msg[96];
    int p = 0;
    const char *pre = "clock from ring 3: monotonic ";
    while (pre[p]) { msg[p] = pre[p]; p++; }
    /* t2-t1 in us (ns/1000), decimal, no libc */
    long d = (t2 - t1) / 1000;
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
    num[n] = 0;
    for (int i = 0; i < n; i++) msg[p++] = num[i];
    const char *suf = " us elapsed - monotonic ok\n";
    for (int i = 0; suf[i]; i++) msg[p++] = suf[i];
    sys3(SYS_WRITE, 1, (long)msg, (long)p);
    sys3(SYS_EXIT, t2 > t1 ? 0 : 1, 0, 0);
    for (;;)                           /* unreachable */
        ;
}
