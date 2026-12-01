/* time/hpet.h - High Precision Event Timer.
 * Pattern adopted from the other.zip prototype (ACPI table -> MMIO map
 * -> caps -> enable main counter), rebuilt on TavrixOS's own root walk,
 * VMM device mapping and logging. One reader at a time (boot context /
 * selftests) keeps the 32-bit-wrap extension race-free. */
#ifndef TAVRIX_HPET_H
#define TAVRIX_HPET_H

#include <stdint.h>
#include <stdbool.h>

bool     hpet_init(void);     /* find table, map, enable + caps log  */
bool     hpet_ok(void);       /* initialized and ticking             */
uint64_t hpet_ns(void);       /* monotonic nanoseconds since init    */

#endif /* TAVRIX_HPET_H */
