/* ipc/uuid.h - non-repeating 128-bit identifiers (UUID v4 shape) */
#ifndef TAVRIX_UUID_H
#define TAVRIX_UUID_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define UUID_STR_LEN 36

typedef struct { uint8_t b[16]; } uuid_t;

void     uuid_generate(uuid_t *out);
void     uuid_to_str(const uuid_t *u, char out[UUID_STR_LEN + 1]);
bool     uuid_equal(const uuid_t *a, const uuid_t *b);
uint64_t uuid_hash(const uuid_t *u);

#endif /* TAVRIX_UUID_H */
