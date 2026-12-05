/* user/syscall.h - the int 0x80 syscall gate (shared userland ABI).
 * Numbers are mirrored by hand in user/hello.c / user/fsdemo.c (userland
 * has no kernel headers). Kernel side exposes the dispatch registration
 * and the result accessors used by the self tests.
 */
#ifndef TAVRIX_USER_SYSCALL_H
#define TAVRIX_USER_SYSCALL_H

#include <stdint.h>

/* syscall numbers (rax at int 0x80) */
#define SYS_WRITE   1   /* rdi=fd rsi=buf rdx=len -> rax=written          */
                        /*   fd 1 = console; fd >= 3 = open write file    */
#define SYS_EXIT    2   /* rdi=code, never returns                        */
#define SYS_UPTIME  3   /* -> rax = uptime ms                             */
#define SYS_OPEN    4   /* rdi=path(NUL) rsi=mode(0 read,1 write/create)  */
                        /*   -> rax = fd or -1                            */
#define SYS_READ    5   /* rdi=fd rsi=buf rdx=len -> rax=n, 0 eof, -1 err */
#define SYS_CLOSE   6   /* rdi=fd (flushes write mode to TFSD) -> 0/-1    */
#define SYS_GETPID  7   /* -> rax = pid of the owning process             */
#define SYS_FORK    8   /* duplicate the task: rax = 0 child, pid parent  */
#define SYS_WAITPID 9   /* rdi=child pid -> rax = exit code (-2 timeout)  */
#define SYS_CLOCK   10  /* -> rax = monotonic nanoseconds (clock layer)   */
#define SYS_NET_INFO 11 /* rdi=buf rsi=len -> gw mac/ip + counters, 0/-1  */
#define SYS_NET_PING 12 /* rdi=timeout_ms -> rax = rtt ms or -1           */
#define SYS_FS_FORMAT 13 /* destructive: re-create the FS, rax = 0/-1      */
#define SYS_PARTCTL 14  /* rdi=op rsi=buf -> TDF disk manager, rax=n/-1  */
                         /*   op 0 list: 12 x tdf_part_t (32B) entries    */
                         /*   op 1 resize mounted TFS: label[16]+u32 size */
                         /*   op 2 create data partition: label[16]+u32   */
                         /*   op 3 delete by label: label[16]             */
#define SYS_FS_TRASH 15 /* rdi=op rsi=arg(NUL path) -> 0/-1              */
                         /*   op 1 trash a file  (arg = store path)       */
                         /*   op 2 restore from trash (arg = name)        */
                         /*   op 3 purge the trash bin                    */
#define SYS_FS_TRASH_LIST 16 /* rdi=buf rsi=cap -> count; buf gets one
                                NUL-terminated name per line, gated     */
#define SYS_USERS_ADMIN 17 /* rdi=op -> 0/-1                                */
                         /*   op 1 create: rsi=name(NUL) rdx=type         */
                         /*   op 2 delete: rsi=name(NUL)                  */
                         /*   op 3 passwd: rsi=name(NUL) rdx=pw(NUL)      */
                         /*   op 4 list:   rsi=buf rdx=cap -> count       */

#define SYS_LBT     18  /* rdi=op: 1 load a book (rsi=lib name)      */
                         /*   2 resolve export (rsi=sym) -> address   */
                         /*   3 info text (rsi=buf rdx=cap) -> count  */

/* stdin plumbing (see syscall.c): the kernel terminal hands the
 * keyboard over ("sh" command), keys flow here, SYS_READ(0) serves
 * whole lines to the ring-3 shell */
void     syscall_stdin_push(char ch);   /* one key, printable or \n    */
void     syscall_stdin_user_mode_set(int on);
int      syscall_stdin_user_mode(void);
int      syscall_stdin_waiter(void);    /* a thread is blocked on read */

/* kernel side */
void     syscall_init(void);            /* register the 0x80 gate       */
long     syscall_exit_code(void);       /* last SYS_EXIT code (-1 none) */
int      syscall_exit_seen(void);
long     syscall_exit_code_of(const char *name); /* per process name    */
int      syscall_exit_seen_of(const char *name);
uint64_t syscall_last_user_cs(void);    /* saved cs of the last syscall */
uint64_t syscall_last_uptime(void);     /* result of the last SYS_UPTIME*/

#endif /* TAVRIX_USER_SYSCALL_H */
