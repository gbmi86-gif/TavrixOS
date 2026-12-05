/* gem/gem.h - TavrixOS "Gem" graphical environment */
#ifndef TAVRIX_GEM_GEM_H
#define TAVRIX_GEM_GEM_H

/* Switch to the LFB mode, paint the Gem desktop, register the PS/2
 * mouse pointer and spawn the live-refresh thread (clock, uptime, SMP
 * stats). Falls back silently (one [gem] log line) when no dispi. */
#include <stdbool.h>

bool    gem_start(void);   /* true: Gem owns the screen            */
void    gem_stop(void);    /* ESC: hand the screen back to text UI */
void    gem_key(char ch);  /* kernel keyboard -> Gem shell queue   */
/* 0.27.0 sessions: the menu asks for the picker, kmain consumes it */
void    gem_request_welcome(void);
bool    gem_take_welcome_request(void);
void    gem_session_cycle(void);

#endif /* TAVRIX_GEM_GEM_H */
