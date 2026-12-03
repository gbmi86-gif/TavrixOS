/* gem/gem.c - TavrixOS "Gem" graphical environment v2 (interactive).
 *
 * Pixel-level desktop over the bochs dispi LFB: wallpaper themes, top
 * status bar, welcome window with live system values, notes window,
 * taskbar with WORKING buttons, a real PS/2 mouse pointer with click
 * routing, and a built-in Gem shell window fed from the kernel
 * keyboard (SPSC key queue: the main thread produces, the gem thread
 * consumes and draws - no shared-state races).
 *
 * The functional console stays on serial COM1; ESC hands the screen
 * back to the text dashboard.
 */
#include "gem.h"
#include "../kernel/power/power.h"
#include "../video/video.h"
#include "../io/io.h"
#include "../io/mouse.h"
#include "../drivers/driver.h"
#include "../scheduler/scheduler.h"
#include "../smp/smp.h"
#include "../memory/pmm.h"
#include "../memory/heap.h"
#include "../cpu/cpu.h"
#include "../time/time.h"
#include "../time/timer.h"
#include "../threads/threads.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"
#include "../kernel/kernel.h"
#include "../kernel/tests.h"

#include <stddef.h>

/* ---- palette ---- */
static uint32_t col_bar_bg, col_bar_fg;
static uint32_t col_win_bg, col_win_border, col_title_a, col_title_b;
static uint32_t col_text, col_dim, col_task_bg, col_btn_bg, col_btn_border;
static uint32_t col_accent, col_cursor, col_cursor_line;
static uint32_t col_menu_power;            /* tint for the destructive rows */
static uint32_t col_menu_hover;            /* hovered row strip             */

/* three wallpaper themes: navy/teal, purple night, forest */
static uint32_t th_wall_a[3], th_wall_b[3];
static int theme;

/* live-region coordinates (the refresh thread redraws these) */
static uint32_t r_top_x, r_top_y;          /* top bar right text        */
static uint32_t r_stats_x, r_stats_y;      /* welcome window smp line   */
static uint32_t r_clock_x, r_clock_y;      /* taskbar clock             */
static uint32_t r_up_x, r_up_y;            /* taskbar uptime            */

static bool gem_ready;
static bool gem_mouse_listener_set;

/* ---- taskbar button geometry (draw + hit-test share these) ---- */
#define BTN_H 24
#define BTN_Y()  (video_height() - 36 + 6)

/* ---- start menu (popup panel above the taskbar, gem thread only) ----
 * The power items route into kernel/power (power_reboot / shutdown):
 * the shutdown callbacks run, the FACP/CF9/8042 chains fire and the
 * calls never return - same paths the shell commands use, now one
 * click away. No halt item: mainstream systems never offer halt on
 * their power menus, so the shell command stays the only way to reach
 * it. Menu state lives here; open/close are INCREMENTAL (rect snapshot
 * restore) - a full repaint per click froze the pointer long enough
 * under TCG that it visibly jumped, which is what the wallpaper cache
 * and this popup path fix. */
#define MENU_X      8
#define MENU_W      208
#define MENU_ROW_H  26
#define MENU_TOP_PAD 8
enum { MI_SHELL, MI_TESTS, MI_ABOUT, MI_THEME, MI_SEP,
       MI_REBOOT, MI_SHUTDOWN, MI_COUNT };
static const char *menu_labels[MI_COUNT] = {
    "Gem shell", "Self tests", "About TavrixOS", "Wallpaper theme", "",
    "Restart", "Shut down",
};
static bool menu_open;
#define MENU_H   (MENU_TOP_PAD + MI_COUNT * MENU_ROW_H + 26)
#define MENU_Y() (video_height() - 36 - MENU_H)

/* ---- windows ----
 * z-order follows the gui prototype's window-manager pattern: every
 * open window has a z rank, clicks raise the window under the tip to
 * ++z_top, and the desktop paints them lowest-z first (ties keep the
 * creation order). */
enum { WIN_SHELL, WIN_TESTS, WIN_ABOUT, WIN_COUNT };
typedef struct {
    bool     open;
    uint32_t x, y, w, h;
    uint32_t z;
    const char *title;
} gwin_t;
static gwin_t wins[WIN_COUNT] = {
    { false, 300, 170, 480, 360, 0, "Gem shell"          },
    { false, 330, 210, 430, 290, 0, "Self test results"  },
    { false, 350, 240, 400, 250, 0, "About TavrixOS"     },
};
static uint32_t z_top = 1;                 /* any z < 1 can be raised   */

/* stable draw order of the open windows, lowest z first */
static int win_draw_order(int out[WIN_COUNT]) {
    int n = 0;
    for (int i = 0; i < WIN_COUNT; i++)
        if (wins[i].open)
            out[n++] = i;
    for (int a = 1; a < n; a++) {          /* insertion sort by z       */
        int w = out[a], b = a - 1;
        while (b >= 0 && wins[out[b]].z > wins[w].z)
            out[b + 1] = out[b], b--;
        out[b + 1] = w;
    }
    return n;
}

/* topmost open window whose rect covers a screen point (-1 = none) */
static int win_topmost_at(uint32_t cx, uint32_t cy) {
    int best = -1;
    for (int i = 0; i < WIN_COUNT; i++) {
        const gwin_t *g = &wins[i];
        if (!g->open)
            continue;
        if (cx >= g->x && cx < g->x + g->w &&
            cy >= g->y && cy < g->y + g->h)
            if (best < 0 || wins[i].z > wins[best].z ||
                (wins[i].z == wins[best].z && i > best))
                best = i;
    }
    return best;
}

/* taskbar toggle: opening a window brings it to the top */
static void gem_desktop_repaint(void);     /* defined below             */
static void draw_shell(void);
static void win_toggle(int i) {
    gwin_t *g = &wins[i];
    g->open = !g->open;
    if (g->open)
        g->z = ++z_top;
    gem_desktop_repaint();
}

/* ---- start menu internals ---- */
static bool start_btn_hit(uint32_t cx, uint32_t cy) {
    return cx >= 8 && cx < 104 && cy >= BTN_Y() && cy < BTN_Y() + BTN_H;
}

/* row under a point while the menu is open (-1 = none/outside). The
 * unsigned arithmetic deliberately catches negative offsets: a point
 * above the padded top wraps to a huge row and reports -1. */
static int menu_item_at(uint32_t cx, uint32_t cy) {
    if (!menu_open)
        return -1;
    if (cx < MENU_X || cx >= MENU_X + MENU_W)
        return -1;
    if (cy < MENU_Y() || cy >= video_height() - 36)
        return -1;
    uint32_t row = (cy - MENU_Y() - MENU_TOP_PAD) / MENU_ROW_H;
    if (row >= MI_COUNT || row == MI_SEP)
        return -1;
    return (int)row;
}

static void menu_action(int item) {
    switch (item) {
    case MI_SHELL:    win_toggle(WIN_SHELL); break;
    case MI_TESTS:    win_toggle(WIN_TESTS); break;
    case MI_ABOUT:    win_toggle(WIN_ABOUT); break;
    case MI_THEME:    theme = (theme + 1) % 3;
                      kprintf("[gem] theme -> %d\n", theme);
                      gem_desktop_repaint();
                      break;
    case MI_REBOOT:   kprintf("[gem] menu: restart requested\n");
                      power_reboot();      /* never returns             */
                      break;
    case MI_SHUTDOWN: kprintf("[gem] menu: shutdown requested\n");
                      power_shutdown();    /* never returns             */
                      break;
    }
}

/* hovered row (the start menu prototype's selected_index pattern):
 * -1 while closed or off-panel, refreshed from the live pointer */
static int menu_hover_row;

/* incremental open/close. OPEN captures the panel rect and draws the
 * popup on top; CLOSE memcpies the capture back. ~180 KB of row-copies
 * instead of a full wallpaper+glyph repaint - the pointer never
 * freezes, which is exactly what made the old full-repaint path feel
 * jumpy. Safe because nothing else writes this rect while the menu is
 * open: the press router swallows every click, drags cannot start, and
 * the per-second clock redraw stays inside the taskbar strip. */
