/* process/session.c - sessions and process (session) groups.
 * A session bundles processes (e.g. one terminal run); groups bundle
 * related processes inside a session for signalling/filtering later.
 */
#include "session.h"
#include "kernel/string.h"

static session_t sessions[SESSION_MAX];
static pgroup_t  groups[GROUP_MAX];

void session_init(void) { memset(sessions, 0, sizeof(sessions)); }
void group_init(void)   { memset(groups, 0, sizeof(groups)); }

session_t *session_create(const char *name, uint64_t leader_pid) {
    for (int i = 0; i < SESSION_MAX; i++) {
        if (sessions[i].used)
            continue;
        session_t *s = &sessions[i];
        s->used = 1;
        s->id = i + 1;
        s->leader_pid = leader_pid;
        s->member_count = 1;
        strncpy(s->name, name, SESSION_NAME_MAX - 1);
        s->name[SESSION_NAME_MAX - 1] = 0;
        return s;
    }
    return 0;
}

session_t *session_get(uint64_t id) {
    if (id == 0 || id > SESSION_MAX)
        return 0;
    session_t *s = &sessions[id - 1];
    return s->used ? s : 0;
}

uint64_t session_count(void) {
    uint64_t n = 0;
    for (int i = 0; i < SESSION_MAX; i++)
        if (sessions[i].used)
            n++;
    return n;
}

pgroup_t *group_create(const char *name, uint64_t session_id) {
    for (int i = 0; i < GROUP_MAX; i++) {
        if (groups[i].used)
            continue;
        pgroup_t *g = &groups[i];
        g->used = 1;
        g->id = i + 1;
        g->session_id = session_id;
        g->member_count = 1;
        strncpy(g->name, name, SESSION_NAME_MAX - 1);
        g->name[SESSION_NAME_MAX - 1] = 0;
        return g;
    }
    return 0;
}

pgroup_t *group_get(uint64_t id) {
    if (id == 0 || id > GROUP_MAX)
        return 0;
    pgroup_t *g = &groups[id - 1];
    return g->used ? g : 0;
}

uint64_t group_count(void) {
    uint64_t n = 0;
    for (int i = 0; i < GROUP_MAX; i++)
        if (groups[i].used)
            n++;
    return n;
}
