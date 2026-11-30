/* crypto/ed25519.h - Ed25519 signing/verification (RFC 8032) */
#ifndef TAVRIX_ED25519_H
#define TAVRIX_ED25519_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define ED25519_SEED_SIZE  32
#define ED25519_PUB_SIZE   32
#define ED25519_SIG_SIZE   64

/* public key from a 32-byte seed */
void ed25519_public_key(uint8_t pub[ED25519_PUB_SIZE],
                        const uint8_t seed[ED25519_SEED_SIZE]);

/* RFC 8032 sign: sig = R || S over message msg */
void ed25519_sign(uint8_t sig[ED25519_SIG_SIZE],
                  const uint8_t seed[ED25519_SEED_SIZE],
                  const void *msg, size_t msg_len);

/* RFC 8032 verify (cofactorless, canonical S check) */
bool ed25519_verify(const uint8_t pub[ED25519_PUB_SIZE],
                    const void *msg, size_t msg_len,
                    const uint8_t sig[ED25519_SIG_SIZE]);

#endif /* TAVRIX_ED25519_H */