static uint32_t *menu_snap;
static bool      menu_snap_valid;      /* false after any full repaint:
                                        * the capture then shows the OLD
                                        * wallpaper, so closing falls back
                                        * to a repaint instead of baking
                                        * a stale patch into the screen  */
static void cursor_erase(void);        /* defined with the sprite below  */
static void cursor_paint(void);
static void draw_menu(void);

static void menu_open_draw(void) {
    uint32_t y = MENU_Y();
    uint32_t pw = video_pitch() / 4;
    if (!menu_snap) {                      /* no heap: slow but correct  */
        gem_desktop_repaint();
        return;
    }
    cursor_erase();
    for (uint32_t r = 0; r < MENU_H && y + r < video_height(); r++)
        memcpy(menu_snap + r * MENU_W,
               video_fb() + (y + r) * pw + MENU_X, MENU_W * 4);
    menu_snap_valid = true;
    menu_hover_row = -1;
    draw_menu();
    cursor_paint();
}

static void menu_close_draw(void) {
    uint32_t y = MENU_Y();
    uint32_t pw = video_pitch() / 4;
    if (!menu_snap || !menu_snap_valid) {
        gem_desktop_repaint();
        return;
    }
    cursor_erase();
    for (uint32_t r = 0; r < MENU_H && y + r < video_height(); r++)
        memcpy(video_fb() + (y + r) * pw + MENU_X,
               menu_snap + r * MENU_W, MENU_W * 4);
    menu_snap_valid = false;
    menu_hover_row = -1;
    cursor_paint();
}

/* popup redraw for pointer movement while the menu is open - lives
 * below the sprite code because it reads the live pointer position */

static void draw_menu(void) {
    if (!menu_open)
        return;
    uint32_t x = MENU_X, y = MENU_Y();
    gfx_rect(x, y, MENU_W, MENU_H, col_win_bg);
    gfx_frame(x, y, MENU_W, MENU_H, col_win_bg, col_win_border);
    for (int i = 0; i < MI_COUNT; i++) {
        uint32_t iy = y + MENU_TOP_PAD + i * MENU_ROW_H;
        if (i == MI_SEP) {
            gfx_rect(x + 10, iy + MENU_ROW_H / 2, MENU_W - 20, 1,
                     col_win_border);
            continue;
        }
        if (i == menu_hover_row)
            gfx_rect(x + 2, iy, MENU_W - 4, MENU_ROW_H, col_menu_hover);
        gfx_text(x + 14, iy + 5, menu_labels[i],
                 i >= MI_REBOOT ? col_menu_power : col_text);
    }
    gfx_text(x + 14, y + MENU_H - 22, "click outside closes", col_dim);
}

/* ---- window dragging (title-bar grab) ----
 * The press edge routes through gem_press: a grab on an open window's
 * title strip starts a drag, the gem thread follows the pointer with
 * full desktop repaints (proven z-order) until the button is released
 * (live button bits come from mouse_get_state). */
#define TITLE_H 30                 /* gradient strip height in window() */
static bool dragging;
static int  drag_win;
static uint32_t drag_offx, drag_offy;

/* BUG-035: a dragged window can sit on top of the live lines (top-bar
 * status, welcome stats). Painting them blindly would bleed the text
 * over the window - the full repaint path already handles occlusion,
 * but the per-second redraws must skip any line whose rect is (even
 * partly) covered by an open window. */
static bool win_over(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    for (int i = 0; i < WIN_COUNT; i++) {
        const gwin_t *g = &wins[i];
        if (!g->open)
            continue;
        if (x < g->x + g->w && g->x < x + w &&
            y < g->y + g->h && g->y < y + h)
            return true;
    }
    return false;
}

/* ---- shell state (SPSC: main thread produces keys, gem thread eats) */
#define SH_LINES 10                 /* output ring                   */
#define SH_LLEN  56
#define SH_LINE  44                 /* input buffer capacity         */
static char         sh_out[SH_LINES][SH_LLEN];
static uint32_t     sh_head, sh_count;         /* ring                */
static char         sh_line[SH_LINE + 1];
static uint32_t     sh_len;
static volatile uint32_t key_head, key_tail;   /* SPSC key queue      */
static char         key_q[64];

/* ---- mouse pointer (arrow, 14x16 box, snapshot/restore) ----
 * BUG-033: the erase must happen at the position the sprite was drawn
 * at (cur_dx/cur_dy), never at the live coordinates. The IRQ moves the
 * cursor between paint and erase (the gem thread sleeps between them);
 * restoring at the live spot stamped a permanent arrow trail along the
 * pointer's whole path - exactly the ghosts on the user's screenshot. */
static const char *cur_sprite[16] = {
    "X             ",
    "XX            ",
    "XWX           ",
    "XWWX          ",
    "XWWWX         ",
    "XWWWWX        ",
    "XWWWWWX       ",
    "XWWWWWWX      ",
    "XWWWWWWWX     ",
    "XWWWWWWWWX    ",
    "XWWWWWWWWWX   ",
    "XWWWWXXXXXX   ",
    "XWXWWX        ",
    "XX XWWX       ",
    "    XWWX      ",
    "     XX       ",
};
#define CUR_W 14
#define CUR_H 16

static uint32_t cur_x, cur_y;              /* live position (IRQ-owned)  */
static uint32_t cur_dx, cur_dy;            /* position the sprite is at  */
static volatile bool cur_moved;
static volatile bool click_pending;        /* left-button press edge     */
static volatile uint32_t click_x, click_y;
static uint8_t prev_buttons;
static bool cur_drawn;
static uint32_t snap[CUR_H][CUR_W];

/* BUG-037: full-screen copy taken at drag grab. During the drag every
 * step restores only the old-vs-new union rectangle from this copy
 * (plain memcpy) and redraws just the dragged window - a full desktop
 * glyph repaint per 25ms tick was slow enough under TCG to freeze the
 * pointer mid-drag (the user-visible stutter). */
static uint32_t *snap_screen;
static uint32_t  snap_w, snap_h;
static uint32_t  paint_lag_peak;
static volatile uint32_t evt_ms;       /* BUG-038: timestamp stamped by
                                        * the listener itself, so the
                                        * storm measures injection->paint
                                        * of ITS packets - the old probe
                                        * read mouse.last_pkt_ms, which
                                        * only real PS/2 packets update;
                                        * on the user's 2-cpu boot a
                                        * stale boot-time timestamp
                                        * reported a bogus 19.5s lag */

/* IRQ context: PS/2 deltas -> absolute pixels + click edges. Only
 * aligned stores here; the gem thread does all drawing. Signed math
 * with clamping: the old unsigned wrap threw the pointer to the far
 * edge instead of stopping it at the left/top border. */
static void gem_mouse_irq(const mouse_event_t *ev) {
    evt_ms = (uint32_t)timer_ms();     /* packet arrival, IRQ context  */
    if (!gem_ready)
        return;
    int nx = (int)cur_x + ev->dx;
    int ny = (int)cur_y - ev->dy;          /* PS/2 dy>0 = up            */
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx >= (int)video_width())  nx = (int)video_width() - 1;
    if (ny >= (int)video_height()) ny = (int)video_height() - 1;
    cur_x = (uint32_t)nx;
    cur_y = (uint32_t)ny;
    uint8_t b = ev->flags & 7;
    if ((b & 1) && !(prev_buttons & 1)) {  /* left button press edge    */
        click_x = cur_x;                   /* the hotspot is the arrow  */
        click_y = cur_y;                   /* tip at the sprite origin  */
        click_pending = true;
    }
    prev_buttons = b;
    cur_moved = true;
}

/* ---- key queue (main thread producer) ---- */
void gem_key(char ch) {
    if (!gem_ready)
        return;
    uint32_t h = key_head;
    if (h - key_tail >= sizeof(key_q))
        return;                            /* queue full: drop          */
    key_q[h & (sizeof(key_q) - 1)] = ch;
    key_head = h + 1;
}

