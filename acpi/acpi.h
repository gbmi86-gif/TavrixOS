/* acpi/acpi.h - RSDP/XSDT/RSDT discovery and MADT (APIC table) parsing.
 * Tables above the low identity map are reached through temporary page
 * mappings in the APIC window (see acpi.c); nothing is trusted without a
 * checksum pass, because firmware tables are the least trustworthy input
 * the kernel ever receives.
 */
#ifndef TAVRIX_ACPI_ACPI_H
#define TAVRIX_ACPI_ACPI_H

#include <stdint.h>
#include <stdbool.h>

#define ACPI_MAX_LAPIC  16
#define ACPI_MAX_ISO     8
#define ACPI_ISO_POLARITY(f)  ((f) & 0x3)       /* 1=active-high 3=active-low */
#define ACPI_ISO_TRIGGER(f)   (((f) >> 2) & 0x3) /* 1=edge 3=level          */

typedef struct {
    uint8_t  rsdp_rev;                       /* 0 = ACPI 1.0, 2 = 2.0+     */
    char     root_sig[9];                    /* "XSDT" or "RSDT"           */
    bool     madt_found;
    uint32_t lapic_paddr;                    /* MMIO base for all LAPICs   */
    uint32_t madt_flags;
    bool     ioapic_found;
    uint8_t  ioapic_id;
    uint64_t ioapic_paddr;
    uint32_t ioapic_gsi_base;
    uint8_t  lapic_ids[ACPI_MAX_LAPIC];
    bool     lapic_ok[ACPI_MAX_LAPIC];       /* enabled flag from MADT     */
    uint32_t lapic_count;
    struct {
        uint8_t  isa_irq;
        uint32_t gsi;
        uint16_t flags;
    } iso[ACPI_MAX_ISO];
    uint32_t iso_count;
} acpi_madt_info_t;

/* FACP (FADT) - only the fields the power module needs. Offsets are the
 * ACPI 1.0/2.0 spec ones, verified against QEMU's live tables at boot. */
typedef struct {
    bool     facp_found;
    uint16_t pm1a_evt;                       /* PM1a_EVT_BLK io port     */
    uint16_t pm1a_cnt;                       /* PM1a_CNT_BLK io port     */
    uint8_t  pm1_cnt_len;
    bool     reset_supported;                /* RESET_REG GAS present    */
    uint16_t reset_port;                     /* RESET_REG (system io)    */
    uint8_t  reset_val;                      /* RESET_VALUE              */
} acpi_fadt_info_t;

/* HPET description table - only the first timer block's base address. */
typedef struct {
    bool     hpet_found;
    uint64_t base_paddr;                     /* system memory address    */
} acpi_hpet_info_t;

bool acpi_init(void);                        /* scan RSDP, walk root, MADT */
const acpi_madt_info_t *acpi_madt(void);
const acpi_fadt_info_t *acpi_fadt(void);
const acpi_hpet_info_t *acpi_hpet(void);

/* ISA IRQ -> GSI translation (MADT Interrupt Source Override table).
 * No override entry = identity map, which is what legacy hardware does. */
uint32_t acpi_gsi_for_isa(uint8_t isa_irq);
uint16_t acpi_gsi_flags(uint8_t isa_irq);

#endif /* TAVRIX_ACPI_ACPI_H */
