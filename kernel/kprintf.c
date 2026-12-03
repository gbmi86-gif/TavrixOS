/* kprintf.c - minimal printf for the kernel console (serial + VGA).
 * Supported: %s %c %d %i %u %x %p %% and 64-bit l/ll modifiers plus
 * zero-padded %0Nx. No floats (kernel runs SSE-free).
 */
#include "kprintf.h"
#include "io/io.h"
#include "cpu/spinlock.h"
#include "kernel/string.h"

static char padbuf[32];

/* output sink: kprintf goes to the console; kvsprintf redirects the
 * same formatter into a caller buffer (shell tree rendering) */
static char  *sink;
static size_t sink_cap, sink_len;

static void emit_char(char c) {
    if (sink) {
        if (sink_len + 1 < sink_cap)
            sink[sink_len++] = c;
        return;
    }
    console_putc(c);
}

static void print_str(const char *s) {
    if (sink) {
        while (*s)
            emit_char(*s++);
        return;
    }
    console_write_raw(s, strlen(s));   /* the console lock is held here */
}

static void print_num(uint64_t v, int base, int negative, int width, char pad) {
    char tmp[24];
    int i = 0;
    const char *digits = "0123456789abcdef";

    if (v == 0)
        tmp[i++] = '0';
    while (v) {
        tmp[i++] = digits[v % base];
        v /= base;
    }
    if (negative)
        tmp[i++] = '-';
    while (i < width && i < (int)sizeof(tmp))
        tmp[i++] = pad;
    /* reverse */
    int len = i;
    for (int j = 0; j < len; j++)
        padbuf[j] = tmp[len - 1 - j];
    padbuf[len] = 0;
    print_str(padbuf);
}

void kvprintf(const char *fmt, __builtin_va_list ap) {
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            emit_char(*fmt);
            continue;
        }
        fmt++;
        /* flags: '-' left-align, '0' zero-pad (numbers) */
        char pad = ' ';
        bool left = false;
        if (*fmt == '-') {
            left = true;
            fmt++;
        }
        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }
        /* width */
        int width = 0;
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');
        /* length modifiers */
        int longs = 0;
        while (*fmt == 'l') {
            longs++;
            fmt++;
        }

        switch (*fmt) {
        case '%':
            emit_char('%');
            break;
        case 'c':
            emit_char((char)__builtin_va_arg(ap, int));
            break;
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s)
                s = "(null)";
            int len = (int)strlen(s);
            if (!left)
                for (int p = len; p < width; p++)
                    emit_char(pad);
            print_str(s);
            if (left)
                for (int p = len; p < width; p++)
                    emit_char(' ');
            break;
        }
        case 'd':
        case 'i': {
            int64_t v = longs ? __builtin_va_arg(ap, int64_t)
                              : __builtin_va_arg(ap, int);
            print_num((uint64_t)((v < 0) ? -v : v), 10, v < 0, width, pad);
            break;
        }
        case 'u': {
            uint64_t v = longs ? __builtin_va_arg(ap, uint64_t)
                               : (uint64_t)__builtin_va_arg(ap, unsigned int);
            print_num(v, 10, 0, width, pad);
            break;
        }
        case 'x': {
            uint64_t v = longs ? __builtin_va_arg(ap, uint64_t)
                               : (uint64_t)__builtin_va_arg(ap, unsigned int);
            print_num(v, 16, 0, width, pad);
            break;
        }
        case 'p': {
            void *p = __builtin_va_arg(ap, void *);
            print_str("0x");
            print_num((uint64_t)(uintptr_t)p, 16, 0, 16, '0');
            break;
        }
        default:
            console_putc('%');
            console_putc(*fmt);
            break;
        }
    }
}

void kvsprintf(char *out, size_t cap, const char *fmt,
               __builtin_va_list ap) {
    static spinlock_t print_lock = SPINLOCK_INIT;
    uint64_t fl = spin_lock_irqsave(&print_lock);
    sink = out;
    sink_cap = cap;
    sink_len = 0;
    kvprintf(fmt, ap);
    out[sink_len < cap ? sink_len : cap - 1] = 0;
    sink = (char *)0;
    spin_unlock_irqrestore(&print_lock, fl);
}

int ksprintf(char *out, size_t cap, const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsprintf(out, cap, fmt, ap);
    __builtin_va_end(ap);
    return (int)strlen(out);
}

void kprintf(const char *fmt, ...) {
    /* BUG-062: hold the SHARED console lock across the whole line so
     * kernel output and ring-3 SYS_WRITE never interleave mid-line;
     * the private print_lock alone could not see user writes */
    uint64_t cl = console_lock_take();
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvprintf(fmt, ap);
    __builtin_va_end(ap);
    console_lock_give(cl);
}
