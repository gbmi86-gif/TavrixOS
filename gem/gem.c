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
#include "../user/lbt.h"
#include "../user/libpgv.h"
#include "../user/gem32.h"
#include "../user/pgv32_icons.h"
#include "../user/pgv_icons.h"
#include "../fs/store.h"
#include "../memory/heap.h"
#include "../cpu/cpu.h"
#include "../time/time.h"
#include "../time/timer.h"
#include "../threads/threads.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"
#include "../kernel/kernel.h"
#include "../kernel/tests.h"
#include "../users/user_accounts.h"    /* 0.24.0: welcome sign-in icon  */
#include "../gui/gui.h"                /* 0.26.0: widget toolkit        */
#include "../sessions/session.h"       /* 0.27.0: who is at the desk    */
#include "../fs/store.h"               /* 0.28.0: workspace file ops    */
#include "../drivers/net_e1000.h"      /* 0.28.0: live arp probe        */
#include "../user/exec.h"               /* 0.30.0: tosr/taex registries  */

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

/* ---- 0.21.0 anchor grid: the single source of desktop geometry ----
 * every strip draw and every hit-test reads this one table. The old
 * scattered magic numbers (8/104, 120/208, 216/304, 312/400, H-36,
 * 28) could drift apart between the draw path and the click router -
 * the root of the desktop-tidiness complaints. New elements join the
 * grid, never free coordinates. */
typedef struct { uint32_t x, y, w, h; } anchor_t;
#define TOP_H 28u                   /* top status bar height           */
#define TB_H  36u                   /* taskbar strip height            */
#define BTN_H 24u
#define BTN_Y()  (video_height() - TB_H + 6)
static const struct { uint32_t x, w; const char *label; } tb_btns[4] = {
    { 8,   96, "\x10 Start" },
    { 120, 88, "Shell"  },
    { 216, 88, "Tests"  },
    { 312, 88, "About"  },
};
static bool tb_hit(uint32_t i, uint32_t cx, uint32_t cy) {
    return cx >= tb_btns[i].x && cx < tb_btns[i].x + tb_btns[i].w &&
           cy >= BTN_Y() && cy < BTN_Y() + BTN_H;
}
static bool taskbar_hit(uint32_t cx, uint32_t cy) {
    (void)cx;
    return cy >= video_height() - TB_H;
}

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
#define MENU_X      tb_btns[0].x          /* menu hangs off the Start anchor */
#define MENU_W      208
#define MENU_ROW_H  26
#define MENU_TOP_PAD 8
enum { MI_CONTROL, MI_SHELL, MI_TESTS, MI_ABOUT, MI_ACCOUNTS,
       MI_FILES, MI_TASKMGR, MI_LOGOUT, MI_LOGOFF, MI_SWITCH, MI_THEME,
       MI_SEP, MI_REBOOT, MI_SHUTDOWN, MI_COUNT };
static const char *menu_labels[MI_COUNT] = {
    "Control Center", "Gem shell", "Self tests", "About TavrixOS",
    "Accounts & profile", "Files", "Task Manager",
    "Log out", "Log off", "Switch user",
    "Wallpaper theme", "",
    "Restart", "Shut down",
};
static bool menu_open;
#define MENU_H   (MENU_TOP_PAD + MI_COUNT * MENU_ROW_H + 26)
#define MENU_Y() (video_height() - TB_H - MENU_H)

/* ---- windows ----
 * z-order follows the gui prototype's window-manager pattern: every
 * open window has a z rank, clicks raise the window under the tip to
 * ++z_top, and the desktop paints them lowest-z first (ties keep the
 * creation order). */
enum { WIN_SHELL, WIN_TESTS, WIN_ABOUT, WIN_ACCOUNTS, WIN_FILES,
       WIN_CONTROL, WIN_TASKMGR, WIN_COUNT };
typedef struct {
    bool     open;
    uint32_t x, y, w, h;
    uint32_t z;
    const char *title;
    bool     minimized;                /* hidden via the _ button        */
    bool     maxed;                    /* maximized over the workarea    */
    uint32_t rx, ry, rw, rh;           /* rect saved before maximize     */
} gwin_t;
static gwin_t wins[WIN_COUNT] = {
    { false, 300, 170, 480, 360, 0, "Gem shell",          false, false, 0, 0, 0, 0 },
    { false, 330, 210, 430, 290, 0, "Self test results",  false, false, 0, 0, 0, 0 },
    { false, 350, 240, 400, 250, 0, "About TavrixOS",     false, false, 0, 0, 0, 0 },
    { false, 340, 200, 520, 330, 0, "Accounts",           false, false, 0, 0, 0, 0 },
    { false, 360, 180, 500, 330, 0, "Files",              false, false, 0, 0, 0, 0 },
    { false, 40, 16, 944, 700, 0, "Control Center",       false, false, 0, 0, 0, 0 },
    { false, 340, 150, 560, 440, 0, "Task Manager (tmr.tosr)",
      false, false, 0, 0, 0, 0 },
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

/* taskbar toggle: opening a window brings it to the top and clears the
 * minimized flag (the _ button set it) */
static void gem_desktop_repaint(void);     /* defined below             */
static void draw_shell(void);
static void draw_accounts(void);           /* 0.26.0 accounts window    */
static void accounts_panel_build(void);
static void cursor_erase(void);
static int welcome_row_at(uint32_t cx, uint32_t cy);
void gem_request_welcome(void);            /* 0.27.0 session plumbing  */
bool gem_take_welcome_request(void);
void gem_session_cycle(void);
static void gem_close_all_windows(void);
static void accounts_click_body(uint32_t cx, uint32_t cy);
static void accounts_key(char c);
static void draw_files(void);              /* 0.28.0 files window        */
static void draw_taskmgr(void);            /* 0.30.0 task manager        */
static void tm_panel_build(void);
static void tm_refresh(void);
static void tm_click_body(uint32_t cx, uint32_t cy);
static void files_panel_build(void);
static void files_refresh(void);
static void files_click_body(uint32_t cx, uint32_t cy);
static void files_key(char c);
static void draw_control(void);            /* 0.28.0 control center      */
static int  cc_mod;                        /* active module, 0 = Home    */
static void control_panel_build(void);
static void cc_module_refresh(int m);
static void control_click_body(uint32_t cx, uint32_t cy);
static void dm_rebuild(void);              /* 0.29.0 device manager      */
static void dm_do_update(void);
static void dm_do_add(void);
static void dm_do_scan(void);
static uint32_t dm_visible_count(void);
static int dm_visible_row(uint32_t v);
static void control_key(char c);
static void win_toggle(int i) {
    gwin_t *g = &wins[i];
    g->open = !g->open;
    if (g->open) {
        g->z = ++z_top;
        g->minimized = false;
        if (i == WIN_ACCOUNTS)
            accounts_panel_build();    /* toolkit state on first open  */
        if (i == WIN_FILES) {
            files_panel_build();
            files_refresh();           /* rows for the current session */
        }
        if (i == WIN_CONTROL) {
            control_panel_build();     /* widgets + live module data   */
            cc_module_refresh(cc_mod);
            dm_rebuild();              /* device manager tree          */
        }
        if (i == WIN_TASKMGR) {
            tm_refresh();              /* fresh snapshot per open      */
            exec_tosr_set_state("tmr.tosr", "running");
            kprintf("[gem] tmr.tosr: task manager open - %u live "
                    "thread(s), %u taex installed\n",
                    (unsigned)thread_count(), exec_taex_count());
        }
    }
    gem_desktop_repaint();
}

/* maximize: cover the workarea (top bar + taskbar from the anchors) */
static void win_max_toggle(int i) {
    gwin_t *g = &wins[i];
    if (!g->maxed) {
        g->rx = g->x;
        g->ry = g->y;
        g->rw = g->w;
        g->rh = g->h;
        g->x = 0;
        g->y = TOP_H;
        g->w = video_width();
        g->h = video_height() - (TOP_H + TB_H);
        g->maxed = true;
        g->z = ++z_top;
    } else {
        g->x = g->rx;
        g->y = g->ry;
        g->w = g->rw;
        g->h = g->rh;
        g->maxed = false;
    }
    gem_desktop_repaint();
}

/* ---- start menu internals ---- */
static bool start_btn_hit(uint32_t cx, uint32_t cy) {
    return tb_hit(0, cx, cy);          /* the Start anchor is truth  */
}

/* row under a point while the menu is open (-1 = none/outside). The
 * unsigned arithmetic deliberately catches negative offsets: a point
 * above the padded top wraps to a huge row and reports -1. */
static int menu_item_at(uint32_t cx, uint32_t cy) {
    if (!menu_open)
        return -1;
    if (cx < MENU_X || cx >= MENU_X + MENU_W)
        return -1;
    if (cy < MENU_Y() || cy >= video_height() - TB_H)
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
    case MI_ACCOUNTS: win_toggle(WIN_ACCOUNTS); break;
    case MI_FILES:    win_toggle(WIN_FILES); break;
    case MI_TASKMGR:  win_toggle(WIN_TASKMGR); break;
    case MI_CONTROL:  win_toggle(WIN_CONTROL); break;
    case MI_LOGOUT:   login_end(false);      /* desk empty afterwards  */
                      gem_close_all_windows();
                      gem_request_welcome();
                      break;
    case MI_LOGOFF:   login_end(false);      /* same end-state, logged
                                                  as a plain sign-off   */
                      gem_close_all_windows();
                      gem_request_welcome();
                      break;
    case MI_SWITCH:   login_end(true);       /* fast user switching:
                                                  the windows survive   */
                      gem_request_welcome();
                      break;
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

/* 0.22.0 live-input health statics (used by gem_mouse_irq AND the gem
 * thread check): an IDLE mouse sends nothing - zero packets is NOT a
 * dead device (the 0.21.0 WARNING false-alarmed exactly on that, the
 * user's log showed healthy clicks right after it), so zero is a soft
 * note and the dead-input hint only fires after 15 s with neither
 * packets nor a single real click. */
static uint32_t live_base_packets;
static uint32_t live_deadline_ms;
static uint32_t live_hint_deadline_ms;
static bool     live_checked;
static bool     live_hint_checked;
static bool     live_clicks_seen;      /* set by a real press edge     */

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
        live_clicks_seen = true;           /* 0.22.0: real input seen   */
        /* 0.21.0: one greppable line per real press - proves the click
         * reached routing (separates "no click events" from "clicks
         * lost inside routing" in the user's serial log) */
        kprintf("[gem] click %u,%u\n", cur_x, cur_y);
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

/* whole-screen sprite census: the desktop must carry exactly one stamp.
 * The boot tail used to reset cur_drawn while the sprite was still on
 * screen (the closing repaint re-stamps it), so the next paint skipped
 * its erase and baked the sprite into its own background snapshot -
 * two arrows side by side, one of them permanent (BUG-053, the user's
 * screenshot). Anchored on the sprite's first WHITE body pixel (row 0
 * here is a dark outline tip - the 0.20.7 census anchored on it and
 * every real stamp became invisible: "0 stamps" boot FAIL). Matching
 * scores RATIOS (85% body-white AND 85% outline-dark), because a
 * second stamp painted over the first breaks part of its pattern;
 * bails out at two. Runs single-threaded, before the threads start. */
static uint32_t cursor_census(void) {
    uint32_t W = video_width(), H = video_height();
    uint32_t pw = video_pitch() / 4;
    uint32_t r0 = CUR_H, c0 = CUR_W;
    for (uint32_t r = 0; r < CUR_H && r0 == CUR_H; r++)
        for (uint32_t c = 0; c < CUR_W; c++)
            if (cur_sprite[r][c] == 'W') { /* anchor on the BODY colour
                                            * only: the scan pre-filters
                                            * white pixels, and this
                                            * sprite's row 0 is a dark
                                            * outline tip - anchoring on
                                            * the first visible pixel
                                            * (BUG-053 follow-up) made
                                            * every real stamp invisible
                                            * to the scan and failed the
                                            * boot census with 0 stamps */
                r0 = r;
                c0 = c;
                break;
            }
    if (r0 == CUR_H)
        return 0;                          /* nothing visible to find   */
    uint32_t n_w = 0, n_x = 0;
    for (uint32_t r = 0; r < CUR_H; r++)
        for (uint32_t c = 0; c < CUR_W; c++) {
            if (cur_sprite[r][c] == 'W')
                n_w++;
            else if (cur_sprite[r][c] == 'X')
                n_x++;
        }
    uint32_t count = 0;
    for (uint32_t y = r0; y < H && count < 2; y++) {
        const uint32_t *row = video_fb() + y * pw;
        for (uint32_t x = c0; x < W; x++) {
            if (row[x] != col_cursor)
                continue;                  /* cheap pre-filter          */
            uint32_t ox = x - c0, oy = y - r0;
            /* ratio scoring, not byte-perfect matching: a second stamp
             * painted OVER the first breaks part of its pattern (the
             * user's screenshot: two arrows side by side) - the first
             * stamp still keeps >=85% of both signatures. Desktop
             * content fails at least one of the two ratios. */
            uint32_t hw = 0, hx = 0;
            for (uint32_t r = 0; r < CUR_H; r++) {
                if (oy + r >= H)
                    break;
                const uint32_t *rr = video_fb() + (oy + r) * pw;
                const char *sp = cur_sprite[r];
                for (uint32_t c = 0; c < CUR_W; c++) {
                    if (ox + c >= W)
                        break;
                    if (sp[c] == 'W') {
                        if (rr[ox + c] == col_cursor)
                            hw++;
                    } else if (sp[c] == 'X') {
                        if (rr[ox + c] == col_cursor_line)
                            hx++;
                    }
                }
            }
            if (hw * 100 >= n_w * 85 && hx * 100 >= n_x * 85) {
                count++;
                if (count >= 2)
                    break;
            }
        }
    }
    return count;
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

/* one title-bar button: 20x22 box, glyph centred; close is red */
static void tb_button(uint32_t x, uint32_t y, const char *glyph,
                      bool danger) {
    gfx_rect(x, y, 20, 22, danger ? 0xB02020u : col_btn_bg);
    gfx_text(x + (20 - gfx_text_w(glyph)) / 2, y + 4, glyph, col_bar_fg);
}

/* windows get the full chrome (min / max / close); static sub-panels
 * (e.g. Gem notes inside the welcome window) draw without buttons -
 * dead buttons on a panel were exactly the "icons that do nothing" */
static void window_ex(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      const char *title, bool chrome) {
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
    if (chrome) {
        tb_button(x + w - 68, y + 3, "_", false);
        tb_button(x + w - 48, y + 3, "[]", false);
        tb_button(x + w - 28, y + 3, "X", true);
    }
    gfx_text(x + 12, y + 7, title, col_bar_fg);
}

static void window(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                   const char *title) {
    window_ex(x, y, w, h, title, true);
}

static void panel(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                  const char *title) {
    window_ex(x, y, w, h, title, false);
}

/* title-bar button under a point. Hit rects match the drawn 20x22
 * boxes: close [w-28,w-8), max [w-48,w-28), min [w-68,w-48) */
typedef enum { TB_NONE, TB_MIN, TB_MAX, TB_CLOSE } tb_t;

static tb_t title_button_at(const gwin_t *g, uint32_t cx, uint32_t cy) {
    if (cx < g->x + g->w - 68 || cx >= g->x + g->w - 8)
        return TB_NONE;
    if (cy < g->y + 3 || cy >= g->y + 25)
        return TB_NONE;
    if (cx >= g->x + g->w - 28)
        return TB_CLOSE;
    if (cx >= g->x + g->w - 48)
        return TB_MAX;
    return TB_MIN;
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
/* drag grab takes its background snapshot through a repaint that must
 * not stamp the cursor sprite into the capture */
static bool      repaint_skip_cursor;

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

/* 0.32.0: PGV desktop icons - the libpgv Linker Book renders the
   sample icons of the Hoobi PGV project (seeded in TFSD). The kernel
   maps the book into its own address space and calls the exports
   directly: one loader, both layers. */
#define PGV_DESK_SZ   48
static uint8_t  pgv_desk_px[PGV_ICON_COUNT][PGV_DESK_SZ * PGV_DESK_SZ * 4];
static uint8_t  pgv_desk_ok[PGV_ICON_COUNT];
static uint8_t  pgv_scratch[64 * 1024];
static unsigned pgv_desk_rendered;

static void pgv_desk_init(void) {
    int bk = lbt_find("libpgv.lbt");
    if (bk < 0) {
        kprintf("[gem] pgv icons: libpgv book missing - no icons\n");
        return;
    }
    if (!lbt_kernel_map((unsigned)bk))
        return;
    long rfn = lbt_export_global("pgv_render");
    if (rfn <= 0)
        return;
    long (*pgv_render)(const uint8_t *, uint32_t, PGV_Arena *,
                       uint8_t *, uint32_t, uint32_t, uint32_t,
                       uint32_t) = (void *)(uintptr_t)rfn;
    PGV_Arena ar = { pgv_scratch, pgv_scratch,
                     pgv_scratch + sizeof(pgv_scratch) };
    for (unsigned i = 0; i < PGV_ICON_COUNT; i++) {
        uint8_t buf[2048];
        uint32_t len = 0;
        char path[24];
        unsigned k = 0;
        for (; pgv_icons[i].name[k] && k < 16; k++)
            path[k] = pgv_icons[i].name[k];
        path[k++] = '.';
        path[k++] = 'p';
        path[k++] = 'g';
        path[k++] = 'v';
        path[k] = 0;
        if (!store_get(path, buf, sizeof(buf), &len))
            continue;
        long n = pgv_render(buf, len, &ar, pgv_desk_px[i],
                            PGV_DESK_SZ, PGV_DESK_SZ, 0x1c2836, 0);
        pgv_desk_ok[i] = (n > 0);
        if (n > 0)
            pgv_desk_rendered++;
    }
    kprintf("[gem] pgv icons: %u/%u rendered on desktop via libpgv\n",
            pgv_desk_rendered, (unsigned)PGV_ICON_COUNT);
}

/* 0.33.0: the gem32 client - the icon pack book reached through the
   loader, exactly like a ring-3 program would. Icons render once into
   static buffers and the UI blits them. */
#define G32_SZ    32
#define G32_SMALL 16
static uint8_t  g32_px[PGV32_ICON_COUNT][G32_SZ * G32_SZ * 4];
static uint8_t  g32_sm[PGV32_ICON_COUNT][G32_SMALL * G32_SMALL * 4];
static uint8_t  g32_ok[PGV32_ICON_COUNT];
static unsigned g32_ready;

static void g32_blit(int32_t x, int32_t y, uint32_t sz,
                     const uint8_t *px) {
    uint32_t *fb = video_fb();
    uint32_t pitch = video_pitch() / 4;
    int32_t W = (int32_t)video_width(), H = (int32_t)video_height();
    for (uint32_t r = 0; r < sz; r++) {
        int32_t yy = y + (int32_t)r;
        if (yy < 0 || yy >= H)
            continue;
        for (uint32_t c = 0; c < sz; c++) {
            int32_t xx = x + (int32_t)c;
            if (xx < 0 || xx >= W)
                continue;
            const uint8_t *q = px + (r * sz + c) * 4;
            if (q[3] > 127)
                fb[yy * pitch + xx] =
                    gfx_rgb(q[0], q[1], q[2]);
        }
    }
}

static int g32_idx_of(const char *nm) {
    if (!nm)
        return -1;
    for (unsigned i = 0; i < PGV32_ICON_COUNT; i++)
        if (pgv32_icons[i].name[0] == nm[0] &&
            !strcmp(pgv32_icons[i].name, nm))
            return (int)i;
    return -1;
}

static void gem32_client_init(void) {
    int bk = lbt_find(GEM32_BOOK);
    if (bk < 0) {
        kprintf("[gem] gem32: pack book missing - chips stay\n");
        return;
    }
    if (!lbt_kernel_map((unsigned)bk))
        return;
    long fn = lbt_export_global("gem32_render_idx");
    long cn = lbt_export_global("gem32_count");
    if (fn <= 0 || cn <= 0)
        return;
    long (*g32_count)(void) = (void *)(uintptr_t)cn;
    long (*g32_render)(uint32_t, uint8_t *, uint32_t, uint32_t,
                       uint32_t) = (void *)(uintptr_t)fn;
    long n = g32_count();
    if (n != (long)PGV32_ICON_COUNT) {
        kprintf("[gem] gem32: pack count %ld != %u - refused\n", n,
                (unsigned)PGV32_ICON_COUNT);
        return;
    }
    for (unsigned i = 0; i < (unsigned)n; i++) {
        g32_ok[i] =
            g32_render(i, g32_px[i], G32_SZ, G32_SZ, 0x000000) > 0 &&
            g32_render(i, g32_sm[i], G32_SMALL, G32_SMALL, 0x000000) > 0;
        if (g32_ok[i])
            g32_ready++;
    }
    kprintf("[gem] gem32: %u/%u pack icons rendered via loader\n",
            g32_ready, (unsigned)PGV32_ICON_COUNT);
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

    /* 0.32.0: PGV icon column, decoded by libpgv - alpha-blended
       over the wallpaper, labels from the gem font */
    for (unsigned i = 0; i < PGV_ICON_COUNT; i++) {
        if (!pgv_desk_ok[i])
            continue;
        uint32_t ix = 16, iy = TOP_H + 12 + i * (PGV_DESK_SZ + 34);
        for (uint32_t y = 0; y < PGV_DESK_SZ; y++) {
            uint32_t *row = video_fb() + (iy + y) * (video_pitch() / 4);
            const uint8_t *px = pgv_desk_px[i] + y * PGV_DESK_SZ * 4;
            for (uint32_t x = 0; x < PGV_DESK_SZ; x++) {
                if (px[x * 4 + 3] > 127)
                    row[ix + x] = gfx_rgb(px[x * 4], px[x * 4 + 1],
                                          px[x * 4 + 2]);
            }
        }
        char lb[16];
        unsigned lo = 0;
        for (; pgv_icons[i].name[lo] && lo < sizeof(lb) - 1; lo++)
            lb[lo] = pgv_icons[i].name[lo];
        lb[lo] = 0;
        uint32_t tw = gfx_text_w(lb);
        gfx_text(ix + (PGV_DESK_SZ - tw) / 2, iy + PGV_DESK_SZ + 6, lb,
                 col_bar_fg);
    }

    /* top bar */
    gfx_rect(0, 0, W, TOP_H, col_bar_bg);
    gfx_rect(0, TOP_H, W, 1, col_accent);
    gfx_text(12, 6, "TavrixOS " TAVRIX_VERSION " - Gem", col_bar_fg);
    char top[96];
    top_line(top, sizeof(top));
    r_top_x = W - gfx_text_w(top) - 12;
    r_top_y = 6;
    gfx_text(r_top_x, r_top_y, top, col_bar_fg);

    /* welcome window - height fits the content (the old 470 left a
     * ~160 px dead band under the hint lines: the "messy desktop") */
    uint32_t wx = 140, wy = 88, ww = 744, wh = 330;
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

    /* notes window - moved up to balance the freed welcome band */
    uint32_t nx = 140, ny = 480, nw = 400, nh = 136;
    panel(nx, ny, nw, nh, "Gem notes");
    gfx_text(nx + 16, ny + 40, "BUG-053 fixed: double cursor at boot.",
             col_text);
    gfx_text(nx + 16, ny + 62, "census guard: one stamp or no boot.",
             col_text);
    gfx_text(nx + 16, ny + 84, "start menu: restart / shut down.",
             col_dim);

    /* taskbar: geometry from the anchor grid, draw and hit-test share it */
    uint32_t ty = video_height() - TB_H;
    gfx_rect(0, ty, video_width(), TB_H, col_task_bg);
    gfx_rect(0, ty, video_width(), 1, col_accent);
    for (uint32_t i = 0; i < 4; i++)
        bar_button(tb_btns[i].x, BTN_Y(), tb_btns[i].w, BTN_H,
                   tb_btns[i].label);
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
            case WIN_ACCOUNTS: draw_accounts(); break;
            case WIN_FILES: draw_files(); break;
            case WIN_TASKMGR: draw_taskmgr(); break;
            case WIN_CONTROL: draw_control(); break;
            }
        }
    }

    draw_menu();                           /* popup: on top of windows  */
    if (!repaint_skip_cursor)
        cursor_paint();
}

/* ---- click routing (gem thread context) ---- */
static void gem_click(uint32_t cx, uint32_t cy) {
    bool acted = false;
    if (taskbar_hit(cx, cy)) {             /* the taskbar strip         */
        if (tb_hit(0, cx, cy)) {           /* Start: toggle the menu    */
            menu_open = !menu_open;
            if (menu_open)
                menu_open_draw();          /* incremental, no full paint */
            else
                menu_close_draw();
            kprintf("[gem] start menu -> %s\n",
                    menu_open ? "open" : "closed");
        } else if (tb_hit(1, cx, cy)) {
            win_toggle(WIN_SHELL);
            acted = true;
        } else if (tb_hit(2, cx, cy)) {
            win_toggle(WIN_TESTS);
            acted = true;
        } else if (tb_hit(3, cx, cy)) {
            win_toggle(WIN_ABOUT);
            acted = true;
        }
    } else {
        /* window buttons are handled in gem_press before the raise/drag
           router - nothing to do here for window hits */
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
        tb_t b = title_button_at(g, cx, cy);
        if (b == TB_CLOSE) {               /* buttons act, never raise  */
            g->open = false;
            g->minimized = false;
            g->maxed = false;
            gem_desktop_repaint();
            kprintf("[gem] window %d closed\n", hit);
            return false;
        }
        if (b == TB_MAX) {
            win_max_toggle(hit);
            kprintf("[gem] window %d %s\n", hit,
                    g->maxed ? "maximized" : "restored");
            return false;
        }
        if (b == TB_MIN) {
            g->open = false;               /* taskbar button brings it  */
            g->minimized = true;           /* back (win_toggle clears)  */
            gem_desktop_repaint();
            kprintf("[gem] window %d minimized\n", hit);
            return false;
        }
        if (g->z < z_top) {
            g->z = ++z_top;                /* bring_window_to_top       */
            gem_desktop_repaint();
        }
        if (cy < g->y + TITLE_H) {
            cursor_erase();
            /* ghost fix (two frames from one spot): capture the screen
             * WITHOUT the dragged window so the per-step restore puts
             * the true background over the old rect. The old snapshot
             * contained the window itself - restoring from it re-stamped
             * the window at its old position and left a second copy
             * behind every drag. Two full repaints, grab-time only. */
            bool vis = g->open;
            g->open = false;
            repaint_skip_cursor = true;
            gem_desktop_repaint();         /* background without it     */
            repaint_skip_cursor = false;
            g->open = vis;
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
            gem_desktop_repaint();         /* window back on top        */
            dragging = true;
            drag_win = hit;
            drag_offx = cx - g->x;
            drag_offy = cy - g->y;
            kprintf("[gem] drag start win %d\n", hit);
            return true;
        }
        if (hit == WIN_ACCOUNTS) {
            accounts_click_body(cx, cy);
            return false;
        }
        if (hit == WIN_FILES) {
            files_click_body(cx, cy);
            return false;
        }
        if (hit == WIN_CONTROL) {
            control_click_body(cx, cy);
            return false;
        }
        if (hit == WIN_TASKMGR) {
            tm_click_body(cx, cy);
            return false;
        }
        return false;                      /* body press: raise only    */
    }
    gem_click(cx, cy);
    return false;
}

/* put the true background back over the window's OLD rectangle. The
 * grab-time snapshot was taken with the dragged window hidden, so this
 * restores wallpaper/other windows exactly - restoring from a snapshot
 * that still contained the window was what re-stamped it at the old
 * spot (the duplicate-frame bug). Without a snapshot (heap refused the
 * block) fall back to the full repaint: correct, just slow. */
static void drag_restore(uint32_t ox, uint32_t oy, const gwin_t *g) {
    if (!snap_screen) {
        gem_desktop_repaint();
        return;
    }
    uint32_t W = video_width(), H = video_height();
    uint32_t x0 = ox, y0 = oy;
    uint32_t xe = ox + g->w, ye = oy + g->h;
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
        case WIN_ACCOUNTS: draw_accounts(); break;
        case WIN_FILES: draw_files(); break;
        case WIN_CONTROL: draw_control(); break;
        case WIN_TASKMGR: draw_taskmgr(); break;
        }
    }
    cursor_paint();
}

