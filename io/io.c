/* io/io.c - port-I/O backed drivers: serial COM1, VGA text, keyboard.
 * Everything is polled/written directly; interrupts only feed the
 * keyboard ring buffer via io/interrupts.c.
 */
#include "../ui/ui_gfx.h"
#include "../video/video.h"
#include "io/io.h"
#include "io/interrupts.h"
#include "../cpu/spinlock.h"
#include "smp/smp.h"

/* ---------------- serial ---------------- */
#define COM1 0x3F8

void serial_init(void) {
    outb(COM1 + 1, 0x00);   /* disable interrupts            */
    outb(COM1 + 3, 0x80);   /* DLAB on                       */
    outb(COM1 + 0, 0x01);   /* divisor 1 -> 115200 baud      */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);   /* 8N1                           */
    outb(COM1 + 2, 0xC7);   /* FIFO on, clear                */
    outb(COM1 + 4, 0x0B);   /* RTS/DSR                       */
}

/* BUG-063b: the THR wait used to spin FOREVER. If the host side stops
 * draining the chardev (terminal selection/copy pause, a full log pipe
 * under -serial stdio/pipe), QEMU flow-controls the UART and LSR.THRE
 * never sets again: the poll loop spun with IF=0 while holding the
 * console lock, the tick never got its EOI, the AP (whose only ticks
 * arrive via the BSP's IPI broadcast) went silent too, and the whole
 * machine froze mid-line - seen live with pingdemo wedged right after
 * printing "52:55:" of the gateway MAC. Budget the wait against the
 * tick counter (50ms) and DROP the byte on timeout; a stalled terminal
 * may lose output, the kernel must never die for it. */
static uint32_t serial_drops;

static bool serial_thr_empty_wait(void) {
    extern uint64_t timer_ticks(void);
    uint32_t spins = 0;
    uint64_t dl = timer_ticks() + 50;    /* TIMER_FREQ_HZ is 1000 */
    while (!(inb(COM1 + 5) & 0x20)) {
        /* two stop conditions: the tick deadline once the timer runs,
           and an absolute iteration cap for the pre-timer boot window
           (ticks stay 0 until time/timer.c programs the PIT) */
        if (++spins > 1000000u || timer_ticks() >= dl)
            return false;
    }
    return true;
}

void serial_putc(char c) {
    if (!serial_thr_empty_wait()) {
        serial_drops++;
        return;                  /* host is not listening: drop, stay alive */
    }
    outb(COM1, (uint8_t)c);
}

uint32_t serial_drop_count(void) { return serial_drops; }

void serial_write(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++)
        serial_putc(s[i]);
}

int serial_read_ready(void)  { return (inb(COM1 + 5) & 0x01) != 0; }
char serial_read(void)       { return (char)inb(COM1); }

/* ---------------- VGA text ---------------- */
static size_t vga_row, vga_col;
static uint8_t vga_attr = 0x0F;      /* white on black */

static volatile uint16_t *const vga = (volatile uint16_t *)0xB8000;

/* When the bootloader left a VBE graphics mode on, the VGA text buffer is
 * not scanned out at all - kernel log lines written only to 0xB8000 are
 * invisible (a real machine without a serial cable then looks dead at
 * "entering long mode"). Mirror the console onto the framebuffer grid
 * (ui_gfx) until Gem/the splash takes the screen over. */
static inline bool fb_mirror(void) {
    return ui_gfx_active() && !video_active();
}

/* Text shadow: the VGA text window cannot be read back in a graphics mode
 * (it returns 0xFF.. garbage), so every write is kept here first and the
 * framebuffer mirror + scrolling work from this copy only. */
static uint16_t vshadow[VGA_ROWS * VGA_COLS];

static void fb_mirror_all(void) {
    for (unsigned r = 0; r < VGA_ROWS; r++)
        for (unsigned c = 0; c < VGA_COLS; c++) {
            uint16_t v = vshadow[r * VGA_COLS + c];
            gfx_cell(r, c, (uint8_t)(v >> 8), (char)(v & 0xFF));
        }
}

static void vga_scroll(void) {
    for (size_t r = 1; r < VGA_ROWS; r++)
        for (size_t c = 0; c < VGA_COLS; c++)
            vshadow[(r - 1) * VGA_COLS + c] = vshadow[r * VGA_COLS + c];
    for (size_t c = 0; c < VGA_COLS; c++)
        vshadow[(VGA_ROWS - 1) * VGA_COLS + c] = (uint16_t)(vga_attr << 8 | ' ');
    for (size_t i = 0; i < VGA_ROWS * VGA_COLS; i++)       /* write-only  */
        vga[i] = vshadow[i];
    if (fb_mirror())
        fb_mirror_all();
}

void vga_init(void) {
    vga_row = vga_col = 0;
    vga_clear();
}

void vga_clear(void) {
    for (size_t i = 0; i < VGA_COLS * VGA_ROWS; i++) {
        vshadow[i] = (uint16_t)(vga_attr << 8 | ' ');
        vga[i] = vshadow[i];
    }
    vga_row = vga_col = 0;
    if (fb_mirror())
        gfx_fill_all(vga_attr);
}

void vga_cell_at(unsigned row, unsigned col, uint8_t attr, char c) {
    if (row >= VGA_ROWS || col >= VGA_COLS)
        return;
    vshadow[(size_t)row * VGA_COLS + col] = (uint16_t)((uint16_t)attr << 8 | (uint8_t)c);
    vga[(size_t)row * VGA_COLS + col] = vshadow[(size_t)row * VGA_COLS + col];
}

void vga_fill_all(uint8_t attr) {
    for (size_t i = 0; i < VGA_COLS * VGA_ROWS; i++) {
        vshadow[i] = (uint16_t)((uint16_t)attr << 8 | ' ');
        vga[i] = vshadow[i];
    }
    vga_row = vga_col = 0;
}