/* erase: restore the background at the position the sprite was drawn
 * at - independent of where the cursor is NOW. */
static void cursor_erase(void) {
    if (!cur_drawn)
        return;
    for (uint32_t r = 0; r < CUR_H; r++) {
        uint32_t py = cur_dy + r;
        if (py >= video_height())
            break;
        uint32_t *row = video_fb() + py * (video_pitch() / 4) + cur_dx;
        for (uint32_t c = 0; c < CUR_W; c++)
            if (cur_dx + c < video_width())
                row[c] = snap[r][c];
    }
    cur_drawn = false;
}

/* paint: snapshot the background and draw the sprite at one consistent
 * position (read once, so an IRQ mid-paint cannot desync snap/sprite).
 * Always erases first: painting twice without an erase would bake the
 * sprite into its own snapshot -> permanent ghost. */
static void cursor_paint(void) {
    if (!gem_ready)
        return;
    cursor_erase();
    uint32_t px = cur_x, py = cur_y;
    for (uint32_t r = 0; r < CUR_H; r++) {
        uint32_t pyr = py + r;
        if (pyr >= video_height())
            break;
        uint32_t *row = video_fb() + pyr * (video_pitch() / 4) + px;
        const char *sp = cur_sprite[r];
        for (uint32_t c = 0; c < CUR_W; c++) {
            if (px + c >= video_width())
                break;
            snap[r][c] = row[c];           /* remember the background   */
            if (sp[c] == 'W')
                row[c] = col_cursor;
            else if (sp[c] == 'X')
                row[c] = col_cursor_line;
        }
    }
    cur_dx = px;
    cur_dy = py;
    cur_drawn = true;
}

/* hovered start-menu row follows the live pointer (the prototype's
 * selected_index pattern); a row change repaints just the panel */
static void menu_hover_update(void) {
    if (!menu_open)
        return;
    int row = menu_item_at(cur_x, cur_y);
    if (row == menu_hover_row)
        return;
    menu_hover_row = row;
    cursor_erase();
    draw_menu();                           /* opaque panel: plain redraw */
    cursor_paint();
}

/* ---- drawing helpers ---- */
static void bar_button(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       const char *label) {
    gfx_rect(x, y, w, h, col_btn_bg);
    gfx_frame(x, y, w, h, col_btn_bg, col_btn_border);
    uint32_t tw = gfx_text_w(label);
    gfx_text(x + (w - tw) / 2, y + (h - 16) / 2, label, col_bar_fg);
}

static void window(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   const char *title) {
    gfx_rect(x, y, w, h, col_win_bg);
    gfx_frame(x, y, w, h, col_win_bg, col_win_border);
    for (uint32_t r = 0; r < 30; r++) {    /* gradient title bar        */
        uint32_t t = r * 255 / 29;
        uint32_t c = ((col_title_a & 0xFF00FFu) * (255 - t) / 255 +
                      (col_title_b & 0xFF00FFu) * t / 255) & 0xFF00FFu;
        c |= ((col_title_a & 0x00FF00u) * (255 - t) / 255 +
              (col_title_b & 0x00FF00u) * t / 255) & 0x00FF00u;
        gfx_rect(x + 1, y + 1 + r, w - 2, 1, c);
    }
    gfx_text(x + w - 66, y + 7, "_", col_bar_fg);
    gfx_text(x + w - 46, y + 7, "[]", col_bar_fg);
    gfx_text_on(x + w - 26, y + 7, "X", col_bar_fg, 0xB02020);
    gfx_text(x + 12, y + 7, title, col_bar_fg);
}

static bool hit_x_button(const gwin_t *g, uint32_t cx, uint32_t cy) {
    return cx >= g->x + g->w - 28 && cx < g->x + g->w - 12 &&
           cy >= g->y + 5 && cy < g->y + 25;
}

static void kv_line(uint32_t x, uint32_t y, const char *k, const char *v) {
    gfx_text(x, y, k, col_dim);
    gfx_text(x + 120, y, v, col_text);
}

static void fmt_uptime(char *buf, size_t n) {
    uint64_t s = timer_ms() / 1000;
    ksprintf(buf, n, "up %llu:%02llu:%02llu",
             (unsigned long long)(s / 3600),
             (unsigned long long)((s / 60) % 60),
             (unsigned long long)(s % 60));
}

/* live regions: callers erase/paint the cursor around these redraws
 * (the helpers never touch the pointer themselves) */
static void top_line(char *line, size_t n) {
    char up[32];
    fmt_uptime(up, sizeof(up));
    ksprintf(line, n, "%u cores - %llu MB free - %s",
             smp_cpu_count(),
             (unsigned long long)(pmm_free_frames() * 4 / 1024), up);
}

static void redraw_stats(void) {
    char line[128];
    int pw = 0, fw = 0, sw = 0;
    tests_results(&pw, &fw, &sw);
    ksprintf(line, sizeof(line), "smp: %u cores online - busy c0=%u",
             smp_cpu_count(), sched_busy_ticks(0));
    for (uint32_t c = 1; c < smp_cpu_count() && c < 4; c++)
        ksprintf(line + strlen(line), sizeof(line) - strlen(line),
                 " c%u=%u", c, sched_busy_ticks(c));
    ksprintf(line + strlen(line), sizeof(line) - strlen(line),
             " - tests %d/%d", pw, fw);
    if (win_over(r_stats_x - 2, r_stats_y - 2, 440, 20))
        return;                        /* occluded: don't bleed        */
    gfx_rect(r_stats_x - 2, r_stats_y - 2, 440, 20, col_win_bg);
    gfx_text(r_stats_x, r_stats_y, line, col_accent);
}

static void redraw_clock(void) {
    rtc_time_t t;
    char clk[24], up[32];
    if (time_read_rtc(&t))
        ksprintf(clk, sizeof(clk), "%02u:%02u:%02u",
                 t.hour, t.minute, t.second);
    else
        ksprintf(clk, sizeof(clk), "--:--:--");
    fmt_uptime(up, sizeof(up));
    gfx_rect(r_clock_x - 2, r_clock_y - 2, 96, 20, col_task_bg);
    gfx_text(r_clock_x, r_clock_y, clk, col_bar_fg);
    gfx_rect(r_up_x - 2, r_up_y - 2, 132, 20, col_task_bg);
    gfx_text(r_up_x, r_up_y, up, col_dim);
}

/* ---- shell: output ring + command execution (gem thread only) ---- */
static void sh_emit(const char *s);    /* drvman report -> shell ring  */
static void sh_push(const char *s) {
    ksprintf(sh_out[sh_head], SH_LLEN, "%s", s);
    sh_head = (sh_head + 1) % SH_LINES;
    if (sh_count < SH_LINES)
        sh_count++;
}

static void gem_desktop_repaint(void);