/* ---- 0.28.0 User Control Panel (was the 0.26 accounts window) ----
 * One window, three modes: LIST is the overview (rows + profile +
 * the three actions the roadmap asked for: add user / delete user /
 * password), ADD is the new-account form, PASSWD sets a password for
 * the selected account (the admin row by default - exactly the
 * "change admin password" box). Mode rows share one widget panel;
 * gui_set_hidden() hides the two rows that do not belong to the
 * active mode, gui_click() and the draw loop skip hidden widgets.
 * Mutations stay admin-gated (login_current) and go through the same
 * registry calls the shell uses via SYS_USERS_ADMIN. */
enum { ACC_LIST, ACC_ADD, ACC_PASSWD };
static gui_panel_t   acc_panel;
static gui_widget_t *acc_wlist, *acc_wprofile;
static gui_widget_t *acc_wopen_add, *acc_wdelete, *acc_wopen_pw;
static gui_widget_t *acc_wname, *acc_wtype, *acc_wcreate, *acc_wcancel;
static gui_widget_t *acc_wpw, *acc_wset, *acc_wcancel2;
static char          acc_name_buf[USER_NAME_MAX];
static char          acc_pw_buf[USER_PW_MAX + 1];
static char          acc_prof_buf[96];
static char          acc_hint_buf[96];
static char          acc_row_buf[USER_ACCOUNTS_MAX][48];
static user_type_t   acc_new_type = USER_TYPE_STANDARD;
static bool          acc_built;
static int           acc_mode = ACC_LIST;
static const char   *acc_type_caps[3] = {
    "type: admin", "type: standard", "type: guest"
};

static void draw_accounts(void);
static void accounts_rows_refresh(void);
static void accounts_mode_apply(void);

static void accounts_panel_build(void) {
    if (acc_built)
        return;
    gui_panel_init(&acc_panel);
    gui_rect_t r;
    r = (gui_rect_t){ 0, 0, 480, 16 };
    gui_add(&acc_panel, GUI_LABEL, r, "user accounts control panel - "
            "pick an action below, or a row first");
    r = (gui_rect_t){ 0, 20, 460, 176 };
    acc_wlist = gui_add(&acc_panel, GUI_LIST, r, 0);
    r = (gui_rect_t){ 0, 200, 480, 16 };
    acc_wprofile = gui_add(&acc_panel, GUI_LABEL, r, "");
    acc_wprofile->text = acc_prof_buf;
    r = (gui_rect_t){ 0, 218, 480, 16 };
    gui_add(&acc_panel, GUI_LABEL, r, "");   /* hint, text = acc_hint_buf */
    acc_panel.w[acc_panel.n - 1].text = acc_hint_buf;
    /* LIST row */
    r = (gui_rect_t){ 0, 240, 110, 24 };
    acc_wopen_add = gui_add(&acc_panel, GUI_BUTTON, r, "add user");
    r = (gui_rect_t){ 120, 240, 130, 24 };
    acc_wdelete = gui_add(&acc_panel, GUI_BUTTON, r, "delete user");
    r = (gui_rect_t){ 260, 240, 120, 24 };
    acc_wopen_pw = gui_add(&acc_panel, GUI_BUTTON, r, "password");
    /* ADD row */
    r = (gui_rect_t){ 0, 244, 40, 16 };
    gui_add(&acc_panel, GUI_LABEL, r, "name:");
    r = (gui_rect_t){ 44, 240, 170, 24 };
    acc_wname = gui_add(&acc_panel, GUI_TEXTLINE, r, 0);
    gui_textline_buf(acc_wname, acc_name_buf, sizeof(acc_name_buf), false);
    r = (gui_rect_t){ 224, 240, 130, 24 };
    acc_wtype = gui_add(&acc_panel, GUI_BUTTON, r,
                        acc_type_caps[acc_new_type]);
    r = (gui_rect_t){ 364, 240, 62, 24 };
    acc_wcreate = gui_add(&acc_panel, GUI_BUTTON, r, "create");
    r = (gui_rect_t){ 436, 240, 58, 24 };
    acc_wcancel = gui_add(&acc_panel, GUI_BUTTON, r, "cancel");
    /* PASSWD row */
    r = (gui_rect_t){ 0, 244, 40, 16 };
    gui_add(&acc_panel, GUI_LABEL, r, "pw:");
    r = (gui_rect_t){ 44, 240, 220, 24 };
    acc_wpw = gui_add(&acc_panel, GUI_TEXTLINE, r, 0);
    gui_textline_buf(acc_wpw, acc_pw_buf, sizeof(acc_pw_buf), true);
    r = (gui_rect_t){ 274, 240, 62, 24 };
    acc_wset = gui_add(&acc_panel, GUI_BUTTON, r, "set");
    r = (gui_rect_t){ 346, 240, 66, 24 };
    acc_wcancel2 = gui_add(&acc_panel, GUI_BUTTON, r, "cancel");
    acc_mode = ACC_LIST;
    accounts_mode_apply();
    accounts_rows_refresh();
    acc_built = true;
}

