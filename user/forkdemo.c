/* user/forkdemo.c - fork/waitpid across private address spaces.
 *
 * The parent stamps a magic string into its own .bss buffer, forks,
 * and the child (fork() == 0, its own copy of every page) overwrites
 * the buffer with a different pattern. Both sides verify: the child
 * exits 42 after seeing ITS pattern; the parent waits, checks the
 * exit code is 42 and that ITS buffer still carries the parent magic.
 * Exit 0 = isolation held end to end; 43-46 = which check failed.
 */
#define SYS_WRITE   1
#define SYS_EXIT    2
#define SYS_GETPID  7
#define SYS_FORK    8
#define SYS_WAITPID 9

static long sys1(long n, long a) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r) : "a"(n), "D"(a)
                      : "memory", "rcx", "r11");
    return r;
}

static void out(const char *s, long n) {
    __asm__ volatile ("int $0x80"
                      : : "a"(SYS_WRITE), "D"(1), "S"(s), "d"(n)
                      : "memory", "rcx", "r11");
}

static void say(const char *s) {
    long n = 0;
    while (s[n])
        n++;
    out(s, n);
}

/* BUG-072: one write() per line - the three-piece "forkdemo: pid N"
 * print let a kernel line land between the pieces (the 0.22.0 log
 * showed "fok: pid 6" torn by a spawn message); kernel console lines
 * are atomic now, but pieces of ONE user line are only safe inside a
 * single write() call */
static long put(char *dst, long n, const char *s) {
    while (*s)
        dst[n++] = *s++;
    return n;
}

static char buf[16];

static void setbuf(const char *p) {
    for (int i = 0; i < 15; i++)
        buf[i] = p[i];
    buf[15] = 0;
}

static int cmpbuf(const char *p) {
    for (int i = 0; i < 15; i++)
        if (buf[i] != p[i])
            return 0;
    return 1;
}

static void num2dec(char *dst, long v) {   /* v < 100 for our uses */
    if (v >= 10) { dst[0] = (char)('0' + v / 10); dst[1] = (char)('0' + v % 10); dst[2] = 0; }
    else { dst[0] = (char)('0' + v); dst[1] = 0; }
}

static const char parent_magic[] = "PARENT-MAGIC-X";
static const char child_magic[]  = "CHILD-PATTERN-";

__attribute__((section(".text.first"))) void _start(void) {
    long pid = sys1(SYS_GETPID, 0);
    char d[12];
    num2dec(d, pid);
    char line[64];
    long n = put(line, 0, "forkdemo: pid ");
    n = put(line, n, d);
    n = put(line, n, " - stamping parent magic and forking\n");
    out(line, n);

    setbuf(parent_magic);
    long cpid = sys1(SYS_FORK, 0);

    if (cpid == 0) {
        /* child: private copy of every page - overwrite freely */
        setbuf(child_magic);
        if (!cmpbuf(child_magic))
            sys1(SYS_EXIT, 43);        /* child cannot see its write */
        sys1(SYS_EXIT, 42);            /* the code the parent waits for */
        for (;;)
            ;
    }
    if (cpid < 0)
        sys1(SYS_EXIT, 44);            /* fork failed */

    long code = sys1(SYS_WAITPID, cpid);
    if (code != 42)
        sys1(SYS_EXIT, 45);            /* wrong child exit code */

    if (!cmpbuf(parent_magic))
        sys1(SYS_EXIT, 46);            /* child corrupted our pages! */

    say("forkdemo: child exited 42, parent memory intact - isolation ok\n");
    sys1(SYS_EXIT, 0);
}
