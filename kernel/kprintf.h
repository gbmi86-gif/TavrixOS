/* kprintf.h - kernel printf (serial + VGA console) */
#ifndef TAVRIX_KPRINTF_H
#define TAVRIX_KPRINTF_H

#include <stdint.h>
#include <stddef.h>

void kprintf(const char *fmt, ...);
void kvprintf(const char *fmt, __builtin_va_list ap);

/* format into a buffer with the same engine (shell tree rendering) */
void kvsprintf(char *out, size_t cap, const char *fmt,
               __builtin_va_list ap);
int  ksprintf(char *out, size_t cap, const char *fmt, ...);

#endif /* TAVRIX_KPRINTF_H */
