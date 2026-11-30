/* crypto/crc32.h - CRC-32 (IEEE 802.3, reflected) */
#ifndef TAVRIX_CRC32_H
#define TAVRIX_CRC32_H

#include <stdint.h>
#include <stddef.h>

void    crc32_init(void);                     /* build lookup table */
uint32_t crc32(const void *data, size_t len);
uint32_t crc32_update(uint32_t crc, const void *data, size_t len);

#endif /* TAVRIX_CRC32_H */
