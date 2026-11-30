/* ui/ui.h - VGA text-mode boot splash + idle desktop dashboard */
#ifndef TAVRIX_UI_UI_H
#define TAVRIX_UI_UI_H

#include <stdint.h>
#include <stdbool.h>

/* splash: full-screen logo + phased progress bar; console logs go to
 * serial while it is on screen (kernel.c sets console_vga_suppress) */
void ui_splash_init(void);
void ui_splash_progress(int pct, const char *label);

/* desktop: live status panel; tick refreshes clock/uptime (1 Hz timer
 * callback), key handles the h/s/t keyboard commands, mouse_tick (16 ms
 * timer callback) drives the cursor + panel drag + right-click popup */
void ui_desktop_show(int pass, int fail, int skip);
void ui_desktop_tick(void *arg);
void ui_desktop_key(char ch);
void ui_mouse_tick(void *arg);

#endif /* TAVRIX_UI_UI_H */
