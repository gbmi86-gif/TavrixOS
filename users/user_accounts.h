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
#define USER_PW_SHA256  32           /* sha256(pw_salt || password)        */
#define USER_PW_SALT    16           /* per-account random salt (0.26.0)   */
#define USER_PW_MAX     63           /* password chars the API accepts     */
#define USER_ACCOUNTS_MAX 8

typedef struct user_account {
    uint32_t    uid;                 /* stable id (1 = seeded default)    */
    char        username[USER_NAME_MAX];
    user_type_t type;
    uint8_t     pw_salt[USER_PW_SALT];   /* random per account (0.26.0)   */
    uint8_t     pw_sha256[USER_PW_SHA256];
    bool        has_pw;              /* false: no password set yet        */
    /* 0.27.0 password recovery: the math question the welcome gate asks
     * after wrong tries. By design NOT a secret - the gate displays a+b
     * and a human answer is what unlocks the reset. Guests never get a
     * password, so they never get a question either. */
    uint8_t     rec_a, rec_b;        /* 1..9 each, answer = a + b         */
} user_account_t;

/* seed the default account; safe to call once from kernel main */
void                    users_init(void);

const user_account_t   *get_all_users_list(void);    /* head of the table  */
const user_account_t   *find_user_by_uid(uint32_t uid);
const user_account_t   *find_user_by_username(const char *name);
uint32_t                user_count(void);
const char             *user_type_str(user_type_t t);

/* ---- 0.26.0: mutators for the profile editor + credential check ----
 * The GUI and the shell admin commands mutate the table through these;
 * guards: the seeded owner (uid 1) cannot be deleted, the last admin
 * cannot be deleted either, usernames are lowercase a-z/0-9/dash. */
int                     users_create(const char *name, user_type_t type);
bool                    users_delete(uint32_t uid);
bool                    users_set_type(uint32_t uid, user_type_t type);
bool                    users_set_password(uint32_t uid, const char *pw);
bool                    users_clear_password(uint32_t uid);
bool                    users_verify_password(uint32_t uid, const char *pw);
bool                    users_verify_recovery(uint32_t uid, uint32_t answer);

#endif /* TAVRIX_USERS_USER_ACCOUNTS_H */
