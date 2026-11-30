/* process/process.h - processes as task containers (session/group aware) */
#ifndef TAVRIX_PROCESS_H
#define TAVRIX_PROCESS_H

#include <stdint.h>
#include <stddef.h>

struct tcb;   /* threads/threads.h */

#define PROCESS_NAME_MAX 24
#define PROCESS_MAX      32

typedef struct process {
    uint64_t          id;
    char              name[PROCESS_NAME_MAX];
    uint64_t          session_id;    /* 0 = no session */
    uint64_t          group_id;      /* 0 = no group   */
    uint64_t          pml4_phys;     /* private address space root     */
    uint32_t          thread_count;
    struct process   *next;
    uint8_t           status;        /* 0 running, 1 killed            */
    /* fork/exec (0.9): real per-process address spaces */
    uint8_t           user_as;       /* ring-3 task with private AS    */
    struct process   *parent;        /* fork parent (0 = kernel spawn) */
    volatile uint8_t  exited;        /* SYS_EXIT ran on this process   */
    volatile long     exit_code;     /* code passed to SYS_EXIT        */
} process_t;

void        process_init(void);
process_t  *process_create(const char *name);
process_t  *process_create_user(const char *name, process_t *parent);
void        process_exit(process_t *p, long code);
process_t  *process_get_child(uint64_t id, process_t *parent);
process_t  *process_list(void);           /* head of the registry (ro) */
void        process_kill(process_t *p);
process_t  *process_get(uint64_t id);
uint64_t    process_count(void);
void        process_attach_thread(process_t *p, struct tcb *t);
void        process_dump(void);

#endif /* TAVRIX_PROCESS_H */
