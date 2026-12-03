/* io/io.h - port I/O, serial console, VGA text and keyboard */
#ifndef TAVRIX_IO_IO_H
#define TAVRIX_IO_IO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---- port I/O ---- */
static inline void outb(uint16_t port, uint8_t v) {
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}
static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void outw(uint16_t port, uint16_t v) {
    __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(port));
}
static inline uint16_t inw(uint16_t port) {
    uint16_t v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void outl(uint16_t port, uint32_t v) {
    __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(port));
}
static inline uint32_t inl(uint16_t port) {
    uint32_t v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void io_wait(void) { outb(0x80, 0); }

/* ---- serial (COM1, 115200 8N1) ---- */
void serial_init(void);
void serial_putc(char c);
void serial_write(const char *s, size_t len);
uint32_t serial_drop_count(void);   /* BUG-063b: bytes dropped when the
                                       host stops draining the UART   */
int  serial_read_ready(void);
char serial_read(void);

/* ---- VGA text mode 80x25 ---- */
#define VGA_COLS 80
#define VGA_ROWS 25
void vga_init(void);
void vga_clear(void);
void vga_cell_at(unsigned row, unsigned col, uint8_t attr, char c);
void vga_fill_all(uint8_t attr);          /* fill screen with attr+space */
void vga_boot_status(const char *s);      /* one live status line (BUG-046) */
void vga_cursor_hide(void);               /* CRTC hardware cursor off   */
void console_vga_suppress(bool on);       /* console_putc -> serial only */
void vga_set_color(uint8_t fg, uint8_t bg);
void vga_putc(char c);
void vga_write(const char *s);
void vga_get_cursor(size_t *row, size_t *col);

/* ---- keyboard (IRQ1, translated scancodes) ---- */
void kbd_init(void);
int  kbd_getchar(void);          /* -1 if empty */
size_t kbd_buffer_count(void);

/* ---- console: mirrors output to serial + VGA ---- */
void console_init(void);
void console_putc(char c);
void console_write(const char *s, size_t len);
void console_write_raw(const char *s, size_t len);
/* BUG-062: the console line lock - kprintf holds it across one format,
 * SYS_WRITE's console path holds it across one user buffer */
uint64_t console_lock_take(void);
void     console_lock_give(uint64_t fl);

#endif /* TAVRIX_IO_IO_H */