static void sh_exec(const char *cmd) {
    char buf[SH_LLEN];
    ksprintf(buf, sizeof(buf), "gem> %s", cmd);
    sh_push(buf);
    if (!strcmp(cmd, "help")) {
        sh_push("commands: help uptime verdict mem modules theme clear "
                "reboot shutdown halt exit");
    } else if (!strcmp(cmd, "modules")) {
        drvman_modules_report(sh_emit);
        draw_shell();
    } else if (!strcmp(cmd, "uptime")) {
        fmt_uptime(buf, sizeof(buf));
        sh_push(buf);
    } else if (!strcmp(cmd, "verdict")) {
        int p = 0, f = 0, s = 0;
        tests_results(&p, &f, &s);
        ksprintf(buf, sizeof(buf), "%d passed, %d failed (%d skipped)",
                 p, f, s);
        sh_push(buf);
    } else if (!strcmp(cmd, "mem")) {
        ksprintf(buf, sizeof(buf), "%llu MB free of %llu MB",
                 (unsigned long long)(pmm_free_frames() * 4 / 1024),
                 (unsigned long long)(pmm_total_frames() * 4 / 1024));
        sh_push(buf);
    } else if (!strcmp(cmd, "theme")) {
        theme = (theme + 1) % 3;
        ksprintf(buf, sizeof(buf), "wallpaper theme %d", theme);
        sh_push(buf);
        gem_desktop_repaint();
    } else if (!strcmp(cmd, "clear")) {
        sh_head = 0;
        sh_count = 0;
    } else if (!strcmp(cmd, "exit")) {
        wins[WIN_SHELL].open = false;
        gem_desktop_repaint();
    } else if (!strcmp(cmd, "reboot")) {
        sh_push("rebooting - FACP reset -> 0xCF9 -> 8042...");
        power_reboot();                    /* never returns             */
    } else if (!strcmp(cmd, "shutdown") || !strcmp(cmd, "poweroff")) {
        sh_push("shutting down - ACPI S5...");
        power_shutdown();                  /* never returns             */
    } else if (!strcmp(cmd, "halt")) {
        sh_push("halted - power cycle to resume");
        power_halt();                      /* never returns             */
    } else {
        ksprintf(buf, sizeof(buf), "unknown: %s - try help", cmd);
        sh_push(buf);
    }
}

/* ---- window bodies ---- */
static void draw_shell(void) {
    const gwin_t *g = &wins[WIN_SHELL];
    window(g->x, g->y, g->w, g->h, g->title);
    uint32_t oy = g->y + 40;
    for (uint32_t i = 0; i < sh_count; i++) {   /* oldest -> newest     */
        uint32_t idx = (sh_head + SH_LINES - sh_count + i) % SH_LINES;
        gfx_text(g->x + 14, oy + i * 20, sh_out[idx], col_text);
    }
    char line[SH_LINE + 12];
    ksprintf(line, sizeof(line), "gem> %s_", sh_line);
    gfx_rect(g->x + 10, g->y + g->h - 34, g->w - 20, 22, col_task_bg);
    gfx_frame(g->x + 10, g->y + g->h - 34, g->w - 20, 22,
              col_task_bg, col_win_border);
    gfx_text(g->x + 16, g->y + g->h - 30, line, col_accent);
}

static void draw_tests(void) {
    const gwin_t *g = &wins[WIN_TESTS];
    window(g->x, g->y, g->w, g->h, g->title);
    int p = 0, f = 0, s = 0;
    tests_results(&p, &f, &s);
    uint32_t lx = g->x + 20, ly = g->y + 52;
    char line[96];
    ksprintf(line, sizeof(line), "%d passed, %d failed (%d skipped)",
             p, f, s);
    kv_line(lx, ly,      "verdict", f ? "FAILURES - see serial"
                                      : "ALL TESTS PASSED");
    kv_line(lx, ly + 28, "counts",  line);
    kv_line(lx, ly + 56, "phases",  "1 boot-context, 2 threaded");
    kv_line(lx, ly + 84, "stream",  "serial COM1 (grep-friendly)");
    gfx_text(lx, ly + 130, "the full [test] log lives on COM1 115200.",
             col_dim);
    gfx_text(lx, ly + 150, "every line starts with [test] PASS/FAIL.",
             col_dim);
}

static void draw_about(void) {
    const gwin_t *g = &wins[WIN_ABOUT];
    window(g->x, g->y, g->w, g->h, g->title);
    uint32_t lx = g->x + 20, ly = g->y + 52;
    char line[96];
    const cpu_info_t *ci = cpu_info();
    ksprintf(line, sizeof(line), "%s family %u model %u",
             ci->vendor, ci->family, ci->model);
    char brand[33];
    memcpy(brand, ci->brand, 32);
    brand[32] = 0;
    kv_line(lx, ly,      "os",      "TavrixOS " TAVRIX_VERSION " - Gem v2");
    kv_line(lx, ly + 28, "cpu",     line);
    kv_line(lx, ly + 56, "brand",   brand);
    kv_line(lx, ly + 84, "cores",   "fair-share SMP, APs online");
    kv_line(lx, ly + 112, "console", "serial COM1 115200");
    gfx_text(lx, ly + 148, "start menu: restart, shut down.",
             col_dim);
    gfx_text(lx, ly + 168, "click taskbar buttons; ESC -> text UI.",
             col_dim);
}

/* ---- full desktop ---- */

/* wallpaper cache: the gradient+grid is rendered once per theme and
 * memcpy'd on every repaint. Recomputing 786k pixels with per-row
 * divisions made each full repaint slow enough under TCG that the
 * pointer froze and visibly jumped on every menu/window interaction -
 * the cache keeps repaints in memcpy territory instead. NULL if the
 * heap refused the block, in which case the old loop stays. */
static uint32_t *wall_cache;
static uint32_t  wall_cache_theme = 0xFFFFFFFFu;

static void wall_render(uint32_t W, uint32_t H) {
    uint32_t wa = th_wall_a[theme], wb = th_wall_b[theme];
    for (uint32_t y = 0; y < H; y++) {
        uint32_t t = y * 255 / (H - 1);
        uint32_t r = ((wa & 0xFF0000u) >> 16) * (255 - t) / 255 +
                     ((wb & 0xFF0000u) >> 16) * t / 255;
        uint32_t g = ((wa & 0x00FF00u) >> 8) * (255 - t) / 255 +
                     ((wb & 0x00FF00u) >> 8) * t / 255;
        uint32_t b = (wa & 0x0000FFu) * (255 - t) / 255 +
                     (wb & 0x0000FFu) * t / 255;
        uint32_t c = gfx_rgb((uint8_t)r, (uint8_t)g, (uint8_t)b);
        uint32_t *row = wall_cache + y * W;
        for (uint32_t x = 0; x < W; x++)
            row[x] = c;
        for (uint32_t x = (y % 32) ? 16 : 0; x < W; x += 32)
            row[x] = gfx_rgb((uint8_t)(r + 10), (uint8_t)(g + 10),
                             (uint8_t)(b + 12));
    }
}

