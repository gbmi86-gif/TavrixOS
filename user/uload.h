/* user/uload.h - kernel-side ring-3 program loader */
#ifndef TAVRIX_USER_ULOAD_H
#define TAVRIX_USER_ULOAD_H

#include <stdbool.h>

bool uload_available(void);   /* magic check against the image payload */
bool uload_start(void);                 /* load + spawn the whole archive */
bool uload_spawn(const char *name);     /* spawn one archive program */
bool uload_sig_selftest(bool tamper);   /* 0.22.0: ed25519 record check;
                                         * tamper=true must REFUSE      */
bool uload_tfsec_selftest(bool tamper); /* 0.25.0: per-binary signatures;
                                         * tamper=true must REFUSE #0   */

#endif /* TAVRIX_USER_ULOAD_H */
