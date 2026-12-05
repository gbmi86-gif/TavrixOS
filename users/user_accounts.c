/* users/user_accounts.c - account registry (0.24.0).
 *
 * Static table, seeded with the machine owner's account. The welcome
 * screen (gem.c) renders its sign-in icon from the first account here;
 * the user_profile editor GUI (roadmap step 2) will mutate this table.
 * No credential checking yet - pw_sha256/has_pw are reserved slots so
 * the later login step does not change the record layout.
 */
#include "user_accounts.h"
#include "../kernel/kernel.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"

static user_account_t users_table[USER_ACCOUNTS_MAX];
static uint32_t       users_n;

static void ws_make(const char *name);   /* workspace for a new account */

void users_init(void) {
    if (users_n)
        return;                        /* idempotent                   */
    user_account_t *u = &users_table[users_n++];
    u->uid = 1;
    for (size_t i = 0; i < sizeof(u->username) - 1 && "tavrix"[i]; i++)
        u->username[i] = "tavrix"[i];
    u->username[sizeof(u->username) - 1] = 0;
    u->type = USER_TYPE_ADMIN;
    u->has_pw = false;
    ws_make(u->username);
    kprintf("[users] registry ready: %u account(s) - uid %u '%s' (%s)\n",
            (unsigned)users_n, (unsigned)u->uid, u->username,
            user_type_str(u->type));
}

const user_account_t *get_all_users_list(void) {
    return users_table;
}

const user_account_t *find_user_by_uid(uint32_t uid) {
    for (uint32_t i = 0; i < users_n; i++)
        if (users_table[i].uid == uid)
            return &users_table[i];
    return 0;
}

const user_account_t *find_user_by_username(const char *name) {
    if (!name)
        return 0;
    for (uint32_t i = 0; i < users_n; i++)
        if (strcmp(users_table[i].username, name) == 0)
            return &users_table[i];
    return 0;
}

uint32_t user_count(void) {
    return users_n;
}

const char *user_type_str(user_type_t t) {
    switch (t) {
    case USER_TYPE_ADMIN:    return "admin";
    case USER_TYPE_STANDARD: return "standard";
    case USER_TYPE_GUEST:    return "guest";
    }
    return "?";
}

/* ---- 0.26.0: mutators + credentials ------------------------------------
 * Passwords are stored as sha256(pw_salt || password) with a random
 * per-account salt from the jitter pool (crypto/salt.c) - the digest
 * slot the 0.24 header reserved. The registry is kernel-private state:
 * the GUI mutates it directly, the ring-3 shell goes through
 * SYS_USERS_ADMIN (user/syscall.c).
 */
#include "../crypto/sha256.h"
#include "../fs/store.h"
#include "../crypto/salt.h"

#define USER_UID_MIN 2u                /* uid 1 is the seeded owner     */

