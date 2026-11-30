/* user/uload.h - kernel-side ring-3 program loader */
#ifndef TAVRIX_USER_ULOAD_H
#define TAVRIX_USER_ULOAD_H

#include <stdbool.h>

bool uload_available(void);   /* magic check against the image payload */
bool uload_start(void);                 /* load + spawn the whole archive */
bool uload_spawn(const char *name);     /* spawn one archive program */       /* map + spawn the "hello" process       */

#endif /* TAVRIX_USER_ULOAD_H */
