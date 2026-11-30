/* crypto/ack.h - acknowledgment records for pmitc delivery receipts.
 * An ACK binds the payload to its track id: crc32 + first 16 bytes of
 * sha256(track || payload) + a monotonic sequence number. */
#ifndef TAVRIX_ACK_H
#define TAVRIX_ACK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct {
    uint32_t crc;          /* crc32 of the payload           */
    uint8_t  digest[16];   /* sha256(track || payload)[0:16] */
    uint64_t seq;          /* ack counter at the receiver    */
} ack_t;

void ack_generate(ack_t *out, const void *data, size_t len,
                  const uint8_t *track_id, size_t track_len);
bool ack_verify(const ack_t *a, const void *data, size_t len,
                const uint8_t *track_id, size_t track_len);

#endif /* TAVRIX_ACK_H */
