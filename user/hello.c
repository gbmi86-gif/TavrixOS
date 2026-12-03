/* user/hello.c - first TavrixOS userland program.
 *
 * Runs at CPL 3, entry 0x10000000. Syscall numbers mirror
 * user/syscall.h by hand: rax = number, rdi/rsi/rdx = args, rax =
 * result. SYS_EXIT never returns - the kernel reaps the task.
 */
#define SYS_WRITE  1
#define SYS_EXIT   2
#define SYS_UPTIME 3

static long sys3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "memory", "rcx", "r11");
    return r;
}

__attribute__((section(".text.first"))) void _start(void) {
    static const char msg[] =
        "hello from ring 3: userland alive via int 0x80\n";
    sys3(SYS_WRITE, 1, (long)msg, (long)(sizeof(msg) - 1));
    sys3(SYS_UPTIME, 0, 0, 0);        /* result ignored, proves the path */
    sys3(SYS_EXIT, 0, 0, 0);          /* exit(0) */
    for (;;)                          /* unreachable */
        ;
}
