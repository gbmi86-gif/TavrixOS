/* user/syscall.c - int 0x80 dispatcher: the ring 3 -> kernel boundary.
 *
 * The IDT gate for vector 0x80 is built with DPL=3, so only a CPL-3
 * entry works without #GP. Arguments arrive in rdi/rsi/rdx (SysV-ish,
 * mirrored by the userland stubs), results go back in rax. SYS_EXIT
 * kills the calling thread through the normal scheduler death path -
 * the interrupted user frame is simply never resumed.
 *
 * File layer: TFSD exposes whole-file put/get, so an fd wraps a 4 KiB
 * kernel buffer - read mode loads the file at SYS_OPEN and serves
 * cursor reads, write mode appends and flushes with tfsd_put at
 * SYS_CLOSE. fds are owned by the opening thread; another process
 * gets -1.
 */
#include "syscall.h"
#include "lbt.h"
#include "../memory/pmm.h"
#include "../process/process.h"
#include "../memory/page.h"
#include "../idt/idt.h"
#include "../gdt/gdt.h"
#include "../io/io.h"
#include "../scheduler/scheduler.h"
#include "../time/timer.h"
#include "../time/clock.h"
#include "../fs/tfsd.h"
#include "../fs/tdf.h"
#include "../fs/diskman.h"
#include "../fs/store.h"
#include "../users/user_accounts.h"
#include "../sessions/session.h"
#include "../crypto/sha256.h"
#include "../drivers/net_e1000.h"
#include "../memory/heap.h"
#include "../cpu/spinlock.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"
#include "../smp/smp.h"

static volatile long     g_exit_code   = -1;
static volatile int      g_exit_seen;
static volatile uint64_t g_last_user_cs;
static volatile uint64_t g_last_uptime;

/* exit registry: last exit code per process name (self-test evidence) */
#define EXIT_REG_MAX 16
static struct {
    char name[THREAD_NAME_MAX];
    long code;
    int  seen;
} g_exits[EXIT_REG_MAX];
static int g_exit_count;
static spinlock_t exitreg_lock;        /* BUG-027: record vs readers */

/* stdin: the ring-3 shell gets whole lines. The kernel terminal
 * routes keys here only while user mode is on (kernel "sh" command,
 * turned off again when the shell exits). SYS_READ(0) blocks by
 * sleeping in the gate - safe: the gate runs on the caller's kernel
 * stack, the same context that thread_sleep_ms assumes. */
#define STDIN_MAX 128
static char     g_sin[STDIN_MAX];      /* partial line being typed     */
static uint32_t g_sin_len;
static char     g_line[STDIN_MAX];     /* completed, unconsumed line   */
static uint32_t g_line_len;
static volatile int g_line_ready;
static volatile int g_stdin_waiting;
static volatile int g_stdin_user_mode;

/* producer/consumer handoff must be atomic on SMP: on 1 CPU the
 * volatile flags alone were enough, but a second core could observe
 * g_line_ready==1 while g_line/g_line_len were still stale and read
 * a truncated line. All users run in thread context (never inside an
 * IRQ), so a tiny test-and-set spinlock is safe here. */
static volatile unsigned char g_sin_lk;

static void stdin_lock(void) {
    while (__atomic_test_and_set(&g_sin_lk, __ATOMIC_ACQUIRE))
        ;
}

static void stdin_unlock(void) {
    __atomic_clear(&g_sin_lk, __ATOMIC_RELEASE);
}

void syscall_stdin_push(char ch) {
    if (ch == '\n' || ch == '\r') {
        console_write("\n", 1);       /* echo the enter               */
        stdin_lock();
        memcpy(g_line, g_sin, g_sin_len);
        g_line_len   = g_sin_len;
        g_sin_len    = 0;
        g_line_ready = 1;
        stdin_unlock();
        return;
    }
    if (ch == '\b') {
        stdin_lock();
        if (g_sin_len)
            g_sin_len--;
        stdin_unlock();
        console_write("\b", 1);
        return;
    }
    if (ch < 32 || ch > 126)
        return;
    if (g_sin_len + 1 < STDIN_MAX) {
        stdin_lock();
        g_sin[g_sin_len++] = ch;
        stdin_unlock();
        console_write(&ch, 1);         /* terminal-style echo          */
    }
}

