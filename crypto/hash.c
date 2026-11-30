/* crypto/hash.c - generic hash facade (sha256/sha512) + HMAC-RFC2104. */
#include "hash.h"
#include "kernel/string.h"

const char *hash_algo_name(hash_algo_t a) {
    return a == HASH_SHA512 ? "sha512" : "sha256";
}

size_t hash_digest_size(hash_algo_t a) {
    return a == HASH_SHA512 ? SHA512_DIGEST_SIZE : SHA256_DIGEST_SIZE;
}

void hash_begin(hash_ctx *h, hash_algo_t algo) {
    memset(h, 0, sizeof(*h));
    h->algo = algo;
    if (algo == HASH_SHA512)
        sha512_init(&h->c512);
    else
        sha256_init(&h->c256);
}

void hash_feed(hash_ctx *h, const void *data, size_t len) {
    if (h->algo == HASH_SHA512)
        sha512_update(&h->c512, data, len);
    else
        sha256_update(&h->c256, data, len);
}

void hash_end(hash_ctx *h, uint8_t *out, size_t out_cap) {
    size_t need = hash_digest_size(h->algo);
    uint8_t tmp[HASH_MAX_DIGEST];
    if (h->algo == HASH_SHA512)
        sha512_final(&h->c512, tmp);
    else
        sha256_final(&h->c256, tmp);
    if (out && out_cap)
        memcpy(out, tmp, out_cap < need ? out_cap : need);
}

size_t hash_buf(hash_algo_t algo, const void *data, size_t len,
                uint8_t *out, size_t out_cap) {
    hash_ctx h;
    hash_begin(&h, algo);
    hash_feed(&h, data, len);
    hash_end(&h, out, out_cap);
    return hash_digest_size(algo);
}

void hash_hmac(hash_algo_t algo,
               const void *key, size_t key_len,
               const void *data, size_t len,
               uint8_t *out, size_t out_cap) {
    size_t bs = algo == HASH_SHA512 ? SHA512_BLOCK_SIZE : SHA256_BLOCK_SIZE;
    size_t ds = hash_digest_size(algo);
    uint8_t k[SHA512_BLOCK_SIZE];
    memset(k, 0, bs);
    if (key_len > bs) {
        hash_buf(algo, key, key_len, k, ds);
    } else {
        memcpy(k, key, key_len);
    }
    uint8_t ki[SHA512_BLOCK_SIZE], ko[SHA512_BLOCK_SIZE];
    for (size_t i = 0; i < bs; i++) {
        ki[i] = k[i] ^ 0x36;
        ko[i] = k[i] ^ 0x5C;
    }
    uint8_t inner[HASH_MAX_DIGEST];
    hash_ctx h;
    hash_begin(&h, algo);
    hash_feed(&h, ki, bs);
    hash_feed(&h, data, len);
    hash_end(&h, inner, ds);
    hash_begin(&h, algo);
    hash_feed(&h, ko, bs);
    hash_feed(&h, inner, ds);
    hash_end(&h, out, out_cap);
}
