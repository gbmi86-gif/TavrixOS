/* user/fddemo.c - per-process fd tables + fork inheritance.
 *
 * The parent opens "shared.txt" (write) and forks. The child inherits
 * a private COPY of the fd table: it appends through the inherited fd
 * and opens+closes its own "child.txt". Both of the child's closes
 * must leave the PARENT's fd completely untouched. After waitpid(42),
 * the parent proves its inherited fd still works (append + close =
 * flush, whole-file put semantics: the last closer of a path owns its
 * content), then reopens "child.txt" to verify the child's flush.
 * Exit 0 = all held; 43-45 = which check failed.
 */
#define SYS_WRITE   1
#define SYS_EXIT    2
#define SYS_OPEN    4
#define SYS_READ    5
#define SYS_CLOSE   6
#define SYS_FORK    8
#define SYS_WAITPID 9

static long sys1(long n, long a) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r) : "a"(n), "D"(a)
                      : "memory", "rcx", "r11");
    return r;
}

static long sys3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "memory", "rcx", "r11");
    return r;
}

static void say(const char *s) {
    long n = 0;
    while (s[n])
        n++;
    sys3(SYS_WRITE, 1, (long)s, n);
}

static long wopen(const char *p) { return sys3(SYS_OPEN, (long)p, 1, 0); }
static long ropen(const char *p) { return sys3(SYS_OPEN, (long)p, 0, 0); }

static int contains(const char *hay, long n, const char *needle) {
    long m = 0;
    while (needle[m])
        m++;
    for (long i = 0; i + m <= n; i++) {
        long j = 0;
        while (j < m && hay[i + j] == needle[j])
            j++;
        if (j == m)
            return 1;
    }
    return 0;
}

static const char p1[] = "FROM-PARENT\n";
static const char ca[] = "CHILD-APPEND\n";
static const char ac[] = "AFTER-CHILD\n";
static const char fc[] = "FROM-CHILD\n";
static const char shared_path[] = "shared.txt";
static const char child_path[]  = "child.txt";
static char buf[256];

__attribute__((section(".text.first"))) void _start(void) {
    long fd = wopen(shared_path);
    if (fd < 0)
        sys1(SYS_EXIT, 43);
    sys3(SYS_WRITE, fd, (long)p1, sizeof(p1) - 1);
    say("fddemo: parent opened shared.txt, forking\n");

    long cpid = sys1(SYS_FORK, 0);
    if (cpid == 0) {
        /* child: inherited fd is a private COPY */
        sys3(SYS_WRITE, fd, (long)ca, sizeof(ca) - 1);
        long cfd = wopen(child_path);
        sys3(SYS_WRITE, cfd, (long)fc, sizeof(fc) - 1);
        sys1(SYS_CLOSE, cfd);            /* flush child.txt */
        sys1(SYS_CLOSE, fd);             /* child's close, parent's stays */
        sys1(SYS_EXIT, 42);
        for (;;)
            ;
    }
    if (cpid < 0)
        sys1(SYS_EXIT, 44);

    long code = sys1(SYS_WAITPID, cpid);
    if (code != 42)
        sys1(SYS_EXIT, 45);

    /* THE KEY CHECK: the child's close+exit must not invalidate our fd */
    if (sys3(SYS_WRITE, fd, (long)ac, sizeof(ac) - 1) != (long)(sizeof(ac) - 1))
        sys1(SYS_EXIT, 46);
    sys1(SYS_CLOSE, fd);                 /* flush shared.txt (parent copy) */

    long rfd = ropen(child_path);
    if (rfd < 0)
        sys1(SYS_EXIT, 47);
    long n = sys3(SYS_READ, rfd, (long)buf, (long)sizeof(buf));
    sys1(SYS_CLOSE, rfd);
    if (!contains(buf, n, fc))
        sys1(SYS_EXIT, 48);              /* child's own file lost */

    say("fddemo: parent fd survived child close; child.txt intact\n");
    sys1(SYS_EXIT, 0);
}
