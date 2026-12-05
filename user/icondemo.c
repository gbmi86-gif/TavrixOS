/* user/icondemo.c - the first ring-3 PGV consumer.
 *
 * Pulls the libpgv book into this process via SYS_LBT, reads a sample
 * icon from TFSD, decodes + renders it through the book's exports and
 * verifies the pixels really landed. Exit 0 = the full chain works
 * from CPL 3: TFSD file -> SYS_LBT book -> pgv_render -> framebuffer.
 */
#include "tavrix_api.h"
#include "libpgv.h"

static uint8_t filebuf[2048];
static uint8_t pixbuf[64 * 64 * 4];
static uint8_t scratch[64 * 1024];

typedef long (*pgv_render_fn)(const uint8_t *, uint32_t, PGV_Arena *,
                              uint8_t *, uint32_t, uint32_t, uint32_t,
                              uint32_t);
typedef long (*pgv_info_fn)(const uint8_t *, uint32_t, PGV_Info *);

__attribute__((section(".text.first"))) void _start(void) {
    if (ta_lbt_load("libpgv.lbt") <= 0)
        ta_exit(1);                    /* book missing                */
    long rin = ta_lbt_sym("pgv_info");
    long rnd = ta_lbt_sym("pgv_render");
    if (rin <= 0 || rnd <= 0)
        ta_exit(2);                    /* exports missing             */
    long fd = ta_open("gear.pgv", 0);
    if (fd < 0)
        ta_exit(3);                    /* TFSD icon missing           */
    long n = ta_read(fd, filebuf, sizeof(filebuf));
    ta_close(fd);
    if (n < 60)
        ta_exit(4);                    /* truncated file              */
    PGV_Info info;
    if (((pgv_info_fn)rin)(filebuf, (uint32_t)n, &info) != 0)
        ta_exit(5);                    /* header refused              */
    if (info.canvas_w != 256 || info.canvas_h != 256 || !info.crc_ok)
        ta_exit(6);                    /* unexpected canvas / bad CRC */
    PGV_Arena ar = { scratch, scratch, scratch + sizeof(scratch) };
    long rn = ((pgv_render_fn)rnd)(filebuf, (uint32_t)n, &ar, pixbuf,
                                   64, 64, 0x1c2836, 0);
    if (rn <= 0)
        ta_exit(7);                    /* render refused              */
    unsigned lit = 0;
    for (unsigned i = 0; i < sizeof(pixbuf); i += 4)
        if (pixbuf[i + 3] == 255)
            lit++;                     /* fully opaque gear pixels    */
    if (lit < 200)
        ta_exit(8);                    /* render produced nothing     */
    char msg[128];
    int p = 0;
    const char *a = "icondemo: gear decoded, ";
    while (a[p]) { msg[p] = a[p]; p++; }
    msg[p++] = (char)('0' + (int)(rn / 10 % 10));
    msg[p++] = (char)('0' + (int)(rn % 10));
    const char *b = " obj(s), crc ok, ";
    for (int k = 0; b[k]; k++) msg[p++] = b[k];
    msg[p++] = (char)('0' + (int)(lit / 1000 % 10));
    msg[p++] = (char)('0' + (int)(lit / 100 % 10));
    msg[p++] = (char)('0' + (int)(lit / 10 % 10));
    msg[p++] = (char)('0' + (int)(lit % 10));
    const char *c = " px via lbt\n";
    for (int k = 0; c[k] && p < 120; k++) msg[p++] = c[k];
    ta_write(1, msg, (unsigned long)p);
    ta_exit(0);
}
