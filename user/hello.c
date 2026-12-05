/* user/hello.c - first TavrixOS userland program.
 *
 * 0.30.0: rewritten on top of Tavrix_api (user/tavrix_api.h) - the
 * syscall numbers and the int 0x80 gate come from the named wrappers
 * now instead of being mirrored by hand in every program.
 */
#include "tavrix_api.h"

__attribute__((section(".text.first"))) void _start(void) {
    static const char msg[] =
        "hello from ring 3: userland alive via int 0x80\n";
    ta_write(1, msg, sizeof(msg) - 1);
    ta_uptime();                       /* result ignored, proves the path */
    ta_exit(0);
    for (;;)                           /* unreachable */
        ;
}
