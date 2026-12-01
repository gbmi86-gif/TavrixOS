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

/* ---- FACP (FADT) parse: the fields the power module needs ----
 * Offsets per the ACPI spec (PM1a_CNT 0x50, RESET_REG GAS 0x84,
 * RESET_VALUE 0x90); every field is length-gated so an ACPI 1.0 table
 * without the reset register simply reports it absent. */

static acpi_fadt_info_t fadt_info;

static void facp_parse(acpi_hdr_t *h) {
    uint8_t *t = (uint8_t *)h;
    if (h->length < 0x58)
        return;                            /* too short for PM1 blocks  */
    memset(&fadt_info, 0, sizeof(fadt_info));
    fadt_info.facp_found = true;
    fadt_info.pm1a_evt    = (uint16_t)*(uint32_t *)(t + 0x48);
    fadt_info.pm1a_cnt    = (uint16_t)*(uint32_t *)(t + 0x50);
    fadt_info.pm1_cnt_len = t[0x32];
    if (h->length >= 0x91) {
        uint8_t space = t[0x84];           /* RESET_REG GAS space id    */
        uint64_t addr = *(uint64_t *)(t + 0x88);
        if (space == 1 && addr != 0 && addr < 0x10000) {
            fadt_info.reset_supported = true;
            fadt_info.reset_port = (uint16_t)addr;
            fadt_info.reset_val  = t[0x90];
        }
    }
    /* Some firmware (QEMU 10's ACPI 1.0 pc table, measured live) lays
     * the IO blocks 16 bytes below the spec offsets, so the pair read
     * above is not self-consistent (evt=0 while cnt is a lone port).
     * Fallback: collect the plausible io-port fields and match an
     * (evt, evt+4) pair anywhere in the table - that found 0x600/0x604
     * on the machine that produced this header. */
    if (!fadt_info.pm1a_evt || !fadt_info.pm1a_cnt ||
        fadt_info.pm1a_cnt != fadt_info.pm1a_evt + 4) {
        uint16_t cands[16];
        int n = 0;
        for (uint32_t o = 0x2C; o + 4 <= h->length && n < 16; o += 4) {
            uint32_t a = *(uint32_t *)(t + o);
            if (a >= 0x400 && a < 0x10000)
                cands[n++] = (uint16_t)a;
        }
        for (int i = 0; i < n &&
             fadt_info.pm1a_cnt != fadt_info.pm1a_evt + 4; i++)
            for (int j = 0; j < n; j++)
                if (cands[j] == cands[i] + 4) {
                    fadt_info.pm1a_evt = cands[i];
                    fadt_info.pm1a_cnt = cands[j];
                    break;
                }
    }
    kprintf("[acpi] FACP: pm1a_evt=0x%x pm1a_cnt=0x%x cnt_len=%u reset=%s",
            fadt_info.pm1a_evt, fadt_info.pm1a_cnt, fadt_info.pm1_cnt_len,
            fadt_info.reset_supported ? "yes" : "no");
    if (fadt_info.reset_supported)
        kprintf(" io:0x%x val=0x%x", fadt_info.reset_port,
                fadt_info.reset_val);
    kprintf("\n");
}

/* ---- HPET table parse: the first event timer block's MMIO base ----
 * Layout: 36-byte SDT header, then the 4-byte event timer block ID at
 * offset 36, then the 12-byte GAS at offset 40 (system memory),
 * then sequence/min-tick. Length-gated. (The first cut read the GAS at
 * 36 and saw "space 1, addr fed0000000000000" - the block ID bytes
 * shifted everything: the live table put it right, trust the dump.) */

static acpi_hpet_info_t hpet_info;

static void hpet_parse(acpi_hdr_t *h) {
    uint8_t *t = (uint8_t *)h;
    if (h->length < 56)
        return;
    uint8_t  space = t[40];                /* GAS after the 4-byte ID    */
    uint64_t addr  = *(uint64_t *)(t + 44);
    if (space != 0 || addr == 0) {         /* 0 = system memory          */
        kprintf("[acpi] HPET table unusable: space %u addr %llx\n",
                space, (unsigned long long)addr);
        return;
    }
    hpet_info.hpet_found = true;
    hpet_info.base_paddr = addr;
    kprintf("[acpi] HPET table: base 0x%llx\n", (unsigned long long)addr);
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
        else if (sig_is(h, "FACP"))
            facp_parse(h);
        else if (sig_is(h, "HPET"))
            hpet_parse(h);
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

const acpi_fadt_info_t *acpi_fadt(void) { return &fadt_info; }

const acpi_hpet_info_t *acpi_hpet(void) { return &hpet_info; }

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