/* visibility + focus + hint per mode */
static void accounts_mode_apply(void) {
    bool list = acc_mode == ACC_LIST, add = acc_mode == ACC_ADD,
         pw = acc_mode == ACC_PASSWD;
    gui_set_hidden(acc_wopen_add, !list);
    gui_set_hidden(acc_wdelete, !list);
    gui_set_hidden(acc_wopen_pw, !list);
    gui_set_hidden(acc_wname, !add);
    gui_set_hidden(acc_wtype, !add);
    gui_set_hidden(acc_wcreate, !add);
    gui_set_hidden(acc_wcancel, !add);
    gui_set_hidden(acc_wpw, !pw);
    gui_set_hidden(acc_wset, !pw);
    gui_set_hidden(acc_wcancel2, !pw);
    acc_panel.w[3].text = acc_hint_buf;
    if (add)
        ksprintf(acc_hint_buf, sizeof(acc_hint_buf),
                 "add user - name + type, create or cancel (Enter = "
                 "create)");
    else if (pw)
        ksprintf(acc_hint_buf, sizeof(acc_hint_buf),
                 "password for '%s' - dots, set or cancel (Enter = set)",
                 acc_prof_buf[0] && acc_wlist->sel < user_count()
                     ? get_all_users_list()[acc_wlist->sel].username
                     : "?");
    else
        ksprintf(acc_hint_buf, sizeof(acc_hint_buf),
                 "pick an action: add user, delete user, password - "
                 "keys: a = add, p = password, q = close");
    /* the focused textline follows the mode */
    gui_widget_t *target = add ? acc_wname : (pw ? acc_wpw : 0);
    acc_panel.focus = -1;
    for (uint32_t i = 0; i < acc_panel.n; i++) {
        acc_panel.w[i].focus = &acc_panel.w[i] == target;
        if (acc_panel.w[i].focus)
            acc_panel.focus = (int)i;
    }
}

static void accounts_rows_refresh(void) {
    const user_account_t *t = get_all_users_list();
    uint32_t n = user_count();
    for (uint32_t i = 0; i < n; i++)
        ksprintf(acc_row_buf[i], sizeof(acc_row_buf[i]),
                 "%u  %-14s %-8s %s", t[i].uid, t[i].username,
                 user_type_str(t[i].type),
                 t[i].has_pw ? "pw set" : "no pw");
    gui_list_set_rows(acc_wlist, n);
    if (acc_wlist->sel < n) {
        const user_account_t *u = find_user_by_uid(
            t[acc_wlist->sel].uid);
        ksprintf(acc_prof_buf, sizeof(acc_prof_buf),
                 "profile: uid %u '%s' (%s) - password: %s",
                 u->uid, u->username, user_type_str(u->type),
                 u->has_pw ? "set" : "none");
    } else
        acc_prof_buf[0] = 0;
    accounts_mode_apply();             /* hint names the current row   */
}

/* the create action, shared by the button and the Enter key */
static void accounts_do_create(void) {
    const login_t *ses = login_current();
    if (!ses || ses->type != USER_TYPE_ADMIN) {
        kprintf("[gem] accounts: create needs an admin session\n");
        return;
    }
    const char *nm = gui_textline_text(acc_wname);
    int uid = users_create(nm, acc_new_type);
    kprintf("[gem] accounts: create '%s' as %s -> %s\n", nm,
            user_type_str(acc_new_type),
            uid > 0 ? "ok" : "refused (taken/invalid/full)");
    if (uid > 0) {
        gui_textline_clear(acc_wname);
        acc_mode = ACC_LIST;           /* back to the overview         */
        accounts_mode_apply();
    }
    accounts_rows_refresh();
}

/* the password box: sets the selected account's password (the admin
 * row by default - the roadmap's "change admin password"). Guests are
 * refused by the registry itself. */
static void accounts_do_passwd(void) {
    const login_t *ses = login_current();
    if (!ses || ses->type != USER_TYPE_ADMIN) {
        kprintf("[gem] accounts: password change needs an admin "
                "session\n");
        return;
    }
    uint32_t n = user_count();
    if (!n || acc_wlist->sel >= n) {
        kprintf("[gem] accounts: password - no row selected\n");
        return;
    }
    const user_account_t *u = &get_all_users_list()[acc_wlist->sel];
    const char *pw = gui_textline_text(acc_wpw);
    bool ok = users_set_password(u->uid, pw);
    kprintf("[gem] accounts: password for '%s' -> %s\n", u->username,
            ok ? "set (salted sha256 + new recovery question)"
               : "refused (guest / empty / too long)");
    gui_textline_clear(acc_wpw);
    if (ok) {
        acc_mode = ACC_LIST;
        accounts_mode_apply();
    }
    accounts_rows_refresh();
}

static void accounts_click_body(uint32_t cx, uint32_t cy) {
    gwin_t *g = &wins[WIN_ACCOUNTS];
    uint32_t lx = cx - (g->x + 10), ly = cy - (g->y + 34);
    gui_click(&acc_panel, lx, ly);
    bool act = false;
    if (acc_wopen_add->armed) {
        acc_wopen_add->armed = false;
        acc_mode = ACC_ADD;
        gui_textline_clear(acc_wname);
        acc_new_type = USER_TYPE_STANDARD;
        acc_wtype->text = acc_type_caps[acc_new_type];
        accounts_rows_refresh();
        act = true;
    }
    if (acc_wopen_pw->armed) {
        acc_wopen_pw->armed = false;
        acc_mode = ACC_PASSWD;
        gui_textline_clear(acc_wpw);
        accounts_rows_refresh();
        act = true;
    }
    if (acc_wcreate->armed) {
        acc_wcreate->armed = false;
        accounts_do_create();
        act = true;
    }
    if (acc_wset->armed) {
        acc_wset->armed = false;
        accounts_do_passwd();
        act = true;
    }
    if (acc_wcancel->armed || acc_wcancel2->armed) {
        acc_wcancel->armed = false;
        acc_wcancel2->armed = false;
        acc_mode = ACC_LIST;
        accounts_rows_refresh();
        act = true;
    }
    if (acc_wdelete->armed) {
        acc_wdelete->armed = false;
        const login_t *ses = login_current();
        if (!ses || ses->type != USER_TYPE_ADMIN) {
            kprintf("[gem] accounts: delete needs an admin session\n");
            accounts_rows_refresh();
            draw_accounts();
            return;
        }
        uint32_t n = user_count();
        if (n && acc_wlist->sel < n) {
            uint32_t uid = get_all_users_list()[acc_wlist->sel].uid;
            bool ok = users_delete(uid);
            kprintf("[gem] accounts: delete uid %u -> %s\n",
                    (unsigned)uid, ok ? "ok" : "refused (owner/last "
                    "admin)");
        } else
            kprintf("[gem] accounts: delete - no row selected\n");
        accounts_rows_refresh();
        act = true;
    }
    if (acc_wtype->armed) {
        acc_wtype->armed = false;
        acc_new_type = (user_type_t)((acc_new_type + 1) % 3);
        acc_wtype->text = acc_type_caps[acc_new_type];
        act = true;
    }
    if (act)
        draw_accounts();
}

/* keyboard into the control panel: Enter submits the active form,
 * a/p open the add-user / password forms straight from the overview */
static void accounts_key(char c) {
    if (c == '\r' || c == '\n') {
        if (acc_mode == ACC_ADD)
            accounts_do_create();
        else if (acc_mode == ACC_PASSWD)
            accounts_do_passwd();
    } else if (acc_mode == ACC_LIST && (c == 'q' || c == 'Q')) {
        win_toggle(WIN_ACCOUNTS);      /* keyboard close from the desk */
        return;
    } else if (acc_mode == ACC_LIST && (c == 'a' || c == 'A')) {
        acc_mode = ACC_ADD;
        gui_textline_clear(acc_wname);
        acc_new_type = USER_TYPE_STANDARD;
        acc_wtype->text = acc_type_caps[acc_new_type];
        kprintf("[gem] accounts: add-user form opened (name + type, "
                "Enter = create)\n");
        accounts_rows_refresh();
    } else if (acc_mode == ACC_LIST && (c == 'p' || c == 'P')) {
        acc_mode = ACC_PASSWD;
        gui_textline_clear(acc_wpw);
        uint32_t n = user_count();
        kprintf("[gem] accounts: password form opened for '%s'\n",
                n && acc_wlist->sel < n
                    ? get_all_users_list()[acc_wlist->sel].username
                    : "?");
        accounts_rows_refresh();
    } else
        gui_key(&acc_panel, c);
    draw_accounts();
}

static void draw_accounts(void) {
    gwin_t *g = &wins[WIN_ACCOUNTS];
    if (!g->open || !acc_built)
        return;
    window(g->x, g->y, g->w, g->h, g->title);
    uint32_t ox = g->x + 10, oy = g->y + 34;
    for (uint32_t i = 0; i < acc_panel.n; i++) {
        const gui_widget_t *w = &acc_panel.w[i];
        if (w->hidden)
            continue;
        uint32_t x = ox + w->r.x, y = oy + w->r.y;
        switch (w->kind) {
        case GUI_LABEL:
            gfx_text(x, y, w->text, col_dim);
            break;
        case GUI_LIST: {
            gfx_frame(x, y, w->r.w, w->r.h, col_win_bg, col_win_border);
            uint32_t row_h = w->r.h / 8;   /* 8 visible rows            */
            for (uint32_t rrow = 0; rrow < w->rows && rrow < 8; rrow++) {
                uint32_t ry = y + rrow * row_h;
                if (rrow == w->sel)
                    gfx_rect(x + 1, ry, w->r.w - 2, row_h,
                             col_menu_hover);
                gfx_text(x + 8, ry + 3, acc_row_buf[rrow], col_text);
            }
            break;
        }
        case GUI_TEXTLINE: {
            gfx_rect(x, y, w->r.w, w->r.h, col_bar_bg);
            gfx_frame(x, y, w->r.w, w->r.h, col_bar_bg,
                      w->focus ? col_accent : col_btn_border);
            if (w->secret && w->len) {
                char dots[40];
                for (uint32_t d = 0; d < w->len && d < sizeof(dots) - 1;
                     d++)
                    dots[d] = '*';
                dots[w->len < sizeof(dots) - 1 ? w->len
                     : sizeof(dots) - 1] = 0;
                gfx_text(x + 6, y + 4, dots, col_text);
            } else if (w->len)
                gfx_text(x + 6, y + 4, w->buf, col_text);
            if (w->focus)                  /* caret bar after the text */
                gfx_rect(x + 8 + gfx_text_w(w->buf), y + 3, 2,
                         w->r.h - 6, col_cursor_line);
            break;
        }
        case GUI_BUTTON: {
            uint32_t bg = w->armed ? col_accent : col_btn_bg;
            gfx_rect(x, y, w->r.w, w->r.h, bg);
            gfx_frame(x, y, w->r.w, w->r.h, bg, col_btn_border);
            uint32_t tw = gfx_text_w(w->text);
            gfx_text(x + (w->r.w - tw) / 2, y + 4, w->text, col_bar_fg);
            break;
        }
        }
    }
}

/* ---- 0.28.0 Files window: the per-user workspace browser ----
 * Shows the signed-in account's own users/<name>/ tree (every tier -
 * admin included - sees exactly its own workspace, which is the
 * roadmap's isolation rule). new file respects the guest cap through
 * login_guest_can_create, trash goes through the 0.25 trash bin, so
 * deletions stay recoverable. */
static gui_panel_t   fil_panel;
static gui_widget_t *fil_wopen, *fil_wup;
static gui_widget_t *fil_wlist, *fil_wname, *fil_wnew, *fil_wtrash,
                    *fil_wrefresh;
static char          fil_name_buf[48];
static char          fil_status_buf[96];
static char          fil_title_buf[64];
static char          fil_row_buf[16][48];
static store_ent_t   fil_ents[16];
static unsigned      fil_n;
static bool          fil_built;
static char          fil_dir[96];      /* 0.33.0: "" = C: root view   */

static void draw_files(void);
static void files_refresh(void);

static void files_ws_path(char *out, size_t cap) {
    const login_t *ses = login_current();
    out[0] = 0;
    if (!ses)
        return;
    size_t j = 0;
    for (; j + 1 < cap && "users/"[j]; j++)
        out[j] = "users/"[j];
    for (size_t k = 0; ses->name[k] && j + 1 < cap; k++, j++)
        out[j] = ses->name[k];
    out[j] = 0;
}

static bool file_name_ok(const char *s) {
    if (!s || !s[0])
        return false;
    for (size_t i = 0; s[i]; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                  c == '_';
        if (!ok || i >= 40)
            return false;
    }
    return true;
}

static void files_panel_build(void) {
    if (fil_built)
        return;
    gui_panel_init(&fil_panel);
    gui_rect_t r;
    r = (gui_rect_t){ 0, 0, 480, 16 };
    gui_add(&fil_panel, GUI_LABEL, r, "");
    fil_panel.w[fil_panel.n - 1].text = fil_title_buf;
    r = (gui_rect_t){ 0, 20, 460, 176 };
    fil_wlist = gui_add(&fil_panel, GUI_LIST, r, 0);
    r = (gui_rect_t){ 0, 200, 480, 16 };
    gui_add(&fil_panel, GUI_LABEL, r, "");
    fil_panel.w[fil_panel.n - 1].text = fil_status_buf;
    r = (gui_rect_t){ 0, 244, 40, 16 };
    gui_add(&fil_panel, GUI_LABEL, r, "file:");
    r = (gui_rect_t){ 44, 240, 200, 24 };
    fil_wname = gui_add(&fil_panel, GUI_TEXTLINE, r, 0);
    gui_textline_buf(fil_wname, fil_name_buf, sizeof(fil_name_buf),
                     false);
    r = (gui_rect_t){ 254, 240, 64, 24 };
    fil_wnew = gui_add(&fil_panel, GUI_BUTTON, r, "new");
    r = (gui_rect_t){ 324, 240, 56, 24 };
    fil_wtrash = gui_add(&fil_panel, GUI_BUTTON, r, "trash");
    r = (gui_rect_t){ 386, 240, 56, 24 };
    fil_wrefresh = gui_add(&fil_panel, GUI_BUTTON, r, "refr");
    r = (gui_rect_t){ 386, 268, 28, 24 };
    fil_wup = gui_add(&fil_panel, GUI_BUTTON, r, "^");
    r = (gui_rect_t){ 418, 268, 56, 24 };
    fil_wopen = gui_add(&fil_panel, GUI_BUTTON, r, "open");
    fil_built = true;
}

static void files_do_open(void);
static void files_do_up(void);

