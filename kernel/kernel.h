/* kernel/kernel.h - kernel entry, panic and boot info access */
#ifndef TAVRIX_KERNEL_H
#define TAVRIX_KERNEL_H

#include <stdint.h>
#include "bootinfo.h"

/* single source of truth for the version: boot banner, splash,
 * title bar and status bar all expand this */
#define TAVRIX_VERSION "0.20.5"

void kmain(bootinfo_t *bi);
void kernel_panic(const char *msg) __attribute__((noreturn));

/* boot info snapshot taken at startup (kernel's own copy) */
extern bootinfo_t g_bootinfo;

/* kernel stack (used by TSS RSP0 and _start) */
#define KERNEL_STACK_SIZE (64 * 1024)
extern uint8_t kernel_stack[KERNEL_STACK_SIZE];
extern uint8_t *kernel_stack_top;

#endif /* TAVRIX_KERNEL_H */
