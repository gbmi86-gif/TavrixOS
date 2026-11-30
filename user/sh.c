/* user/sh.c - the TavrixOS ring-3 shell, third userland program.
 *
 * Prints a banner, then blocks on SYS_READ(0) until the kernel
 * terminal hands the keyboard over ("sh" command). Runs entirely at
 * CPL 3: every keystroke arrives through the int 0x80 gate, every
 * file command goes through SYS_OPEN/READ/WRITE/CLOSE to TFSD.
 *
 * Commands: help, echo <text>, write <path> <text>, cat <path>,
 * uptime, probe (self-test exit). Unknown commands are rejected
 * politely. probe exits with 77 - the kernel test injects that line
 * through the stdin path and checks the exit code.
 */
#define SYS_WRITE  1
#define SYS_EXIT   2
#define SYS_UPTIME 3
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

static void out(const char *s, long n) {
    sys3(SYS_WRITE, 1, (long)s, n);
}

static long slen(const char *s) {
    long n = 0;
    while (s[n])
        n++;
    return n;
}

static void say(const char *s) { out(s, slen(s)); }

static int scmp(const char *a, const char *b) {   /* tiny strcmp */
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static void num2dec(char *dst, long v) {   /* v < 1000 for our uses */
    if (v >= 100) { dst[0] = (char)('0' + v / 100); dst[1] = (char)('0' + v / 10 % 10); dst[2] = (char)('0' + v % 10); dst[3] = 0; }
    else if (v >= 10) { dst[0] = (char)('0' + v / 10); dst[1] = (char)('0' + v % 10); dst[2] = 0; }
    else { dst[0] = (char)('0' + v); dst[1] = 0; }
}

static char lbuf[128];
static char fbuf[64];

static void cmd_cat(const char *path) {
    long fd = sys3(SYS_OPEN, (long)path, 0, 0);
    if (fd < 0) { say("cat: cannot open "); say(path); say("\n"); return; }
    long n = sys3(SYS_READ, fd, (long)fbuf, sizeof(fbuf));
    sys3(SYS_CLOSE, fd, 0, 0);
    if (n < 0) { say("cat: read failed\n"); return; }
    out(fbuf, n);                          /* file already ends with \n */
}

static void cmd_write(const char *path, const char *text) {
    long fd = sys3(SYS_OPEN, (long)path, 1, 0);
    if (fd < 0) { say("write: cannot open "); say(path); say("\n"); return; }
    long n = slen(text);
    if (sys3(SYS_WRITE, fd, (long)text, n) != n ||
        sys3(SYS_CLOSE, fd, 0, 0) != 0)
        say("write: failed (flush rejected?)\n");
    else
        say("written\n");
}

void _start(void) {
    say("sh: ring-3 shell ready - the kernel terminal owns the keys\n");
    say("    type 'sh' there to hand the keyboard over\n");

    for (;;) {
        long n = sys3(SYS_READ, 0, (long)lbuf, sizeof(lbuf));
        if (n <= 0)
            continue;
        /* split "cmd arg" in the mutable line buffer */
        char *cmd = lbuf;
        while (*cmd == ' ')
            cmd++;
        char *arg = cmd;
        while (*arg && *arg != ' ')
            arg++;
        if (*arg)
            *arg++ = 0;
        while (*arg == ' ')
            arg++;

        if (*cmd == 0) {
            /* empty line */
        } else if (scmp(cmd, "help") == 0) {
            say("commands: help echo write cat uptime probe\n");
        } else if (scmp(cmd, "echo") == 0) {
            say(arg); say("\n");
        } else if (scmp(cmd, "write") == 0) {
            char *p2 = arg;
            while (*p2 && *p2 != ' ')
                p2++;
            if (*p2)
                *p2++ = 0;
            cmd_write(arg, p2);
        } else if (scmp(cmd, "cat") == 0) {
            cmd_cat(arg);
        } else if (scmp(cmd, "uptime") == 0) {
            long ms = sys3(SYS_UPTIME, 0, 0, 0);
            char d[12];
            num2dec(d, ms / 1000);
            say("uptime: "); say(d); say("s\n");
        } else if (scmp(cmd, "probe") == 0) {
            sys3(SYS_EXIT, 77, 0, 0);      /* self-test probe */
            for (;;)
                ;
        } else {
            say("unknown command - try help\n");
        }
    }
}
