/* crypto/ack.c - see crypto/ack.h */
#include "ack.h"
#include "crc32.h"
#include "sha256.h"
#include "salt.h"
#include "kernel/string.h"

static uint64_t ack_seq_counter;

void ack_generate(ack_t *out, const void *data, size_t len,
                  const uint8_t *track_id, size_t track_len) {
    out->crc = crc32(data, len);

    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, track_id, track_len);
    sha256_update(&c, data, len);
    uint8_t d[SHA256_DIGEST_SIZE];
    sha256_final(&c, d);
    memcpy(out->digest, d, 16);

    out->seq = ++ack_seq_counter;
}

bool ack_verify(const ack_t *a, const void *data, size_t len,
                const uint8_t *track_id, size_t track_len) {
    ack_t recomputed;
    ack_generate(&recomputed, data, len, track_id, track_len);
    return a->crc == recomputed.crc &&
           memcmp(a->digest, recomputed.digest, 16) == 0;
}
