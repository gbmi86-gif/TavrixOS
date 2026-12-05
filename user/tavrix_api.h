/* user/tavrix_api.h - Tavrix_api: the ring-3 application interface.
 *
 * 0.30.0: the int 0x80 ABI is now a first-class named API. Userland
 * programs include THIS header (freestanding: only <stdint.h>) and call
 * the ta_* wrappers instead of hand-mirroring numbers and inline asm
 * per program. The kernel side of every call lives in user/syscall.c -
 * keep the numbers in sync with the table there.
 *
 * Program layers (user/exec.h):
 *   .tosr  Tavrix OS run      - system-layer programs living with the
 *                               kernel (gem.tosr, tmr.tosr, exec.tosr)
 *   .taex  Tavrix application ex(eutable) - user-space programs
 *                               installed from a container (chrome.taex)
 */
#ifndef TAVRIX_API_H
#define TAVRIX_API_H

#include <stdint.h>

/* syscall numbers (rax at int 0x80) - mirror of user/syscall.h */
#define SYS_WRITE   1   /* rdi=fd rsi=buf rdx=len -> rax=written          */
#define SYS_EXIT    2   /* rdi=code, never returns                        */
#define SYS_UPTIME  3   /* -> rax = uptime ms                             */
#define SYS_OPEN    4   /* rdi=path(NUL) rsi=mode(0 read,1 write/create)  */
#define SYS_READ    5   /* rdi=fd rsi=buf rdx=len -> rax=n, 0 eof, -1 err */
#define SYS_CLOSE   6   /* rdi=fd -> 0/-1                                 */
#define SYS_GETPID  7   /* -> rax = pid                                   */
#define SYS_FORK    8   /* rax = 0 child, pid parent                      */
#define SYS_WAITPID 9   /* rdi=child pid -> rax = exit code               */
#define SYS_CLOCK   10  /* -> rax = monotonic nanoseconds                 */
#define SYS_NET_INFO 11 /* rdi=buf rsi=len -> gw mac/ip + counters        */
#define SYS_NET_PING 12 /* rdi=timeout_ms -> rax = rtt ms or -1           */
#define SYS_LBT     18  /* rdi=op: 1 load book (rsi=name), 2 resolve      */
                        /*   (rsi=sym) -> address, 3 info (buf/cap)       */

/* the one gate: rax = number, rdi/rsi/rdx = args, rax = result */
static long ta_syscall(long n, long a, long b, long c) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "memory", "rcx", "r11");
    return r;
}

static long ta_write(long fd, const void *buf, unsigned long len) {
    return ta_syscall(SYS_WRITE, fd, (long)buf, (long)len);
}
static void ta_exit(long code) {
    ta_syscall(SYS_EXIT, code, 0, 0);
}
static long ta_uptime(void) {
    return ta_syscall(SYS_UPTIME, 0, 0, 0);
}
static long ta_open(const char *path, long mode) {
    return ta_syscall(SYS_OPEN, (long)path, mode, 0);
}
static long ta_read(long fd, void *buf, unsigned long len) {
    return ta_syscall(SYS_READ, fd, (long)buf, (long)len);
}
static long ta_close(long fd) {
    return ta_syscall(SYS_CLOSE, fd, 0, 0);
}
static long ta_getpid(void) {
    return ta_syscall(SYS_GETPID, 0, 0, 0);
}
static long ta_clock(void) {
    return ta_syscall(SYS_CLOCK, 0, 0, 0);
}
static long ta_netinfo(void *buf, unsigned long cap) {
    return ta_syscall(SYS_NET_INFO, (long)buf, (long)cap, 0);
}
static long ta_ping(long timeout_ms) {
    return ta_syscall(SYS_NET_PING, timeout_ms, 0, 0);
}
/* LBT sync - the library loader reaches ring 3 through these */
static long ta_lbt_load(const char *lib) {
    return ta_syscall(SYS_LBT, 1, (long)lib, 0);
}
static long ta_lbt_sym(const char *sym) {
    return ta_syscall(SYS_LBT, 2, (long)sym, 0);
}
static long ta_lbt_info(void *buf, unsigned long cap) {
    return ta_syscall(SYS_LBT, 3, (long)buf, (long)cap);
}

#endif /* TAVRIX_API_H */