static void files_refresh(void) {
    const login_t *ses = login_current();
    fil_n = 0;
    if (!ses) {
        ksprintf(fil_title_buf, sizeof(fil_title_buf),
                 "workspace: (no session)");
        ksprintf(fil_status_buf, sizeof(fil_status_buf),
                 "sign in to see your workspace");
        gui_list_set_rows(fil_wlist, 0);
        return;
    }
    /* 0.33.0: the drive view - C: TFSS, windows-style. The root lists
       the system folders; deeper levels are real TFSS directories. */
    if (!fil_dir[0]) {
        static const char *root_dirs[3] = { "operation", "program",
                                            "user" };
        for (unsigned i = 0; i < 3; i++) {
            ksprintf(fil_ents[i].name, sizeof(fil_ents[i].name), "%s",
                     root_dirs[i]);
            fil_ents[i].is_dir = true;
            fil_ents[i].size = 0;
            ksprintf(fil_row_buf[i], sizeof(fil_row_buf[i]),
                     "%-26s %s", root_dirs[i], "<dir>");
        }
        fil_n = 3;
        gui_list_set_rows(fil_wlist, 3);
        ksprintf(fil_title_buf, sizeof(fil_title_buf),
                 "C: TFSS (system drive)");
        ksprintf(fil_status_buf, sizeof(fil_status_buf),
                 "%u folder(s) - select one and press open", fil_n);
        return;
    }
    ksprintf(fil_title_buf, sizeof(fil_title_buf), "C: %s (%s)",
             fil_dir, user_type_str(ses->type));
    char ws[64];
    size_t wo = 0;
    for (; fil_dir[wo] && wo + 1 < sizeof(ws); wo++)
        ws[wo] = fil_dir[wo];
    ws[wo] = 0;
    bool got = store_list(ws, fil_ents, 16, &fil_n);
    for (unsigned i = 0; i < fil_n && i < 16; i++) {
        char sz[16];
        if (fil_ents[i].is_dir)
            ksprintf(sz, sizeof(sz), "<dir>");
        else
            ksprintf(sz, sizeof(sz), "%u B", fil_ents[i].size);
        ksprintf(fil_row_buf[i], sizeof(fil_row_buf[i]), "%-26s %s",
                 fil_ents[i].name, sz);
    }
    gui_list_set_rows(fil_wlist, got ? fil_n : 0);
    if (ses->type == USER_TYPE_GUEST) {
        unsigned used = 0;
        for (unsigned i = 0; i < fil_n && i < 16; i++)
            if (!fil_ents[i].is_dir)
                used++;
        ksprintf(fil_status_buf, sizeof(fil_status_buf),
                 "%u item(s) - guest cap: %u of %u files used", fil_n,
                 used, (unsigned)GUEST_MAX_FILES);
    } else
        ksprintf(fil_status_buf, sizeof(fil_status_buf),
                 "%u item(s) in C:%s - open enters folders", fil_n,
                 fil_dir[0] ? fil_dir : "\"");
}

/* 0.33.0: enter the selected folder (root 'user' maps to users/) */
static void files_do_open(void) {
    if (!fil_n || fil_wlist->sel >= fil_n) {
        kprintf("[gem] files: open - no row selected\n");
        return;
    }
    store_ent_t *e = &fil_ents[fil_wlist->sel];
    if (!e->is_dir) {
        ksprintf(fil_status_buf, sizeof(fil_status_buf),
                 "'%s' - %u B file (read-only view)", e->name,
                 e->size);
        kprintf("[gem] files: '%s' is a file - %u B\n", e->name,
                e->size);
        return;
    }
    char nxt[96];
    size_t o = 0;
    if (fil_dir[0] == 0 && !strcmp(e->name, "user")) {
        for (; "users"[o]; o++)
            nxt[o] = "users"[o];       /* C:\user -> users tree      */
    } else {
        for (; fil_dir[o]; o++)
            nxt[o] = fil_dir[o];
        if (o > 0 && o + 1 < sizeof(nxt))
            nxt[o++] = '/';     /* no leading slash: TFSS paths are
                                   root-relative (split_parent refuses
                                   a leading '/') */
        for (size_t k = 0; e->name[k] && o + 1 < sizeof(nxt); k++, o++)
            nxt[o] = e->name[k];
    }
    nxt[o] = 0;
    for (size_t k = 0; k + 1 < sizeof(fil_dir) && nxt[k]; k++)
        fil_dir[k] = nxt[k];
    fil_dir[o < sizeof(fil_dir) ? o : sizeof(fil_dir) - 1] = 0;
    files_refresh();
}

/* 0.33.0: one level up; at root go back to the C: view */
static void files_do_up(void) {
    if (!fil_dir[0]) {
        files_refresh();
        return;
    }
    size_t o = 0;
    while (fil_dir[o])
        o++;
    while (o > 0 && fil_dir[o - 1] != '/')
        o--;
    fil_dir[o ? o - 1 : 0] = 0;
    files_refresh();
}

static void files_do_new(void) {
    const login_t *ses = login_current();
    if (!ses) {
        kprintf("[gem] files: no session\n");
        return;
    }
    const char *nm = gui_textline_text(fil_wname);
    if (!file_name_ok(nm)) {
        kprintf("[gem] files: bad file name '%s'\n", nm);
        return;
    }
    char ws[64], p[96];
    files_ws_path(ws, sizeof(ws));
    size_t o = 0;
    for (; ws[o] && o + 1 < sizeof(p); o++)
        p[o] = ws[o];
    if (o + 1 < sizeof(p))
        p[o++] = '/';
    for (size_t k = 0; nm[k] && o + 1 < sizeof(p); k++, o++)
        p[o] = nm[k];
    p[o] = 0;
    if (!login_guest_can_create(p)) {
        kprintf("[gem] files: guest cap reached (%u files)\n",
                (unsigned)GUEST_MAX_FILES);
        return;
    }
    store_mkdir(ws);                   /* the selftests re-create the
                                          fs: restore the workspace if
                                          it vanished (EEXIST is ok)   */
    bool ok = store_put(p, "new\n", 4);
    kprintf("[gem] files: create '%s' -> %s\n", p,
            ok ? "ok" : "refused");
    if (ok)
        gui_textline_clear(fil_wname);
    files_refresh();
}

static void files_do_trash(void) {
    const login_t *ses = login_current();
    if (!ses) {
        kprintf("[gem] files: no session\n");
        return;
    }
    if (!fil_n || fil_wlist->sel >= fil_n) {
        kprintf("[gem] files: trash - no row selected\n");
        return;
    }
    store_ent_t *e = &fil_ents[fil_wlist->sel];
    if (e->is_dir) {
        kprintf("[gem] files: '%s' is a folder - files only\n",
                e->name);
        return;
    }
    char ws[64], p[96];
    files_ws_path(ws, sizeof(ws));
    size_t o = 0;
    for (; ws[o] && o + 1 < sizeof(p); o++)
        p[o] = ws[o];
    if (o + 1 < sizeof(p))
        p[o++] = '/';
    for (size_t k = 0; e->name[k] && o + 1 < sizeof(p); k++, o++)
        p[o] = e->name[k];
    p[o] = 0;
    bool ok = store_trash(p);
    kprintf("[gem] files: trash '%s' -> %s\n", p,
            ok ? "ok (recoverable)" : "refused");
    files_refresh();
}

static void files_click_body(uint32_t cx, uint32_t cy) {
    gwin_t *g = &wins[WIN_FILES];
    uint32_t lx = cx - (g->x + 10), ly = cy - (g->y + 34);
    gui_click(&fil_panel, lx, ly);
    bool act = false;
    if (fil_wnew->armed) {
        fil_wnew->armed = false;
        files_do_new();
        act = true;
    }
    if (fil_wtrash->armed) {
        fil_wtrash->armed = false;
        files_do_trash();
        act = true;
    }
    if (fil_wrefresh->armed) {
        fil_wrefresh->armed = false;
        files_refresh();
        act = true;
    }
    if (fil_wopen->armed) {
        fil_wopen->armed = false;
        files_do_open();
        act = true;
    }
    if (fil_wup->armed) {
        fil_wup->armed = false;
        files_do_up();
        act = true;
    }
    if (act)
        draw_files();
}

static void files_key(char c) {
    if (c == '\r' || c == '\n')
        files_do_new();                /* Enter = new file             */
    else
        gui_key(&fil_panel, c);
    draw_files();
}

/* ---- 0.30.0 Task Manager (tmr.tosr): live system snapshot ----
 * The system-layer task manager: every number here is live kernel
 * state - the thread table comes from the scheduler's own list, the
 * memory gauge from pmm, the program layers from the exec subsystem
 * (tosr registry + installed taex containers). Nothing is invented. */
static gui_panel_t   tm_panel;
static gui_widget_t *tm_wlist, *tm_wrefresh, *tm_wend;
static bool          tm_built;
static char          tm_gauge0[96], tm_gauge1[96], tm_gauge2[96],
                     tm_status[96];
static thread_info_t tm_thr[12];
static unsigned      tm_thr_n;
static char          tm_rows[12][64];

static void tm_panel_build(void) {
    if (tm_built)
        return;
    gui_panel_init(&tm_panel);
    gui_rect_t r;
    r = (gui_rect_t){ 0, 6, 540, 16 };
    gui_add(&tm_panel, GUI_LABEL, r, "");
    tm_panel.w[tm_panel.n - 1].text = tm_gauge0;
    r = (gui_rect_t){ 0, 26, 540, 16 };
    gui_add(&tm_panel, GUI_LABEL, r, "");
    tm_panel.w[tm_panel.n - 1].text = tm_gauge1;
    r = (gui_rect_t){ 0, 46, 540, 16 };
    gui_add(&tm_panel, GUI_LABEL, r, "");
    tm_panel.w[tm_panel.n - 1].text = tm_gauge2;
    r = (gui_rect_t){ 0, 70, 540, 240 };
    tm_wlist = gui_add(&tm_panel, GUI_LIST, r, 0);
    r = (gui_rect_t){ 0, 318, 540, 16 };
    gui_add(&tm_panel, GUI_LABEL, r, "");
    tm_panel.w[tm_panel.n - 1].text = tm_status;
    r = (gui_rect_t){ 0, 342, 110, 26 };
    tm_wrefresh = gui_add(&tm_panel, GUI_BUTTON, r, "refresh");
    r = (gui_rect_t){ 120, 342, 110, 26 };
    tm_wend = gui_add(&tm_panel, GUI_BUTTON, r, "End Task");
    tm_built = true;
}

static void tm_refresh(void) {
    tm_panel_build();
    tm_thr_n = threads_snapshot(tm_thr, 12);
    for (unsigned i = 0; i < tm_thr_n; i++)
        ksprintf(tm_rows[i], sizeof(tm_rows[i]),
                 "%-4llu %-10s %-8s nice%+d cpu+%llums",
                 (unsigned long long)tm_thr[i].id, tm_thr[i].name,
                 tm_thr[i].state, (int)tm_thr[i].nice,
                 (unsigned long long)tm_thr[i].cpu_time);
    gui_list_set_rows(tm_wlist, tm_thr_n);
    ksprintf(tm_gauge0, sizeof(tm_gauge0),
             "uptime %llu ms - memory %llu/%llu frames free",
             (unsigned long long)timer_ms(),
             (unsigned long long)pmm_free_frames(),
             (unsigned long long)pmm_total_frames());
    ksprintf(tm_gauge1, sizeof(tm_gauge1),
             "threads %u live, runnable %u, scheduler weight %llu",
             (unsigned)thread_count(),
             (unsigned)sched_runnable(),
             (unsigned long long)sched_total_weight());
    char apps[64];
    unsigned ao = 0;
    for (unsigned i = 0; i < 4; i++) {
        const char *nm = exec_taex_name(i);
        if (!nm)
            continue;
        int w = ksprintf(apps + ao, sizeof(apps) - ao, "%s%s",
                         ao ? " " : "", nm);
        if (w > 0)
            ao += (unsigned)w;
    }
    ksprintf(tm_gauge2, sizeof(tm_gauge2),
             "exec: tosr %u resident, taex %u installed %s",
             exec_tosr_count(), exec_taex_count(),
             ao ? apps : "(none)");
    ksprintf(tm_status, sizeof(tm_status),
             "tmr.tosr - live scheduler snapshot; refresh pulls it "
             "again");
}

static void tm_click_body(uint32_t cx, uint32_t cy) {
    gwin_t *g = &wins[WIN_TASKMGR];
    uint32_t lx = cx - (g->x + 10), ly = cy - (g->y + 34);
    gui_click(&tm_panel, lx, ly);
    if (tm_wrefresh->armed) {
        tm_wrefresh->armed = false;
        tm_refresh();
        draw_taskmgr();
    }
    if (tm_wend->armed) {
        tm_wend->armed = false;
        if (!tm_thr_n || tm_wlist->sel >= (long)tm_thr_n) {
            kprintf("[tmr] end task: no row selected\n");
        } else {
            thread_info_t *ti = &tm_thr[tm_wlist->sel];
            int r = thread_terminate(ti->id);
            kprintf("[tmr] end task '%s' (tid %llu) -> %s\n",
                    ti->name, (unsigned long long)ti->id,
                    r == 0 ? "terminated"
                           : (r == -3 ? "refused (kernel thread)"
                                      : "refused"));
        }
        tm_refresh();
        draw_taskmgr();
    }
}

static void draw_taskmgr(void) {
    gwin_t *g = &wins[WIN_TASKMGR];
    if (!g->open || !tm_built)
        return;
    window(g->x, g->y, g->w, g->h, g->title);
    uint32_t ox = g->x + 10, oy = g->y + 34;
    for (uint32_t i = 0; i < tm_panel.n; i++) {
        const gui_widget_t *w = &tm_panel.w[i];
        if (w->hidden)
            continue;
        uint32_t x = ox + w->r.x, y = oy + w->r.y;
        switch (w->kind) {
        case GUI_LABEL:
            gfx_text(x, y, w->text, col_dim);
            break;
        case GUI_LIST: {
            gfx_frame(x, y, w->r.w, w->r.h, col_win_bg, col_win_border);
            uint32_t row_h = w->r.h / 12;
            for (uint32_t rrow = 0; rrow < w->rows && rrow < 12;
                 rrow++) {
                uint32_t ry = y + rrow * row_h;
                if (rrow == w->sel)
                    gfx_rect(x + 1, ry, w->r.w - 2, row_h,
                             col_menu_hover);
                gfx_text(x + 8, ry + 3, tm_rows[rrow], col_text);
            }
            break;
        }
        case GUI_BUTTON: {
            uint32_t bg = w->armed ? col_accent : col_btn_bg;
            gfx_rect(x, y, w->r.w, w->r.h, bg);
            gfx_frame(x, y, w->r.w, w->r.h, bg, col_btn_border);
            uint32_t tw = gfx_text_w(w->text);
            gfx_text(x + (w->r.w - tw) / 2, y + 4, w->text,
                     col_bar_fg);
            break;
        }
        default:
            break;
        }
    }
}

static void draw_files(void) {
    gwin_t *g = &wins[WIN_FILES];
    if (!g->open || !fil_built)
        return;
    window(g->x, g->y, g->w, g->h, g->title);
    uint32_t ox = g->x + 10, oy = g->y + 34;
    for (uint32_t i = 0; i < fil_panel.n; i++) {
        const gui_widget_t *w = &fil_panel.w[i];
        if (w->hidden)
            continue;
        uint32_t x = ox + w->r.x, y = oy + w->r.y;
        switch (w->kind) {
        case GUI_LABEL:
            gfx_text(x, y, w->text, col_dim);
            break;
        case GUI_LIST: {
            gfx_frame(x, y, w->r.w, w->r.h, col_win_bg, col_win_border);
            uint32_t row_h = w->r.h / 8;
            for (uint32_t rrow = 0; rrow < w->rows && rrow < 8; rrow++) {
                uint32_t ry = y + rrow * row_h;
                if (rrow == w->sel)
                    gfx_rect(x + 1, ry, w->r.w - 2, row_h,
                             col_menu_hover);
                /* 0.33.0: a gem32 icon per row - folder for dirs,
                   doc for files */
                uint32_t tx = x + 8;
                if (rrow < fil_n) {
                    int ii = fil_ents[rrow].is_dir
                                 ? g32_idx_of("folder")
                                 : g32_idx_of("doc");
                    if (ii >= 0 && g32_ok[ii]) {
                        g32_blit((int32_t)(x + 6), (int32_t)(ry + (row_h > G32_SMALL ? (row_h - G32_SMALL) / 2 : 1)),
                                 G32_SMALL, g32_sm[ii]);
                        tx = x + 6 + G32_SMALL + 6;
                    }
                }
                gfx_text(tx, ry + 3, fil_row_buf[rrow], col_text);
            }
            break;
        }
        case GUI_TEXTLINE: {
            gfx_rect(x, y, w->r.w, w->r.h, col_bar_bg);
            gfx_frame(x, y, w->r.w, w->r.h, col_bar_bg,
                      w->focus ? col_accent : col_btn_border);
            if (w->len)
                gfx_text(x + 6, y + 4, w->buf, col_text);
            if (w->focus)
                gfx_rect(x + 8 + gfx_text_w(w->buf), y + 3, 2,
                         w->r.h - 6, col_cursor_line);
            break;
        }
        case GUI_BUTTON: {
            uint32_t bg = w->armed ? col_accent : col_btn_bg;
            gfx_rect(x, y, w->r.w, w->r.h, bg);
            gfx_frame(x, y, w->r.w, w->r.h, bg, col_btn_border);
            uint32_t tw = gfx_text_w(w->text);
            gfx_text(x + (w->r.w - tw) / 2, y + 4, w->text, col_bar_fg);
            break;
        }
        }
    }
}

