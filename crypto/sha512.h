/* crypto/sha512.h - FIPS 180-4 SHA-512 */
#ifndef TAVRIX_SHA512_H
#define TAVRIX_SHA512_H

#include <stdint.h>
#include <stddef.h>

#define SHA512_DIGEST_SIZE 64
#define SHA512_BLOCK_SIZE  128

typedef struct {
    uint64_t state[8];
    uint64_t bitlen;
    uint8_t  buf[SHA512_BLOCK_SIZE];
    size_t   buflen;
} sha512_ctx;

void sha512_init(sha512_ctx *c);
void sha512_update(sha512_ctx *c, const void *data, size_t len);
void sha512_final(sha512_ctx *c, uint8_t out[SHA512_DIGEST_SIZE]);
void sha512(const void *data, size_t len, uint8_t out[SHA512_DIGEST_SIZE]);

#endif /* TAVRIX_SHA512_H */
