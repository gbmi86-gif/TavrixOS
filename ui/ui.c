/* ui/ui.c - VGA text-mode boot splash + idle desktop dashboard.
 * The console logs go to serial while the UI owns the VGA screen:
 * the splash shows a logo + phased progress bar during boot, then the
 * desktop shows a live status panel (clock/uptime driven by a 1 Hz timer
 * callback) with light keyboard commands (h/s/t). CP437 box characters.
 */
#include "ui/ui.h"
#include "kernel/kernel.h"
#include "io/io.h"
#include "io/mouse.h"
#include "fs/store.h"
#include "drivers/driver.h"
#include "memory/heap.h"
#include "string.h"
#include "time/time.h"
#include "time/timer.h"
#include "memory/pmm.h"
#include "cpu/cpu.h"
#include "apic/apic.h"
#include "ui/ui_gfx.h"
#include "memory/vmm.h"
#include "memory/page.h"
#include "scheduler/scheduler.h"
#include "ipc/uuid.h"
#include "crypto/sha256.h"
#include "../user/syscall.h"
#include "../user/uload.h"

/* VGA text attributes: (bg << 4) | fg */
#define A_SPLASH_BG   0x17   /* blue bg, white fg            */
#define A_TITLE       0x1E   /* blue bg, yellow fg           */
#define A_SUB         0x1B   /* blue bg, bright cyan fg      */
#define A_PANEL       0x17
#define A_PANEL_ACC   0x1B
#define A_PANEL_KEY   0x1C   /* blue bg, bright red fg       */
#define A_BAR_FILL    0x1A   /* blue bg, bright green fg     */
#define A_BAR_EMPTY   0x18   /* blue bg, gray fg             */
#define A_GRAY        0x18
#define A_TOPBAR      0x30   /* cyan bg, black fg            */

/* CP437 box glyphs */
#define G_DBL_TL  '\xC9'   /* ╔ */
#define G_DBL_HZ  '\xCD'   /* ═ */
#define G_DBL_TR  '\xBB'   /* ╗ */
#define G_DBL_VT  '\xBA'   /* ║ */
#define G_DBL_BL  '\xC8'   /* ╚ */
#define G_DBL_BR  '\xBC'   /* ╝ */
#define G_BLOCK   '\xDB'   /* █ */
#define G_SHADE   '\xB0'   /* ░ */

#define COLS 80
#define ROWS 25

/* cell shadow: the text-mode mouse cursor restores the cell under it */
static uint8_t  u_attr[ROWS * COLS];
static char     u_ch[ROWS * COLS];

static void ui_cell(unsigned r, unsigned c, uint8_t attr, char ch) {
    if (r < ROWS && c < COLS) {
        u_attr[r * COLS + c] = attr;
        u_ch[r * COLS + c] = ch;
    }
    if (ui_gfx_active())
        gfx_cell(r, c, attr, ch);
    else
        vga_cell_at(r, c, attr, ch);
}

static void ui_fill_all(uint8_t attr) {
    if (ui_gfx_active())
        gfx_fill_all(attr);
    else
        vga_fill_all(attr);
}

static void ui_text(unsigned r, unsigned c, uint8_t attr, const char *s) {
    for (; *s; c++)
        ui_cell(r, c, attr, *s++);
}

static void ui_clear(unsigned r, unsigned c, unsigned len, uint8_t attr) {
    for (unsigned i = 0; i < len; i++)
        ui_cell(r, c + i, attr, ' ');
}

static unsigned ui_center(unsigned len) { return (COLS - len) / 2; }

/* tiny line builder (no printf path: the UI must not touch serial) */
static unsigned ui_app(char *b, unsigned off, unsigned cap, const char *s) {
    while (*s && off + 1 < cap)
        b[off++] = *s++;
    return off;
}

static unsigned ui_app_num(char *b, unsigned off, unsigned cap, uint64_t v) {
    char d[20];
    unsigned n = 0;
    if (v == 0)
        d[n++] = '0';
    while (v && n < sizeof(d))
        d[n++] = (char)('0' + (v % 10)), v /= 10;
    while (n && off + 1 < cap)
        b[off++] = d[--n];
    return off;
}

static void ui_box(unsigned r, unsigned c, unsigned h, unsigned w, uint8_t a) {
    ui_cell(r, c, a, G_DBL_TL);
    for (unsigned i = 1; i < w - 1; i++) {
        ui_cell(r, c + i, a, G_DBL_HZ);
        ui_cell(r + h - 1, c + i, a, G_DBL_HZ);
    }
    ui_cell(r, c + w - 1, a, G_DBL_TR);
    ui_cell(r + h - 1, c, a, G_DBL_BL);
    ui_cell(r + h - 1, c + w - 1, a, G_DBL_BR);
    for (unsigned i = 1; i < h - 1; i++) {
        ui_cell(r + i, c, a, G_DBL_VT);
        ui_cell(r + i, c + w - 1, a, G_DBL_VT);
        ui_clear(r + i, c + 1, w - 2, a);
    }
}

/* ---------------- splash ---------------- */

#define SPL_BOX_R 8
#define SPL_BOX_C 10
#define SPL_BOX_H 9
#define SPL_BOX_W 60
#define SPL_BAR_W 44

