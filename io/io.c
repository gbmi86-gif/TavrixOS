/* io/io.c - port-I/O backed drivers: serial COM1, VGA text, keyboard.
 * Everything is polled/written directly; interrupts only feed the
 * keyboard ring buffer via io/interrupts.c.
 */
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

static void vga_scroll(void) {
    for (size_t r = 1; r < VGA_ROWS; r++)
        for (size_t c = 0; c < VGA_COLS; c++)
            vga[(r - 1) * VGA_COLS + c] = vga[r * VGA_COLS + c];
    for (size_t c = 0; c < VGA_COLS; c++)
        vga[(VGA_ROWS - 1) * VGA_COLS + c] = (uint16_t)(vga_attr << 8 | ' ');
}

void vga_init(void) {
    vga_row = vga_col = 0;
    vga_clear();
}

void vga_clear(void) {
    for (size_t i = 0; i < VGA_COLS * VGA_ROWS; i++)
        vga[i] = (uint16_t)(vga_attr << 8 | ' ');
    vga_row = vga_col = 0;
}

void vga_cell_at(unsigned row, unsigned col, uint8_t attr, char c) {
    if (row >= VGA_ROWS || col >= VGA_COLS)
        return;
    vga[(size_t)row * VGA_COLS + col] = (uint16_t)((uint16_t)attr << 8 | (uint8_t)c);
}

void vga_fill_all(uint8_t attr) {
    for (size_t i = 0; i < VGA_COLS * VGA_ROWS; i++)
        vga[i] = (uint16_t)((uint16_t)attr << 8 | ' ');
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
        vga[vga_row * VGA_COLS + vga_col] = (uint16_t)(vga_attr << 8 | (uint8_t)c);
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

/* BUG-063: kprintf also runs from IRQ context (the tick heartbeat in
 * timer_irq_handler). When the tick fired on a core whose interrupted
 * thread was INSIDE console_write/kprintf, the ISR spun forever on a
 * lock its own interrupted context still held: the byte loop never
 * resumed, the EOI never happened, and once the second core hit the
 * same lock the whole machine froze - seen live at t~7s with pingdemo
 * wedged mid-MAC ("52:" then "55:" out, "0a" never printed) and the
 * fddemo fork silently stopped. Track the owning CPU: same-CPU
 * re-entry (IRQ inside a held write) bypasses the lock and writes
 * raw - the holder is paused until the IRQ returns, so bytes stay
 * sequential on that core; cross-CPU callers still spin, and the
 * holder always progresses. CONSOLE_REENTRANT can never collide with
 * a real pushf result: the upper 32 RFLAGS bits read as zero. */
#define CONSOLE_REENTRANT ((uint64_t)-1)
static volatile uint32_t con_owner = (uint32_t)-1;

uint64_t console_lock_take(void) {
    if (con_owner == smp_cpu_index())
        return CONSOLE_REENTRANT;    /* our own core re-entered mid-write */
    uint64_t fl = spin_lock_irqsave(&con_lock);
    con_owner = smp_cpu_index();
    return fl;
}

void console_lock_give(uint64_t fl) {
    if (fl == CONSOLE_REENTRANT)
        return;
    con_owner = (uint32_t)-1;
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
