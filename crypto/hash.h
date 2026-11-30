/* crypto/hash.h - unified hash interface over sha256/sha512 */
#ifndef TAVRIX_HASH_H
#define TAVRIX_HASH_H

#include <stdint.h>
#include <stddef.h>
#include "sha256.h"
#include "sha512.h"

typedef enum {
    HASH_SHA256 = 0,
    HASH_SHA512 = 1
} hash_algo_t;

#define HASH_MAX_DIGEST SHA512_DIGEST_SIZE

const char *hash_algo_name(hash_algo_t a);
size_t      hash_digest_size(hash_algo_t a);

typedef struct {
    hash_algo_t algo;
    sha256_ctx  c256;
    sha512_ctx  c512;
} hash_ctx;

void hash_begin(hash_ctx *h, hash_algo_t algo);
void hash_feed(hash_ctx *h, const void *data, size_t len);
void hash_end(hash_ctx *h, uint8_t *out, size_t out_cap);

/* one-shot: returns digest size written */
size_t hash_buf(hash_algo_t algo, const void *data, size_t len,
                uint8_t *out, size_t out_cap);

/* HMAC (RFC 2104) over the selected hash */
void hash_hmac(hash_algo_t algo,
               const void *key, size_t key_len,
               const void *data, size_t len,
               uint8_t *out, size_t out_cap);

#endif /* TAVRIX_HASH_H */