void ui_splash_init(void) {
    if (!ui_gfx_active())
        vga_cursor_hide();
    ui_fill_all(A_SPLASH_BG);

    static const char title[] = "T a v r i x O S";
    ui_text(3, ui_center(sizeof(title) - 1), A_TITLE, title);
    static const char sub[] = "the modular x86-64 kernel";
    ui_text(4, ui_center(sizeof(sub) - 1), A_SUB, sub);

    ui_box(SPL_BOX_R, SPL_BOX_C, SPL_BOX_H, SPL_BOX_W, A_PANEL);
    static const char booting[] = "TavrixOS " TAVRIX_VERSION " booting";
    ui_text(SPL_BOX_R + 2, SPL_BOX_C + 2, A_PANEL, booting);
    static const char logln[] = "console logs -> serial COM1 115200";
    ui_text(SPL_BOX_R + 6, SPL_BOX_C + 2, A_GRAY, logln);

    static const char foot[] = "(c) 2026 TavrixOS project - self-hosted tests at boot";
    ui_text(21, ui_center(sizeof(foot) - 1), A_GRAY, foot);

    ui_splash_progress(0, "starting...");
}

void ui_splash_progress(int pct, const char *label) {
    ui_clear(SPL_BOX_R + 4, SPL_BOX_C + 2, SPL_BOX_W - 4, A_PANEL);
    ui_text(SPL_BOX_R + 4, SPL_BOX_C + 2, A_PANEL, label);

    ui_clear(SPL_BOX_R + 6 - 1, SPL_BOX_C + 2, SPL_BOX_W - 4, A_PANEL);
    /* bar row (inside the box, above the log line) */
    unsigned br = SPL_BOX_R + 5;
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    unsigned fill = (unsigned)pct * SPL_BAR_W / 100;
    for (unsigned i = 0; i < SPL_BAR_W; i++)
        ui_cell(br, SPL_BOX_C + 2 + i, i < fill ? A_BAR_FILL : A_BAR_EMPTY,
                i < fill ? G_BLOCK : G_SHADE);
}

/* ---------------- desktop ---------------- */

static int d_pass, d_fail, d_skip;

/* ---------------- terminal pane (rows 18..22 out, row 23 input) -------- */
#define TERM_OUT_R 18
#define TERM_OUT_C 10
#define TERM_OUT_H 5
#define TERM_OUT_W 58
#define TERM_IN_R  23

static char     term_lines[TERM_OUT_H][TERM_OUT_W + 1];
static char     tbuf[48];
static unsigned tlen;
static bool     guess_active;
static unsigned guess_target, guess_tries;
static const char *prompt_str = "tavrix> ";

#define MEM_SCRATCH_VA 0xFFFFFFFF80200000ull   /* past the kernel image */

static void ui_term_print(const char *s) {
    for (unsigned i = 0; i < TERM_OUT_H - 1; i++)
        for (unsigned c = 0; c <= TERM_OUT_W; c++)
            term_lines[i][c] = term_lines[i + 1][c];
    unsigned i = 0;
    for (; s[i] && i < TERM_OUT_W; i++)
        term_lines[TERM_OUT_H - 1][i] = s[i];
    term_lines[TERM_OUT_H - 1][i] = 0;
    for (unsigned r = 0; r < TERM_OUT_H; r++) {
        ui_clear(TERM_OUT_R + r, TERM_OUT_C - 2, TERM_OUT_W + 4, 0x07);
        ui_text(TERM_OUT_R + r, TERM_OUT_C, 0x07, term_lines[r]);
    }
}

static void term_prompt(void) {
    ui_clear(TERM_IN_R, TERM_OUT_C - 2, TERM_OUT_W + 4, 0x07);
    unsigned plen = 0;
    while (prompt_str[plen])
        plen++;
    ui_text(TERM_IN_R, TERM_OUT_C, 0x0A, prompt_str);
    unsigned i = 0;
    for (; i < tlen; i++)
        ui_cell(TERM_IN_R, TERM_OUT_C + plen + i, 0x0F, tbuf[i]);
    ui_cell(TERM_IN_R, TERM_OUT_C + plen + tlen, 0x0F, '_');
}

static void term_separator(void) {
    for (unsigned c = 8; c < 72; c++)
        ui_cell(17, c, 0x08, G_DBL_HZ);
}

/* ---- tiny helpers for command output ---- */
static unsigned sh_app(char *b, unsigned off, unsigned cap, const char *t) {
    while (*t && off + 1 < cap)
        b[off++] = *t++;
    return off;
}

static unsigned sh_app_num(char *b, unsigned off, unsigned cap, uint64_t v) {
    char d[20];
    unsigned n = 0;
    if (v == 0)
        d[n++] = '0';
    while (v && n < sizeof(d))
        d[n++] = (char)('0' + (v % 10)), v /= 10;
    while (n && off + 1 < cap)
        b[off++] = d[--n];
    return off;
}

static unsigned sh_app_hex(char *b, unsigned off, unsigned cap,
                           const uint8_t *data, unsigned len) {
    static const char hx[] = "0123456789abcdef";
    for (unsigned i = 0; i < len && off + 2 < cap; i++) {
        b[off++] = hx[data[i] >> 4];
        b[off++] = hx[data[i] & 15];
    }
    return off;
}

