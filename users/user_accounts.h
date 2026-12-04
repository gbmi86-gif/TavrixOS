/* users/user_accounts.h - account registry (0.24.0).
 *
 * Foundation the user_profile GUI skeleton (upload/user_profile_gui.h)
 * is written against: user_account_t + user_type_t + the lookup calls
 * it includes from "../users/user_accounts.h". 0.24.0 keeps the
 * registry MINIMAL on purpose: one seeded default account, no password
 * gate yet (the welcome screen's sign-in is icon-click only). The
 * profile editor GUI and per-account credentials come with the
 * user_accounts step of the agreed roadmap; this header already uses
 * the API names that skeleton so the step is additive, not a rewrite.
 */
#ifndef TAVRIX_USERS_USER_ACCOUNTS_H
#define TAVRIX_USERS_USER_ACCOUNTS_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef enum {
    USER_TYPE_ADMIN    = 0,            /* full control (the seeded one) */
    USER_TYPE_STANDARD = 1,
    USER_TYPE_GUEST    = 2
} user_type_t;

#define USER_NAME_MAX   24           /* username storage inside the record */
#define USER_PW_SHA256  32           /* credential slot (unused in 0.24)   */
#define USER_ACCOUNTS_MAX 8

typedef struct user_account {
    uint32_t    uid;                 /* stable id (1 = seeded default)    */
    char        username[USER_NAME_MAX];
    user_type_t type;
    uint8_t     pw_sha256[USER_PW_SHA256];
    bool        has_pw;              /* false: no password set yet        */
} user_account_t;

/* seed the default account; safe to call once from kernel main */
void                    users_init(void);

const user_account_t   *get_all_users_list(void);    /* head of the table  */
const user_account_t   *find_user_by_uid(uint32_t uid);
const user_account_t   *find_user_by_username(const char *name);
uint32_t                user_count(void);
const char             *user_type_str(user_type_t t);

#endif /* TAVRIX_USERS_USER_ACCOUNTS_H */
