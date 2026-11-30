/* ipc/uuid.c - UUID v4-shaped ids from the salt entropy pool
 * (crypto/salt.c); version/variant bits set per RFC 4122. */
#include "uuid.h"
#include "crypto/salt.h"

void uuid_generate(uuid_t *out) {
    crypto_rand(out->b, 16);
    out->b[6] = (uint8_t)((out->b[6] & 0x0F) | 0x40);   /* version 4  */
    out->b[8] = (uint8_t)((out->b[8] & 0x3F) | 0x80);   /* variant 10 */
}

void uuid_to_str(const uuid_t *u, char out[UUID_STR_LEN + 1]) {
    static const char hexd[] = "0123456789abcdef";
    int p = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            out[p++] = '-';
        out[p++] = hexd[u->b[i] >> 4];
        out[p++] = hexd[u->b[i] & 0xF];
    }
    out[p] = 0;
}

bool uuid_equal(const uuid_t *a, const uuid_t *b) {
    for (int i = 0; i < 16; i++)
        if (a->b[i] != b->b[i])
            return false;
    return true;
}

uint64_t uuid_hash(const uuid_t *u) {
    uint64_t h = 0;
    for (int i = 0; i < 16; i++)
        h = h * 31 + u->b[i];
    return h;
}
