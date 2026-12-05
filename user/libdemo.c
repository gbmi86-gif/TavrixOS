/* user/libdemo.c - the first ring-3 LBT consumer.
 *
 * Asks the kernel to sync the Linker Book into this process (SYS_LBT
 * op 1), resolves the fmt_u64 export (op 2), CALLS the library code at
 * its mapped address and prints the result. Exit 0 = the whole chain
 * worked: kernel-embedded book -> loader map -> export call from CPL 3.
 */
#include "tavrix_api.h"

typedef long (*fmt_u64_fn)(char *, unsigned long);

#define TA_LBT_LOAD 1                  /* rsi = library name           */
#define TA_LBT_SYM  2                  /* rsi = export symbol          */

__attribute__((section(".text.first"))) void _start(void) {
    long base = ta_syscall(18, TA_LBT_LOAD, (long) "libfmt.lbt", 0);
    long fn = ta_syscall(18, TA_LBT_SYM, (long) "fmt_u64", 0);
    if (fn <= 0)
        ta_exit(1);                    /* book missing or export gone  */
    char num[24];
    long n = ((fmt_u64_fn)fn)(num, 90210ul);   /* the library runs    */
    if (n != 5 || num[0] != '9' || num[4] != '0')
        ta_exit(2);                    /* wrong digits -> wrong book   */
    char msg[96];
    int p = 0;
    const char *pre = "libdemo: fmt_u64(90210) = '";
    while (pre[p]) { msg[p] = pre[p]; p++; }
    for (int k = 0; k < n && p < 80; k++)
        msg[p++] = num[k];
    const char *mid = "' via lbt (base 0x14000000)\n";
    for (int k = 0; mid[k] && p < 94; k++)
        msg[p++] = mid[k];
    ta_write(1, msg, (unsigned long)p);
    (void)base;
    ta_exit(0);
}
