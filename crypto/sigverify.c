/* crypto/sigverify.c - see crypto/sigverify.h */
#include "sigverify.h"
#include "crc32.h"

void sig_sign(uint8_t sig[ED25519_SIG_SIZE], const uint8_t seed[ED25519_SEED_SIZE],
              const void *msg, size_t len) {
    ed25519_sign(sig, seed, msg, len);
}

bool sig_verify(const uint8_t pk[ED25519_PUB_SIZE],
                const void *msg, size_t len, const uint8_t sig[ED25519_SIG_SIZE]) {
    return ed25519_verify(pk, msg, len, sig);
}

bool sig_verify_with_crc(const uint8_t pk[ED25519_PUB_SIZE],
                         const void *msg, size_t len, uint32_t crc,
                         const uint8_t sig[ED25519_SIG_SIZE]) {
    if (crc32(msg, len) != crc)
        return false;
    return ed25519_verify(pk, msg, len, sig);
}