static void cmd_status(void) {
    char l[80];
    unsigned off;
    const cpu_info_t *ci = cpu_info();
    off = sh_app(l, 0, sizeof(l), "cpu: ");
    off = sh_app(l, off, sizeof(l), ci->vendor);
    off = sh_app(l, off, sizeof(l), " family ");
    off = sh_app_num(l, off, sizeof(l), ci->family);
    off = sh_app(l, off, sizeof(l), " model ");
    off = sh_app_num(l, off, sizeof(l), ci->model);
    l[off] = 0;
    ui_term_print(l);
    uint64_t mib = pmm_free_frames() / 256u;
    off = sh_app(l, 0, sizeof(l), "memory free: ");
    off = sh_app_num(l, off, sizeof(l), mib);
    off = sh_app(l, off, sizeof(l), " MB");
    l[off] = 0;
    ui_term_print(l);
    if (apic_active()) {
        const apic_status_t *as = apic_status();
        off = sh_app(l, 0, sizeof(l), "timer: LAPIC ");
        off = sh_app_num(l, off, sizeof(l), as->lapic_timer_hz);
        off = sh_app(l, off, sizeof(l), " Hz");
    } else {
        off = sh_app(l, 0, sizeof(l), "timer: PIT 1000 Hz (LAPIC declined)");
    }
    l[off] = 0;
    ui_term_print(l);
    off = sh_app(l, 0, sizeof(l), "tests: ");
    off = sh_app_num(l, off, sizeof(l), (uint64_t)d_pass);
    off = sh_app(l, off, sizeof(l), " passed, ");
    off = sh_app_num(l, off, sizeof(l), (uint64_t)d_fail);
    off = sh_app(l, off, sizeof(l), " failed, ");
    off = sh_app_num(l, off, sizeof(l), (uint64_t)d_skip);
    off = sh_app(l, off, sizeof(l), " skipped");
    l[off] = 0;
    ui_term_print(l);
    off = sh_app(l, 0, sizeof(l), "uptime: ");
    off = sh_app_num(l, off, sizeof(l), timer_ms() / 1000);
    off = sh_app(l, off, sizeof(l), "s");
    l[off] = 0;
    ui_term_print(l);
}

static void cmd_ticks(void) {
    char l[80];
    unsigned off = sh_app(l, 0, sizeof(l), "irq0/ipi:");
    for (unsigned c = 0; c < 4; c++) {
        off = sh_app(l, off, sizeof(l), " c");
        off = sh_app_num(l, off, sizeof(l), c);
        off = sh_app(l, off, sizeof(l), "=");
        off = sh_app_num(l, off, sizeof(l), timer_irq0_count(c));
        off = sh_app(l, off, sizeof(l), "/");
        off = sh_app_num(l, off, sizeof(l), sched_ipi_count(c));
    }
    l[off] = 0;
    ui_term_print(l);
}

static void cmd_uuid(void) {
    uuid_t u;
    char str[UUID_STR_LEN + 1];
    uuid_generate(&u);
    uuid_to_str(&u, str);
    ui_term_print(str);
}

static void cmd_sha256(const char *arg) {
    char l[80];
    if (!*arg) {
        ui_term_print("usage: sha256 <text>");
        return;
    }
    uint8_t dig[32];
    sha256(arg, strlen(arg), dig);
    unsigned off = sh_app(l, 0, sizeof(l), "sha256: ");
    off = sh_app_hex(l, off, sizeof(l), dig, 32);
    l[off] = 0;
    ui_term_print(l);
}

static void cmd_mem(const char *arg) {
    char l[80];
    uint64_t addr = 0;
    const char *q = arg;
    if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X'))
        q += 2;
    bool any = false;
    for (; *q; q++) {
        unsigned v;
        if (*q >= '0' && *q <= '9')
            v = (unsigned)(*q - '0');
        else if (*q >= 'a' && *q <= 'f')
            v = (unsigned)(*q - 'a' + 10);
        else if (*q >= 'A' && *q <= 'F')
            v = (unsigned)(*q - 'A' + 10);
        else
            break;
        addr = (addr << 4) | v;
        any = true;
    }
    if (!any) {
        ui_term_print("usage: mem <hex-physical-address>");
        return;
    }
    uint64_t page = addr & ~0xFFFull;
    if (!vmm_map(MEM_SCRATCH_VA, page, PAGE_PRESENT | PAGE_WRITE)) {
        ui_term_print("mem: scratch map failed");
        return;
    }
    const uint8_t *src =
        (const uint8_t *)(uintptr_t)(MEM_SCRATCH_VA + (addr & 0xFFF));
    uint8_t row[16];
    for (unsigned i = 0; i < 16; i++)
        row[i] = src[i];
    vmm_unmap(MEM_SCRATCH_VA);

    unsigned off = sh_app(l, 0, sizeof(l), "mem[");
    off = sh_app_hex(l, off, sizeof(l), row, 8);
    off = sh_app(l, off, sizeof(l), " ");
    off = sh_app_hex(l, off, sizeof(l), row + 8, 8);
    l[off] = 0;
    ui_term_print(l);
    off = sh_app(l, 0, sizeof(l), "ascii: ");
    for (unsigned i = 0; i < 16 && off + 1 < sizeof(l); i++) {
        char c = (row[i] >= 32 && row[i] < 127) ? (char)row[i] : '.';
        l[off++] = c;
    }
    l[off] = 0;
    ui_term_print(l);
}

