/* user/sh.c - the TavrixOS ring-3 shell, third userland program.
 *
 * Prints a banner, then blocks on SYS_READ(0) until the kernel
 * terminal hands the keyboard over ("sh" command). Runs entirely at
 * CPL 3: every keystroke arrives through the int 0x80 gate, every
 * file command goes through SYS_OPEN/READ/WRITE/CLOSE to TFSD.
 *
 * Commands: help, echo <text>, write <path> <text>, cat <path>,
 * uptime, format yes, parts / part resize|create|delete (the TDF
 * disk manager), probe (self-test exit). Unknown commands are
 * rejected politely. probe exits with 77 - the kernel test injects
 * that line through the stdin path and checks the exit code.
 */
#define SYS_WRITE  1
#define SYS_EXIT   2
#define SYS_UPTIME 3
#define SYS_OPEN   4
#define SYS_READ   5
#define SYS_CLOSE  6
#define SYS_FS_FORMAT 13
#define SYS_PARTCTL   14
#define SYS_FS_TRASH  15            /* op 1 trash / 2 restore / 3 purge */
#define SYS_FS_TRASH_LIST 16        /* rdi=buf rsi=cap -> count         */
#define SYS_USERS_ADMIN 17          /* op 1 add / 2 del / 3 passwd / 4 ls */

static long sys3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile ("int $0x80"
                      : "=a"(r)
                      : "a"(n), "D"(a), "S"(b), "d"(c)
                      : "memory", "rcx", "r11");
    return r;
}

/* 0.27.0: account management is an admin act - the shell asks the
   kernel session record through SYS_USERS_ADMIN(whoami) */
static int sh_is_admin(void) {
    long w = sys3(SYS_USERS_ADMIN, 5, 0, 0);
    return w >= 0 && (w & 0xff) == 0;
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

static void u32dec(char *dst, unsigned v) {   /* partition sizes      */
    char t[12];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int i = 0; i < n; i++)
        dst[i] = t[n - 1 - i];
    dst[n] = 0;
}

static unsigned pdec(const char *s) {        /* tiny parse of digits */
    unsigned v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10u + (unsigned)(*s++ - '0');
    return v;
}

static unsigned ld32(const char *p) {        /* LE u32 from a struct */
    const unsigned char *q = (const unsigned char *)p;
    return q[0] | (q[1] << 8) | (q[2] << 16) | ((unsigned)q[3] << 24);
}

