/* user/pingdemo.c - 0.20.0: ring-3 network reachability. Four ICMP
 * echo round trips to the slirp gateway through SYS_NET_PING, each
 * bracketed by SYS_CLOCK reads for a nanosecond-resolution RTT view.
 * exits 0 only if all four replies made it back in time. */
#include "syscall.h"

#define SYS_NET_INFO 11
#define SYS_NET_PING 12

static long sys2(long n, long a, long b) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r)
                      : "a"(n), "D"(a), "S"(b)
                      : "memory", "rcx", "r11");
    return r;
}
static long sys3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "memory", "rcx", "r11");
    return r;
}

static void emit(const char *s);
static void num(long v, char *b);

/* BUG-072: one write() per line - the piecewise MAC emit let a kernel
 * line tear the header apart ("52:55:0a:forkdemo:" in the 0.22.0
 * log); the per-seq lines had the same exposure. Kernel console lines
 * are atomic now, but pieces of ONE user line are only safe inside a
 * single write() call. */
static long ap(char *dst, long n, const char *s);
static void emit_n(const char *s, long len);

__attribute__((section(".text.first"))) void _start(void) {
    uint8_t info[24];
    long gw = sys2(SYS_NET_INFO, (long)info, (long)sizeof(info));
    if (gw <= 0) {                     /* rax is 0 (unresolved) or 1 */
        emit("ping: gateway unresolved (no arp reply this boot)\n");
        sys2(2, 1, 0);                 /* exit 1                        */
        __builtin_unreachable();
    }
    static const char hx[] = "0123456789abcdef";
    char lb[96];
    long n = ap(lb, 0, "arp ping from ring 3: gateway 10.0.2.2 mac ");
    for (int i = 0; i < 6; i++) {
        lb[n++] = hx[info[i] >> 4];
        lb[n++] = hx[info[i] & 15];
        if (i < 5)
            lb[n++] = ':';
    }
    n = ap(lb, n, ", tx+rx frames ");
    char b[16];
    num((long)info[16] + ((long)info[17] << 8), b);
    n = ap(lb, n, b);
    n = ap(lb, n, "+");
    num((long)info[20] + ((long)info[21] << 8), b);
    n = ap(lb, n, b);
    n = ap(lb, n, "\n");
    emit_n(lb, n);

    int okn = 0;
    for (uint16_t seq = 1; seq <= 4; seq++) {
        long ns0 = sys3(10, 0, 0, 0);              /* SYS_CLOCK          */
        long rtt = sys2(SYS_NET_PING, 1500, seq);  /* 1.5s timeout       */
        long ns1 = sys3(10, 0, 0, 0);
        n = ap(lb, 0, "  seq ");
        num(seq, b);
        n = ap(lb, n, b);                      /* BUG-045: digits never printed */
        if (rtt < 0) {
            n = ap(lb, n, ": timeout\n");
            emit_n(lb, n);
            continue;
        }
        okn++;
        n = ap(lb, n, ": reply rtt ");
        num(rtt, b);
        n = ap(lb, n, b);
        n = ap(lb, n, "ms (");
        num((ns1 - ns0) / 1000000, b);
        n = ap(lb, n, b);
        n = ap(lb, n, "ms wall)\n");
        emit_n(lb, n);
    }
    emit(okn == 4 ? "ping: 4/4 ARP replies - ring-3 network alive\n"
                  : "ping: some replies lost\n");
    sys2(2, okn == 4 ? 0 : 1, 0);                  /* SYS_EXIT           */
    __builtin_unreachable();
}
static void emit(const char *s) {
    long p = 0;
    while (s[p]) p++;
    sys3(1, 1, (long)s, p);
}

static void emit_n(const char *s, long len) {
    sys3(1, 1, (long)s, len);
}

static long ap(char *dst, long n, const char *s) {
    while (*s)
        dst[n++] = *s++;
    return n;
}

static void num(long v, char *b) {
    if (v < 0) { *b++ = '-'; v = -v; }
    char d[20]; int n = 0;
    do { d[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *b++ = d[--n];
    *b = 0;
}