static void gem_desktop_repaint(void) {
    uint32_t W = video_width(), H = video_height();

    cursor_erase();                        /* one paint at the end only */
    menu_snap_valid = false;               /* any capture is stale now  */
    /* wallpaper: vertical gradient + dot grid (cached per theme) */
    if (wall_cache && wall_cache_theme != (uint32_t)theme) {
        wall_cache_theme = theme;
        wall_render(W, H);
    }
    if (wall_cache) {
        for (uint32_t y = 0; y < H; y++)
            memcpy(video_fb() + y * (video_pitch() / 4),
                   wall_cache + y * W, W * 4);
    } else {
        uint32_t wa = th_wall_a[theme], wb = th_wall_b[theme];
        for (uint32_t y = 0; y < H; y++) {
            uint32_t t = y * 255 / (H - 1);
            uint32_t r = ((wa & 0xFF0000u) >> 16) * (255 - t) / 255 +
                         ((wb & 0xFF0000u) >> 16) * t / 255;
            uint32_t g = ((wa & 0x00FF00u) >> 8) * (255 - t) / 255 +
                         ((wb & 0x00FF00u) >> 8) * t / 255;
            uint32_t b = (wa & 0x0000FFu) * (255 - t) / 255 +
                         (wb & 0x0000FFu) * t / 255;
            uint32_t c = gfx_rgb((uint8_t)r, (uint8_t)g, (uint8_t)b);
            uint32_t *row = video_fb() + y * (video_pitch() / 4);
            for (uint32_t x = 0; x < W; x++)
                row[x] = c;
            for (uint32_t x = (y % 32) ? 16 : 0; x < W; x += 32)
                row[x] = gfx_rgb((uint8_t)(r + 10), (uint8_t)(g + 10),
                                 (uint8_t)(b + 12));
        }
    }

    /* top bar */
    gfx_rect(0, 0, W, 28, col_bar_bg);
    gfx_rect(0, 28, W, 1, col_accent);
    gfx_text(12, 6, "TavrixOS " TAVRIX_VERSION " - Gem", col_bar_fg);
    char top[96];
    top_line(top, sizeof(top));
    r_top_x = W - gfx_text_w(top) - 12;
    r_top_y = 6;
    gfx_text(r_top_x, r_top_y, top, col_bar_fg);

    /* welcome window */
    uint32_t wx = 140, wy = 88, ww = 744, wh = 470;
    window(wx, wy, ww, wh, "Welcome to TavrixOS - Gem v2");
    uint32_t lx = wx + 24, ly = wy + 48;
    char line[96];
    const cpu_info_t *ci = cpu_info();
    ksprintf(line, sizeof(line), "%s family %u model %u - sse sse2",
             ci->vendor, ci->family, ci->model);
    kv_line(lx, ly,       "cpu",     line);
    ksprintf(line, sizeof(line), "%llu MB free of %llu MB",
             (unsigned long long)(pmm_free_frames() * 4 / 1024),
             (unsigned long long)(pmm_total_frames() * 4 / 1024));
    kv_line(lx, ly + 24,  "memory",  line);
    kv_line(lx, ly + 48,  "ipc",     "pmitc pack/messenger/uuid/track/crc32");
    kv_line(lx, ly + 72,  "crypto",  "sha256 sha512 hmac ed25519 salt");
    kv_line(lx, ly + 96,  "console", "serial COM1 115200 (logs + terminal)");
    kv_line(lx, ly + 120, "mouse",   mouse_present() ?
                                      "PS/2 pointer + clicks live" :
                                      "PS/2 not detected");
    int pw = 0, fw = 0, sw = 0;
    tests_results(&pw, &fw, &sw);
    if (sw)
        ksprintf(line, sizeof(line), "%d passed, %d failed (%d skipped)",
                 pw, fw, sw);
    else
        ksprintf(line, sizeof(line), "%d passed, %d failed", pw, fw);
    kv_line(lx, ly + 144, "self test", line);
    gfx_rect(lx, ly + 176, ww - 48, 1, col_win_border);
    r_stats_x = lx;
    r_stats_y = ly + 192;
    redraw_stats();
    gfx_text(lx, ly + 224,
             "Drag windows by their title bar; buttons + shortcuts too:",
             col_dim);
    gfx_text(lx, ly + 244,
             "s shell, t tests, a about, g theme, m start menu (restart/"
             "shut down).",
             col_dim);

    /* notes window */
    uint32_t nx = 140, ny = 584, nw = 400, nh = 136;
    window(nx, ny, nw, nh, "Gem notes");
    gfx_text(nx + 16, ny + 40, "BUG-034 fixed: PS/2 rate 10 -> 200 Hz.",
             col_text);
    gfx_text(nx + 16, ny + 62, "Windows drag + raise (z-order).",
             col_text);
    gfx_text(nx + 16, ny + 84, "start menu: restart / shut down.",
             col_dim);

    /* taskbar */
    uint32_t ty = H - 36;
    gfx_rect(0, ty, W, 36, col_task_bg);
    gfx_rect(0, ty, W, 1, col_accent);
    bar_button(8,   BTN_Y(), 96, BTN_H, "\x10 Start");
    bar_button(120, BTN_Y(), 88, BTN_H, "Shell");
    bar_button(216, BTN_Y(), 88, BTN_H, "Tests");
    bar_button(312, BTN_Y(), 88, BTN_H, "About");
    char clk[24];
    rtc_time_t t;
    if (time_read_rtc(&t))
        ksprintf(clk, sizeof(clk), "%02u:%02u:%02u",
                 t.hour, t.minute, t.second);
    else
        ksprintf(clk, sizeof(clk), "--:--:--");
    r_clock_x = W - 12 - gfx_text_w(clk) - 128;
    r_clock_y = ty + 10;
    gfx_text(r_clock_x, r_clock_y, clk, col_bar_fg);
    char ub[32];
    fmt_uptime(ub, sizeof(ub));
    r_up_x = W - 12 - gfx_text_w(ub);
    r_up_y = ty + 10;
    gfx_text(r_up_x, r_up_y, ub, col_dim);

    /* open windows, lowest z first (raised windows draw on top) */
    {
        int order[WIN_COUNT];
        int n = win_draw_order(order);
        for (int k = 0; k < n; k++) {
            switch (order[k]) {
            case WIN_SHELL: draw_shell(); break;
            case WIN_TESTS: draw_tests(); break;
            case WIN_ABOUT: draw_about(); break;
            }
        }
    }

    draw_menu();                           /* popup: on top of windows  */
    cursor_paint();
}

/* ---- click routing (gem thread context) ---- */
static void gem_click(uint32_t cx, uint32_t cy) {
    uint32_t H = video_height();
    bool acted = false;
    if (cy >= H - 36) {                    /* the taskbar strip         */
        if (cx >= 8 && cx < 104) {         /* Start: toggle the menu    */
            menu_open = !menu_open;
            if (menu_open)
                menu_open_draw();          /* incremental, no full paint */
            else
                menu_close_draw();
            kprintf("[gem] start menu -> %s\n",
                    menu_open ? "open" : "closed");
        } else if (cx >= 120 && cx < 208) {
            win_toggle(WIN_SHELL);
            acted = true;
        } else if (cx >= 216 && cx < 304) {
            win_toggle(WIN_TESTS);
            acted = true;
        } else if (cx >= 312 && cx < 400) {
            win_toggle(WIN_ABOUT);
            acted = true;
        }
    } else {
        int hit = win_topmost_at(cx, cy);  /* occlusion-aware X hits    */
        if (hit >= 0 && hit_x_button(&wins[hit], cx, cy)) {
            wins[hit].open = false;
            acted = true;
            kprintf("[gem] window %d closed\n", hit);
        }
    }
    if (acted)
        gem_desktop_repaint();
}

/* press routing (the gem thread and the selftests share this path):
 * the window under the tip is raised first (window-manager pattern),
 * a grab on its title strip then starts a drag, a body press is only
 * the raise, and anything else goes to the click router. Returns true
 * when a drag started. */
static bool gem_press(uint32_t cx, uint32_t cy) {
    /* the open menu swallows everything: an item row acts (the power
     * rows never return), a click on Start toggles it shut, any other
     * point just closes it - no window raise or drag can start through
     * a live menu */
    if (menu_open) {
        if (start_btn_hit(cx, cy)) {
            menu_open = false;
            menu_close_draw();             /* incremental restore       */
            return false;
        }
        int item = menu_item_at(cx, cy);
        menu_open = false;
        if (item >= 0)
            menu_action(item);             /* may repaint or never return */
        else
            menu_close_draw();
        return false;
    }
    if (start_btn_hit(cx, cy)) {           /* the Start button itself   */
        menu_open = true;
        menu_open_draw();
        return false;
    }
    int hit = win_topmost_at(cx, cy);
    if (hit >= 0) {
        gwin_t *g = &wins[hit];
        if (!hit_x_button(g, cx, cy)) {    /* X closes, never raises    */
            if (g->z < z_top) {
                g->z = ++z_top;            /* bring_window_to_top       */
                gem_desktop_repaint();
            }
            if (cy < g->y + TITLE_H) {
                cursor_erase();            /* snapshot without the arrow */
                uint32_t W = video_width(), H = video_height();
                uint32_t *ns = krealloc(snap_screen,
                                        (size_t)W * H * 4);
                if (ns) {
                    snap_screen = ns;
                    snap_w = W;
                    snap_h = H;
                    memcpy(snap_screen, video_fb(),
                           (size_t)W * H * 4);
                }
                dragging = true;
                drag_win = hit;
                drag_offx = cx - g->x;
                drag_offy = cy - g->y;
                kprintf("[gem] drag start win %d\n", hit);
                return true;
            }
            return false;                  /* body press: raise only    */
        }
    }
    gem_click(cx, cy);
    return false;
}