static void cmd_ls(const char *arg) {
    char l[80];
    const char *path = arg;
    static store_ent_t ents[32];
    unsigned n = 0;
    while (*path == ' ')
        path++;
    if (!store_list(path, ents, 32, &n)) {
        ui_term_print("ls: no such directory");
        return;
    }
    unsigned o = sh_app(l, 0, sizeof(l), "store: ");
    o = sh_app(l, o, sizeof(l), store_backend());
    o = sh_app(l, o, sizeof(l), ", ");
    o = sh_app_num(l, o, sizeof(l), n);
    o = sh_app(l, o, sizeof(l), " entr");
    o = sh_app(l, o, sizeof(l), n == 1 ? "y" : "ies");
    o = sh_app(l, o, sizeof(l), ", ");
    o = sh_app_num(l, o, sizeof(l), store_used_bytes());
    o = sh_app(l, o, sizeof(l), " B in files");
    l[o] = 0;
    ui_term_print(l);
    for (unsigned i = 0; i < n; i++) {
        o = sh_app(l, 0, sizeof(l), "  ");
        o = sh_app(l, o, sizeof(l), ents[i].name);
        if (ents[i].is_dir)
            o = sh_app(l, o, sizeof(l), "/");
        else {
            o = sh_app(l, o, sizeof(l), " (");
            o = sh_app_num(l, o, sizeof(l), ents[i].size);
            o = sh_app(l, o, sizeof(l), " B)");
        }
        l[o] = 0;
        ui_term_print(l);
    }
}

static void cmd_cat(const char *arg) {
    if (!*arg) {
        ui_term_print("usage: cat <file>");
        return;
    }
    uint32_t len;
    if (!store_size(arg, &len)) {
        char l[48 + STORE_PATH_MAX];
        unsigned o = sh_app(l, 0, sizeof(l), "cat: no such file '");
        o = sh_app(l, o, sizeof(l), arg);
        o = sh_app(l, o, sizeof(l), "'");
        l[o] = 0;
        ui_term_print(l);
        return;
    }
    if (len > 65536) {
        ui_term_print("cat: file too big for terminal view");
        return;
    }
    char *d = (char *)kmalloc(len + 1);
    if (!d) {
        ui_term_print("cat: out of memory");
        return;
    }
    if (!store_get(arg, d, len, &len)) {
        kfree(d);
        ui_term_print("cat: read failed");
        return;
    }
    char line[80];
    unsigned o = 0;
    for (uint32_t i = 0; i < len; i++) {
        char c = d[i];
        if (c == '\n') {
            line[o] = 0;
            ui_term_print(line);
            o = 0;
        } else if (o + 1 < sizeof(line)) {
            line[o++] = (c >= 32 && c < 127) ? c : '.';
        }
    }
    if (o) {
        line[o] = 0;
        ui_term_print(line);
    }
    kfree(d);
}

static void cmd_write(const char *arg) {
    char name[STORE_PATH_MAX];
    unsigned n = 0;
    const char *p = arg;
    while (*p && *p != ' ' && n + 1 < STORE_PATH_MAX)
        name[n++] = *p++;
    name[n] = 0;
    while (*p == ' ')
        p++;
    if (!n || !*p) {
        ui_term_print("usage: write <file> <text>");
        return;
    }
    if (!store_put(name, p, strlen(p))) {
        ui_term_print("write: failed (bad name / full)");
        return;
    }
    char l[24 + STORE_PATH_MAX];
    unsigned o = sh_app(l, 0, sizeof(l), "wrote ");
    o = sh_app_num(l, o, sizeof(l), strlen(p));
    o = sh_app(l, o, sizeof(l), " B -> ");
    o = sh_app(l, o, sizeof(l), name);
    o = sh_app(l, o, sizeof(l), store_disk() ? " (on disk)" : " (ram only)");
    l[o] = 0;
    ui_term_print(l);
}

static void cmd_rm(const char *arg) {
    char l[24 + STORE_PATH_MAX];
    unsigned o;
    if (!*arg) {
        ui_term_print("usage: rm <file>");
        return;
    }
    if (store_delete(arg)) {
        o = sh_app(l, 0, sizeof(l), "deleted '");
        o = sh_app(l, o, sizeof(l), arg);
        o = sh_app(l, o, sizeof(l), "'");
    } else {
        o = sh_app(l, 0, sizeof(l), "rm: no such file '");
        o = sh_app(l, o, sizeof(l), arg);
        o = sh_app(l, o, sizeof(l), "'");
    }
    l[o] = 0;
    ui_term_print(l);
}

static void cmd_mkdir(const char *arg) {
    if (!*arg) {
        ui_term_print("usage: mkdir <path>");
        return;
    }
    if (store_mkdir(arg))
        ui_term_print("created directory");
    else
        ui_term_print("mkdir: failed (exists? / needs disk store)");
}

static void cmd_rmdir(const char *arg) {
    if (!*arg) {
        ui_term_print("usage: rmdir <path>");
        return;
    }
    if (store_rmdir(arg))
        ui_term_print("removed directory");
    else
        ui_term_print("rmdir: failed (not empty? / not a dir?)");
}

static void cmd_drivers(void) {
    devtree_dump(ui_term_print);
}

