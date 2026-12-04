/* crypto/tfsec.c - per-binary signature verification (0.25.0).
 *
 * Parses the TFSC table stamped by scripts/sign_userarc.py
 * (stamp_tfsc_bytes) into the USERARC reservation:
 *   0:4 magic "TFSC" | 4 version u32 | 8 count u32 | 12 reserved u32
 *   16 + i*88: tfsec_rec_t - name[16], size u32, off u32, sig[64]
 * Each signature covers archive[off .. off+size) - the EXACT bytes the
 * loader maps for that binary. A tampered binary fails BOTH its own
 * record here AND the whole-archive TVSG record (defense in depth).
 */
#include "tfsec.h"
#include "ed25519.h"
#include "sigverify.h"
#include "../kernel/string.h"
#include "../kernel/kprintf.h"

static tfsec_rec_t tf_recs[TFSEC_MAX];
static bool        tf_ok[TFSEC_MAX];
static unsigned    tf_n;
static bool        tf_present;

bool tfsec_sig_ok(const uint8_t *bytes, uint32_t len,
                  const uint8_t sig[64], const uint8_t pub[32]) {
    return sig_verify(pub, bytes, len, sig);
}

bool tfsec_rec_ok(const tfsec_rec_t *r, const uint8_t *archive,
                  uint32_t archive_len, const uint8_t pub[32]) {
    uint64_t off = r->off;
    if (r->size == 0 || r->size > 31 * 512u)
        return false;                  /* loader bound: 31 sectors max  */
    if (off + r->size > archive_len)   /* 64-bit safe vs u32 wraparound */
        return false;
    for (unsigned i = 0; i < 16; i++) {
        char c = r->name[i];
        if (!c)
            break;
        if (c < 'a' || c > 'z')
            return false;              /* program names are lowercase   */
    }
    return tfsec_sig_ok(archive + off, r->size, r->sig, pub);
}

bool tfsec_init(const void *tbl, uint32_t tbl_len,
                const uint8_t *archive, uint32_t archive_len,
                const uint8_t pub[32]) {
    tf_present = false;
    tf_n = 0;
    if (!tbl || tbl_len < 16 + TFSEC_MAX * TFSEC_REC_SIZE)
        return false;
    const uint8_t *b = (const uint8_t *)tbl;
    uint32_t magic, ver, cnt;
    memcpy(&magic, b, 4);
    memcpy(&ver, b + 4, 4);
    memcpy(&cnt, b + 8, 4);
    if (magic != TFSEC_MAGIC || ver != TFSEC_VERSION ||
        cnt == 0 || cnt > TFSEC_MAX)
        return false;
    for (uint32_t i = 0; i < cnt; i++) {
        memcpy(&tf_recs[i], b + 16 + i * TFSEC_REC_SIZE, TFSEC_REC_SIZE);
        tf_recs[i].name[15] = 0;
        tf_ok[i] = tfsec_rec_ok(&tf_recs[i], archive, archive_len, pub);
    }
    tf_n = cnt;
    tf_present = true;

    unsigned ok = 0;
    for (unsigned i = 0; i < tf_n; i++)
        if (tf_ok[i])
            ok++;
    kprintf("[tfsec] table: %u record(s), %u/%u signature(s) ok "
            "(anchor pubkey)\n", (unsigned)tf_n, ok, (unsigned)tf_n);
    for (unsigned i = 0; i < tf_n; i++)
        if (!tf_ok[i])
            kprintf("[tfsec] '%s' signature MISMATCH - exec will be "
                    "refused\n", tf_recs[i].name);
    return true;
}

unsigned tfsec_count(void)        { return tf_n; }
unsigned tfsec_ok_count(void)     {
    unsigned ok = 0;
    for (unsigned i = 0; i < tf_n; i++)
        if (tf_ok[i])
            ok++;
    return ok;
}
bool tfsec_present(void)          { return tf_present; }

int tfsec_find(const char *name) {
    for (unsigned i = 0; i < tf_n; i++)
        if (strcmp(tf_recs[i].name, name) == 0)
            return (int)i;
    return -1;
}

const tfsec_rec_t *tfsec_rec(unsigned i) {
    return i < tf_n ? &tf_recs[i] : 0;
}

bool tfsec_binary_ok(const char *name) {
    int i = tfsec_find(name);
    return i >= 0 && tf_ok[(unsigned)i];
}
