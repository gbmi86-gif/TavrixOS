/* crypto/salt.h - non-repeating salt/entropy generation.
 * A jitter pool (rdtsc + RTC + tick counters) feeds a 64-bit-state
 * xorshift; adequate for kernel salt/nonce use, not a CSPRNG claim. */
#ifndef TAVRIX_SALT_H
#define TAVRIX_SALT_H

#include <stdint.h>
#include <stddef.h>

void     salt_init(void);
void     crypto_rand(void *buf, size_t len);
uint64_t salt_u64(void);
void     salt_hex(char *out, size_t out_len);  /* NUL-terminated hex */

#endif /* TAVRIX_SALT_H */