static void cmd_mouse(void) {
    char l[80];
    if (!mouse_present()) {
        ui_term_print("mouse: no PS/2 aux device detected");
        return;
    }
    mouse_state_t st;
    mouse_get_state(&st);
    unsigned o = sh_app(l, 0, sizeof(l), "mouse: x=");
    o = sh_app_num(l, o, sizeof(l), (uint64_t)(st.x < 0 ? 0 : st.x));
    o = sh_app(l, o, sizeof(l), " y=");
    o = sh_app_num(l, o, sizeof(l), (uint64_t)(st.y < 0 ? 0 : st.y));
    l[o] = 0;
    ui_term_print(l);
    o = sh_app(l, 0, sizeof(l), "buttons: ");
    o = sh_app(l, o, sizeof(l), (st.buttons & 1) ? "L" : ".");
    o = sh_app(l, o, sizeof(l), (st.buttons & 2) ? "R" : ".");
    o = sh_app(l, o, sizeof(l), (st.buttons & 4) ? "M" : ".");
    o = sh_app(l, o, sizeof(l), "  packets: ");
    o = sh_app_num(l, o, sizeof(l), st.packets);
    o = sh_app(l, o, sizeof(l), "  resyncs: ");
    o = sh_app_num(l, o, sizeof(l), st.resyncs);
    l[o] = 0;
    ui_term_print(l);
    ui_term_print("drag the panel by its title bar; right-click = info box");
}

static void cmd_guess_start(void) {
    uuid_t u;
    uuid_generate(&u);
    guess_target = (unsigned)u.b[0] % 100u + 1u;
    guess_tries = 0;
    guess_active = true;
    prompt_str = "guess> ";
    ui_term_print("I picked a number 1..100 - type your guess");
    ui_term_print("(q = give up)");
}

/* returns true when the line was consumed by the guessing game */
static bool guess_line(char *line) {
    if (!guess_active)
        return false;
    if (line[0] == 'q' && !line[1]) {
        guess_active = false;
        prompt_str = "tavrix> ";
        char l[48];
        unsigned o = sh_app(l, 0, sizeof(l), "it was ");
        o = sh_app_num(l, o, sizeof(l), guess_target);
        o = sh_app(l, o, sizeof(l), " - back to the shell");
        l[o] = 0;
        ui_term_print(l);
        return true;
    }
    unsigned n = 0;
    bool any = false;
    for (const char *q = line; *q; q++) {
        if (*q < '0' || *q > '9') {
            ui_term_print("numbers only (or q to give up)");
            return true;
        }
        n = n * 10u + (unsigned)(*q - '0');
        any = true;
    }
    if (!any) {
        ui_term_print("type a number 1..100 (q quits)");
        return true;
    }
    guess_tries++;
    char l[56];
    unsigned o;
    if (n == guess_target) {
        guess_active = false;
        prompt_str = "tavrix> ";
        o = sh_app(l, 0, sizeof(l), "got it in ");
        o = sh_app_num(l, o, sizeof(l), guess_tries);
        o = sh_app(l, o, sizeof(l), guess_tries == 1 ? " try!" : " tries!");
        l[o] = 0;
        ui_term_print(l);
        return true;
    }
    o = sh_app(l, 0, sizeof(l), n < guess_target ? "higher" : "lower");
    o = sh_app(l, o, sizeof(l), " - try ");
    o = sh_app_num(l, o, sizeof(l), guess_tries + 1);
    l[o] = 0;
    ui_term_print(l);
    return true;
}