void syscall_stdin_user_mode_set(int on) { g_stdin_user_mode = on; }
int  syscall_stdin_user_mode(void)    { return g_stdin_user_mode; }
int  syscall_stdin_waiter(void)       { return g_stdin_waiting; }

/* the fd table moved into process_t (0.10): fd = slot index + 3,
 * 0/1/2 reserved; each process owns UFILE_MAX private slots and fork
 * duplicates the whole table (process_dup_files) - BUG-021 */

/* single-address-space userland lives in its own VA window */
#define USER_VA_LO 0x0000000010000000ull
#define USER_VA_HI 0x0000000012000000ull

static bool user_mem_ok(uint64_t ptr, uint64_t len) {
    return ptr >= USER_VA_LO && len <= USER_VA_HI - ptr;
}

/* copy a printable NUL-terminated path out of user memory, bounded */
static bool copy_user_str(char *dst, uint64_t uptr, uint32_t max) {
    if (!user_mem_ok(uptr, 1))
        return false;
    for (uint32_t i = 0; i < max; i++) {
        char c = *(const char *)(uintptr_t)(uptr + i);
        dst[i] = c;
        if (!c)
            return i > 0;                  /* empty paths rejected */
        if (c < 32 || c > 126)
            return false;                  /* printable ASCII only */
    }
    return false;                          /* ran past the bound */
}

/* raw bounded copy out of user memory (disk-manager request structs) */
static bool copy_user_bytes(void *dst, uint64_t uptr, uint32_t len) {
    if (!user_mem_ok(uptr, len))
        return false;
    memcpy(dst, (const void *)(uintptr_t)uptr, len);
    return true;
}

static void record_exit(const char *name, long code) {
    uint64_t fl = spin_lock_irqsave(&exitreg_lock);
    for (int i = 0; i < g_exit_count; i++) {
        if (strncmp(g_exits[i].name, name, THREAD_NAME_MAX) == 0) {
            g_exits[i].code = code;
            g_exits[i].seen = 1;
            spin_unlock_irqrestore(&exitreg_lock, fl);
            return;
        }
    }
    if (g_exit_count < EXIT_REG_MAX) {
        strncpy(g_exits[g_exit_count].name, name, THREAD_NAME_MAX - 1);
        g_exits[g_exit_count].code = code;
        g_exits[g_exit_count].seen = 1;
        g_exit_count++;
    }
    spin_unlock_irqrestore(&exitreg_lock, fl);
}