static bool name_ok(const char *name) {
    if (!name || !name[0])
        return false;
    for (size_t i = 0; name[i]; i++) {
        char c = name[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_';
        if (!ok || i >= sizeof(((user_account_t *)0)->username) - 1)
            return false;
    }
    return true;
}

static user_account_t *by_uid(uint32_t uid) {
    for (uint32_t i = 0; i < users_n; i++)
        if (users_table[i].uid == uid)
            return &users_table[i];
    return 0;
}

static unsigned admin_count(void) {
    unsigned n = 0;
    for (uint32_t i = 0; i < users_n; i++)
        if (users_table[i].type == USER_TYPE_ADMIN)
            n++;
    return n;
}

/* every account gets its own /users/<name>/ workspace so account
 * data never collide (0.27.0). The store backend is always mounted by
 * the time accounts are created (store_init runs before users_init). */
static void ws_make(const char *name) {
    /* store paths carry NO leading slash (tfsd split_parent refuses
       them) - workspaces live at users/<name>                       */
    char p[7 + USER_NAME_MAX];
    size_t j = 0;
    for (; j < 6; j++)
        p[j] = "users/"[j];
    for (size_t k = 0; name[k] && k < USER_NAME_MAX; k++, j++)
        p[j] = name[k];
    p[j] = 0;
    store_mkdir("users");              /* parent first; exists -> no-op */
    uint32_t sz = 0;
    bool isdir = false;
    if (store_mkdir(p) || (store_stat(p, &sz, &isdir) && isdir))
        kprintf("[users] workspace '%s' ready\n", p);
    else
        kprintf("[users] workspace '%s' NOT created\n", p);
}

int users_create(const char *name, user_type_t type) {
    if (!name_ok(name) || users_n >= USER_ACCOUNTS_MAX)
        return -1;
    if (type != USER_TYPE_ADMIN && type != USER_TYPE_STANDARD &&
        type != USER_TYPE_GUEST)
        return -1;
    if (find_user_by_username(name))
        return -1;                     /* duplicate name                */
    uint32_t uid = USER_UID_MIN;
    for (uint32_t i = 0; i < users_n; i++)
        if (users_table[i].uid >= uid)
            uid = users_table[i].uid + 1;
    user_account_t *u = &users_table[users_n++];
    memset(u, 0, sizeof(*u));
    u->uid = uid;
    for (size_t i = 0; name[i]; i++)
        u->username[i] = name[i];
    u->type = type;
    ws_make(u->username);
    kprintf("[users] created uid %u '%s' (%s)\n", (unsigned)uid,
            u->username, user_type_str(u->type));
    return (int)uid;
}

bool users_delete(uint32_t uid) {
    user_account_t *u = by_uid(uid);
    if (!u)
        return false;
    if (uid == 1)
        return false;                  /* seeded owner is immovable     */
    if (u->type == USER_TYPE_ADMIN && admin_count() <= 1)
        return false;                  /* never without an admin        */
    uint32_t idx = (uint32_t)(u - users_table);
    for (uint32_t i = idx; i + 1 < users_n; i++)
        users_table[i] = users_table[i + 1];
    users_n--;
    kprintf("[users] deleted uid %u - registry now %u account(s)\n",
            (unsigned)uid, (unsigned)users_n);
    return true;
}

bool users_set_type(uint32_t uid, user_type_t type) {
    user_account_t *u = by_uid(uid);
    if (!u)
        return false;
    if (u->type == USER_TYPE_ADMIN && type != USER_TYPE_ADMIN &&
        admin_count() <= 1)
        return false;                  /* keep at least one admin       */
    if (type != USER_TYPE_ADMIN && type != USER_TYPE_STANDARD &&
        type != USER_TYPE_GUEST)
        return false;
    u->type = type;
    return true;
}

static void pw_digest(const user_account_t *u, const char *pw,
                      uint8_t out[SHA256_DIGEST_SIZE]) {
    uint8_t msg[USER_PW_SALT + USER_PW_MAX];
    size_t plen = 0;
    for (; pw && pw[plen] && plen < USER_PW_MAX; plen++)
        msg[USER_PW_SALT + plen] = (uint8_t)pw[plen];
    memcpy(msg, u->pw_salt, USER_PW_SALT);
    sha256(msg, USER_PW_SALT + plen, out);
}

bool users_set_password(uint32_t uid, const char *pw) {
    user_account_t *u = by_uid(uid);
    if (!u || !pw)
        return false;
    size_t len = 0;
    for (; pw[len]; len++)
        ;
    if (len == 0 || len > USER_PW_MAX)
        return false;                  /* empty password = clear, not set */
    if (u->type == USER_TYPE_GUEST)
        return false;                  /* guests stay password-free       */
    crypto_rand(u->pw_salt, USER_PW_SALT);
    pw_digest(u, pw, u->pw_sha256);
    uint8_t r[2];
    crypto_rand(r, 2);                 /* the forgot-password question    */
    u->rec_a = (uint8_t)((r[0] % 9) + 1);
    u->rec_b = (uint8_t)((r[1] % 9) + 1);
    u->has_pw = true;
    return true;
}

bool users_clear_password(uint32_t uid) {
    user_account_t *u = by_uid(uid);
    if (!u)
        return false;
    u->has_pw = false;
    memset(u->pw_sha256, 0, sizeof(u->pw_sha256));
    return true;
}

/* the forgot-password reset: the gate shows a + b, the human types the
 * sum. Not a cryptographic check - the question is displayed, the sum
 * is human-derived by design (0.27.0). */
bool users_verify_recovery(uint32_t uid, uint32_t answer) {
    const user_account_t *u = by_uid(uid);
    if (!u || !u->has_pw)
        return false;
    return answer == (uint32_t)u->rec_a + (uint32_t)u->rec_b;
}

bool users_verify_password(uint32_t uid, const char *pw) {
    user_account_t *u = by_uid(uid);
    if (!u || !u->has_pw || !pw)
        return false;
    uint8_t got[SHA256_DIGEST_SIZE];
    pw_digest(u, pw, got);
    uint8_t diff = 0;                  /* constant-time compare         */
    for (size_t i = 0; i < SHA256_DIGEST_SIZE; i++)
        diff |= (uint8_t)(got[i] ^ u->pw_sha256[i]);
    return diff == 0;
}
