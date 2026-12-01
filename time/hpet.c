/* time/hpet.c - High Precision Event Timer driver.
 *
 * Pattern adopted from the other.zip prototype's hpet.c: find the ACPI
 * HPET description table, map the timer block, read the capabilities
 * (tick period in femtoseconds, vendor, timer count), enable the main
 * counter, expose nanoseconds. Rebuilt for TavrixOS: the ACPI table
 * comes from our own checksummed root walk (acpi/acpi.c), the MMIO page
 * goes through vmm_map with PCD set like the LAPIC/IOAPIC pages, and
 * the main counter is treated as 32-bit (QEMU's HPET) with signed
 * 32-bit wrap extension into a 64-bit monotonic read.
 */
#include "hpet.h"
#include "../acpi/acpi.h"
#include "../memory/vmm.h"
#include "../memory/page.h"
#include "../kernel/kprintf.h"

/* HPET register block (64-bit registers) */
#define HPET_CAP      0x00            /* capabilities & id            */
#define HPET_CONF     0x10            /* general config, bit0 enable  */
#define HPET_COUNTER  0xF0            /* main counter value           */
#define HPET_ENABLE   1u              /* ENABLE_CNF                   */

/* second page of the kernel's APIC MMIO window (LAPIC +0, IOAPIC +1000) */
#define HPET_VA       0xFFFF830000002000ull

static volatile uint64_t *hpet_regs;
static uint64_t period_fs;              /* tick period in femtoseconds  */
static uint64_t counter_base;           /* accumulated ticks            */
static uint32_t last_raw;               /* last physical counter read   */
static bool     enabled;

bool hpet_init(void) {
    const acpi_hpet_info_t *h = acpi_hpet();
    if (!h->hpet_found) {
        kprintf("[hpet] no ACPI HPET table - LAPIC timer stays alone\n");
        return false;
    }
    if (!vmm_map(HPET_VA, h->base_paddr,
                 PAGE_PRESENT | PAGE_WRITE | 0x10)) {
        kprintf("[hpet] map failed for base 0x%llx\n",
                (unsigned long long)h->base_paddr);
        return false;
    }
    hpet_regs = (volatile uint64_t *)HPET_VA;

    uint64_t caps = hpet_regs[HPET_CAP / 8];
    period_fs = caps >> 32;             /* CLOCK_PERIOD, femtoseconds   */
    uint16_t vendor  = (uint16_t)((caps >> 16) & 0xFFFF);
    uint8_t  ntimers = (uint8_t)(((caps >> 8) & 0x1F) + 1);
    bool     is64    = (caps >> 13) & 1;
    if (period_fs == 0) {
        kprintf("[hpet] bogus clock period - declining\n");
        hpet_regs = 0;
        return false;
    }

    hpet_regs[HPET_CONF / 8] |= HPET_ENABLE;
    last_raw = (uint32_t)hpet_regs[HPET_COUNTER / 8];
    counter_base = 0;
    enabled = true;

    kprintf("[hpet] base 0x%llx: vendor 0x%04x period %llu fs (%llu MHz), "
            "%u timer%s, counter %u-bit\n",
            (unsigned long long)h->base_paddr, vendor,
            (unsigned long long)period_fs,
            (unsigned long long)(1000000000ull / period_fs),
            ntimers, ntimers == 1 ? "" : "s", is64 ? 64 : 32);
    return true;
}

bool hpet_ok(void) {
    return enabled;
}

uint64_t hpet_ns(void) {
    if (!enabled)
        return 0;
    uint32_t raw = (uint32_t)hpet_regs[HPET_COUNTER / 8];
    /* signed 32-bit delta handles a wrap as long as consecutive reads
     * are under 2^31 ticks apart (21 s at QEMU's 100 MHz counter) */
    int32_t d = (int32_t)(raw - last_raw);
    counter_base += (uint64_t)(uint32_t)d;
    last_raw = raw;
    return counter_base * period_fs / 1000;   /* fs -> ns */
}
