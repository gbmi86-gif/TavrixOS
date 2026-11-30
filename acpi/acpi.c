/* acpi/acpi.c - firmware table discovery: RSDP signature scan (EBDA and
 * 0xE0000..0xFFFFF), XSDT/RSDT root walk, MADT parse. Anything outside the
 * boot-time low identity map (0..8 MiB) is reached through page mappings
 * in the APIC window, because real firmware puts its tables in high memory
 * (QEMU happens to place them low - never rely on that).
 */
#include "acpi/acpi.h"
#include "memory/page.h"
#include "memory/vmm.h"
#include "kernel/string.h"
#include "kprintf.h"

#define APIC_WINDOW_BASE 0xFFFF830000000000ull  /* PML4 index 386        */
#define ACPI_SCRATCH_OFF 0x2000
#define ACPI_SCRATCH_MAX 0x40                   /* 64 pages, bump-allocated */

static acpi_madt_info_t madt_info;
static bool acpi_ready;

/* ---- temporary physical -> virtual mapping for firmware tables ---- */

static void *acpi_map_phys(uint64_t paddr) {
    static uint32_t used;
    if (used >= ACPI_SCRATCH_MAX)
        return 0;
    uint64_t va = APIC_WINDOW_BASE + ACPI_SCRATCH_OFF + (uint64_t)used * 0x1000;
    used++;
    if (!vmm_map(va, paddr & ~0xFFFull, PAGE_PRESENT | PAGE_WRITE | 0x10))
        return 0;
    return (void *)(uintptr_t)(va + (paddr & 0xFFF));
}

/* ---- ACPI header / checksum validation ---- */

typedef struct {
    uint32_t signature;
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    char     oem_id[6];
    char     oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed)) acpi_hdr_t;

static bool hdr_ok(acpi_hdr_t *h) {
    if (h->length < sizeof(acpi_hdr_t) || h->length > 0x20000)
        return false;
    const uint8_t *p = (const uint8_t *)h;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < h->length; i++)
        sum = (uint8_t)(sum + p[i]);
    return sum == 0;
}

static bool sig_is(acpi_hdr_t *h, const char *sig) {
    return memcmp(h, sig, 4) == 0;
}

/* ---- RSDP scan: 16-byte aligned "RSD PTR " with valid checksums ---- */

typedef struct {
    char     signature[8];
    uint8_t  checksum;
    char     oem_id[6];
    uint8_t  revision;
    uint32_t rsdt_paddr;
    uint32_t length;
    uint64_t xsdt_paddr;
    uint8_t  ext_checksum;
    uint8_t  reserved[3];
} __attribute__((packed)) rsdp_t;

static bool rsdp_ok(rsdp_t *r) {
    if (memcmp(r->signature, "RSD PTR ", 8) != 0)
        return false;
    const uint8_t *p = (const uint8_t *)r;
    uint8_t sum = 0;
    for (int i = 0; i < 20; i++)
        sum = (uint8_t)(sum + p[i]);
    if (sum)
        return false;
    if (r->revision >= 2) {
        uint8_t sum = 0;
        for (uint32_t i = 0; i < (uint32_t)sizeof(rsdp_t); i++)
            sum = (uint8_t)(sum + p[i]);
        if (sum)
            return false;
    }
    return true;
}

static rsdp_t *rsdp_scan_range(uint64_t base, uint32_t span) {
    for (uint64_t a = base; a + sizeof(rsdp_t) <= base + span; a += 16) {
        rsdp_t *r = (rsdp_t *)(uintptr_t)a;
        if (rsdp_ok(r))
            return r;
    }
    return 0;
}

static rsdp_t *rsdp_find(void) {
    /* EBDA base from BDA word 0x40E (segment), fall back to BIOS ROM area.
     * Register-indirect inline-asm read: the BDA is a fixed physical
     * address outside C's object model, and GCC 14 -Warray-bounds flags
     * any C-level dereference of an integer-cast pointer (even asm "m"
     * operands) as a zero-sized array access. */
    uintptr_t bda_addr = 0x40E;
    uint16_t ebda_seg;
    __asm__ volatile("movw (%1), %0" : "=r"(ebda_seg) : "r"(bda_addr));
    if (ebda_seg) {
        rsdp_t *r = rsdp_scan_range((uint64_t)ebda_seg << 4, 0x400);
        if (r)
            return r;
    }
    return rsdp_scan_range(0xE0000, 0x20000);
}

