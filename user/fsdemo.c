/* user/fsdemo.c - second TavrixOS userland program: exercises the
 * file syscalls (SYS_OPEN/SYS_WRITE/SYS_CLOSE/SYS_READ) over TFSD
 * from ring 3. Creates "fsdemo.txt", writes into it, closes (which
 * flushes to the journaled filesystem on the ATA disk), reopens and
 * reads it back, echoes the content to the console and exits with
 * the byte count.
 *
 * Exit codes: 0 always impossible here; 22 = success (bytes round
 * tripped); 100..104 = which step failed (see below).
 */
#define SYS_WRITE  1
#define SYS_EXIT   2
#define SYS_OPEN   4
#define SYS_READ   5
#define SYS_CLOSE  6

static long sys3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "memory", "rcx", "r11");
    return r;
}

__attribute__((section(".text.first"))) void _start(void) {
    static const char path[] = "fsdemo.txt";
    static const char msg[]  = "tavrix userland fs ok\n";   /* 22 bytes */
    static char rbuf[64];

    long fd = sys3(SYS_OPEN, (long)path, 1, 0);   /* write/create mode */
    if (fd < 0)
        sys3(SYS_EXIT, 100, 0, 0);                /* open failed   */
    if (sys3(SYS_WRITE, fd, (long)msg, 22) != 22)
        sys3(SYS_EXIT, 101, 0, 0);                /* write failed  */
    if (sys3(SYS_CLOSE, fd, 0, 0) != 0)
        sys3(SYS_EXIT, 102, 0, 0);                /* flush failed  */

    fd = sys3(SYS_OPEN, (long)path, 0, 0);        /* read mode */
    if (fd < 0)
        sys3(SYS_EXIT, 103, 0, 0);                /* reopen failed */
    long n = sys3(SYS_READ, fd, (long)rbuf, 64);
    sys3(SYS_CLOSE, fd, 0, 0);
    if (n != 22)
        sys3(SYS_EXIT, 104, 0, 0);                /* data mismatch */

    sys3(SYS_WRITE, 1, (long)rbuf, n);            /* console echo  */
    sys3(SYS_EXIT, 22, 0, 0);                     /* success       */
    for (;;)                                      /* unreachable   */
        ;
}
