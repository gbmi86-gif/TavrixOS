/* sessions/session.h - signed-in user tracking (0.27.0).
 *
 * One kernel-wide "who is at the desk" record plus a small history of
 * closed sessions. The welcome gate (gem.c) opens a session after a
 * successful sign-in; the Start menu items Log out / Log off / Switch
 * user end it; the FS enforcement (user/syscall.c) and the shell
 * (whoami, admin gating) read the current session.
 *
 * Access tiers, per the roadmap: the account installed with the OS
 * (uid 1) is the admin with full access; local (standard) and guest
 * accounts may only write inside their own /users/<name>/ workspace.
 * Guests are additionally capped at GUEST_MAX_FILES workspace files
 * and cannot be given a password at all (users/user_accounts.c). */
#ifndef TAVRIX_SESSIONS_SESSION_H
#define TAVRIX_SESSIONS_SESSION_H

#include <stdbool.h>
#include <stdint.h>
#include "../users/user_accounts.h"

#define SESSION_LOG_MAX  4            /* closed sessions kept            */
#define GUEST_MAX_FILES  8            /* workspace file cap for guests   */

typedef struct {
    uint32_t    uid;
    user_type_t type;
    char        name[USER_NAME_MAX];
} login_t;

/* sign in: replaces any active session (the old one goes to history) */
void               login_start(uint32_t uid);
/* end the session; keeps the record in the history (reason recorded) */
bool               login_end(bool switched);
/* close everything: current + history (used by the FS selftests) */
void               login_reset(void);
const login_t   *login_current(void);          /* NULL: nobody in    */
unsigned           login_history_count(void);
const login_t   *login_history_at(unsigned i);  /* 0 = most recent   */

/* workspace enforcement (pure logic, selftest-covered):
 * no session  -> everything allowed (boot-time tests, the desk itself)
 * admin       -> everything allowed
 * local/guest -> only paths inside /users/<name>/                    */
bool               login_path_allowed(const char *path);

/* guest file cap: true when the current guest may create one more
 * workspace file (re-writing an existing path is always allowed) */
bool               login_guest_can_create(const char *path);

#endif /* TAVRIX_SESSIONS_SESSION_H */
