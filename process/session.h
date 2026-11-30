/* process/session.h - login sessions and process groups */
#ifndef TAVRIX_SESSION_H
#define TAVRIX_SESSION_H

#include <stdint.h>

#define SESSION_MAX 16
#define SESSION_NAME_MAX 24
#define GROUP_MAX 16

typedef struct session {
    uint64_t id;
    char     name[SESSION_NAME_MAX];
    uint64_t leader_pid;
    uint32_t member_count;
    uint8_t  used;
} session_t;

typedef struct pgroup {
    uint64_t id;
    uint64_t session_id;
    char     name[SESSION_NAME_MAX];
    uint32_t member_count;
    uint8_t  used;
} pgroup_t;

void        session_init(void);
session_t  *session_create(const char *name, uint64_t leader_pid);
session_t  *session_get(uint64_t id);
uint64_t    session_count(void);

void        group_init(void);
pgroup_t   *group_create(const char *name, uint64_t session_id);
pgroup_t   *group_get(uint64_t id);
uint64_t    group_count(void);

#endif /* TAVRIX_SESSION_H */