static void shell_exec(void) {
    char line[56];
    for (unsigned i = 0; i < tlen; i++)
        line[i] = tbuf[i];
    line[tlen] = 0;
    char echo[56 + 9];
    unsigned off = sh_app(echo, 0, sizeof(echo), prompt_str);
    off = sh_app(echo, off, sizeof(echo), line);
    echo[off] = 0;
    ui_term_print(echo);
    if (guess_line(line)) {
        tlen = 0;
        tbuf[0] = 0;
        return;
    }

    char *cmd = line;
    while (*cmd == ' ')
        cmd++;
    char *arg = cmd;
    while (*arg && *arg != ' ')
        arg++;
    if (*arg)
        *arg++ = 0;      /* split cmd/arg in our mutable copy */
    while (*arg == ' ')
        arg++;

    if (!*cmd) {
        /* empty enter: just a blank line */
    } else if (!strcmp(cmd, "help")) {
        ui_term_print("commands:");
        ui_term_print("  status           cpu/memory/timer/tests");
        ui_term_print("  ticks            irq0/ipi per core");
        ui_term_print("  uptime           seconds since boot");
        ui_term_print("  uuid             generate a uuid v4");
        ui_term_print("  sha256 <text>    hash a string");
        ui_term_print("  echo <text>      print text");
        ui_term_print("  mem <hex>        dump 16 bytes at phys addr");
        ui_term_print("  mouse            cursor state / packet counters");
        ui_term_print("  ls [path]        list a directory");
        ui_term_print("  cat <path>       print a file");
        ui_term_print("  write <p> <txt>  create/overwrite a file");
        ui_term_print("  mkdir <path>     create a directory");
        ui_term_print("  rmdir <path>     remove an empty directory");
        ui_term_print("  rm <path>        delete a file");
        ui_term_print("  guess            number guessing game");
        ui_term_print("  sh               spawn the ring-3 shell (keys go to it)");
        ui_term_print("  clear            clear the terminal");
    } else if (!strcmp(cmd, "status")) {
        cmd_status();
    } else if (!strcmp(cmd, "ticks")) {
        cmd_ticks();
    } else if (!strcmp(cmd, "uptime")) {
        char l[40];
        unsigned o = sh_app(l, 0, sizeof(l), "uptime: ");
        o = sh_app_num(l, o, sizeof(l), timer_ms() / 1000);
        o = sh_app(l, o, sizeof(l), "s");
        l[o] = 0;
        ui_term_print(l);
    } else if (!strcmp(cmd, "uuid")) {
        cmd_uuid();
    } else if (!strcmp(cmd, "sha256")) {
        cmd_sha256(arg);
    } else if (!strcmp(cmd, "echo")) {
        ui_term_print(arg);
    } else if (!strcmp(cmd, "mem")) {
        cmd_mem(arg);
    } else if (!strcmp(cmd, "mouse")) {
        cmd_mouse();
    } else if (!strcmp(cmd, "ls")) {
        cmd_ls(arg);
    } else if (!strcmp(cmd, "drivers")) {
        cmd_drivers();
    } else if (!strcmp(cmd, "mkdir")) {
        cmd_mkdir(arg);
    } else if (!strcmp(cmd, "rmdir")) {
        cmd_rmdir(arg);
    } else if (!strcmp(cmd, "cat")) {
        cmd_cat(arg);
    } else if (!strcmp(cmd, "write")) {
        cmd_write(arg);
    } else if (!strcmp(cmd, "rm")) {
        cmd_rm(arg);
    } else if (!strcmp(cmd, "sh")) {
        if (syscall_stdin_user_mode() || syscall_stdin_waiter()) {
            ui_term_print("a ring-3 shell is already attached");
        } else if (!uload_spawn("sh")) {
            ui_term_print("spawn failed - 'sh' missing from the archive?");
        } else {
            syscall_stdin_user_mode_set(1);
            ui_term_print("ring-3 shell owns the keyboard now");
        }
    } else if (!strcmp(cmd, "guess")) {
        cmd_guess_start();
    } else if (!strcmp(cmd, "clear")) {
        for (unsigned r = 0; r < TERM_OUT_H; r++) {
            term_lines[r][0] = 0;
            ui_clear(TERM_OUT_R + r, TERM_OUT_C - 2, TERM_OUT_W + 4, 0x07);
        }
    } else {
        char l[48 + 40];
        unsigned o = sh_app(l, 0, sizeof(l), "unknown command '");
        o = sh_app(l, o, sizeof(l), cmd);
        o = sh_app(l, o, sizeof(l), "' - try help");
        l[o] = 0;
        ui_term_print(l);
    }
    tlen = 0;
    tbuf[0] = 0;
}

#define DESK_BOX_R 3
#define DESK_BOX_C 8
#define DESK_BOX_H 14
#define DESK_BOX_W 64

/* the welcome panel is a draggable window: grab it anywhere on its
 * title row and move it; these are its live row/col origin */
static int panel_r = DESK_BOX_R, panel_c = DESK_BOX_C;

static void desktop_clock(void) {
    char buf[24];
    time_format(time_unix_boot() + timer_ms() / 1000, buf, sizeof(buf));
    /* buf = "yyyy-mm-dd hh:mm:ss" -> show the hh:mm:ss part top right */
    const char *tm = buf + 11;
    ui_text(0, COLS - 9, A_TOPBAR, tm);
}

static void desktop_uptime(void) {
    /* "uptime NNNNNs" sits left of the right-hand brand on the taskbar */
    static const char pre[] = "uptime ";
    unsigned c = COLS - 24;
    ui_text(ROWS - 1, c, A_TOPBAR, pre);
    char d[12];
    unsigned n = 0;
    uint64_t v = timer_ms() / 1000;
    if (v == 0)
        d[n++] = '0';
    while (v && n < 9) {
        d[n++] = (char)('0' + (v % 10));   /* least significant first */
        v /= 10;
    }
    char line[16];
    unsigned nd = 0;
    while (n)
        line[nd++] = d[--n];               /* reverse -> most significant first */
    line[nd++] = 's';
    line[nd] = 0;
    ui_text(ROWS - 1, c + sizeof(pre) - 1, A_TOPBAR, line);
    ui_clear(ROWS - 1, c + sizeof(pre) - 1 + nd,
             COLS - (c + sizeof(pre) - 1 + nd) - 14, A_TOPBAR);
}

