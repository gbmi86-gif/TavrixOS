/* sessions/session.c - login-session tracking (0.27.0).
 * Names are login_* - process/session.h owns the session_t/proc
 * side (login sessions + process groups there is process state;
 * this module is the single desk's signed-in account).
 *
 * Static current session + a 4-deep history of closed ones. The
 * welcome gate calls login_start after a successful sign-in; the
 * Start menu items end it (login_end(switched) keeps the reason);
 * the FS write path and the shell admin commands read
 * login_current. No locking: every mutation happens on the BSP
 * thread (kmain pump / gem flow) and the readers are the same thread
 * plus the syscall path under the same scheduler.
 *
 * The workspace rule lives here because the accounts GUI, the shell
 * and the syscall layer must agree on ONE definition: admin writes
 * everywhere, local and guest accounts only inside
 * /users/<their name>/. Guest creations additionally respect the
 * GUEST_MAX_FILES cap, counted through the store backend.
 */
#include "session.h"
#include "../kernel/kernel.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"
#include "../fs/store.h"

static login_t  cur;
static bool       cur_active;
static login_t  hist[SESSION_LOG_MAX];
static uint32_t   hist_n;

static void fill_from(const user_account_t *u, login_t *s) {
    s->uid  = u->uid;
    s->type = u->type;
    size_t i = 0;
    for (; i < sizeof(s->name) - 1 && u->username[i]; i++)
        s->name[i] = u->username[i];
    s->name[i] = 0;
}

void login_start(uint32_t uid) {
    const user_account_t *u = find_user_by_uid(uid);
    if (!u)
        return;
    if (cur_active)                     /* replaced session -> history  */
        login_end(true);
    fill_from(u, &cur);
    cur_active = true;
    kprintf("[session] user '%s' (uid %u, %s) signed in\n",
            cur.name, (unsigned)cur.uid, user_type_str(cur.type));
}

bool login_end(bool switched) {
    if (!cur_active)
        return false;
    for (uint32_t i = (hist_n < SESSION_LOG_MAX ? hist_n : SESSION_LOG_MAX);
         i >= 1; i--)
        hist[i] = hist[i - 1];          /* shift, newest first          */
    if (hist_n < SESSION_LOG_MAX)
        hist_n++;
    hist[0] = cur;
    kprintf("[session] user '%s' signed %s - %u session(s) in history\n",
            cur.name, switched ? "off (switch)" : "out",
            (unsigned)hist_n);
    cur_active = false;
    return true;
}

void login_reset(void) {
    cur_active = false;
    hist_n = 0;
}

const login_t *login_current(void) {
    return cur_active ? &cur : 0;
}

unsigned login_history_count(void) {
    return hist_n;
}

const login_t *login_history_at(unsigned i) {
    return i < hist_n ? &hist[i] : 0;
}

bool login_path_allowed(const char *path) {
    const login_t *s = login_current();
    if (!s || s->type == USER_TYPE_ADMIN)
        return true;                    /* desk without a session or the
                                           admin: the whole tree        */
    const char *prefix = "/users/";
    size_t pi = 0;
    while (prefix[pi] && path[pi] == prefix[pi])
        pi++;
    if (prefix[pi])                     /* not under /users/            */
        return false;
    /* the next path segment must be this account's name             */
    size_t ni = 0;
    for (; s->name[ni]; ni++)
        if (path[pi + ni] != s->name[ni])
            return false;
    return path[pi + ni] == '/';        /* exact segment, then a slash  */
}

bool login_guest_can_create(const char *path) {
    const login_t *s = login_current();
    if (!s || s->type != USER_TYPE_GUEST)
        return true;
    uint32_t size = 0;
    bool is_dir = false;
    if (store_stat(path, &size, &is_dir) && !is_dir)
        return true;                    /* overwrite: no new entry      */
    char wspath[8 + USER_NAME_MAX + 1];
    size_t j = 0;
    for (; j < 7; j++)
        wspath[j] = "/users/"[j];       /* 7 chars + NUL                */
    for (size_t k = 0; k < USER_NAME_MAX && s->name[k]; k++, j++)
        wspath[j] = s->name[k];
    wspath[j] = 0;
    store_ent_t ents[16];
    unsigned n = 0, used = 0;
    if (!store_list(wspath, ents, 16, &n))
        return false;                   /* no workspace: refuse new     */
    for (unsigned e = 0; e < n && e < 16; e++)
        if (!ents[e].is_dir)
            used++;
    return used < GUEST_MAX_FILES;
}
