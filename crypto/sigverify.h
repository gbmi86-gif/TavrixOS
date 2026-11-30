/* crypto/sigverify.h - signature facade used by pmitc and later ring-3 */
#ifndef TAVRIX_SIGVERIFY_H
#define TAVRIX_SIGVERIFY_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "ed25519.h"

/* sign + verify over Ed25519 (crypto/ed25519.c) */
void sig_sign(uint8_t sig[ED25519_SIG_SIZE], const uint8_t seed[ED25519_SEED_SIZE],
              const void *msg, size_t len);
bool sig_verify(const uint8_t pk[ED25519_PUB_SIZE],
                const void *msg, size_t len, const uint8_t sig[ED25519_SIG_SIZE]);

/* guard variant: verify signature AND that crc32(msg) matches `crc` */
bool sig_verify_with_crc(const uint8_t pk[ED25519_PUB_SIZE],
                         const void *msg, size_t len, uint32_t crc,
                         const uint8_t sig[ED25519_SIG_SIZE]);

#endif /* TAVRIX_SIGVERIFY_H */