static void desktop_panel(void) {
    ui_box(panel_r, panel_c, DESK_BOX_H, DESK_BOX_W, A_PANEL);
    static const char w[] = "Welcome to TavrixOS";
    ui_text(panel_r + 1, panel_c + (DESK_BOX_W - (sizeof(w) - 1)) / 2,
            A_TITLE, w);

    char line[72];
    unsigned off;
    const cpu_info_t *ci = cpu_info();
    off = ui_app(line, 0, sizeof(line), "cpu      : ");
    off = ui_app(line, off, sizeof(line), ci->vendor);
    off = ui_app(line, off, sizeof(line), " family ");
    off = ui_app_num(line, off, sizeof(line), ci->family);
    off = ui_app(line, off, sizeof(line), " model ");
    off = ui_app_num(line, off, sizeof(line), ci->model);
    line[off] = 0;
    ui_text(panel_r + 3, panel_c + 2, A_PANEL, line);
    /* memory line */
    uint64_t mib = pmm_free_frames() / 256u;   /* 4096 B / 1024 KiB = 4 frames */
    off = ui_app(line, 0, sizeof(line), "memory   : ");
    off = ui_app_num(line, off, sizeof(line), mib);
    off = ui_app(line, off, sizeof(line), " MB free");
    line[off] = 0;
    ui_text(panel_r + 4, panel_c + 2, A_PANEL, line);
    /* timer line */
    if (apic_active()) {
        const apic_status_t *as = apic_status();
        off = ui_app(line, 0, sizeof(line), "timer    : LAPIC ");
        off = ui_app_num(line, off, sizeof(line), as->lapic_timer_hz);
        off = ui_app(line, off, sizeof(line), " Hz (+ PIT 1000 Hz)");
    } else {
        off = ui_app(line, 0, sizeof(line),
                     "timer    : PIT 1000 Hz (LAPIC declined)");
    }
    line[off] = 0;
    ui_text(panel_r + 5, panel_c + 2, A_PANEL, line);
    /* tests line */
    off = ui_app(line, 0, sizeof(line), "self test: ");
    off = ui_app_num(line, off, sizeof(line), (uint64_t)d_pass);
    off = ui_app(line, off, sizeof(line), " passed, ");
    off = ui_app_num(line, off, sizeof(line), (uint64_t)d_fail);
    off = ui_app(line, off, sizeof(line), " failed, ");
    off = ui_app_num(line, off, sizeof(line), (uint64_t)d_skip);
    off = ui_app(line, off, sizeof(line), " skipped");
    line[off] = 0;
    ui_text(panel_r + 6, panel_c + 2,
            d_fail ? A_PANEL_KEY : A_PANEL_ACC, line);
    static const char ipc[] = "ipc      : pmitc pack/messenger/uuid/track ready";
    ui_text(panel_r + 7, panel_c + 2, A_PANEL, ipc);
    static const char cry[] = "crypto   : sha256/512 - hmac - ed25519 - crc32";
    ui_text(panel_r + 8, panel_c + 2, A_PANEL, cry);
    static const char con[] = "console  : serial COM1 115200 logs + keyboard";
    ui_text(panel_r + 9, panel_c + 2, A_PANEL, con);
    static const char keys[] = "keys     : terminal below - type help + enter";
    ui_text(panel_r + 11, panel_c + 2, A_PANEL_ACC, keys);
}

static void desktop_bars(void) {
    static const char brand[] = " TavrixOS " TAVRIX_VERSION " ";
    ui_text(0, 0, A_TOPBAR, brand);
    for (unsigned c = sizeof(brand) - 1; c < COLS; c++)
        ui_cell(0, c, A_TOPBAR, ' ');
    static const char state[] = " idle ";
    ui_text(ROWS - 1, 0, A_TOPBAR, state);
    for (unsigned c = sizeof(state) - 1; c < COLS; c++)
        ui_cell(ROWS - 1, c, A_TOPBAR, ' ');
    static const char rbrand[] = " TavrixOS " TAVRIX_VERSION " ";
    ui_text(ROWS - 1, COLS - (sizeof(rbrand) - 1), A_TOPBAR, rbrand);
    desktop_clock();
    desktop_uptime();
}

/* ---------------- mouse cursor + window interaction ---------------- */

static bool     mouse_on;          /* cursor active (desktop up + device) */
static uint8_t  mouse_prev_btn;
static bool     drag_on;           /* dragging the welcome panel          */
static int      drag_dr, drag_dc;  /* grab offset in rows/cols            */
static bool     popup_on;          /* right-click status popup            */
static bool     cur_text_valid;    /* text-mode cursor restore state      */
static unsigned cur_tr, cur_tc;
static uint8_t  cur_tattr;
static char     cur_tch;

static void desktop_popup(void) {
    mouse_state_t st;
    mouse_get_state(&st);
    ui_box(1, 1, 5, 18, 0x17);
    ui_text(1, 3, 0x1E, " mouse ");
    char l[24];
    unsigned o = ui_app(l, 0, sizeof(l), "x=");
    o = ui_app_num(l, o, sizeof(l), (uint64_t)st.x);
    o = ui_app(l, o, sizeof(l), " y=");
    o = ui_app_num(l, o, sizeof(l), (uint64_t)st.y);
    l[o] = 0;
    ui_text(2, 3, 0x1B, l);
    o = ui_app(l, 0, sizeof(l), "buttons: ");
    o = ui_app(l, o, sizeof(l), (st.buttons & 1) ? "L" : ".");
    o = ui_app(l, o, sizeof(l), (st.buttons & 2) ? "R" : ".");
    o = ui_app(l, o, sizeof(l), (st.buttons & 4) ? "M" : ".");
    l[o] = 0;
    ui_text(3, 3, 0x1B, l);
    o = ui_app(l, 0, sizeof(l), "packets: ");
    o = ui_app_num(l, o, sizeof(l), st.packets);
    l[o] = 0;
    ui_text(4, 3, 0x1B, l);
}

