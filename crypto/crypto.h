/* crypto/crypto.h - crypto core: init, facade, and self-test hooks */
#ifndef TAVRIX_CRYPTO_H
#define TAVRIX_CRYPTO_H

#include <stdint.h>
#include <stddef.h>
#include "hash.h"
#include "crc32.h"

void crypto_init(void);              /* crc table + salt pool  */
int  crypto_selftest(void);          /* returns number of failures */

#endif /* TAVRIX_CRYPTO_H */