/* ---- MADT entry walk ---- */

static void madt_parse(acpi_hdr_t *h) {
    uint8_t *t = (uint8_t *)h;
    madt_info.madt_found = true;
    madt_info.lapic_paddr   = *(uint32_t *)(t + 36);
    madt_info.madt_flags    = *(uint32_t *)(t + 40);

    uint32_t off = 44;
    while (off + 2 <= h->length) {
        uint8_t type = t[off];
        uint8_t elen = t[off + 1];
        if (elen < 2 || off + elen > h->length)
            break;
        if (type == 0 && elen >= 8) {               /* Local APIC          */
            uint8_t  id    = t[off + 3];
            uint32_t flags = *(uint32_t *)(t + off + 4);
            if (madt_info.lapic_count < ACPI_MAX_LAPIC) {
                uint32_t i = madt_info.lapic_count++;
                madt_info.lapic_ids[i] = id;
                madt_info.lapic_ok[i]  = (flags & 1) != 0;
            }
        } else if (type == 1 && elen >= 12) {       /* IO APIC             */
            madt_info.ioapic_found   = true;
            madt_info.ioapic_id      = t[off + 2];
            madt_info.ioapic_paddr   = *(uint32_t *)(t + off + 4);
            madt_info.ioapic_gsi_base= *(uint32_t *)(t + off + 8);
        } else if (type == 2 && elen >= 10) {       /* Interrupt Override  */
            if (madt_info.iso_count < ACPI_MAX_ISO) {
                uint32_t i = madt_info.iso_count++;
                madt_info.iso[i].isa_irq = t[off + 3];
                madt_info.iso[i].gsi     = *(uint32_t *)(t + off + 4);
                madt_info.iso[i].flags   = *(uint16_t *)(t + off + 8);
            }
        }
        off += elen;
    }
}

/* ---- root table walk: follow every entry, keep the MADT ---- */

static void root_walk(uint64_t paddr, const char *sig) {
    acpi_hdr_t *root = acpi_map_phys(paddr);
    if (!root || !hdr_ok(root))
        return;
    memcpy(madt_info.root_sig, sig, 4);
    madt_info.root_sig[4] = 0;
    madt_info.rsdp_rev = sig[0] == 'X' ? 2 : 0;

    uint32_t n = (root->length - sizeof(acpi_hdr_t)) / (sig[0] == 'X' ? 8 : 4);
    uint8_t *entries = (uint8_t *)root + sizeof(acpi_hdr_t);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t tp = sig[0] == 'X'
            ? *(uint64_t *)(entries + i * 8)
            : *(uint32_t *)(entries + i * 4);
        if (!tp)
            continue;
        acpi_hdr_t *h = acpi_map_phys(tp);
        if (!h || !hdr_ok(h))
            continue;
        if (sig_is(h, "APIC"))
            madt_parse(h);
    }
}

bool acpi_init(void) {
    memset(&madt_info, 0, sizeof(madt_info));
    acpi_ready = false;
    rsdp_t *r = rsdp_find();
    if (!r)
        return false;
    madt_info.rsdp_rev = r->revision;
    if (r->revision >= 2 && r->xsdt_paddr) {
        root_walk(r->xsdt_paddr, "XSDT");
    } else if (r->rsdt_paddr) {
        root_walk(r->rsdt_paddr, "RSDT");
    }
    acpi_ready = madt_info.madt_found;
    return acpi_ready;
}

const acpi_madt_info_t *acpi_madt(void) { return &madt_info; }

uint32_t acpi_gsi_for_isa(uint8_t isa_irq) {
    for (uint32_t i = 0; i < madt_info.iso_count; i++)
        if (madt_info.iso[i].isa_irq == isa_irq)
            return madt_info.iso[i].gsi;
    return isa_irq;
}

uint16_t acpi_gsi_flags(uint8_t isa_irq) {
    for (uint32_t i = 0; i < madt_info.iso_count; i++)
        if (madt_info.iso[i].isa_irq == isa_irq)
            return madt_info.iso[i].flags;
    return 0;                                    /* conform to spec default */
}