/* ---- 0.28.0 Control Center: the roadmap's "control panel" ----
 * Windows-style: a sidebar of categories (Home + 8 modules), a header
 * card, and on Home a 2x4 grid of category cards with sub-lines, the
 * layout of the reference screenshot. Every module shows live kernel
 * state (pmm, rtc, store, trash, net, devtree) and the actionable
 * ones carry real buttons: theme switch, live arp probe, trash purge,
 * open Accounts/Files, reboot/shutdown via the same menu_action paths
 * as the start menu. Sidebar + cards are hit-tested by hand; module
 * buttons go through the gui toolkit panel per module. */
enum { CC_HOME, CC_SYS, CC_USERS, CC_NET, CC_APPEAR, CC_HW, CC_CLOCK,
       CC_STORE, CC_DM, CC_POWER, CC_COUNT };
#define CC_LINES 10
static gui_panel_t   cc_panels[CC_COUNT];  /* action buttons per module */
static gui_widget_t *cc_b_refresh_sys, *cc_b_users, *cc_b_probe,
                    *cc_b_theme[3], *cc_b_refresh_hw, *cc_b_refresh_clk,
                    *cc_b_files, *cc_b_purge, *cc_b_reboot,
                    *cc_b_shutdown;
static gui_widget_t *cc_b_dm, *dm_wname, *cc_b_update, *cc_b_add,
                    *cc_b_scan, *cc_b_refresh_dm;
static char          cc_line[CC_COUNT][CC_LINES][96];
static uint32_t      cc_line_n[CC_COUNT];
static bool          cc_built;
static uint16_t      cc_probe_seq;

/* ---- device manager tree (0.29.0, skeleton from the 1HrL
 * device_tree / devicemanager_gui reference: bus branches, leaf per
 * device, selection, update/add/scan actions) ---- */
enum { DM_B_ROOT, DM_B_PCI, DM_B_LEGACY, DM_B_INPUT, DM_B_USB,
       DM_B_OTHER, DM_B_COUNT };
#define DM_ROWS 22
typedef struct {
    char    label[72];
    uint8_t depth;                 /* 0 root, 1 branch, 2 leaf         */
    bool    branch;
    uint8_t bid;                   /* owning branch (collapse state)   */
    int     dev_idx;               /* devmgr index for update, else -1 */
    int     drv_idx;               /* drvman index (unclaimed), else -1*/
} dm_row_t;
static dm_row_t dm_rows[DM_ROWS];
static uint32_t dm_n;
static int      dm_sel = -1;       /* selected row                     */
static bool     dm_open[DM_B_COUNT] = { true, true, true, true, true,
                                        true };
static char         dm_name_buf[24];
static char         dm_stub_name[4][16];
static driver_t     dm_stub[4];
static unsigned     dm_stub_n;
static int          cc_hw_budget;  /* devtree line cap for CC_HW       */

/* dm_* helpers are declared at the top of the file */

static const char *cc_sidebar[CC_COUNT] = {
    "Home", "System", "Accounts", "Network", "Appearance",
    "Hardware", "Clock", "Storage", "Devices", "Power"
};
/* 0.33.0: one gem32 icon per module - sidebar and home cards */
static const char *cc_icon_name[CC_COUNT] = {
    "prog", "sec", "users", "globe", "theme",
    "speaker", "clockr", "drive", "dev", "power"
};

static const uint32_t cc_chip[CC_COUNT] = {
    0x4a90d9, 0xd94a4a, 0xd9a44a, 0x4ad97f, 0xb44ad9,
    0x4ab4d9, 0xd9d24a, 0x7fd94a, 0x4ad9b4, 0xd94a7f
};
static const char *cc_titles[CC_COUNT] = {
    "", "System and Security", "User Accounts",
    "Network and Internet", "Appearance and Personalization",
    "Hardware and Sound", "Clock and Region", "Storage",
    "Device Manager", "Power"
};
static const char *cc_sub[CC_COUNT] = {
    "",
    "review your computer's status, security and memory",
    "change account type, manage another account, passwords",
    "view network status, gateway mac, live arp probe",
    "change the theme, resolution and window chrome",
    "devices on the bus, device tree, drivers attached",
    "the rtc readout, unix seconds, system uptime",
    "disk usage and entries, trash bin, files window",
    "drivers as a tree - add, update, scan for changes",
    "reboot the machine, acpi shutdown, power state"
};
/* the Home grid keeps 8 cards; CC_DM opens from the Hardware card's
 * button and the sidebar row */
static const int cc_card_mod[8] = {
    CC_SYS, CC_USERS, CC_NET, CC_APPEAR,
    CC_HW, CC_CLOCK, CC_STORE, CC_POWER
};
/* card sub-lines on the Home grid (3 per card, image style) */
static const char *cc_card_sub[CC_COUNT - 1][3] = {
    { "review your computer's status", "ed25519 + sha256 verified",
      "tfsec signs every binary" },
    { "change account type", "manage another account",
      "set or change passwords" },
    { "view network status", "gateway and counters",
      "probe the link live" },
    { "change the theme", "resolution 1024x768x32",
      "pointer and windows" },
    { "devices on the pci bus", "device tree dump",
      "drivers attached" },
    { "the rtc readout", "unix seconds now", "system uptime" },
    { "disk usage and entries", "trash bin", "open the files window" },
    { "reboot the machine", "acpi shutdown", "power state" },
};

static void draw_control(void);
static void control_panel_build(void);
static void cc_module_refresh(int m);
static void control_click_body(uint32_t cx, uint32_t cy);
static void control_open_module(int m) {
    if (m < 0 || m >= CC_COUNT || m == cc_mod)
        return;
    cc_mod = m;
    if (m == CC_DM) {
        dm_rebuild();                  /* fresh registry snapshot       */
        /* the name field takes the keys (Enter = add driver)        */
        gui_panel_t *dp = &cc_panels[CC_DM];
        dp->focus = -1;
        for (uint32_t i = 0; i < dp->n; i++) {
            dp->w[i].focus = &dp->w[i] == dm_wname;
            if (dp->w[i].focus)
                dp->focus = (int)i;
        }
    } else
        cc_module_refresh(m);
    kprintf("[gem] control: module '%s' opened\n",
            cc_titles[m][0] ? cc_titles[m] : "Home");
}

static void control_panel_build(void) {
    if (cc_built)
        return;
    gui_rect_t r;
    for (int m = 0; m < CC_COUNT; m++)
        gui_panel_init(&cc_panels[m]);
    r = (gui_rect_t){ 196, 596, 120, 26 };
    cc_b_refresh_sys = gui_add(&cc_panels[CC_SYS], GUI_BUTTON, r,
                               "refresh");
    r = (gui_rect_t){ 196, 596, 190, 26 };
    cc_b_users = gui_add(&cc_panels[CC_USERS], GUI_BUTTON, r,
                         "open the accounts window");
    r = (gui_rect_t){ 196, 596, 160, 26 };
    cc_b_probe = gui_add(&cc_panels[CC_NET], GUI_BUTTON, r,
                         "arp probe now");
    r = (gui_rect_t){ 196, 596, 100, 26 };
    cc_b_theme[0] = gui_add(&cc_panels[CC_APPEAR], GUI_BUTTON, r,
                            "light");
    r = (gui_rect_t){ 306, 596, 100, 26 };
    cc_b_theme[1] = gui_add(&cc_panels[CC_APPEAR], GUI_BUTTON, r,
                            "dark");
    r = (gui_rect_t){ 416, 596, 120, 26 };
    cc_b_theme[2] = gui_add(&cc_panels[CC_APPEAR], GUI_BUTTON, r,
                            "contrast");
    r = (gui_rect_t){ 196, 596, 120, 26 };
    cc_b_refresh_hw = gui_add(&cc_panels[CC_HW], GUI_BUTTON, r,
                              "refresh");
    r = (gui_rect_t){ 326, 596, 180, 26 };
    cc_b_dm = gui_add(&cc_panels[CC_HW], GUI_BUTTON, r,
                      "open device manager");
    r = (gui_rect_t){ 196, 596, 120, 26 };
    cc_b_refresh_clk = gui_add(&cc_panels[CC_CLOCK], GUI_BUTTON, r,
                               "refresh");
    r = (gui_rect_t){ 196, 596, 130, 26 };
    cc_b_files = gui_add(&cc_panels[CC_STORE], GUI_BUTTON, r,
                         "open files");
    r = (gui_rect_t){ 336, 596, 140, 26 };
    cc_b_purge = gui_add(&cc_panels[CC_STORE], GUI_BUTTON, r,
                         "empty the trash");
    r = (gui_rect_t){ 196, 596, 120, 26 };
    cc_b_reboot = gui_add(&cc_panels[CC_POWER], GUI_BUTTON, r,
                          "reboot");
    r = (gui_rect_t){ 326, 596, 120, 26 };
    cc_b_shutdown = gui_add(&cc_panels[CC_POWER], GUI_BUTTON, r,
                            "shutdown");
    /* device manager: name field + the four actions */
    r = (gui_rect_t){ 196, 592, 150, 24 };
    dm_wname = gui_add(&cc_panels[CC_DM], GUI_TEXTLINE, r, 0);
    gui_textline_buf(dm_wname, dm_name_buf, sizeof(dm_name_buf), false);
    r = (gui_rect_t){ 356, 592, 110, 24 };
    cc_b_update = gui_add(&cc_panels[CC_DM], GUI_BUTTON, r,
                          "update driver");
    r = (gui_rect_t){ 476, 592, 100, 24 };
    cc_b_add = gui_add(&cc_panels[CC_DM], GUI_BUTTON, r, "add driver");
    r = (gui_rect_t){ 586, 592, 110, 24 };
    cc_b_scan = gui_add(&cc_panels[CC_DM], GUI_BUTTON, r,
                        "scan changes");
    r = (gui_rect_t){ 706, 592, 80, 24 };
    cc_b_refresh_dm = gui_add(&cc_panels[CC_DM], GUI_BUTTON, r,
                              "refresh");
    cc_mod = CC_HOME;
    cc_built = true;
}

static void dm_push(uint8_t depth, bool branch, uint8_t bid,
                    int dev, int drv, const char *text) {
    if (dm_n >= DM_ROWS)
        return;
    dm_row_t *r = &dm_rows[dm_n++];
    ksprintf(r->label, sizeof(r->label), "%s", text);
    r->depth = depth;
    r->branch = branch;
    r->bid = bid;
    r->dev_idx = dev;
    r->drv_idx = drv;
}

/* rebuild the rows from the live registries (drvman + devmgr) */
static void dm_rebuild(void) {
    char b[80];
    dm_n = 0;
    dm_sel = -1;
    dm_push(0, true, DM_B_ROOT, -1, -1, "TavrixOS hardware");
    unsigned pci_n = 0;
    for (unsigned i = 0; i < devmgr_count(); i++)
        if (devmgr_at(i) && devmgr_at(i)->bus == BUS_PCI)
            pci_n++;
    ksprintf(b, sizeof(b), "PCI bus (%u device(s))", pci_n);
    dm_push(1, true, DM_B_PCI, -1, -1, b);
    for (unsigned i = 0; i < devmgr_count(); i++) {
        device_t *d = devmgr_at(i);
        if (!d || d->bus != BUS_PCI)
            continue;
        ksprintf(b, sizeof(b),
                 "pci %02u.%u %04x:%04x '%s' - drv %s, %s",
                 d->slot, d->func, d->vid, d->did, d->name,
                 d->drv ? d->drv->name : "none",
                 d->active ? "active"
                           : (d->drv ? "claimed" : "unclaimed"));
        dm_push(2, false, DM_B_PCI, (int)i, -1, b);
    }
    unsigned leg_n = 0;
    for (unsigned i = 0; i < devmgr_count(); i++)
        if (devmgr_at(i) && devmgr_at(i)->bus == BUS_LEGACY)
            leg_n++;
    ksprintf(b, sizeof(b), "Legacy / ISA (%u)", leg_n);
    dm_push(1, true, DM_B_LEGACY, -1, -1, b);
    for (unsigned i = 0; i < devmgr_count(); i++) {
        device_t *d = devmgr_at(i);
        if (!d || d->bus != BUS_LEGACY)
            continue;
        ksprintf(b, sizeof(b), "%s - %s, drv %s, %s",
                 d->name, d->desc, d->drv ? d->drv->name : "none",
                 d->active ? "active" : "inactive");
        dm_push(2, false, DM_B_LEGACY, (int)i, -1, b);
    }
    dm_push(1, true, DM_B_INPUT, -1, -1, "Input (i8042 legacy)");
    dm_push(2, false, DM_B_INPUT, -1, -1,
            "keyboard - irq 1, io layer");
    dm_push(2, false, DM_B_INPUT, -1, -1,
            "ps/2 mouse - irq 12, gem live");
    dm_push(1, true, DM_B_USB, -1, -1, "USB / video capture");
    int uvc_idx = -1;
    for (unsigned i = 0; i < drvman_count(); i++) {
        driver_t *m = drvman_driver_at(i);
        if (m && m->name && !strcmp(m->name, "uvc"))
            uvc_idx = (int)i;
    }
    ksprintf(b, sizeof(b),
             "webcam (uvc v%s) - registered, no device on bus",
             drv_uvc.mod_ver);
    dm_push(2, false, DM_B_USB, -1, uvc_idx, b);
    unsigned un = 0;
    for (unsigned i = 0; i < drvman_count(); i++) {
        driver_t *m = drvman_driver_at(i);
        if (!m)
            continue;
        bool used = false;
        for (unsigned j = 0; j < devmgr_count(); j++)
            if (devmgr_at(j) && devmgr_at(j)->drv == m)
                used = true;
        if (!used)
            un++;
    }
    ksprintf(b, sizeof(b), "Other registered drivers (%u)", un);
    dm_push(1, true, DM_B_OTHER, -1, -1, b);
    for (unsigned i = 0; i < drvman_count(); i++) {
        driver_t *m = drvman_driver_at(i);
        if (!m)
            continue;
        bool used = false;
        for (unsigned j = 0; j < devmgr_count(); j++)
            if (devmgr_at(j) && devmgr_at(j)->drv == m)
                used = true;
        if (used)
            continue;
        ksprintf(b, sizeof(b), "drv '%s' v%s - %s", m->name,
                 m->mod_ver ? m->mod_ver : "-", m->desc);
        dm_push(2, false, DM_B_OTHER, -1, (int)i, b);
    }
}

static uint32_t dm_visible_count(void) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < dm_n; i++)
        if (!(dm_rows[i].depth == 2 && !dm_open[dm_rows[i].bid]))
            v++;
    return v;
}

static int dm_visible_row(uint32_t v) {
    uint32_t seen = 0;
    for (uint32_t i = 0; i < dm_n; i++) {
        if (dm_rows[i].depth == 2 && !dm_open[dm_rows[i].bid])
            continue;
        if (seen == v)
            return (int)i;
        seen++;
    }
    return -1;
}

/* user-added stub drivers: registered for real, claim nothing */
static bool dm_stub_probe(device_t *d) {
    (void)d;
    return false;                      /* honest: claims no hardware   */
}

static bool dm_stub_start(device_t *d) {
    kprintf("[drv] stub driver started on '%s'\n", d->name);
    return true;
}