void vga_cursor_hide(void) {
    outb(0x3D4, 0x0A);
    outb(0x3D5, 0x20);       /* bit 5 = cursor off (CRTC) */
}

void vga_set_color(uint8_t fg, uint8_t bg) {
    vga_attr = (uint8_t)((bg << 4) | (fg & 0x0F));
}

void vga_putc(char c) {
    if (c == '\n') {
        vga_col = 0;
        vga_row++;
    } else if (c == '\r') {
        vga_col = 0;
    } else {
        vshadow[vga_row * VGA_COLS + vga_col] = (uint16_t)(vga_attr << 8 | (uint8_t)c);
        vga[vga_row * VGA_COLS + vga_col] = vshadow[vga_row * VGA_COLS + vga_col];
        if (fb_mirror())
            gfx_cell((unsigned)vga_row, (unsigned)vga_col, vga_attr, c);
        if (++vga_col >= VGA_COLS) { vga_col = 0; vga_row++; }
    }
    if (vga_row >= VGA_ROWS) {
        vga_scroll();
        vga_row = VGA_ROWS - 1;
    }
}

void vga_write(const char *s) {
    while (*s)
        vga_putc(*s++);
}

void vga_get_cursor(size_t *row, size_t *col) { *row = vga_row; *col = vga_col; }

/* BUG-046: since the text splash removal the self-test window sat as a fully
 * black screen and users read it as a silent panic. One live status line drawn
 * straight into VGA text memory, independent of vga_suppress; GEM replaces it
 * when the graphics splash takes over. */
void vga_boot_status(const char *s) {
    static bool wiped;
    if (!wiped) { vga_fill_all(0x00); vga_cursor_hide(); wiped = true; }
    for (unsigned c = 0; c < VGA_COLS; c++)
        vga_cell_at(0, c, 0x07, ' ');
    vga_cell_at(0, 0, 0x0E, '*');        /* amber marker */
    unsigned c = 2;
    while (*s && c < VGA_COLS - 1)
        vga_cell_at(0, c++, 0x07, *s++);
}

/* ---------------- keyboard ---------------- */
/* translated set-1 scancodes for a US layout (printable subset) */
static const char kbd_map[128] = {
    0, 27, '1','2','3','4','5','6','7','8','9','0','-','=','\b',
    '\t','q','w','e','r','t','y','u','i','o','p','[',']','\n', 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\',
    'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' '
};
static volatile char kbd_buf[128];
static volatile size_t kbd_head, kbd_tail;

void kbd_init(void) {
    kbd_head = kbd_tail = 0;
    /* real firmware often leaves stale bytes in the 8042 output buffer;
       drain them or the first IRQ1 deliverables are phantom keystrokes */
    for (int i = 0; i < 64 && (inb(0x64) & 0x01); i++)
        (void)inb(0x60);
    irq_clear_mask(1);           /* unmask IRQ1 */
}

/* called from the IRQ1 handler inside io/interrupts.c */
void kbd_irq_handler(void) {
    uint8_t sc = inb(0x60);
    if (sc & 0x80)               /* key release */
        return;
    if (sc < 128) {
        char c = kbd_map[sc];
        if (c) {
            size_t next = (kbd_head + 1) % 128;
            if (next != kbd_tail) {
                kbd_buf[kbd_head] = c;
                kbd_head = next;
            }
        }
    }
}

int kbd_getchar(void) {
    if (kbd_head == kbd_tail)
        return -1;
    char c = kbd_buf[kbd_tail];
    kbd_tail = (kbd_tail + 1) % 128;
    return (unsigned char)c;
}

size_t kbd_buffer_count(void) { return (kbd_head - kbd_tail) % 128; }

/* ---------------- console ---------------- */
void console_init(void) {
    serial_init();
    vga_init();
}

static bool vga_suppressed;

void console_vga_suppress(bool on) {
    vga_suppressed = on;      /* UI owns the screen; logs stay on serial */
}

void console_putc(char c) {
    serial_putc(c);
    if (!vga_suppressed)
        vga_putc(c);
}

/* BUG-062: one console lock shared by kprintf and ring-3 SYS_WRITE -
 * without it, user output and kernel kprintf interleaved BYTE BY BYTE
 * on serial whenever a userland print raced a kernel one */
static spinlock_t con_lock = SPINLOCK_INIT;

/* BUG-071: the 0.20.x owner-tracking RE-ENTRANT lock let an IRQ that
 * fired on a core mid-write bypass the lock and print raw; the
 * interrupted holder's line continued after it, so kernel/diag lines
 * landed in the MIDDLE of user lines - seen in the 0.22.0 log as
 * "fok: pid 6" (forkdemo split by a kernel spawn line) and
 * "52:55:0a:forkdemo:" (pingdemo's MAC split). The deadlock BUG-063
 * guarded against is gone the proper way: the lock keeps interrupts
 * disabled for the WHOLE hold, so an ISR can never fire while this
 * core holds the console, and a cross-CPU caller merely spins for one
 * line. Console emission never sleeps or switches, so the hold is
 * bounded: one formatted line over the 16550 FIFO. */
uint64_t console_lock_take(void) {
    return spin_lock_irqsave(&con_lock);
}

void console_lock_give(uint64_t fl) {
    spin_unlock_irqrestore(&con_lock, fl);
}

/* no-lock writer: for callers that already hold the console lock
 * (kprintf's kvprintf path does - the locked console_write would
 * self-deadlock there) */
void console_write_raw(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++)
        console_putc(s[i]);
}

void console_write(const char *s, size_t len) {
    uint64_t fl = console_lock_take();
    console_write_raw(s, len);
    console_lock_give(fl);
}