/* next space-separated token, split in place (NULL at the end) */
static char *tok(char **p) {
    char *s = *p;
    while (*s == ' ')
        s++;
    if (!*s) { *p = s; return 0; }
    char *t = s;
    while (*s && *s != ' ')
        s++;
    if (*s)
        *s++ = 0;
    *p = s;
    return t;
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

/* ---- TDF disk management (the "Disk Management" of TavrixOS).
 * 0.20.4: multi-disk - 'disks' lists every disk + partitions, 'parts'
 * takes an optional disk index, and the part ops take an optional
 * trailing disk index (omit it = the boot disk, as before). ---- */

static void cmd_parts(unsigned dev) {
    char buf[12 * 32];
    long n = sys3(SYS_PARTCTL, 0, (long)buf, (long)dev);
    if (n <= 0) { say("parts: no TDF table on that disk\n"); return; }
    static const char *tn[6] = { "?", "boot", "krnl", "uarc", "tfs", "data" };
    char d[12];
    u32dec(d, dev);
    say("disk "); say(d); say("\n");
    say("idx type  start    size(LBA) flags label\n");
    for (long i = 0; i < n; i++) {
        const char *e = buf + i * 32;
        unsigned type = ld32(e), flags = ld32(e + 4);
        unsigned start = ld32(e + 8), size = ld32(e + 12);
        char d[12];
        u32dec(d, (unsigned)i);
        say(d); say("   ");
        say(tn[type < 6 ? type : 0]);
        for (int pad = slen(tn[type < 6 ? type : 0]); pad < 6; pad++)
            say(" ");
        u32dec(d, start);
        say(d);
        for (int pad = slen(d); pad < 9; pad++)
            say(" ");
        u32dec(d, size);
        say(d);
        for (int pad = slen(d); pad < 10; pad++)
            say(" ");
        say(flags & 1 ? "ro " : "rw ");
        say(e + 16);
        say("\n");
    }
}

static int alldigits(const char *s) {      /* a decimal token? */
    if (!s || !s[0])
        return 0;
    for (; *s; s++)
        if (*s < '0' || *s > '9')
            return 0;
    return 1;
}

static void cmd_disks(void) {
    char buf[4 * 32];
    long nd = sys3(SYS_PARTCTL, 4, (long)buf, (long)sizeof(buf));
    if (nd <= 0) { say("disks: kernel has no disk list\n"); return; }
    static const char *tn[6] = { "?", "boot", "krnl", "uarc", "tfs", "data" };
    for (long d = 0; d < nd; d++) {
        const char *e = buf + d * 32;
        char name[17];
        for (int i = 0; i < 16; i++)
            name[i] = e[i];
        name[16] = 0;
        unsigned lbas = ld32(e + 16), nparts = ld32(e + 20),
                 flags = ld32(e + 24);
        char c[12];
        u32dec(c, (unsigned)d);
        say("disk "); say(c); say(" "); say(name);
        say("  "); u32dec(c, lbas); say(c); say(" LBA(s)  ");
        if (!(flags & 1)) {
            say("no TDF table\n");
            continue;
        }
        u32dec(c, nparts); say(c); say(" part(s)\n");
        char pbuf[12 * 32];
        long n = sys3(SYS_PARTCTL, 0, (long)pbuf, d);
        for (long i = 0; i < n; i++) {
            const char *pe = pbuf + i * 32;
            unsigned type = ld32(pe), fl = ld32(pe + 4);
            unsigned start = ld32(pe + 8), size = ld32(pe + 12);
            say("  ");
            u32dec(c, (unsigned)i); say(c);
            for (int pad = slen(c); pad < 4; pad++)
                say(" ");
            say(tn[type < 6 ? type : 0]);
            for (int pad = slen(tn[type < 6 ? type : 0]); pad < 6; pad++)
                say(" ");
            u32dec(c, start); say(c);
            for (int pad = slen(c); pad < 9; pad++)
                say(" ");
            u32dec(c, size); say(c);
            for (int pad = slen(c); pad < 10; pad++)
                say(" ");
            say(fl & 1 ? "ro " : "rw ");
            say(pe + 16);
            say("\n");
        }
    }
}

static void part_req(long op, const char *label, unsigned size_lbas) {
    char req[20];
    for (int i = 0; i < 20; i++)
        req[i] = 0;
    for (int i = 0; label[i] && i < 15; i++)
        req[i] = label[i];
    req[16] = (char)size_lbas;
    req[17] = (char)(size_lbas >> 8);
    req[18] = (char)(size_lbas >> 16);
    req[19] = (char)(size_lbas >> 24);
    long r = sys3(SYS_PARTCTL, op, (long)req, (long)sizeof(req));
    if (r == 0)
        say("part: done (run 'parts' to see the table)\n");
    else
        say("part: rejected by the kernel\n");
}

/* ops 5..7 carry the disk index: label[16] + size u32 + dev u32 */
static void part_req_disk(long op, const char *label, unsigned size_lbas,
                          unsigned dev) {
    char req[24];
    for (int i = 0; i < 24; i++)
        req[i] = 0;
    for (int i = 0; label[i] && i < 15; i++)
        req[i] = label[i];
    req[16] = (char)size_lbas;
    req[17] = (char)(size_lbas >> 8);
    req[18] = (char)(size_lbas >> 16);
    req[19] = (char)(size_lbas >> 24);
    req[20] = (char)dev;
    req[21] = (char)(dev >> 8);
    req[22] = (char)(dev >> 16);
    req[23] = (char)(dev >> 24);
    long r = sys3(SYS_PARTCTL, op, (long)req, (long)sizeof(req));
    if (r == 0)
        say("part: done (run 'disks' to see the tables)\n");
    else
        say("part: rejected by the kernel\n");
}

static void cmd_part(char *args) {
    char *sub = tok(&args);
    if (!sub) {
        say("usage: parts [disk]\n"
            "       disks\n"
            "       part resize <label> <MiB> [disk]\n"
            "       part create <label> <MiB> [disk]\n"
            "       part delete <label> [disk]\n");
        return;
    }
    if (scmp(sub, "resize") == 0 || scmp(sub, "create") == 0) {
        char *lbl = tok(&args), *ms = tok(&args), *ds = tok(&args);
        if (!lbl || !ms) {
            say("usage: part "); say(sub);
            say(" <label> <MiB> [disk]\n");
            return;
        }
        unsigned mib = pdec(ms);
        if (mib == 0 || mib > 64) {
            say("part: size must be 1..64 MiB\n");
            return;
        }
        if (scmp(sub, "resize") == 0) {
            if (alldigits(ds))
                part_req_disk(7, lbl, mib * 2048u, pdec(ds));
            else
                part_req(1, lbl, mib * 2048u);
        } else if (alldigits(ds)) {
            part_req_disk(5, lbl, mib * 2048u, pdec(ds));
        } else {
            part_req(2, lbl, mib * 2048u);
        }
    } else if (scmp(sub, "delete") == 0) {
        char *lbl = tok(&args), *ds = tok(&args);
        if (!lbl) {
            say("usage: part delete <label> [disk]\n");
            return;
        }
        if (alldigits(ds))
            part_req_disk(6, lbl, 0, pdec(ds));
        else
            part_req(3, lbl, 0);
    } else {
        say("part: unknown sub-command - try 'part'\n");
    }
}

__attribute__((section(".text.first"))) void _start(void) {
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
            say("commands: help echo write cat uptime format parts disks part probe trash users\n");
        } else if (scmp(cmd, "trash") == 0) {
            /* 0.25.0 trash bin: ls / rm <file> / restore <name> / purge */
            char *sub = tok(&arg);
            if (scmp(sub, "ls") == 0) {
                char b[512];
                long n = sys3(SYS_FS_TRASH_LIST, (long)b, sizeof(b), 0);
                if (n <= 0)
                    say("trash: empty\n");
                else
                    say(b);
            } else if (scmp(sub, "rm") == 0 && *arg) {
                say(sys3(SYS_FS_TRASH, 1, (long)arg, 0) == 0
                    ? "trash: moved\n" : "trash: failed\n");
            } else if (scmp(sub, "restore") == 0 && *arg) {
                say(sys3(SYS_FS_TRASH, 2, (long)arg, 0) == 0
                    ? "trash: restored\n" : "trash: failed\n");
            } else if (scmp(sub, "purge") == 0) {
                say(sys3(SYS_FS_TRASH, 3, 0, 0) == 0
                    ? "trash: purged\n" : "trash: failed\n");
            } else {
                say("usage: trash ls | trash rm <file> | "
                    "trash restore <name> | trash purge\n");
            }
        } else if (scmp(cmd, "whoami") == 0) {
            long w = sys3(SYS_USERS_ADMIN, 5, 0, 0);
            if (w < 0)
                say("whoami: nobody signed in\n");
            else {
                char d[12];
                num2dec(d, (w >> 8) & 0xff);
                say("uid "); say(d);
                say((w & 0xff) == 0 ? " (admin)\n"
                    : (w & 0xff) == 1 ? " (standard)\n" : " (guest)\n");
            }
        } else if (scmp(cmd, "users") == 0) {
            char b[512];
            long n = sys3(SYS_USERS_ADMIN, 4, (long)b, sizeof(b));
            if (n <= 0)
                say("users: registry empty\n");
            else
                say(b);
        } else if (scmp(cmd, "useradd") == 0) {
            if (!sh_is_admin())
                say("useradd: admin session required\n");
            else {
            /* useradd <name> <admin|standard|guest> */
            char *nm = tok(&arg), *ty = tok(&arg);
            long t = scmp(ty, "admin") == 0 ? 0
                   : scmp(ty, "guest") == 0 ? 2 : 1;
            if (!*nm)
                say("usage: useradd <name> <admin|standard|guest>\n");
            else
                say(sys3(SYS_USERS_ADMIN, 1, (long)nm, t) == 0
                    ? "useradd: created\n" : "useradd: refused\n");
            }
        } else if (scmp(cmd, "userdel") == 0 && *arg) {
            if (!sh_is_admin())
                say("userdel: admin session required\n");
            else
                say(sys3(SYS_USERS_ADMIN, 2, (long)arg, 0) == 0
                    ? "userdel: deleted\n"
                    : "userdel: refused (owner/last admin)\n");
        } else if (scmp(cmd, "passwd") == 0) {
            /* passwd <name> <password> - guests can never get one */
            char *nm = tok(&arg), *pw = tok(&arg);
            if (!sh_is_admin())
                say("passwd: admin session required\n");
            else if (!*nm || !*pw)
                say("usage: passwd <name> <password>\n");
            else
                say(sys3(SYS_USERS_ADMIN, 3, (long)nm, (long)pw) == 0
                    ? "passwd: set (salted sha256)\n" : "passwd: failed\n");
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
        } else if (scmp(cmd, "format") == 0) {
            /* destructive - it only runs with the confirmation word */
            if (scmp(arg, "yes") != 0) {
                say("usage: format yes   (re-creates the filesystem, "
                    "all files are lost)\n");
            } else if (sys3(SYS_FS_FORMAT, 0, 0, 0) == 0) {
                say("format: fresh filesystem seeded (readme.txt, "
                    "demo.txt, docs/)\n");
            } else {
                say("format: failed\n");
            }
        } else if (scmp(cmd, "parts") == 0) {
            char *ds = tok(&arg);
            cmd_parts(alldigits(ds) ? pdec(ds) : 0u);
        } else if (scmp(cmd, "disks") == 0) {
            cmd_disks();
        } else if (scmp(cmd, "part") == 0) {
            cmd_part(arg);
        } else if (scmp(cmd, "probe") == 0) {
            sys3(SYS_EXIT, 77, 0, 0);      /* self-test probe */
            for (;;)
                ;
        } else {
            say("unknown command - try help\n");
        }
    }
}