static void dm_do_add(void) {
    const char *nm = gui_textline_text(dm_wname);
    if (!nm[0]) {
        kprintf("[gem] dm: add driver - type a name first\n");
        return;
    }
    size_t len = 0;
    for (size_t i = 0; nm[i]; i++) {
        char c = nm[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-';
        if (!ok || i >= 11) {
            kprintf("[gem] dm: '%s' - letters/digits/dash, max 12\n",
                    nm);
            return;
        }
        len = i + 1;
    }
    (void)len;
    if (dm_stub_n >= 4) {
        kprintf("[gem] dm: stub slots full (4)\n");
        return;
    }
    unsigned before = drvman_count();
    driver_t *d = &dm_stub[dm_stub_n];
    size_t k = 0;
    for (; nm[k] && k < 12; k++)
        dm_stub_name[dm_stub_n][k] = nm[k];
    dm_stub_name[dm_stub_n][k] = 0;
    d->name = dm_stub_name[dm_stub_n];
    d->desc = "user-added stub (device manager)";
    d->class = DCLASS_OTHER;
    d->bus = BUS_LEGACY;
    d->probe = dm_stub_probe;
    d->start = dm_stub_start;
    d->stop = 0;
    d->mod_ver = "0.29.0";
    d->mod_deps = 0;
    drvman_register(d);
    if (drvman_count() > before) {
        kprintf("[gem] dm: driver '%s' registered (stub, claims "
                "nothing)\n", nm);
        dm_stub_n++;
    } else
        kprintf("[gem] dm: driver '%s' refused - registry full\n",
                nm);
    gui_textline_clear(dm_wname);
    dm_rebuild();
}

static void dm_do_update(void) {
    if (dm_sel < 0 || (uint32_t)dm_sel >= dm_n) {
        kprintf("[gem] dm: update - no row selected\n");
        return;
    }
    dm_row_t *r = &dm_rows[dm_sel];
    if (r->branch) {
        kprintf("[gem] dm: that row is a branch - select a device "
                "leaf\n");
        return;
    }
    if (r->dev_idx >= 0) {
        device_t *d = devmgr_at((unsigned)r->dev_idx);
        if (d && d->drv) {
            bool ok = d->drv->probe(d) && d->drv->start(d);
            d->active = ok;
            kprintf("[gem] dm: update '%s' -> driver '%s' re-probe: "
                    "%s\n", d->name, d->drv->name,
                    ok ? "ok, active" : "failed");
            dm_rebuild();
            return;
        }
        kprintf("[gem] dm: '%s' is unclaimed - nothing to update\n",
                d ? d->name : "?");
        return;
    }
    if (r->drv_idx >= 0) {
        driver_t *m = drvman_driver_at((unsigned)r->drv_idx);
        kprintf("[gem] dm: '%s' v%s has no device yet - waiting for "
                "hardware (probe honest)\n", m->name,
                m->mod_ver ? m->mod_ver : "-");
        return;
    }
    kprintf("[gem] dm: io-owned row - managed by the io layer, no "
            "driver file\n");
}

static void dm_do_scan(void) {
    kprintf("[gem] dm: scan - %u device(s), %u driver(s), %u "
            "attached, blk %u\n", devmgr_count(), drvman_count(),
            drvman_attached(), blk_count());
    cc_module_refresh(CC_HW);
    dm_rebuild();
}

static void cc_devtree_line(const char *text) {
    int m = CC_HW;
    if (cc_hw_budget > 0 && cc_line_n[m] < CC_LINES) {
        cc_hw_budget--;
        ksprintf(cc_line[m][cc_line_n[m]], 96, "%s", text);
        cc_line_n[m]++;
    }
}

static void cc_module_refresh(int m) {
    if (m <= CC_HOME || m >= CC_COUNT)
        return;
    cc_line_n[m] = 0;
    if (m == CC_SYS) {
        ksprintf(cc_line[m][0], 96, "kernel: TavrixOS %s (x86-64) "
                 "modular", TAVRIX_VERSION);
        ksprintf(cc_line[m][1], 96, "cpu: %s - 2 cores",
                 cpu_info()->brand);
        ksprintf(cc_line[m][2], 96, "memory: %llu/%llu frames free",
                 (unsigned long long)pmm_free_frames(),
                 (unsigned long long)pmm_total_frames());
        ksprintf(cc_line[m][3], 96, "uptime: %u.%u s",
                 timer_ms() / 1000, (timer_ms() % 1000) / 100);
        ksprintf(cc_line[m][4], 96, "security: sha256/sha512 + hmac "
                 "+ ed25519 ready");
        ksprintf(cc_line[m][5], 96, "tfsec: per-binary signatures "
                 "verified at boot");
        cc_line_n[m] = 6;
    } else if (m == CC_USERS) {
        const user_account_t *t = get_all_users_list();
        uint32_t n = user_count();
        ksprintf(cc_line[m][0], 96, "accounts: %u registered", n);
        for (uint32_t i = 0; i < n && cc_line_n[m] < 6; i++) {
            cc_line_n[m]++;
            ksprintf(cc_line[m][cc_line_n[m]], 96,
                     "   uid %u '%s' (%s)%s", t[i].uid, t[i].username,
                     user_type_str(t[i].type),
                     t[i].has_pw ? " - pw set" : "");
        }
        const login_t *ses = login_current();
        ksprintf(cc_line[m][cc_line_n[m]++], 96, "session: '%s' (%s)",
                 ses ? ses->name : "-", ses ? user_type_str(ses->type)
                                            : "-");
        ksprintf(cc_line[m][cc_line_n[m]++], 96, "the accounts window "
                 "adds, deletes and sets passwords");
    } else if (m == CC_NET) {
        uint8_t mac[6];
        net_gw_mac(mac);
        ksprintf(cc_line[m][0], 96, "link: e1000 up (qemu slirp)");
        ksprintf(cc_line[m][1], 96, "gateway mac: %02x:%02x:%02x:%02x:"
                 "%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4],
                 mac[5]);
        ksprintf(cc_line[m][2], 96, "gateway resolved: %s",
                 net_gw_resolved() ? "yes (arp cache)" : "no");
        ksprintf(cc_line[m][3], 96, "arp probe: click the button for "
                 "a live round trip");
        cc_line_n[m] = 4;
    } else if (m == CC_APPEAR) {
        ksprintf(cc_line[m][0], 96, "theme: %d (0 light, 1 dark, "
                 "2 contrast)", theme);
        ksprintf(cc_line[m][1], 96, "resolution: 1024x768x32 (bochs "
                 "dispi, lfb)");
        ksprintf(cc_line[m][2], 96, "windows: drag, min/max/restore, "
                 "z-order, start menu");
        cc_line_n[m] = 3;
    } else if (m == CC_HW) {
        ksprintf(cc_line[m][cc_line_n[m]++], 96,
                 "drivers: %u registered, %u/%u device(s) attached - "
                 "device manager has the tree", drvman_count(),
                 drvman_attached(), devmgr_count());
        uint32_t brd = 0, bwr = 0;
        blk_stats(&brd, &bwr);
        ksprintf(cc_line[m][cc_line_n[m]++], 96,
                 "block: %u device(s), r+%u w+%u, capacity %u sectors",
                 blk_count(), brd, bwr, blk_sectors(0));
        ksprintf(cc_line[m][cc_line_n[m]++], 96, "device tree:");
        cc_hw_budget = CC_LINES - cc_line_n[m];
        devtree_dump(cc_devtree_line);
    } else if (m == CC_CLOCK) {
        rtc_time_t t;
        time_read_rtc(&t);
        ksprintf(cc_line[m][0], 96, "rtc: %04u-%02u-%02u "
                 "%02u:%02u:%02u", t.year, t.month, t.day, t.hour,
                 t.minute, t.second);
        ksprintf(cc_line[m][1], 96, "unix now: %llu s",
                 (unsigned long long)time_unix_now());
        ksprintf(cc_line[m][2], 96, "uptime: %u s", timer_ms() / 1000);
        ksprintf(cc_line[m][3], 96, "clock: hpet monotonic, lapic "
                 "periodic 1000 hz");
        cc_line_n[m] = 4;
    } else if (m == CC_STORE) {
        ksprintf(cc_line[m][0], 96, "backend: %s", store_backend());
        ksprintf(cc_line[m][1], 96, "entries: %u, used bytes: %u",
                 store_count(), store_used_bytes());
        ksprintf(cc_line[m][2], 96, "trash: %u item(s)",
                 store_trash_count());
        ksprintf(cc_line[m][3], 96, "persistent disk: %s",
                 store_disk() ? "ata0, 131072 sectors" : "none (ram)");
        cc_line_n[m] = 4;
    } else if (m == CC_POWER) {
        ksprintf(cc_line[m][0], 96, "acpi FACP ready - shutdown goes "
                 "to S5");
        ksprintf(cc_line[m][1], 96, "reboot: acpi reset or the 8042 "
                 "controller");
        ksprintf(cc_line[m][2], 96, "suspend: S0 (S3 needs AML "
                 "SLP_TYP - not supported)");
        ksprintf(cc_line[m][3], 96, "buttons use the same power paths "
                 "as the start menu");
        cc_line_n[m] = 4;
    }
}

static void control_click_body(uint32_t cx, uint32_t cy) {
    gwin_t *g = &wins[WIN_CONTROL];
    uint32_t lx = cx - (g->x + 10), ly = cy - (g->y + 34);
    /* sidebar rows: Home + 8 modules */
    if (lx >= 8 && lx <= 184 && ly >= 6 && ly < 6 + CC_COUNT * 30) {
        control_open_module((int)((ly - 6) / 30));
        draw_control();
        return;
    }
    if (cc_mod == CC_HOME) {
        /* 2x4 category cards */
        for (int i = 0; i < 8; i++) {
            uint32_t cxx = 196 + (i % 2) * 358;
            uint32_t cyy = 78 + (i / 2) * 138;
            if (lx >= cxx && lx < cxx + 348 && ly >= cyy &&
                ly < cyy + 128) {
                control_open_module(cc_card_mod[i]);
                draw_control();
                return;
            }
        }
        return;
    }
    if (cc_mod == CC_DM) {
        /* tree rows: branch toggles, leaf selection */
        uint32_t vn = dm_visible_count();
        if (lx >= 196 && lx <= 912 && ly >= 56 &&
            ly < 56 + vn * 24) {
            int ri = dm_visible_row((uint32_t)((ly - 56) / 24));
            if (ri >= 0) {
                if (dm_rows[ri].branch)
                    dm_open[dm_rows[ri].bid] =
                        !dm_open[dm_rows[ri].bid];
                else
                    dm_sel = ri;
                draw_control();
            }
            return;
        }
        gui_click(&cc_panels[CC_DM], lx, ly);
        bool act = false;
        if (cc_b_update->armed) {
            cc_b_update->armed = false;
            dm_do_update();
            act = true;
        }
        if (cc_b_add->armed) {
            cc_b_add->armed = false;
            dm_do_add();
            act = true;
        }
        if (cc_b_scan->armed) {
            cc_b_scan->armed = false;
            dm_do_scan();
            act = true;
        }
        if (cc_b_refresh_dm->armed) {
            cc_b_refresh_dm->armed = false;
            dm_rebuild();
            act = true;
        }
        if (act)
            draw_control();
        return;
    }
    /* module view: the buttons of the active panel */
    gui_click(&cc_panels[cc_mod], lx, ly);
    bool act = false;
    if (cc_mod == CC_SYS && cc_b_refresh_sys->armed) {
        cc_b_refresh_sys->armed = false;
        cc_module_refresh(CC_SYS);
        act = true;
    }
    if (cc_mod == CC_USERS && cc_b_users->armed) {
        cc_b_users->armed = false;
        win_toggle(WIN_ACCOUNTS);
        act = true;
    }
    if (cc_mod == CC_NET && cc_b_probe->armed) {
        cc_b_probe->armed = false;
        long rtt = net_gw_ping(600, ++cc_probe_seq);
        ksprintf(cc_line[CC_NET][3], 96, "arp probe: rtt %ld ms "
                 "(seq %u)", rtt, cc_probe_seq);
        kprintf("[gem] control: arp probe rtt %ld ms\n", rtt);
        act = true;
    }
    if (cc_mod == CC_APPEAR) {
        for (int th = 0; th < 3; th++)
            if (cc_b_theme[th]->armed) {
                cc_b_theme[th]->armed = false;
                theme = th;
                kprintf("[gem] theme -> %d\n", theme);
                gem_desktop_repaint();
                cc_module_refresh(CC_APPEAR);
                act = true;
            }
    }
    if (cc_mod == CC_HW && cc_b_refresh_hw->armed) {
        cc_b_refresh_hw->armed = false;
        cc_module_refresh(CC_HW);
        act = true;
    }
    if (cc_mod == CC_HW && cc_b_dm->armed) {
        cc_b_dm->armed = false;
        control_open_module(CC_DM);
        act = true;
    }
    if (cc_mod == CC_CLOCK && cc_b_refresh_clk->armed) {
        cc_b_refresh_clk->armed = false;
        cc_module_refresh(CC_CLOCK);
        act = true;
    }
    if (cc_mod == CC_STORE) {
        if (cc_b_files->armed) {
            cc_b_files->armed = false;
            win_toggle(WIN_FILES);
            act = true;
        }
        if (cc_b_purge->armed) {
            cc_b_purge->armed = false;
            kprintf("[gem] control: trash purge -> %s\n",
                    store_trash_purge() ? "ok" : "empty/failed");
            cc_module_refresh(CC_STORE);
            act = true;
        }
    }
    if (cc_mod == CC_POWER) {
        if (cc_b_reboot->armed) {
            cc_b_reboot->armed = false;
            menu_action(MI_REBOOT);    /* never returns              */
        }
        if (cc_b_shutdown->armed) {
            cc_b_shutdown->armed = false;
            menu_action(MI_SHUTDOWN);  /* never returns              */
        }
    }
    if (act)
        draw_control();
}

/* keyboard into the control center: types into the focused field;
 * Enter in the Device Manager submits the add-driver form */
static void control_key(char c) {
    if (cc_mod == CC_DM && (c == '\r' || c == '\n')) {
        dm_do_add();
        draw_control();
        return;
    }
    gui_key(&cc_panels[cc_mod], c);
    draw_control();
}

static void draw_control(void) {
    gwin_t *g = &wins[WIN_CONTROL];
    if (!g->open || !cc_built)
        return;
    window(g->x, g->y, g->w, g->h, g->title);
    uint32_t ox = g->x + 10, oy = g->y + 34;
    /* sidebar */
    for (int m = 0; m < CC_COUNT; m++) {
        uint32_t ry = oy + 6 + m * 30;
        if (m == cc_mod)
            gfx_rect(ox + 8, ry, 176, 30, col_menu_hover);
        {
            int ii = g32_idx_of(cc_icon_name[m]);
            if (ii >= 0 && g32_ok[ii])
                g32_blit(ox + 14, ry + 6, G32_SMALL, g32_sm[ii]);
            else
                gfx_rect(ox + 16, ry + 9, 12, 12, cc_chip[m]);
        }
        gfx_text(ox + 38, ry + 7, cc_sidebar[m],
                 m == cc_mod ? col_text : col_dim);
    }
    /* sidebar/main divider */
    gfx_rect(ox + 190, oy + 6, 2, CC_COUNT * 30 + 20, col_win_border);
    if (cc_mod == CC_HOME) {
        /* header card */
        gfx_rect(ox + 196, oy + 6, 716, 64, col_win_bg);
        gfx_frame(ox + 196, oy + 6, 716, 64, col_win_bg,
                  col_win_border);
        gfx_text(ox + 212, oy + 18, "Control Panel", col_text);
        gfx_text(ox + 212, oy + 42, "adjust your computer settings "
                 "and customize your experience", col_dim);
        /* 2x4 category cards */
        for (int i = 0; i < 8; i++) {
            int m = cc_card_mod[i];
            uint32_t cxx = ox + 196 + (i % 2) * 358;
            uint32_t cyy = oy + 78 + (i / 2) * 138;
            gfx_rect(cxx, cyy, 348, 128, col_win_bg);
            gfx_frame(cxx, cyy, 348, 128, col_win_bg, col_win_border);
            {
                int ii = g32_idx_of(cc_icon_name[m]);
                if (ii >= 0 && g32_ok[ii])
                    g32_blit(cxx + 11, cyy + 11, G32_SZ, g32_px[ii]);
                else
                    gfx_rect(cxx + 14, cyy + 14, 26, 26, cc_chip[m]);
            }
            gfx_text(cxx + 52, cyy + 18, cc_titles[m], col_text);
            for (int k = 0; k < 3; k++)
                gfx_text(cxx + 52, cyy + 48 + k * 24,
                         cc_card_sub[i][k], col_dim);
        }
        return;
    }
    /* module view: header + data lines + buttons */
    gfx_text(ox + 196, oy + 10, cc_titles[cc_mod], col_text);
    gfx_text(ox + 196, oy + 32, cc_sub[cc_mod], col_dim);
    if (cc_mod == CC_DM) {
        for (uint32_t v = 0; v < dm_visible_count(); v++) {
            int ri = dm_visible_row(v);
            if (ri < 0)
                break;
            dm_row_t *r = &dm_rows[ri];
            uint32_t y = oy + 56 + v * 24;
            uint32_t x = ox + 196 + r->depth * 18;
            if ((int)ri == dm_sel)
                gfx_rect(ox + 196, y, 716, 24, col_menu_hover);
            if (r->branch) {
                gfx_rect(x, y + 5, 14, 14, col_win_bg);
                gfx_frame(x, y + 5, 14, 14, col_win_bg,
                          col_btn_border);
                gfx_text(x + 4, y + 5,
                         dm_open[r->bid] ? "-" : "+", col_text);
            } else
                gfx_rect(x + 2, y + 8, 10, 10, cc_chip[CC_DM]);
            gfx_text(x + 24, y + 4, r->label, col_text);
        }
    } else
        for (uint32_t i = 0; i < cc_line_n[cc_mod] && i < CC_LINES;
             i++)
            gfx_text(ox + 196, oy + 60 + i * 26, cc_line[cc_mod][i],
                     col_text);
    const gui_panel_t *p = &cc_panels[cc_mod];
    for (uint32_t i = 0; i < p->n; i++) {
        const gui_widget_t *w = &p->w[i];
        if (w->hidden)
            continue;
        uint32_t x = ox + w->r.x, y = oy + w->r.y;
        if (w->kind == GUI_BUTTON) {
            uint32_t bg = w->armed ? col_accent : col_btn_bg;
            gfx_rect(x, y, w->r.w, w->r.h, bg);
            gfx_frame(x, y, w->r.w, w->r.h, bg, col_btn_border);
            uint32_t tw = gfx_text_w(w->text);
            gfx_text(x + (w->r.w - tw) / 2, y + 4, w->text,
                     col_bar_fg);
        } else if (w->kind == GUI_LABEL)
            gfx_text(x, y, w->text, col_dim);
    }
}

/* ---- refresh thread ---- */
/* 0.21.0: one-shot live-input health check, run by the gem thread
 * (statics declared above gem_mouse_irq). */

static void gem_thread(void *arg) {
    (void)arg;
    uint32_t last_sec = 0xFFFFFFFFu;
    for (;;) {
        if (!gem_ready)
            thread_exit();
        thread_sleep_ms(25);               /* pointer cadence           */

        if (!live_checked && (int32_t)((uint32_t)timer_ms() - live_deadline_ms) >= 0) {
            live_checked = true;
            mouse_state_t s;
            mouse_get_state(&s);
            kprintf("[mouse] live: %u packet(s) since desktop, resyncs %u, last %ums ago\n",
                    s.packets - live_base_packets, s.resyncs,
                    s.last_pkt_ms ? (uint32_t)timer_ms() - s.last_pkt_ms : 0u);
            if (s.packets == live_base_packets)
                kprintf("[mouse] 0 packets so far - idle mouse sends nothing, "
                        "not a fault\n");
        }
        if (!live_hint_checked &&
            (int32_t)((uint32_t)timer_ms() - live_hint_deadline_ms) >= 0) {
            live_hint_checked = true;
            mouse_state_t s;
            mouse_get_state(&s);
            if (s.packets == live_base_packets && !live_clicks_seen)
                kprintf("[mouse] hint: no input 15s after desktop - if the "
                        "pointer never moves, check the PS/2 mouse in the VM "
                        "and send the [mouse] lines\n");
        }

        /* keyboard: drain the SPSC queue (main thread produces). With
         * the shell closed, s/t/a/g act as window shortcuts; once the
         * shell is open every key types into its input line. */
        while (key_tail != key_head) {
            char c = key_q[key_tail & (sizeof(key_q) - 1)];
            key_tail++;
            if ((wins[WIN_ACCOUNTS].open || wins[WIN_FILES].open ||
                 wins[WIN_CONTROL].open) && !wins[WIN_SHELL].open) {
                if (wins[WIN_ACCOUNTS].open)
                    accounts_key(c);       /* forms first: keys type    */
                else if (wins[WIN_FILES].open)
                    files_key(c);
                else
                    control_key(c);
                if (menu_open) {
                    cursor_erase();
                    draw_menu();
                    cursor_paint();
                }
                continue;
            }
            if (!wins[WIN_SHELL].open) {
                bool shortcut = true;
                if (c == 's')
                    win_toggle(WIN_SHELL); /* open + bring to top       */
                else if (c == 't')
                    win_toggle(WIN_TESTS);
                else if (c == 'a')
                    win_toggle(WIN_ABOUT);
                else if (c == 'u')
                    win_toggle(WIN_ACCOUNTS);
                else if (c == 'f')
                    win_toggle(WIN_FILES);
                else if (c == 'c')
                    win_toggle(WIN_CONTROL);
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

static int splash_last;                    /* last painted percentage   */

/* The bar eases to the new value instead of jumping: the steps used to be
 * issued back to back (70 -> 80 -> 92 in the same millisecond) after a long
 * frozen stretch, which on a slow host looks like a freeze followed by a
 * jump to 100%. Each step is capped at ~35 ms per percent and ~500 ms in
 * total so boot time stays bounded. */
static void splash_step(int pct, const char *label) {
    ksprintf(splash_label, sizeof(splash_label), "%s", label);
    int from = splash_last < 40 ? 40 : splash_last;
    if (pct > from) {
        int steps = pct - from;
        uint32_t per = 500u / (uint32_t)steps;
        if (per > 35u)
            per = 35u;
        for (int p = from + 1; p <= pct; p++) {
            splash_paint(p);
            if (per)
                thread_sleep_ms(per);
        }
    } else {
        splash_paint(pct);
    }
    splash_last = pct;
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

/* ---- welcome / sign-in screen (0.24.0) --------------------------------
 * The agreed gate between the boot splash and the desktop: the splash
 * reaches 100%, then the welcome card paints with the default
 * account's avatar (users/user_accounts.h registry); only a click on
 * the icon - or Enter, or the no-input safety timeout - composes the
 * desktop. The route selftest is a DRY run: it proves the hit-test
 * without consuming the gate. */
static uint32_t wel_av_x, wel_av_y;    /* avatar centre (hit-test)      */
static char     wel_name[USER_NAME_MAX];
static char     wel_type[12];

static bool welcome_hit(uint32_t cx, uint32_t cy) {
    return welcome_row_at(cx, cy) >= 0;    /* any account row            */
}


/* ---- 0.27.0 account picker ----
 * The welcome card lists every registry account (the OS install owner
 * first - it is the admin). A row click or the 1..n keys pick, Enter
 * signs in; an account with has_pw opens the password field (dots,
 * three tries), and 'r' or a third wrong try opens the recovery card:
 * the math question the account got when its password was set. Right
 * answer -> the password is cleared and the picker returns. The auto
 * sign-in timeout only applies to the untouched default picker state
 * so headless boots still complete; gated states never time out. */
enum { WP_PICK, WP_PASSWORD, WP_RECOVERY };
#define WEL_ROW_H    24
#define WEL_ROWS_TOP 20
static uint32_t wel_uid;            /* the account the card offers      */
static uint32_t wel_sel;            /* highlighted registry row         */
static int      wel_state = WP_PICK;
static char     wel_pw_buf[32];
static uint32_t wel_pw_len;
static uint32_t wel_pw_tries;
static char     wel_pw_msg[48];
static char     wel_rec_buf[4];     /* typed recovery sum               */
static uint32_t wel_rec_len;
static uint32_t wel_rec_tries;

static const user_account_t *wel_selected(void) {
    uint32_t n = user_count();
    if (!n)
        return 0;
    if (wel_sel >= n)
        wel_sel = 0;
    return &get_all_users_list()[wel_sel];
}

static bool wel_sel_has_pw(void) {
    const user_account_t *u = wel_selected();
    return u && u->has_pw;
}

static int welcome_row_at(uint32_t cx, uint32_t cy) {
    uint32_t W = video_width(), H = video_height();
    uint32_t cardx = W / 2 - 190, cardy = H / 2 - 140 - 30;
    uint32_t n = user_count();
    if (!n || cx < cardx + 12 || cx >= cardx + 12 + (380 - 24) ||
        cy < cardy + WEL_ROWS_TOP ||
        cy >= cardy + WEL_ROWS_TOP + n * WEL_ROW_H)
        return -1;
    return (int)((cy - cardy - WEL_ROWS_TOP) / WEL_ROW_H);
}

static void welcome_paint(void) {
    uint32_t W = video_width(), H = video_height();
    uint32_t cx = W / 2;
    uint32_t page = gfx_rgb(8, 11, 22);
    gfx_clear(page);
    gfx_rect(0, 0, W, 4, col_accent);          /* top + bottom strips    */
    gfx_rect(0, H - 4, W, 4, col_accent);

    uint32_t cw = 380, ch = 280;
    uint32_t cardx = cx - cw / 2, cardy = H / 2 - ch / 2 - 30;
    gfx_frame(cardx, cardy, cw, ch, col_bar_bg, col_win_border);

    /* the account rows: name (type) and whether a password guards it */
    const user_account_t *t = get_all_users_list();
    uint32_t n = user_count();
    for (uint32_t i = 0; i < n && i < 8; i++) {
        uint32_t ry = cardy + WEL_ROWS_TOP + i * WEL_ROW_H;
        if (i == wel_sel)
            gfx_rect(cardx + 12, ry, cw - 24, 22, col_menu_hover);
        char row[64];
        ksprintf(row, sizeof(row), " %u. %-14s %-9s %s",
                 (unsigned)(i + 1), t[i].username, user_type_str(t[i].type),
                 t[i].has_pw ? "pw" : "-");
        gfx_text(cardx + 16, ry + 3, row,
                 i == wel_sel ? col_text : col_dim);
        if (i == wel_sel) {
            wel_av_x = cardx + 12 + (cw - 24) / 2;
            wel_av_y = ry + 11;
        }
    }

    char line[64];
    int  tw;
    if (wel_state == WP_PASSWORD) {
        ksprintf(line, sizeof(line), "password for '%s' - Enter submits",
                 wel_name);
        tw = gfx_text_w(line);
        gfx_text_on(cx - tw / 2, cardy + 218, line, col_text, col_bar_bg);
        uint32_t fx = cx - 80, fy = cardy + 238;
        gfx_rect(fx, fy, 160, 22, col_bar_bg);
        gfx_frame(fx, fy, 160, 22, col_bar_bg, col_accent);
        if (wel_pw_len) {
            char dots[36];
            for (uint32_t d = 0; d < wel_pw_len && d < sizeof(dots) - 1;
                 d++)
                dots[d] = '*';
            dots[wel_pw_len < sizeof(dots) - 1 ? wel_pw_len
                 : sizeof(dots) - 1] = 0;
            gfx_text(fx + 6, fy + 4, dots, col_text);
        }
        gfx_rect(fx + 8 + gfx_text_w(wel_pw_buf), fy + 3, 2, 16,
                 col_cursor_line);
    } else if (wel_state == WP_RECOVERY) {
        const user_account_t *su = wel_selected();
        ksprintf(line, sizeof(line), "forgot password - %u + %u = ?",
                 su ? (unsigned)su->rec_a : 0u,
                 su ? (unsigned)su->rec_b : 0u);
        tw = gfx_text_w(line);
        gfx_text_on(cx - tw / 2, cardy + 218, line, col_text, col_bar_bg);
        uint32_t fx = cx - 40, fy = cardy + 238;
        gfx_rect(fx, fy, 80, 22, col_bar_bg);
        gfx_frame(fx, fy, 80, 22, col_bar_bg, col_accent);
        if (wel_rec_len)
            gfx_text(fx + 6, fy + 4, wel_rec_buf, col_text);
        gfx_rect(fx + 8 + gfx_text_w(wel_rec_buf), fy + 3, 2, 16,
                 col_cursor_line);
    } else {
        ksprintf(line, sizeof(line), "click a row or press 1..%u to pick",
                 (unsigned)(user_count() ? user_count() : 1));
        tw = gfx_text_w(line);
        gfx_text_on(cx - tw / 2, cardy + 218, line, col_dim, col_bar_bg);
    }
    if (wel_pw_msg[0]) {
        tw = gfx_text_w(wel_pw_msg);
        gfx_text_on(cx - tw / 2, cardy + 262, wel_pw_msg, 0xE0A030u,
                    col_bar_bg);
    }

    ksprintf(line, sizeof(line), "TavrixOS %s - modular kernel",
             TAVRIX_VERSION);
    tw = gfx_text_w(line);
    gfx_text_on(cx - tw / 2, H - 28, line, col_dim, page);
}

static void wel_sync_selected(void) {
    uint32_t n = user_count();
    if (!n)
        return;
    if (wel_sel >= n)
        wel_sel = 0;
    const user_account_t *u = &get_all_users_list()[wel_sel];
    size_t i = 0;
    for (; i < sizeof(wel_name) - 1 && u->username[i]; i++)
        wel_name[i] = u->username[i];
    wel_name[i] = 0;
    ksprintf(wel_type, sizeof(wel_type), "%s", user_type_str(u->type));
    wel_uid = u->uid;
}

static void welcome_show(void) {
    wel_sel = 0;
    wel_state = WP_PICK;
    wel_pw_len = 0;
    wel_pw_tries = 0;
    wel_pw_msg[0] = 0;
    wel_rec_len = 0;
    wel_rec_tries = 0;
    wel_sync_selected();

    welcome_paint();
    kprintf("[gem] welcome: %u account(s) - press 1..%u or click a row, "
            "Enter signs in\n", (unsigned)user_count(),
            (unsigned)user_count());
}

/* dry run: proves the routing geometry without consuming the gate */
static void welcome_route_selftest(void) {
    bool hit  = welcome_hit(wel_av_x, wel_av_y);
    bool miss = !welcome_hit(4, 4);
    kprintf("[gem] welcome selftest: icon hit %s, corner miss %s -> %s\n",
            hit ? "ok" : "FAIL", miss ? "ok" : "FAIL",
            hit && miss ? "routing verified" : "ROUTING BROKEN");
}

static bool welcome_wait(uint32_t timeout_ms) {
    uint64_t start = timer_ms();
    bool signed_in = false;
    /* Input guard: keys and clicks that arrived BEFORE the card was on
     * screen (the user poking the VM window while the splash ran, a held
     * Enter from the boot menu) must never sign anybody in - that is how
     * the welcome screen used to "vanish" straight into the account.
     * Everything is dropped for the first 400 ms and the queues are
     * flushed once more at the end of the guard. */
    uint64_t guard_until = start + 400;
    bool human_seen = false;
    while (timer_ms() < guard_until) {
        if (click_pending || cur_moved)
            human_seen = true;             /* dropped, but proof of a hand */
        click_pending = false;
        cur_moved = false;
        int kc;
        while ((kc = kbd_getchar()) >= 0)
            human_seen = true;
        thread_sleep_ms(20);
    }
    click_pending = false;
    while (!signed_in) {
        if (click_pending) human_seen = true;
        if (cur_moved)     human_seen = true;
        if (click_pending) {               /* real mouse press edge      */
            uint32_t cx = click_x, cy = click_y;
            click_pending = false;
            int row = welcome_row_at(cx, cy);
            if (row >= 0) {
                wel_sel = (uint32_t)row;
                wel_sync_selected();
                kprintf("[gem] welcome: picked '%s' (%s)\n", wel_name,
                        wel_type);
                if (!wel_sel_has_pw()) {
                    signed_in = true;      /* click-through sign-in      */
                    continue;
                }
                wel_state = WP_PASSWORD;
                wel_pw_len = 0;
                wel_pw_buf[0] = 0;
                wel_pw_tries = 0;
                wel_pw_msg[0] = 0;
                welcome_paint();
            } else
                kprintf("[gem] welcome: click %u,%u outside the card\n",
                        (unsigned)cx, (unsigned)cy);
        }
        while (key_tail != key_head && !signed_in) {
            char ch = key_q[key_tail & (sizeof(key_q) - 1)];
            key_tail++;
            if (wel_state == WP_PICK) {
                if (ch >= '1' && ch <= '9') {
                    uint32_t k = (uint32_t)(ch - '1');
                    if (k < user_count() && k != wel_sel) {
                        wel_sel = k;
                        wel_sync_selected();
                        kprintf("[gem] welcome: picked '%s' (%s)\n",
                                wel_name, wel_type);
                        welcome_paint();
                    }
                } else if (ch == '\r' || ch == '\n') {
                    if (!wel_sel_has_pw())
                        signed_in = true;  /* keyboard sign-in           */
                    else {
                        wel_state = WP_PASSWORD;
                        wel_pw_len = 0;
                        wel_pw_buf[0] = 0;
                        wel_pw_tries = 0;
                        wel_pw_msg[0] = 0;
                        kprintf("[gem] welcome: '%s' is password-protected "
                                "- type it, Enter submits\n", wel_name);
                        welcome_paint();
                    }
                }
                continue;
            }
            if (wel_state == WP_PASSWORD) {
                if (ch == 'r' || ch == 'R') {
                    wel_state = WP_RECOVERY;
                    wel_rec_len = 0;
                    wel_rec_buf[0] = 0;
                    wel_rec_tries = 0;
                    wel_pw_msg[0] = 0;
                    kprintf("[gem] welcome: recovery question for '%s'\n",
                            wel_name);
                    welcome_paint();
                } else if (ch == '\r' || ch == '\n') {
                    wel_pw_buf[wel_pw_len] = 0;
                    if (users_verify_password(wel_uid, wel_pw_buf)) {
                        kprintf("[gem] welcome: password accepted for "
                                "'%s'\n", wel_name);
                        signed_in = true;
                    } else {
                        wel_pw_tries++;
                        ksprintf(wel_pw_msg, sizeof(wel_pw_msg),
                                 "wrong password (%u/3) - r = recovery",
                                 (unsigned)wel_pw_tries);
                        kprintf("[gem] welcome: wrong password (%u/3) for "
                                "'%s'\n", (unsigned)wel_pw_tries,
                                wel_name);
                        wel_pw_len = 0;
                        wel_pw_buf[0] = 0;
                        if (wel_pw_tries >= 3) {
                            wel_state = WP_RECOVERY;
                            wel_rec_len = 0;
                            wel_rec_buf[0] = 0;
                            wel_rec_tries = 0;
                            wel_pw_msg[0] = 0;
                            kprintf("[gem] welcome: 3 wrong passwords - "
                                    "recovery question\n");
                        }
                        welcome_paint();
                    }
                } else if (ch == '\b' || ch == 0x7f) {
                    if (wel_pw_len)
                        wel_pw_len--;
                    welcome_paint();
                } else if (ch >= 32 && ch < 127 &&
                           wel_pw_len < sizeof(wel_pw_buf) - 1) {
                    wel_pw_buf[wel_pw_len++] = ch;
                    welcome_paint();
                }
                continue;
            }
            /* WP_RECOVERY: the math question resets the password */
            if (ch == '\r' || ch == '\n') {
                uint32_t v = 0;
                for (uint32_t d = 0; d < wel_rec_len; d++) {
                    if (wel_rec_buf[d] < '0' || wel_rec_buf[d] > '9') {
                        v = 99;            /* junk -> always wrong       */
                        break;
                    }
                    v = v * 10 + (uint32_t)(wel_rec_buf[d] - '0');
                }
                if (users_verify_recovery(wel_uid, v)) {
                    users_clear_password(wel_uid);
                    ksprintf(wel_pw_msg, sizeof(wel_pw_msg),
                             "password cleared - sign in without one");
                    kprintf("[gem] welcome: recovery answer right - "
                            "password cleared for '%s'\n", wel_name);
                    wel_state = WP_PICK;
                    welcome_paint();
                } else {
                    wel_rec_tries++;
                    ksprintf(wel_pw_msg, sizeof(wel_pw_msg),
                             "wrong answer (%u/3)", (unsigned)wel_rec_tries);
                    kprintf("[gem] welcome: wrong recovery answer (%u/3)"
                            "\n", (unsigned)wel_rec_tries);
                    wel_rec_len = 0;
                    wel_rec_buf[0] = 0;
                    if (wel_rec_tries >= 3) {
                        wel_state = WP_PICK;
                        wel_pw_msg[0] = 0;
                        kprintf("[gem] welcome: 3 wrong answers - back to "
                                "the picker\n");
                    }
                    welcome_paint();
                }
            } else if (ch == '\b' || ch == 0x7f) {
                if (wel_rec_len)
                    wel_rec_len--;
                welcome_paint();
            } else if (ch >= '0' && ch <= '9' &&
                       wel_rec_len < sizeof(wel_rec_buf) - 1) {
                wel_rec_buf[wel_rec_len++] = ch;
                wel_rec_buf[wel_rec_len] = 0;
                welcome_paint();
            }
        }
        if (signed_in)
            break;
        if (cur_moved && gem_ready) {      /* live pointer on the card   */
            cursor_paint();
            cur_moved = false;
        }
        /* keyboard pump: the kmain gem_key pump only starts AFTER
           welcome_wait returns, so the picker polls the PS/2 driver
           here - without this its keyboard path never saw a key */
        {
            int kc;
            while ((kc = kbd_getchar()) >= 0) {
                human_seen = true;
                gem_key((char)kc);
            }
        }
        /* headless boots: only the untouched picker with a pw-free
           account auto-signs-in; the password/recovery states wait */
        /* ... and only when NO human input was ever seen: a person who
           moved the pointer or touched a key is deciding, not a headless
           run, so the card waits for them as long as it takes */
        if (wel_state == WP_PICK && !wel_sel_has_pw() && !human_seen &&
            timer_ms() - start >= timeout_ms) {
            kprintf("[gem] welcome: no input in %ums - auto sign-in as "
                    "'%s'\n", (unsigned)timeout_ms, wel_name);
            signed_in = true;
        }
        thread_sleep_ms(20);
    }
    if (signed_in)
        login_start(wel_uid);            /* one place: who is at the desk */
    return signed_in;
}

/* ---- 0.27.0 session plumbing ----
 * The menu items run on the gem thread; the welcome picker runs on the
 * BSP thread inside kmain's pump. The request flag bridges them: the
 * menu sets it, kmain consumes it once and calls gem_session_cycle. */
static volatile bool wel_requested;

void gem_request_welcome(void) {
    wel_requested = true;
}

bool gem_take_welcome_request(void) {
    if (!wel_requested)
        return false;
    wel_requested = false;
    return true;
}

void gem_session_cycle(void) {
    kprintf("[gem] session cycle: back to the account picker\n");
    welcome_show();
    welcome_route_selftest();
    welcome_wait(60000);
    kprintf("[gem] welcome: signed in as '%s' - composing desktop\n",
            wel_name);
    gfx_clear(0x00000000);
    gem_desktop_repaint();
    cursor_erase();
    cur_x = video_width() / 2;
    cur_y = video_height() / 2;
    cur_dx = cur_x;
    cur_dy = cur_y;
    cur_drawn = false;
}

/* every window down, including the popup: the desk belongs to the
 * next sign-in (Log out / Log off; Switch user keeps the windows) */
static void gem_close_all_windows(void) {
    for (int i = 0; i < WIN_COUNT; i++) {
        wins[i].open = false;
        wins[i].minimized = false;
        wins[i].maxed = false;
    }
    menu_open = false;
    gem_desktop_repaint();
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
    int t0 = theme;
    /* start menu regression: open through the taskbar Start button,
     * hit-test every row (separator + outside report -1), hover a row
     * with a synthetic pointer, close by clicking outside, then route
     * the Theme item for real. The power rows (Restart / Shut down)
     * are never clicked here - they would actually reset the machine. */
    gem_press(tb_btns[0].x + 48, video_height() - TB_H + 12);   /* Start */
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
    gem_press(tb_btns[0].x + 48, video_height() - TB_H + 12);   /* Start */
    gem_press(50, MENU_Y() + MENU_TOP_PAD + MI_THEME * MENU_ROW_H + 6);
    if (theme == t0) {
        kprintf("[gem] FAIL drag: menu item did not route\n");
        return false;
    }
    theme = t0;                        /* restore the wallpaper       */

    /* title buttons: minimize / maximize / close. The old build drew
     * all three glyphs but only wired the X - the dead _ and [] were
     * the "icons that do nothing". Every press here must act. */
    bool tests_was = wins[WIN_TESTS].open;
    gwin_t *tw = &wins[WIN_TESTS];
    wins[WIN_TESTS].open = true;
    tw->z = ++z_top;
    tw->minimized = false;
    tw->maxed = false;
    gem_desktop_repaint();
    uint32_t tx0 = tw->x, ty0 = tw->y, tw0 = tw->w, th0 = tw->h;
    bool bt = true;
    gem_press(tw->x + tw->w - 18, tw->y + 14);      /* close        */
    if (!tw->open)
        ;                              /* acted as expected           */
    else {
        bt = false;
        kprintf("[gem] FAIL drag: close button dead\n");
    }
    tw->open = true;
    tw->z = ++z_top;
    gem_desktop_repaint();
    gem_press(tw->x + tw->w - 58, tw->y + 14);      /* minimize     */
    if (!tw->open && tw->minimized)
        ;                              /* hidden, restorable          */
    else {
        bt = false;
        kprintf("[gem] FAIL drag: minimize button dead\n");
    }
    win_toggle(WIN_TESTS);                          /* taskbar back */
    if (tw->open && !tw->minimized)
        ;                              /* restored from the taskbar   */
    else {
        bt = false;
        kprintf("[gem] FAIL drag: taskbar did not unminimize\n");
    }
    gem_press(tw->x + tw->w - 38, tw->y + 14);      /* maximize     */
    if (tw->maxed && tw->x == 0 && tw->y == 28 &&
        tw->w == video_width() &&
        tw->h == video_height() - (TOP_H + TB_H))
        ;                              /* covers the workarea         */
    else {
        bt = false;
        kprintf("[gem] FAIL drag: maximize button dead\n");
    }
    gem_press(tw->x + tw->w - 38, tw->y + 14);      /* back to normal */
    if (!tw->maxed && tw->x == tx0 && tw->y == ty0 &&
        tw->w == tw0 && tw->h == th0)
        ;                              /* old rect recovered          */
    else {
        bt = false;
        kprintf("[gem] FAIL drag: maximize restore wrong\n");
    }
    gem_press(tw->x + tw->w - 18, tw->y + 14);      /* close again  */
    tw->open = tests_was;                           /* boot layout  */
    gem_desktop_repaint();
    if (!bt)
        return false;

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

    /* ghost scan (the two-frames-from-one-spot bug): the old title
     * strip must hold background now. The broken restore re-stamped
     * the window's own gradient there - scan for title-gradient rows
     * at the old rect and fail if a whole strip matches. */
    {
        uint32_t pw = video_pitch() / 4;
        for (uint32_t r = 1; r < 29 && ok; r++) {
            uint32_t t = r * 255 / 29;
            uint32_t gc = ((col_title_a & 0xFF00FFu) * (255 - t) / 255 +
                           (col_title_b & 0xFF00FFu) * t / 255) & 0xFF00FFu;
            gc |= ((col_title_a & 0x00FF00u) * (255 - t) / 255 +
                   (col_title_b & 0x00FF00u) * t / 255) & 0x00FF00u;
            uint32_t hits = 0;
            for (uint32_t c = 2; c + 2 < g->w; c++)
                if (video_fb()[(oy + r) * pw + ox + c] == gc)
                    hits++;
            if (hits > g->w / 3) {
                ok = false;
                kprintf("[gem] FAIL drag: ghost frame left at the "
                        "old spot (row %u)\n", r);
            }
        }
    }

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
    kprintf("[gem] drag selftest ok (window moved +120,+80, no ghost "
            "frame, z raised, title buttons min/max/close routed, "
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

    /* 0.20.9 staged entry (skeleton C): a banner before every step that
     * could stall, so the next boot log pins any wedge exactly */
    kprintf("[gem] init: probe + switch 1024x768x32\n");
    video_probe();
    if (!video_gem_mode(1024, 768)) {
        kprintf("[gem] no dispi LFB - staying on the text backend\n");
        return false;
    }
    kprintf("[gem] init: mode set - wall cache\n");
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
    bool st_ok = cursor_trail_selftest();
    splash_step(54, "pointer selftests");
    st_ok = st_ok && cursor_move_selftest();
    splash_step(62, "pointer selftests");
    st_ok = st_ok && gem_drag_selftest();
    if (!st_ok) {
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
    splash_step(100, "welcome screen");
    thread_sleep_ms(650);                  /* completed bar hold        */
    /* 0.24.0: the agreed gate - the desktop composes only after the
     * welcome screen. A click on the avatar (or Enter) signs in; the
     * generous timeout only exists so a headless boot still completes
     * and every post-desktop selftest stays verifiable. */
    welcome_show();
    welcome_route_selftest();
    welcome_wait(15000);
    kprintf("[gem] welcome: signed in as '%s' - composing desktop\n",
            wel_name);
    /* 0.20.9: the splash dies here - a clean canvas zero before the
     * compose guarantees no 80-100 remnant can bleed into the desktop */
    pgv_desk_init();                    /* 0.32.0: decode via libpgv  */
    gem32_client_init();                /* 0.33.0: pack via loader     */
    if (!login_current())               /* 0.33.1: auto sign-in - the
                                           desktop owns a session like a
                                           Windows install with one
                                           default user, so the files
                                           window opens on the C: view  */
        login_start(1);
    kprintf("[gem] init: canvas zero + compose\n");
    gfx_clear(0x00000000);
    /* BUG-048: BUG-041 pattern - the last splash frame must not survive
     * boot (the user saw the splash frozen at 100% forever). Repaint the
     * desktop over it and re-anchor the pointer at the desktop centre. */
    gem_desktop_repaint();
    /* BUG-053 (the user's screenshot: two arrows side by side): the
     * repaint above ENDS with cursor_paint, so the sprite is stamped
     * right now. The old tail then did a bare cur_drawn=false - the
     * bookkeeping lied, the next paint skipped its erase and baked the
     * sprite into its own snapshot: one permanent ghost plus one live
     * cursor. Erase properly instead, then re-anchor and stamp once. */
    cursor_erase();
    cur_x = video_width() / 2;
    cur_y = video_height() / 2;
    cur_dx = cur_x;
    cur_dy = cur_y;
    cur_drawn = false;
    cur_moved = false;
    if (mouse_present())
        cursor_paint();                    /* pointer visible at once   */
    /* boot regression (single-threaded window, before the threads):
     * exactly one stamp on screen, and the background snapshot must not
     * hold the sprite itself - a baked snap resurrects the ghost on the
     * first move even when the census looks right. Poisoned = every
     * body pixel white AND every outline pixel dark, which no real
     * desktop background produces. */
    {
        uint32_t cc = cursor_census();
        bool poisoned = false;
        if (mouse_present()) {
            bool all_w = true, all_x = true;
            for (uint32_t r = 0; r < CUR_H; r++)
                for (uint32_t c = 0; c < CUR_W; c++) {
                    if (cur_sprite[r][c] == 'W' && snap[r][c] != col_cursor)
                        all_w = false;
                    if (cur_sprite[r][c] == 'X' &&
                        snap[r][c] != col_cursor_line)
                        all_x = false;
                }
            poisoned = all_w && all_x;
        }
        bool ok = cc == (mouse_present() ? 1u : 0u) && !poisoned;
        kprintf("[gem] cursor census: %u stamp(s), snap %s: %s\n", cc,
                poisoned ? "poisoned" : "clean", ok ? "ok" : "FAIL");
        if (!ok) {
            /* 0.20.9 policy (skeleton D): a census FAIL means the
             * compose/paint step misbehaved ONCE - tearing the video
             * down (the 0.20.7 boot: text mode, no desktop at all) is
             * a worse outcome than a redraw. Recover: clean canvas,
             * fresh compose, re-anchor, stamp, and stay online. */
            kprintf("[gem] census FAIL - desktop redraw, video stays online\n");
            gem_ready = false;
            gfx_clear(0x00000000);
            gem_desktop_repaint();
            cursor_erase();
            cur_x = video_width() / 2;
            cur_y = video_height() / 2;
            cur_dx = cur_x;
            cur_dy = cur_y;
            cur_drawn = false;
            cur_moved = false;
            gem_ready = true;
            if (mouse_present())
                cursor_paint();
            kprintf("[gem] census after redraw: %u stamp(s)\n",
                    cursor_census());
        }
    }
    {
        mouse_state_t s0;
        mouse_get_state(&s0);
        live_base_packets = s0.packets;    /* boot selftests' packets   */
        live_deadline_ms = (uint32_t)timer_ms() + 3000;
        live_hint_deadline_ms = (uint32_t)timer_ms() + 15000;
        live_checked = false;
        live_hint_checked = false;
        live_clicks_seen = false;
    }
    tcb_t *st = thread_create("gemstorm", gem_storm_thread, 0, 0);
    if (st)
        thread_launch(st);
    tcb_t *t = thread_create("gem", gem_thread, 0, 0);
    thread_launch(t);
    kprintf("[gem] desktop online 1024x768x32 - clicks %s\n",
            mouse_present() ? "routed" : "absent");
    return true;
}