static void syscall_handler(isr_frame_t *f) {
    if ((f->cs & 3) == 3)
        g_last_user_cs = f->cs;          /* CPL-3 evidence for the tests */
    tcb_t *cur = sched_current();
    /* BUG-073 probe: a CPL-3 syscall served while g_current points at
     * an idle TCB is THE desync - the ring-3 context on the CPU belongs
     * to a real task but the per-cpu current (and therefore TSS.rsp0,
     * armed by the last finish_switch) says idle. Log the moment with
     * the syscall number, before any exit path can muddy the picture. */
    if (cur == sched_idle() && (f->cs & 3) == 3)
        kprintf("[bug073] CPL-3 syscall %llu on idle-named current "
                "tid %u '%s' cpu %u\n", (unsigned long long)f->rax,
                (unsigned)cur->id, cur->name, (unsigned)smp_cpu_index());
    uint64_t tid = cur ? cur->id : 0;
    ufile_t *uf = (cur && cur->owner) ? cur->owner->files : 0;

    switch (f->rax) {
    case SYS_WRITE: {
        long r = -1;
        if (f->rdi == 1) {               /* console */
            uint64_t len = f->rdx > 4096 ? 4096 : f->rdx;
            if (len && user_mem_ok(f->rsi, len)) {
                console_write((const char *)(uintptr_t)f->rsi, len);
                r = (long)len;
            }
        } else {                         /* file append (fd >= 3) */
            int i = (int)f->rdi - 3;
            ufile_t *u = uf ? &uf[i] : 0;
            if (u && i >= 0 && i < UFILE_MAX && u->inuse && u->owner_tid == tid &&
                u->mode == 1 && f->rdx > 0 && f->rdx <= UFILE_CAP &&
                u->size + f->rdx <= UFILE_CAP && user_mem_ok(f->rsi, f->rdx)) {
                memcpy(u->data + u->size, (const void *)(uintptr_t)f->rsi,
                       f->rdx);
                u->size += (uint32_t)f->rdx;
                u->pos = u->size;
                r = (long)f->rdx;
            }
        }
        f->rax = (uint64_t)r;
        break;
    }
    case SYS_FORK: {
        /* duplicate the calling task into a fresh private address
         * space: copy every present user page through the copy
         * window, then build the child TCB from the live frame with
         * rax = 0. Parent returns the child pid. */
        process_t *par = cur ? cur->owner : 0;
        if (!par || !par->user_as || !par->pml4_phys) {
            f->rax = -1;
            break;
        }
        char cname[THREAD_NAME_MAX];
        strncpy(cname, par->name, THREAD_NAME_MAX - 2);
        cname[THREAD_NAME_MAX - 2] = '+';
        cname[THREAD_NAME_MAX - 1] = 0;
        process_t *cp = process_create_user(cname, par);
        if (!cp) {
            f->rax = -1;
            break;
        }
        bool ok = true;
        /* BUG-022: the whole copy runs with interrupts off - it flips
         * CR3 per page (page_map_into) and a preemption inside would
         * resume with the parent's CR3 while the code still believes
         * it is under the child's tables, routing PTE writes into the
         * wrong address space. ~a dozen pages: a few microseconds. */
        uint64_t irqfl = irq_save();
        for (uint64_t va = 0x10000000ull; va < 0x12000000ull; va += 4096) {
            uint64_t pa = page_get_phys(va);
            if (!pa)
                continue;              /* unmapped in the parent      */
            uint64_t fr = pmm_alloc();
            if (!fr) {
                ok = false;
                break;
            }
            /* BUG-024: the window leaf PTE is shared across address
             * spaces - serialize against page_new_pml4_user (and any
             * other window user) for the whole map/copy/unmap step */
            spin_lock(&page_window_lock);
            bool mapped = page_map(PAGE_COPY_VA, fr,
                                   PAGE_PRESENT | PAGE_WRITE);
            if (mapped) {
                memcpy((void *)(uintptr_t)PAGE_COPY_VA,
                       (const void *)(uintptr_t)va, 4096);
                page_unmap(PAGE_COPY_VA);
            }
            bool inok = mapped && page_map_into(cp->pml4_phys, va, fr,
                                   PAGE_PRESENT | PAGE_WRITE | PAGE_USER);
            spin_unlock(&page_window_lock);
            if (!inok) {
                pmm_free(fr);
                ok = false;
                break;
            }
        }
        irq_restore(irqfl);
        tcb_t *ct = ok ? thread_create_user_fork(cname, f) : 0;
        if (!ct) {
            process_kill(cp);
            f->rax = -1;
            break;
        }
        process_dup_files(cp, par, ct->id);   /* fd inheritance */
        process_attach_thread(cp, ct);
        thread_launch(ct);
        kprintf("[user] fork: pid %llu (as %x) -> child pid %llu (as %x)\n",
                (unsigned long long)par->id, (unsigned)par->pml4_phys,
                (unsigned long long)cp->id, (unsigned)cp->pml4_phys);
        f->rax = (long)cp->id;
        break;
    }
    case SYS_WAITPID: {
        process_t *par = cur ? cur->owner : 0;
        process_t *c = process_get_child((uint64_t)f->rdi, par);
        if (!c) {
            f->rax = -1;               /* not our child / no process  */
            break;
        }
        uint64_t dl = timer_ms() + 5000;
        while (!c->exited && timer_ms() < dl)
            thread_sleep_ms(5);        /* block the parent in-gate    */
        f->rax = c->exited ? c->exit_code : -2;
        break;
    }
    case SYS_GETPID:
        f->rax = (cur && cur->owner) ? (long)cur->owner->id : 0;
        break;
    case SYS_EXIT:
        /* 0.20.9: announce FIRST - the exit line in the log now precedes
           the file flush and AS teardown, so a wedge in either shows up
           as "exit line printed, then silence" and pins the culprit.
           BUG-073 probe: tid/cpu expose a stale g_current (an exit line
           naming "idle" while a real task exits means the per-cpu
           current pointer desynced from the actually-running context) */
        kprintf("[user] %s exited with code %u (tid %u cpu %u)\n",
                cur ? cur->name : "?", (unsigned)f->rdi,
                cur ? (unsigned)cur->id : 0, (unsigned)smp_cpu_index());
        g_exit_code = (long)f->rdi;
        g_exit_seen = 1;
        if (cur && cur->owner) {
            process_close_files(cur->owner);   /* flush open write files */
            process_exit(cur->owner, (long)f->rdi);
        }
        if (cur)
            record_exit(cur->name, (long)f->rdi);
        if (cur && strncmp(cur->name, "sh", THREAD_NAME_MAX) == 0 &&
            g_stdin_user_mode) {
            g_stdin_user_mode = 0;     /* keyboard back to the kernel  */
            kprintf("[user] keyboard handed back to the kernel terminal\n");
        }
        sched_die();                     /* never returns */
        for (;;)                         /* unreachable */
            ;
    case SYS_UPTIME:
        g_last_uptime = timer_ms();
        f->rax = g_last_uptime;
        break;
    case SYS_NET_INFO: {                   /* 0.20.0: NIC facts to ring 3 */
        /* 0.20.9 security gate: the 24-byte reply is written straight
           into ring-3 memory - without a window check a kernel-half
           pointer would hand kernel memory over to userland */
        if (!f->rdi || f->rsi < 24 || !user_mem_ok(f->rdi, 24)) {
            f->rax = -1;
            break;
        }
        uint8_t *u = (uint8_t *)f->rdi;
        net_gw_mac(u);                     /* 6 bytes gateway mac        */
        u[6] = 10; u[7] = 0; u[8] = 0; u[9] = 2;    /* gw  10.0.2.2      */
        u[10] = 10; u[11] = 0; u[12] = 2; u[13] = 15; /* me 10.0.2.15   */
        uint32_t tx = net_tx_count(), rx = net_rx_count();
        kprintf("[netinfo] gw=%02x%02x%02x%02x%02x%02x tx=%u rx=%u\n",
                u[0], u[1], u[2], u[3], u[4], u[5], tx, rx);
        u[16] = (uint8_t)tx; u[17] = (uint8_t)(tx >> 8);
        u[18] = (uint8_t)(tx >> 16); u[19] = (uint8_t)(tx >> 24);
        u[20] = (uint8_t)rx; u[21] = (uint8_t)(rx >> 8);
        u[22] = (uint8_t)(rx >> 16); u[23] = (uint8_t)(rx >> 24);
        f->rax = (long)net_gw_resolved();
        break;
    }
    case SYS_NET_PING:                     /* 0.20.0: one ARP roundtrip  */
        f->rax = net_gw_ping((uint32_t)f->rdi, (uint16_t)(f->rsi & 0xFFFF));
        break;
    case SYS_CLOCK:                        /* 0.18.0: ring-3 clock service */
        f->rax = (long)clock_now_ns();
        break;
    case SYS_FS_FORMAT:                    /* 0.20.1: explicit mkfs - the
                                              shell asks for it by name
                                              ("format yes"); mount never
                                              erases a disk on its own  */
        f->rax = store_format() ? 0 : -1;
        break;
    case SYS_FS_TRASH: {
        if (f->rdi == 1 && f->rsi) {       /* 0.27.0: same workspace rule
                                              for trashing files        */
            char tp[TFS_PATH_MAX];
            if (copy_user_str(tp, f->rsi, TFS_PATH_MAX - 1) &&
                !login_path_allowed(tp)) {
                kprintf("[fs] trash %s refused by session policy\n", tp);
                f->rax = -1;
                break;
            }
        }
        /* 0.25.0 trash bin: op 1 trash
                                              a file / 2 restore / 3 purge;
                                              the arg is ring-3 memory and
                                              goes through copy_user_str
                                              like every other path */
        long op = f->rdi;
        if (op != 1 && op != 2 && op != 3) {
            f->rax = -1;
            break;
        }
        char p[STORE_PATH_MAX];
        if (op != 3) {
            if (!copy_user_str(p, f->rsi, sizeof(p) - 1)) {
                f->rax = -1;
                break;
            }
        } else
            p[0] = 0;
        f->rax = op == 1 ? (store_trash(p) ? 0 : -1)
               : op == 2 ? (store_restore(p) ? 0 : -1)
                         : (store_trash_purge() ? 0 : -1);
        break;
    }
    case SYS_FS_TRASH_LIST: {              /* 0.25.0: one NUL-terminated
                                              name per line into the
                                              gated ring-3 buffer */
        if (!f->rdi || f->rsi < 2 || !user_mem_ok(f->rdi, (uint32_t)f->rsi)) {
            f->rax = -1;
            break;
        }
        store_ent_t ents[32];
        unsigned n = 0;
        if (!store_trash_list(ents, 32, &n)) {
            f->rax = -1;
            break;
        }
        uint8_t *u = (uint8_t *)(uintptr_t)f->rdi;
        uint32_t cap = (uint32_t)f->rsi, o = 0;
        for (unsigned i = 0; i < n; i++) {
            for (unsigned c = 0; ents[i].name[c]; c++)
                if (o + 2 < cap)
                    u[o++] = (uint8_t)ents[i].name[c];
            if (o + 2 < cap)
                u[o++] = '\n';
        }
        if (o < cap)
            u[o] = 0;
        f->rax = (long)n;
        break;
    }
    case SYS_USERS_ADMIN: {                /* 0.26.0: account registry
                                              admin - names and passwords
                                              go through copy_user_str,
                                              the list buffer is gated
                                              like SYS_FS_TRASH_LIST    */
        long op = f->rdi;
        if (op == 1) {                     /* create                     */
            char name[USER_NAME_MAX];
            if (!copy_user_str(name, f->rsi, sizeof(name) - 1)) {
                f->rax = -1;
                break;
            }
            f->rax = users_create(name, (user_type_t)f->rdx) > 0 ? 0 : -1;
            break;
        }
        if (op == 2) {                     /* delete by name             */
            char name[USER_NAME_MAX];
            if (!copy_user_str(name, f->rsi, sizeof(name) - 1)) {
                f->rax = -1;
                break;
            }
            const user_account_t *u = find_user_by_username(name);
            f->rax = u && users_delete(u->uid) ? 0 : -1;
            break;
        }
        if (op == 3) {                     /* set password               */
            char name[USER_NAME_MAX], pw[USER_PW_MAX + 1];
            if (!copy_user_str(name, f->rsi, sizeof(name) - 1) ||
                !copy_user_str(pw, f->rdx, sizeof(pw) - 1)) {
                f->rax = -1;
                break;
            }
            const user_account_t *u = find_user_by_username(name);
            f->rax = u && users_set_password(u->uid, pw) ? 0 : -1;
            break;
        }
        if (op == 4) {                     /* list                       */
            if (!f->rsi || f->rdx < 2 ||
                !user_mem_ok(f->rsi, (uint32_t)f->rdx)) {
                f->rax = -1;
                break;
            }
            const user_account_t *t = get_all_users_list();
            uint32_t n = user_count();
            uint8_t *u = (uint8_t *)(uintptr_t)f->rsi;
            uint32_t cap = (uint32_t)f->rdx, o = 0;
            for (uint32_t i = 0; i < n; i++) {
                char line[64];
                ksprintf(line, sizeof(line), "%u %s %s %s\n", t[i].uid,
                         t[i].username, user_type_str(t[i].type),
                         t[i].has_pw ? "pw" : "-");
                for (unsigned c = 0; line[c]; c++)
                    if (o + 2 < cap)
                        u[o++] = (uint8_t)line[c];
            }
            if (o < cap)
                u[o] = 0;
            f->rax = (long)n;
            break;
        }
        if (op == 5) {                     /* whoami: packed uid+type   */
            const login_t *ses = login_current();
            f->rax = ses ? (long)(((ses->uid & 0xff) << 8) |
                                  (unsigned)ses->type) : -1;
            break;
        }
        f->rax = -1;
        break;
    }
    case SYS_LBT: {                        /* 0.31.0: Linker Book sync */
        /* name/sym/buf are user pointers: they are copied or gated
           here, the loader only ever sees kernel-side copies */
        char kname[16], ksym[24];
        void *kbuf = 0;
        unsigned long cap = 0;
        kname[0] = ksym[0] = 0;
        if (f->rdi == 1) {
            if (!copy_user_str(kname, f->rsi, sizeof(kname) - 1)) {
                f->rax = -1;
                break;
            }
        } else if (f->rdi == 2) {
            if (!copy_user_str(ksym, f->rsi, sizeof(ksym) - 1)) {
                f->rax = -1;
                break;
            }
        } else if (f->rdi == 3) {
            cap = f->rdx;
            if (!f->rsi || !cap || cap > 1024 ||
                !user_mem_ok(f->rsi, cap)) {
                f->rax = -1;
                break;
            }
            kbuf = (void *)(uintptr_t)f->rsi;
        } else {
            f->rax = -1;
            break;
        }
        f->rax = lbt_syscall((long)f->rdi,
                             f->rdi == 1 ? kname : 0,
                             f->rdi == 2 ? ksym : 0,
                             kbuf, cap,
                             (cur && cur->owner) ? cur->owner : 0);
        break;
    }
    case SYS_PARTCTL: {                    /* 0.20.2: TDF disk manager   */
        long op = f->rdi;
        if (op == 0) {                     /* list: tdf_part_t entries;
                                              rdx = disk (0.20.4: default
                                              disk stays 0)              */
            unsigned dev = (unsigned)f->rdx;
            unsigned n = dev ? tdf_tab_parts(dev) : tdf_part_count();
            if (!f->rsi || !user_mem_ok(f->rsi, n * 32u)) {
                f->rax = -1;
                break;
            }
            uint8_t *u = (uint8_t *)(uintptr_t)f->rsi;
            for (unsigned i = 0; i < n; i++)
                memcpy(u + i * 32u,
                       dev ? tdf_tab_part(dev, i) : tdf_part(i), 32);
            f->rax = (long)n;
            break;
        }
        if (op == 1 || op == 2) {          /* resize mounted TFS / create */
            struct {
                char     label[16];
                uint32_t size_lbas;
            } req;
            if (!copy_user_bytes(&req, f->rsi, sizeof(req))) {
                f->rax = -1;
                break;
            }
            req.label[15] = 0;
            f->rax = (op == 1 ? tfsd_resize(req.label, req.size_lbas)
                              : tdf_create(req.label, req.size_lbas))
                         ? 0 : -1;
            break;
        }
        if (op == 3) {                     /* delete by label            */
            char label[17];
            if (!copy_user_bytes(label, f->rsi, 16)) {
                f->rax = -1;
                break;
            }
            label[16] = 0;
            f->rax = tdf_delete(label) ? 0 : -1;
            break;
        }
        if (op == 4) {                     /* 0.20.4: disk enumeration   */
            struct {
                char     name[16];
                uint32_t lbas;
                uint32_t nparts;
                uint32_t flags;        /* bit0 = valid TDF            */
                uint32_t rsvd;
            } out[4];
            unsigned nd = diskman_count();
            if (nd > 4)
                nd = 4;
            for (unsigned d = 0; d < nd; d++) {
                const char *nm = diskman_name(d);
                for (unsigned k = 0; k < 16; k++)
                    out[d].name[k] = nm && nm[k] ? nm[k] : 0;
                out[d].lbas   = diskman_lbas(d);
                out[d].nparts = tdf_tab_parts(d);
                out[d].flags  = diskman_has_tdf(d) ? 1u : 0u;
                out[d].rsvd   = 0;
            }
            if (!f->rsi || !user_mem_ok(f->rsi, nd * 32u)) {
                f->rax = -1;
                break;
            }
            memcpy((void *)(uintptr_t)f->rsi, out, nd * 32u);
            f->rax = (long)nd;
            break;
        }
        if (op >= 5 && op <= 7) {          /* 0.20.4: per-disk ops       */
            struct {
                char     label[16];
                uint32_t size_lbas;
                uint32_t dev;
            } req;
            if (!copy_user_bytes(&req, f->rsi, sizeof(req))) {
                f->rax = -1;
                break;
            }
            req.label[15] = 0;
            if (op == 5)
                f->rax = diskman_create(req.dev, req.label,
                                        req.size_lbas) ? 0 : -1;
            else if (op == 6)
                f->rax = diskman_delete(req.dev, req.label) ? 0 : -1;
            else
                f->rax = diskman_resize(req.dev, req.label,
                                        req.size_lbas) ? 0 : -1;
            break;
        }
        f->rax = -1;
        break;
    }
    case SYS_OPEN: {
        char path[TFS_PATH_MAX];
        long fd = -1;
        if (copy_user_str(path, f->rdi, TFS_PATH_MAX - 1) &&
            (f->rsi == 0 || f->rsi == 1)) {
            if (f->rsi == 1 && (!login_path_allowed(path) ||
                                !login_guest_can_create(path))) {
                /* 0.27.0: admin writes everywhere; local and guest
                   accounts only inside /users/<name>/, guests also
                   under the GUEST_MAX_FILES cap */
                kprintf("[fs] open %s mode 1 refused by session policy\n",
                        path);
                break;                     /* fd stays -1             */
            }
            if (!uf)
                break;
            for (int i = 0; i < UFILE_MAX && fd < 0; i++) {
                ufile_t *u = &uf[i];
                if (u->inuse)
                    continue;
                u->data = kmalloc(UFILE_CAP);
                if (!u->data)
                    break;
                memset(u->path, 0, sizeof(u->path));
                strncpy(u->path, path, strlen(path));
                u->mode  = (int)f->rsi;
                u->size  = 0;
                u->pos   = 0;
                u->owner_tid = tid;
                if (u->mode == 0) {      /* read: load the file now */
                    uint32_t n = 0;
                    if (!tfsd_get(u->path, u->data, UFILE_CAP, &n)) {
                        kfree(u->data);
                        u->data = 0;
                        break;           /* fd stays -1: not found */
                    }
                    u->size = n;
                }
                u->inuse = 1;
                fd = i + 3;
            }
        }
        f->rax = (uint64_t)fd;
        break;
    }
    case SYS_READ: {
        long r = -1;
        if (f->rdi == 0) {             /* stdin: block for a line      */
            g_stdin_waiting = 1;
            while (!g_line_ready)
                thread_sleep_ms(10);   /* yields in-gate; resumes here */
            stdin_lock();
            uint64_t n = g_line_len > f->rdx ? f->rdx : g_line_len;
            if (user_mem_ok(f->rsi, n))
                memcpy((void *)(uintptr_t)f->rsi, g_line, n);
            g_line_ready = 0;
            stdin_unlock();
            g_stdin_waiting = 0;
            f->rax = n;
            break;
        }
        int i = (int)f->rdi - 3;
        ufile_t *u = uf ? &uf[i] : 0;
        if (u && i >= 0 && i < UFILE_MAX && u->inuse && u->owner_tid == tid &&
            u->mode == 0 && user_mem_ok(f->rsi, f->rdx)) {
            uint64_t n = u->size - u->pos;
            if (n > f->rdx)
                n = f->rdx;
            memcpy((void *)(uintptr_t)f->rsi, u->data + u->pos, n);
            u->pos += (uint32_t)n;
            r = (long)n;
        }
        f->rax = (uint64_t)r;
        break;
    }
    case SYS_CLOSE: {
        long r = -1;
        int i = (int)f->rdi - 3;
        ufile_t *u = uf ? &uf[i] : 0;
        if (u && i >= 0 && i < UFILE_MAX && u->inuse && u->owner_tid == tid) {
            r = 0;
            if (u->mode == 1)
                r = tfsd_put(u->path, u->data, u->size) ? 0 : -1;
            kfree(u->data);
            u->data  = 0;
            u->inuse = 0;
        }
        f->rax = (uint64_t)r;
        break;
    }
    default:
        f->rax = (uint64_t)-1;
        break;
    }
}