/* full repaint with the panel at its current origin (drag / popup erase) */
static void desktop_redraw_all(void) {
    ui_fill_all(0x07);
    desktop_bars();
    desktop_panel();
    term_separator();
    for (unsigned r = 0; r < TERM_OUT_H; r++)
        ui_text(TERM_OUT_R + r, TERM_OUT_C, 0x07, term_lines[r]);
    term_prompt();
    if (popup_on)
        desktop_popup();
}

/* text-mode cursor: one inverse diamond cell, restored from the shadow */
static void cursor_text_draw(unsigned r, unsigned c) {
    if (cur_text_valid) {
        ui_cell(cur_tr, cur_tc, cur_tattr, cur_tch);
        cur_text_valid = false;
    }
    if (r >= ROWS || c >= COLS)
        return;
    cur_tr = r;
    cur_tc = c;
    cur_tattr = u_attr[r * COLS + c];
    cur_tch = u_ch[r * COLS + c];
    ui_cell(r, c, 0x70, '\x04');
    cur_text_valid = true;
}

/* 16 ms tick: polls the driver state, processes button edges, drives the
 * panel drag + popup, and repaints the cursor on top of everything */
void ui_mouse_tick(void *arg) {
    (void)arg;
    if (!mouse_on)
        return;
    mouse_state_t st;
    mouse_get_state(&st);

    bool l_dn = (st.buttons & 1) && !(mouse_prev_btn & 1);
    bool l_up = !(st.buttons & 1) && (mouse_prev_btn & 1);
    bool r_dn = (st.buttons & 2) && !(mouse_prev_btn & 2);
    mouse_prev_btn = st.buttons;

    uint32_t gox, goy, gw, gh;
    if (ui_gfx_active())
        gfx_grid_geom(&gox, &goy, &gw, &gh);
    else {
        gox = 0;
        goy = 0;
        gw = COLS * 8;
        gh = ROWS * 16;
    }
    int px = st.x, py = st.y;
    if (px < (int)gox) px = (int)gox;
    if (py < (int)goy) py = (int)goy;
    if (px > (int)(gox + gw) - 1) px = (int)(gox + gw) - 1;
    if (py > (int)(goy + gh) - 1) py = (int)(goy + gh) - 1;
    int hit_c = (px - (int)gox) / 8;
    int hit_r = (py - (int)goy) / 16;

    if (l_dn && !drag_on && hit_r == panel_r + 1 &&
        hit_c >= panel_c + 1 && hit_c < panel_c + DESK_BOX_W - 1) {
        drag_on = true;
        drag_dr = panel_r - hit_r;
        drag_dc = panel_c - hit_c;
    }
    if (l_up && drag_on)
        drag_on = false;
    if (r_dn) {
        popup_on = !popup_on;
        if (!popup_on)
            desktop_redraw_all();      /* erase the popup cleanly       */
    }

    if (drag_on) {
        int nr = hit_r + drag_dr;
        int nc = hit_c + drag_dc;
        if (nr < 1)
            nr = 1;
        if (nr > (int)ROWS - (int)DESK_BOX_H - 1)
            nr = ROWS - DESK_BOX_H - 1;
        if (nc < 0)
            nc = 0;
        if (nc > (int)COLS - (int)DESK_BOX_W)
            nc = COLS - DESK_BOX_W;
        if (nr != panel_r || nc != panel_c) {
            panel_r = nr;
            panel_c = nc;
            desktop_redraw_all();
        }
    } else if (popup_on) {
        desktop_popup();               /* live counters                 */
    }

    if (ui_gfx_active())
        gfx_cursor_draw((uint32_t)px, (uint32_t)py);
    else
        cursor_text_draw((unsigned)hit_r, (unsigned)hit_c);
}

void ui_desktop_show(int pass, int fail, int skip) {
    d_pass = pass; d_fail = fail; d_skip = skip;
    tlen = 0;
    tbuf[0] = 0;
    panel_r = DESK_BOX_R;
    panel_c = DESK_BOX_C;
    drag_on = false;
    popup_on = false;
    cur_text_valid = false;
    if (!ui_gfx_active())
        vga_cursor_hide();
    ui_fill_all(0x07);
    desktop_bars();
    desktop_panel();
    term_separator();
    for (unsigned r = 0; r < TERM_OUT_H; r++)
        term_lines[r][0] = 0;
    ui_term_print("terminal ready - type help and press enter");
    term_prompt();
    mouse_on = mouse_present();
    mouse_prev_btn = 0;
}

void ui_desktop_key(char ch) {
    if (syscall_stdin_user_mode()) {
        syscall_stdin_push(ch);        /* keyboard belongs to ring 3  */
        return;
    }
    if (ch == '\b') {
        if (tlen) {
            tlen--;
            tbuf[tlen] = 0;
        }
    } else if (ch == '\n' || ch == '\r') {
        shell_exec();
    } else if (ch >= 32 && ch < 127) {
        if (tlen + 1 < sizeof(tbuf)) {
            tbuf[tlen++] = ch;
            tbuf[tlen] = 0;
        }
    } else {
        return;                /* ignore other control bytes */
    }
    term_prompt();
}

void ui_desktop_tick(void *arg) {
    (void)arg;
    desktop_clock();
    desktop_uptime();
}
