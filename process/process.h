/* process/process.h - processes as task containers (session/group aware) */
#ifndef TAVRIX_PROCESS_H
#define TAVRIX_PROCESS_H

#include <stdint.h>
#include <stddef.h>
#include "../fs/tfsd.h"

struct tcb;   /* threads/threads.h */

#define PROCESS_NAME_MAX 24
#define PROCESS_MAX      32

/* per-process file descriptor table (0.10): fd = slot index + 3,
 * 0/1/2 reserved for stdin/console. Moved out of the syscall gate's
 * global array - fork must inherit it and one process's open/close
 * must not touch another's (BUG-021). */
#define UFILE_MAX 16
#define UFILE_CAP 4096
typedef struct {
    int      inuse;
    uint64_t owner_tid;
    char     path[TFS_PATH_MAX];
    int      mode;              /* 0 read, 1 write/create           */
    char    *data;              /* kernel-side whole-file buffer    */
    uint32_t size, pos;
} ufile_t;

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
    uint32_t          lbt_map_mask;  /* 0.31.0: books synced via SYS_LBT */
    struct process   *parent;        /* fork parent (0 = kernel spawn) */
    volatile uint8_t  exited;        /* SYS_EXIT ran on this process   */
    volatile long     exit_code;     /* code passed to SYS_EXIT        */
    ufile_t           files[UFILE_MAX];  /* private fd table           */
} process_t;

void        process_init(void);
process_t  *process_create(const char *name);
process_t  *process_create_user(const char *name, process_t *parent);
void        process_exit(process_t *p, long code);
process_t  *process_get_child(uint64_t id, process_t *parent);
process_t  *process_list(void);           /* head of the registry (ro) */
void        process_close_files(process_t *p);
/* close+flush every open fd (process exit); also dup a table for fork */
void        process_dup_files(process_t *dst, process_t *src, uint64_t tid);
void        process_kill(process_t *p);
process_t  *process_get(uint64_t id);
uint64_t    process_count(void);
void        process_attach_thread(process_t *p, struct tcb *t);
void        process_dump(void);

#endif /* TAVRIX_PROCESS_H */
