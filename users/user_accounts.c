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
