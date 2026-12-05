/* user/libfmt.c - the first LBT (Linker Book Tavrix) library.
 *
 * Freestanding, linked at 0x14000000 - the library district, well
 * above the program bases (0x10000000+) and the stack region
 * (0x11000000+). The build packs the linked binary into a .lbt
 * container (scripts/mklbt.py) and embeds it in the kernel image; the
 * LBT loader maps it into any private address space on demand and
 * ring-3 callers resolve the exports below via SYS_LBT.
 *
 * Exports (offsets recorded in the container's export table):
 *   long fmt_u64(char *out, unsigned long v) - decimal digits of v,
 *                                              NUL-terminated, returns
 *                                              the digit count
 *   long fmt_len(const char *s)              - string length
 */
long fmt_u64(char *out, unsigned long v) {
    char rev[24];
    int r = 0;
    if (v == 0)
        rev[r++] = '0';
    while (v) {
        rev[r++] = (char)('0' + v % 10);
        v /= 10;
    }
    int n = 0;
    while (r > 0)
        out[n++] = rev[--r];
    out[n] = 0;
    return n;
}

long fmt_len(const char *s) {
    long n = 0;
    if (!s)
        return 0;
    while (s[n])
        n++;
    return n;
}
