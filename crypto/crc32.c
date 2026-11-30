/* crypto/crc32.c - standard reflected CRC-32 (poly 0xEDB88320),
 * used by the pmitc pack integrity check and by crypto/ack. */
#include "crc32.h"
#include "kernel/string.h"
#include <stdbool.h>

static uint32_t table[256];
static bool table_ready;

void crc32_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    table_ready = true;
}

uint32_t crc32_update(uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = data;
    crc ^= 0xFFFFFFFFu;
    while (len--)
        crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

uint32_t crc32(const void *data, size_t len) {
    return crc32_update(0, data, len);
}