/* restore the union of the window's old and new rectangle from the
 * grab-time snapshot, then the caller redraws the window at its new
 * spot. Without a snapshot (direct drag without a grab) fall back to
 * the full repaint: correct, just slow. */
static void drag_restore(uint32_t ox, uint32_t oy, const gwin_t *g) {
    if (!snap_screen) {
        gem_desktop_repaint();
        return;
    }
    uint32_t W = video_width(), H = video_height();
    uint32_t x0 = ox < g->x ? ox : g->x;
    uint32_t y0 = oy < g->y ? oy : g->y;
    uint32_t xe = ox + g->w > g->x + g->w ? ox + g->w : g->x + g->w;
    uint32_t ye = oy + g->h > g->y + g->h ? oy + g->h : g->y + g->h;
    if (x0 >= W || y0 >= H)
        return;
    if (xe > W) xe = W;
    if (ye > H) ye = H;
    uint32_t pw = video_pitch() / 4;
    for (uint32_t y = y0; y < ye; y++)
        memcpy(video_fb() + y * pw + x0, snap_screen + y * pw + x0,
               (xe - x0) * 4);
}

/* follow the pointer while a drag is held. The dragged window stays
 * fully on screen (below the top bar, above the taskbar); movement
 * repaints only what changed (BUG-037 fast path). */
static void gem_drag_step(void) {
    if (!dragging)
        return;
    gwin_t *g = &wins[drag_win];
    uint32_t W = video_width(), H = video_height();
    uint32_t nx = cur_x >= drag_offx ? cur_x - drag_offx : 0;
    uint32_t ny = cur_y >= drag_offy ? cur_y - drag_offy : 0;
    uint32_t xmax = (W > g->w) ? W - g->w : 0;
    uint32_t ymax = (H - 66 > g->h) ? H - 66 - g->h : 0;
    if (nx > xmax)
        nx = xmax;
    if (ny < 30)
        ny = 30;                           /* keep the top bar clear    */
    if (ny > ymax)
        ny = ymax;
    if (nx != g->x || ny != g->y) {
        uint32_t ox = g->x, oy = g->y;
        g->x = nx;
        g->y = ny;
        drag_restore(ox, oy, g);
        switch (drag_win) {              /* only the moved window      */
        case WIN_SHELL: draw_shell(); break;
        case WIN_TESTS: draw_tests(); break;
        case WIN_ABOUT: draw_about(); break;
        }
    }
    cursor_paint();
}

/* ---- refresh thread ---- */
static void gem_thread(void *arg) {
    (void)arg;
    uint32_t last_sec = 0xFFFFFFFFu;
    for (;;) {
        if (!gem_ready)
            thread_exit();
        thread_sleep_ms(25);               /* pointer cadence           */

        /* keyboard: drain the SPSC queue (main thread produces). With
         * the shell closed, s/t/a/g act as window shortcuts; once the
         * shell is open every key types into its input line. */
        while (key_tail != key_head) {
            char c = key_q[key_tail & (sizeof(key_q) - 1)];
            key_tail++;
            if (!wins[WIN_SHELL].open) {
                bool shortcut = true;
                if (c == 's')
                    win_toggle(WIN_SHELL); /* open + bring to top       */
                else if (c == 't')
                    win_toggle(WIN_TESTS);
                else if (c == 'a')
                    win_toggle(WIN_ABOUT);
                else if (c == 'g') {
                    theme = (theme + 1) % 3;
                    kprintf("[gem] theme -> %d\n", theme);
                    gem_desktop_repaint(); /* old code skipped the paint */
                } else if (c == 'm') {
                    menu_open = !menu_open;
                    kprintf("[gem] start menu -> %s\n",
                            menu_open ? "open" : "closed");
                    if (menu_open)
                        menu_open_draw();  /* incremental, like clicks  */
                    else
                        menu_close_draw();
                }
                else
                    shortcut = false;
                if (shortcut) {
                    kprintf("[gem] key shortcut '%c'\n", c);
                    if (menu_open) {       /* menu survives the repaint */
                        cursor_erase();
                        draw_menu();
                        cursor_paint();
                    }
                    continue;
                }
            }
            if (c == '\n' || c == '\r') {
                sh_line[sh_len] = 0;
                sh_exec(sh_line);
                sh_len = 0;
            } else if (c == 0x08 || c == 0x7F) {
                if (sh_len)
                    sh_len--;
            } else if (c >= 32 && c < 127 && sh_len < SH_LINE) {
                sh_line[sh_len++] = c;
            }
            if (wins[WIN_SHELL].open)
                draw_shell();
            if (menu_open) {               /* popup wins over windows   */
                cursor_erase();
                draw_menu();
                cursor_paint();
            }
        }

        /* clicks: a title-bar grab starts a drag, the rest routes */
        if (click_pending) {
            click_pending = false;
            gem_press(click_x, click_y);
        }

        /* pointer movement / window dragging. cursor_paint erases the
         * previously drawn position itself, so an IRQ that fired while
         * we slept cannot leave a trail. */
        mouse_state_t mst;
        mouse_get_state(&mst);
        if (cur_moved && evt_ms) {
            uint32_t lag = (uint32_t)timer_ms() - evt_ms;
            if (lag > paint_lag_peak)
                paint_lag_peak = lag;      /* worst event->paint delay  */
        }
        if (dragging && !(mst.buttons & 1)) {
            dragging = false;              /* button released mid-drag  */
            kprintf("[gem] drag done\n");
        }
        if (cur_moved && gem_ready) {
            if (dragging)
                gem_drag_step();           /* moves + repaints + paints */
            else
                cursor_paint();
            menu_hover_update();           /* hovered row follows the tip */
            cur_moved = false;
        }

        /* once per kernel second: live values. Only the clock/uptime
         * actually change - BUG-037: redrawing the top bar and stats
         * here too hitched the pointer once per second for the whole
         * glyph pass (top/stats are static, drawn at init). */
        uint32_t sec = (uint32_t)(timer_ms() / 1000);
        if (sec != last_sec && gem_ready) {
            last_sec = sec;
            cursor_erase();
            redraw_clock();
            cursor_paint();
        }
    }
}

static void sh_emit(const char *s) { sh_push(s); }

/* ---- boot splash: BUG-047 moved the actual painting into
 * video_boot_splash (logo + progress bar in video.c); gem only feeds it
 * real desktop milestones (40-100% of the unified boot bar). ---- */
static char splash_label[48];

static void splash_paint(int pct) {
    video_boot_splash(pct, splash_label);
}

static void splash_step(int pct, const char *label) {
    ksprintf(splash_label, sizeof(splash_label), "%s", label);
    splash_paint(pct);
    kprintf("[gem] splash %d%% - %s\n", pct, label);
}

/* ---- pointer stress hook (BUG-037 verification) ----
 * Drives the exact listener the PS/2 IRQ drives, from thread context:
 * 200 synthetic packets while the gem thread paints at its cadence.
 * The peak IRQ->paint lag must stay far below one pointer-cadence
 * multiple (150ms budget) and the decoder must never lose sync. */
static void gem_storm_thread(void *arg) {
    (void)arg;
    thread_sleep_ms(400);                  /* desktop settles           */
    mouse_state_t m0, m1;
    mouse_get_state(&m0);
    paint_lag_peak = 0;
    evt_ms = 0;                        /* measure only storm packets   */
    for (int i = 0; i < 200; i++) {
        mouse_event_t ev = { (i % 7) - 3, (i % 5) - 2, 0 };
        gem_mouse_irq(&ev);
        if (i % 8 == 0)
            thread_sleep_ms(1);            /* let the painter run       */
    }
    thread_sleep_ms(120);                  /* last paint lands          */
    mouse_get_state(&m1);
    bool ok = m1.resyncs == m0.resyncs && paint_lag_peak < 150;
    kprintf("[gem] pointer storm: 200 packets, peak paint lag %ums, "
            "resyncs %u -> %u: %s\n", paint_lag_peak,
            m0.resyncs, m1.resyncs, ok ? "ok" : "FAIL");
    thread_exit();
}

