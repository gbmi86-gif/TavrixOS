/* user/exec.h - the TavrixOS exec subsystem (0.30.0).
 *
 * Two named program layers, so kernel/system-interface software and
 * user-space software never blur into each other:
 *
 *   .tosr  "Tavrix OS run"      system-layer programs that live with
 *                               the kernel: gem.tosr (GUI compositor),
 *                               tmr.tosr (task manager), exec.tosr
 *                               (this subsystem). Registered at boot,
 *                               reported to the shell and the task
 *                               manager.
 *   .taex  "Tavrix application ex(eutable)"  user-space programs
 *                               installed from a container file
 *                               (chrome.taex). The container carries a
 *   header (magic/version/size/link-base/crc32/name) followed by the
 *   raw payload; install() validates every field and the CRC before
 *   anything from it ever runs, run() maps the payload at its link
 *   base in a fresh private address space and starts it in ring 3.
 */
#ifndef TAVRIX_USER_EXEC_H
#define TAVRIX_USER_EXEC_H

#include <stdint.h>
#include <stdbool.h>

#define TAEX_MAGIC   0x58454154u        /* 'TAEX' little-endian         */
#define TAEX_VERSION 1u
#define TAEX_MAX_PAYLOAD 16384u         /* per installed program        */
#define TAEX_MAX_APPS 4u

typedef struct {
    uint32_t magic;                    /* TAEX_MAGIC                   */
    uint32_t version;                  /* TAEX_VERSION                 */
    uint32_t size;                     /* payload bytes after header   */
    uint32_t base;                     /* payload link base (entry)    */
    uint32_t crc32;                    /* CRC-32 of the payload        */
    char     name[16];                 /* process name, NUL-padded     */
} taex_hdr_t;                          /* 36 B, no padding             */

void     exec_init(void);              /* register the .tosr programs  */
unsigned exec_tosr_count(void);
void     exec_tosr_register(const char *name, const char *desc);
void     exec_tosr_set_state(const char *name, const char *state);
void     exec_tosr_report(void (*emit)(const char *));

bool     exec_taex_install(const char *file, const void *buf,
                           uint32_t size);
void     exec_seed_program_folders(void);   /* 0.33.1: C:\program   */
bool     exec_taex_install_store(const char *store_path,
                                 const char *as_name); /* 0.31.0 TFS */
bool     exec_taex_run(const char *file);
unsigned exec_taex_count(void);
const char *exec_taex_name(unsigned idx); /* installed file name or 0   */
void     exec_taex_report(void (*emit)(const char *));

void     exec_report(void (*emit)(const char *)); /* one summary line */

#endif /* TAVRIX_USER_EXEC_H */