void syscall_init(void) {
    idt_register_handler(0x80, syscall_handler);
}

long syscall_exit_code(void) { return g_exit_code; }
int  syscall_exit_seen(void) { return g_exit_seen; }

long syscall_exit_code_of(const char *name) {
    uint64_t fl = spin_lock_irqsave(&exitreg_lock);
    for (int i = 0; i < g_exit_count; i++)
        if (strncmp(g_exits[i].name, name, THREAD_NAME_MAX) == 0) {
            long c = g_exits[i].code;
            spin_unlock_irqrestore(&exitreg_lock, fl);
            return c;
        }
    spin_unlock_irqrestore(&exitreg_lock, fl);
    return -1;
}

int syscall_exit_seen_of(const char *name) {
    uint64_t fl = spin_lock_irqsave(&exitreg_lock);
    for (int i = 0; i < g_exit_count; i++)
        if (strncmp(g_exits[i].name, name, THREAD_NAME_MAX) == 0) {
            int s = g_exits[i].seen;
            spin_unlock_irqrestore(&exitreg_lock, fl);
            return s;
        }
    spin_unlock_irqrestore(&exitreg_lock, fl);
    return 0;
}

uint64_t syscall_last_user_cs(void) { return g_last_user_cs; }
uint64_t syscall_last_uptime(void) { return g_last_uptime; }