/* ---- entry / exit ---- */
void gem_stop(void) {
    if (snap_screen) {
        kfree(snap_screen);
        snap_screen = 0;
    }
    if (wall_cache) {
        kfree(wall_cache);
        wall_cache = 0;
    }
    if (menu_snap) {
        kfree(menu_snap);
        menu_snap = 0;
    }
    gem_ready = false;                     /* the gem thread exits      */
    cursor_erase();
    if (gem_mouse_listener_set)
        mouse_set_listener(0);
    gem_mouse_listener_set = false;
    video_text_mode();
    kprintf("[gem] screen handed back to the text dashboard\n");
}

/* region helpers shared by both selftest phases */
static void region_capture(uint32_t px, uint32_t py,
                           uint32_t out[CUR_H][CUR_W]) {
    for (uint32_t r = 0; r < CUR_H; r++) {
        uint32_t y = py + r;
        if (y >= video_height())
            break;
        uint32_t *row = video_fb() + y * (video_pitch() / 4) + px;
        for (uint32_t c = 0; c < CUR_W && px + c < video_width(); c++)
            out[r][c] = row[c];
    }
}

static bool region_matches(uint32_t px, uint32_t py,
                           const uint32_t ref[CUR_H][CUR_W]) {
    for (uint32_t r = 0; r < CUR_H; r++) {
        uint32_t y = py + r;
        if (y >= video_height())
            break;
        uint32_t *row = video_fb() + y * (video_pitch() / 4) + px;
        for (uint32_t c = 0; c < CUR_W && px + c < video_width(); c++)
            if (row[c] != ref[r][c])
                return false;
    }
    return true;
}

/* ---- BUG-033 regression, phase 1: paint/erase must round-trip every
 * pixel. Runs before the mouse listener is registered, so nothing else
 * draws. Sampled positions include clipped corners (right/bottom). ---- */
static bool cursor_trail_selftest(void) {
    static const uint32_t pts[][2] = {
        {512, 384}, {60, 40},  {300, 500}, {880, 120}, {900, 560},
        {1000, 700}, {1017, 758}, {0, 0},  {1016, 100},
    };
    uint32_t ref[CUR_H][CUR_W];
    for (uint32_t i = 0; i < sizeof(pts) / sizeof(pts[0]); i++) {
        uint32_t px = pts[i][0], py = pts[i][1];
        cur_x = px;
        cur_y = py;
        cursor_erase();                    /* clear the previous sample */
        region_capture(px, py, ref);       /* clean background          */
        cursor_paint();
        if (!cur_drawn) {
            kprintf("[gem] FAIL trail: paint no-op at %u,%u\n", px, py);
            return false;
        }
        cursor_erase();
        if (!region_matches(px, py, ref)) {
            kprintf("[gem] FAIL trail: residue at %u,%u\n", px, py);
            return false;
        }
    }
    kprintf("[gem] pointer trail selftest ok (9 positions, no residue)\n");
    return true;
}

/* ---- BUG-033 regression, phase 2: simulated movement. The IRQ moves
 * the cursor between paint and erase (the exact trail mechanism from
 * the user's screenshot): each repaint must restore the OLD spot byte
 * for byte and stop cleanly at clamped screen edges. ---- */
static bool cursor_move_selftest(void) {
    static const int32_t mv[][2] = {       /* dx, dy (dy>0 = up)       */
        { 120, -80 }, { -200, -60 }, { 300, 200 }, { -150, 100 },
        { 60, -300 }, { -420, 0 }, { 900, 0 },          /* right edge   */
        { -350, -250 },                                 /* bottom edge  */
        { -1200, 400 },                                 /* left edge    */
        { 150, -80 },
    };
    uint32_t bg[CUR_H][CUR_W], prev[CUR_H][CUR_W];
    uint32_t px = video_width() / 2, py = video_height() / 2;
    uint32_t prefx = 0, prefy = 0;
    bool have_prev = false;
    cur_x = px;
    cur_y = py;
    cursor_erase();                        /* clean start              */
    for (uint32_t i = 0; i < sizeof(mv) / sizeof(mv[0]); i++) {
        /* the previous spot must already be byte-identical: the last
         * paint of the packet loop restored it (BUG-033 mechanism) */
        if (have_prev && !region_matches(prefx, prefy, prev)) {
            kprintf("[gem] FAIL move: trail left at %u,%u\n",
                    prefx, prefy);
            return false;
        }
        cursor_erase();                    /* sprite off at px,py      */
        region_capture(px, py, bg);        /* true clean background    */
        cursor_paint();                    /* sprite now at px,py      */
        if (!cur_drawn || cur_dx != px || cur_dy != py) {
            kprintf("[gem] FAIL move: paint off-target at %u,%u\n",
                    px, py);
            return false;
        }
        for (uint32_t r = 0; r < CUR_H; r++)
            for (uint32_t c = 0; c < CUR_W; c++)
                prev[r][c] = bg[r][c];
        prefx = px;
        prefy = py;
        have_prev = true;
        int32_t dx = mv[i][0], dy = mv[i][1];
        while (dx || dy) {                 /* 1-3 PS/2 packets, IRQ ctx */
            int32_t sx = dx > 100 ? 100 : dx < -100 ? -100 : dx;
            int32_t sy = dy > 100 ? 100 : dy < -100 ? -100 : dy;
            mouse_event_t ev = { sx, sy, 0 };
            gem_mouse_irq(&ev);
            dx -= sx;
            dy -= sy;
            cursor_paint();                /* the gem thread does this  */
        }
        if (cur_x == prefx && cur_y == prefy) {
            kprintf("[gem] FAIL move: cursor stuck at %u,%u\n", px, py);
            return false;
        }
        px = cur_x;
        py = cur_y;
    }
    cursor_erase();
    if (!region_matches(prefx, prefy, prev)) {
        kprintf("[gem] FAIL move: final trail at %u,%u\n", prefx, prefy);
        return false;
    }
    kprintf("[gem] pointer movement selftest ok "
            "(10 waypoints, edges clamped)\n");
    return true;
}

/* ---- drag + click routing regression: driven through the exact path
 * the gem thread uses (gem_press / gem_drag_step), no mouse hardware.
 * Clamps are chosen so the expected +120,+80 never hits them. ---- */
