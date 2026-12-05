/* user/uload.h - kernel-side ring-3 program loader */
#ifndef TAVRIX_USER_ULOAD_H
#define TAVRIX_USER_ULOAD_H

#include <stdbool.h>
#include <stdint.h>

bool uload_available(void);   /* magic check against the image payload */
bool uload_start(void);                 /* load + spawn the whole archive */
bool uload_spawn(const char *name);     /* spawn one archive program */
bool uload_exec_buf(const char *name, const void *buf, uint32_t size,
                    uint64_t entry, uint32_t slot); /* .taex container */
const uint8_t *uload_program_bytes(const char *name, uint32_t *size,
                                   uint64_t *entry); /* archive bytes */
bool uload_sig_selftest(bool tamper);   /* 0.22.0: ed25519 record check;
                                         * tamper=true must REFUSE      */
bool uload_tfsec_selftest(bool tamper); /* 0.25.0: per-binary signatures;
                                         * tamper=true must REFUSE #0   */

#endif /* TAVRIX_USER_ULOAD_H */
