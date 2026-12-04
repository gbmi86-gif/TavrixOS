/* crypto/tfsec.h - per-binary signature verification API (0.25.0).
 *
 * Security instalment 3: the whole-archive ed25519 gate (TVSG, 0.22.0)
 * stays; this layer adds ONE signature per userland binary so a single
 * program can be reasoned about (and refused) on its own. The build
 * stamps a "TFSC" table into the USERARC reservation (8 sectors right
 * before the TVSG record sector); user/uload.c parses it through this
 * module and refuses to run any binary whose own signature fails.
 *
 * Trust anchor: the SAME baked-in pubkey as the TVSG record lives in
 * user/uload.c and is passed in at init - tfsec stays policy-free.
 */
#ifndef TAVRIX_CRYPTO_TFSEC_H
#define TAVRIX_CRYPTO_TFSEC_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define TFSEC_MAGIC       0x43534654u /* "TFSC" little-endian            */
#define TFSEC_VERSION     1
#define TFSEC_MAX         8           /* mirrors ULOAD_MAX_PROGS         */
#define TFSEC_REC_SIZE    88          /* name16 + size + off + sig64     */
#define TFSEC_TABLE_SECT  8           /* 4 KiB table window              */

typedef struct __attribute__((packed)) {
    char     name[16];
    uint32_t size;                   /* payload length in bytes         */
    uint32_t off;                    /* byte offset inside the archive  */
    uint8_t  sig[64];                /* ed25519 over archive[off..off+size) */
} tfsec_rec_t;                       /* dense on disk, 88 bytes         */

/* parse + sanity-bound a TFSC table against the archive; verifies every
 * record's signature with the anchor pub and keeps the per-binary
 * verdicts. Returns false when the table is absent/malformed. */
bool     tfsec_init(const void *tbl, uint32_t tbl_len,
                    const uint8_t *archive, uint32_t archive_len,
                    const uint8_t pub[32]);

unsigned tfsec_count(void);          /* records in the table            */
unsigned tfsec_ok_count(void);       /* records whose sig verified      */
bool     tfsec_present(void);
int      tfsec_find(const char *name);
const tfsec_rec_t *tfsec_rec(unsigned i);   /* direct record access     */
/* verdict for the binary at dir-entry name: present AND sig ok */
bool     tfsec_binary_ok(const char *name);

/* pure primitives (selftest-callable without a table) */
bool     tfsec_sig_ok(const uint8_t *bytes, uint32_t len,
                      const uint8_t sig[64], const uint8_t pub[32]);
bool     tfsec_rec_ok(const tfsec_rec_t *r, const uint8_t *archive,
                      uint32_t archive_len, const uint8_t pub[32]);

#endif /* TAVRIX_CRYPTO_TFSEC_H */