static bool gem_drag_selftest(void) {
    uint32_t H = video_height();
    int t0 = theme;
    /* start menu regression: open through the taskbar Start button,
     * hit-test every row (separator + outside report -1), hover a row
     * with a synthetic pointer, close by clicking outside, then route
     * the Theme item for real. The power rows (Restart / Shut down)
     * are never clicked here - they would actually reset the machine. */
    gem_press(56, H - 36 + 12);        /* Start button -> menu opens  */
    if (!menu_open) {
        kprintf("[gem] FAIL drag: Start button did not open the menu\n");
        return false;
    }
    bool ht = menu_item_at(50, MENU_Y() + MENU_TOP_PAD + MI_SHELL * MENU_ROW_H + 6)
                  == MI_SHELL &&
              menu_item_at(50, MENU_Y() + MENU_TOP_PAD + MI_REBOOT * MENU_ROW_H + 6)
                  == MI_REBOOT &&
              menu_item_at(50, MENU_Y() + MENU_TOP_PAD + MI_SEP * MENU_ROW_H + 6)
                  == -1 &&
              menu_item_at(600, 300) == -1;
    if (!ht) {
        kprintf("[gem] FAIL drag: menu hit-test wrong\n");
        menu_open = false;
        gem_desktop_repaint();
        return false;
    }
    cur_x = 50;                        /* hover the theme row         */
    cur_y = MENU_Y() + MENU_TOP_PAD + MI_THEME * MENU_ROW_H + 6;
    menu_hover_update();
    ht = menu_hover_row == MI_THEME;
    cur_x = 600;                       /* off-panel: hover clears     */
    cur_y = 300;
    menu_hover_update();
    ht = ht && menu_hover_row == -1;
    if (!ht) {
        kprintf("[gem] FAIL drag: menu hover tracking wrong\n");
        menu_open = false;
        gem_desktop_repaint();
        return false;
    }
    gem_press(600, 300);               /* outside click closes it     */
    if (menu_open) {
        kprintf("[gem] FAIL drag: outside click did not close the menu\n");
        return false;
    }
    gem_press(56, H - 36 + 12);        /* open again                  */
    gem_press(50, MENU_Y() + MENU_TOP_PAD + MI_THEME * MENU_ROW_H + 6);
    if (theme == t0) {
        kprintf("[gem] FAIL drag: menu item did not route\n");
        return false;
    }
    theme = t0;                        /* restore the wallpaper       */
    bool was_open = wins[WIN_SHELL].open;
    wins[WIN_SHELL].open = true;
    gem_desktop_repaint();
    gwin_t *g = &wins[WIN_SHELL];
    uint32_t ox = g->x, oy = g->y;
    if (!gem_press(g->x + 40, g->y + 14) || !dragging ||
        drag_win != WIN_SHELL) {
        kprintf("[gem] FAIL drag: title press did not grab\n");
        wins[WIN_SHELL].open = was_open;
        return false;
    }
    cur_x = g->x + 40 + 120;           /* synthetic pointer move      */
    cur_y = g->y + 14 + 80;
    gem_drag_step();
    dragging = false;                  /* button released             */
    bool ok = g->x == ox + 120 && g->y == oy + 80;
    g->x = ox;                         /* restore the boot layout     */
    g->y = oy;

    /* z-order regression (window-manager pattern): a body click on the
     * about window must raise it above everything else. The shell sits
     * fully over the about window, so it is closed for this check - the
     * topmost-at rule is exactly what makes an occluded click land on
     * the cover instead, which the drag phase already exercised. */
    bool about_was = wins[WIN_ABOUT].open;
    wins[WIN_ABOUT].open = true;
    wins[WIN_ABOUT].z = 0;
    wins[WIN_SHELL].open = false;
    gem_desktop_repaint();
    gem_press(wins[WIN_ABOUT].x + 60, wins[WIN_ABOUT].y + 120);
    if (!ok || wins[WIN_ABOUT].z <= wins[WIN_SHELL].z ||
        wins[WIN_ABOUT].z != z_top) {
        wins[WIN_ABOUT].open = about_was;
        wins[WIN_SHELL].open = was_open;
        kprintf("[gem] FAIL drag: z-order raise did not happen\n");
        return false;
    }
    wins[WIN_ABOUT].open = about_was;
    for (int i = 0; i < WIN_COUNT; i++)
        wins[i].z = 0;                 /* restore the boot z-order     */
    z_top = 1;
    wins[WIN_SHELL].open = was_open;
    gem_desktop_repaint();             /* final paint must come first */
    cursor_erase();                    /* ...the erase lands after it */
    if (!ok) {
        kprintf("[gem] FAIL drag: window did not follow\n");
        return false;
    }
    kprintf("[gem] drag selftest ok (window moved +120,+80, z raised, "
            "start menu open/item/close routed)\n");
    return true;
}

bool gem_start(void) {
    col_bar_bg      = gfx_rgb(24, 28, 44);
    col_bar_fg      = gfx_rgb(235, 238, 245);
    col_win_bg      = gfx_rgb(16, 18, 28);
    col_win_border  = gfx_rgb(64, 84, 160);
    col_title_a     = gfx_rgb(18, 70, 170);
    col_title_b     = gfx_rgb(30, 130, 220);
    col_text        = gfx_rgb(225, 228, 235);
    col_dim         = gfx_rgb(130, 140, 165);
    col_task_bg     = gfx_rgb(20, 24, 38);
    col_btn_bg      = gfx_rgb(34, 40, 60);
    col_btn_border  = gfx_rgb(80, 96, 150);
    col_accent      = gfx_rgb(70, 160, 255);
    col_cursor      = gfx_rgb(255, 255, 255);
    col_cursor_line = gfx_rgb(10, 10, 10);
    col_menu_power  = gfx_rgb(235, 150, 150);   /* Restart / Shut down   */
    col_menu_hover  = gfx_rgb(38, 66, 140);     /* hovered row strip     */
    th_wall_a[0] = gfx_rgb(10, 16, 44);  th_wall_b[0] = gfx_rgb(6, 58, 72);
    th_wall_a[1] = gfx_rgb(24, 10, 44);  th_wall_b[1] = gfx_rgb(62, 16, 76);
    th_wall_a[2] = gfx_rgb(6, 32, 20);   th_wall_b[2] = gfx_rgb(10, 62, 40);
    theme = 0;

    video_probe();
    if (!video_gem_mode(1024, 768)) {
        kprintf("[gem] no dispi LFB - staying on the text backend\n");
        return false;
    }
    console_vga_suppress(true);            /* logs -> serial only now   */
    wall_cache = kmalloc((size_t)video_width() * video_height() * 4);
    if (wall_cache)
        wall_cache_theme = 0xFFFFFFFFu;    /* force the first render    */
    else
        kprintf("[gem] wallpaper cache unavailable - repaint recomputes\n");
    menu_snap = kmalloc((size_t)MENU_W * MENU_H * 4);
    if (!menu_snap)
        kprintf("[gem] menu snapshot unavailable - menu falls back to "
                "full repaints\n");
    sh_head = sh_count = sh_len = 0;
    sh_push("Gem shell v2 - type help");
    gem_desktop_repaint();

    cur_x = video_width() / 2;
    cur_y = video_height() / 2;
    cur_dx = cur_x;
    cur_dy = cur_y;
    cur_drawn = false;
    cur_moved = false;
    click_pending = false;
    prev_buttons = 0;
    splash_step(45, "framebuffer online");        /* BUG-047: 40-80 desktop */
    gem_ready = true;                      /* BEFORE the first draw     */
    if (!cursor_trail_selftest() || !cursor_move_selftest() ||
        !gem_drag_selftest()) {
        gem_ready = false;
        console_vga_suppress(false);
        video_text_mode();
        return false;
    }
    splash_step(70, "windows + input selftests");
    splash_step(80, "composing desktop");
    cursor_erase();                        /* selftests may have painted */
    cur_x = video_width() / 2;             /* the selftests moved it;   */
    cur_y = video_height() / 2;            /* park the pointer centred  */
    cur_dx = cur_x;
    cur_dy = cur_y;
    cur_drawn = false;
    cur_moved = false;
    /* BUG-041: the splash paints after the drag selftest's final desktop
     * repaint, so without an explicit repaint here the splash stayed on
     * screen forever (clock/uptime dots kept appearing on the splash) */
    gem_desktop_repaint();
    splash_step(92, "welcome");            /* BUG-047: 80-100 welcome   */
    thread_sleep_ms(450);                  /* BUG-048: let it register  */
    if (mouse_present()) {
        mouse_set_listener(gem_mouse_irq);
        gem_mouse_listener_set = true;
    }
    splash_step(100, "entering desktop");
    thread_sleep_ms(650);                  /* completed bar hold        */
    /* BUG-048: BUG-041 pattern - the last splash frame must not survive
     * boot (the user saw the splash frozen at 100% forever). Repaint the
     * desktop over it, reset the sprite bookkeeping (the repaint wiped
     * the sprite) and re-anchor the pointer at the desktop centre. */
    gem_desktop_repaint();
    cur_drawn = false;
    cur_x = video_width() / 2;
    cur_y = video_height() / 2;
    cur_dx = cur_x;
    cur_dy = cur_y;
    if (mouse_present())
        cursor_paint();                    /* pointer visible at once   */

    tcb_t *st = thread_create("gemstorm", gem_storm_thread, 0, 0);
    if (st)
        thread_launch(st);
    tcb_t *t = thread_create("gem", gem_thread, 0, 0);
    thread_launch(t);
    kprintf("[gem] desktop online 1024x768x32 - clicks %s\n",
            mouse_present() ? "routed" : "absent");
    return true;
}
