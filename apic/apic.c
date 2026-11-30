/* apic/apic.c - LAPIC + IO-APIC bring-up and the IRQ0/IRQ1 migration.
 *
 * Sequence: locate the LAPIC through IA32_APIC_BASE (enable it in xAPIC
 * mode; x2APIC mode is detected and deliberately declined because our MMIO
 * path would be wrong for it), map LAPIC and IOAPIC MMIO pages into the
 * APIC window, calibrate the LAPIC timer against the PIT ticks that are
 * already running, then switch: IOAPIC RTE for the timer GSI -> vector
 * 0x20, PIC fully masked, spurious vector registered, verify ticks really
 * advance through the new path before claiming success. Keyboard GSI is
 * routed last so there is no window where both controllers deliver it.
 */
#include "apic/apic.h"
#include "acpi/acpi.h"
#include "io/interrupts.h"
#include "io/mouse.h"
#include "time/timer.h"
#include "idt/idt.h"
#include "memory/vmm.h"
#include "memory/page.h"
#include "cpu/cpu.h"
#include "kernel/string.h"
#include "kprintf.h"

/* ---- registers ---- */
#define MSR_APIC_BASE        0x1B
#define APIC_BASE_ADDR_MASK  0xFFFFF000ull
#define APIC_BASE_ENABLE     (1ull << 11)
#define APIC_BASE_X2APIC     (1ull << 10)

#define LAPIC_ID      0x020
#define LAPIC_VERSION 0x030
#define LAPIC_TPR     0x080
#define LAPIC_EOI     0x0B0
#define LAPIC_SVR     0x0F0
#define LAPIC_ICR_LOW 0x300     /* interrupt command register        */
#define LAPIC_ICR_HIGH 0x310
#define LAPIC_ESR     0x280
#define LAPIC_TIMER_LVT 0x320
#define LAPIC_TIMER_ICR 0x380     /* initial count */
#define LAPIC_TIMER_CCR 0x390     /* current count */
#define LAPIC_TIMER_DCR 0x3E0     /* divide configuration */

#define LAPIC_LVT_MASK     (1u << 16)
#define LAPIC_LVT_PERIODIC (1u << 17)
#define LAPIC_SVR_ENABLE   (1u << 8)
#define LAPIC_TIMER_DIV16  0x3    /* DCR encoding: 0b0011 = divide by 16 */
#define LAPIC_SPURIOUS_VEC 0x1F

#define APIC_WINDOW_BASE   0xFFFF830000000000ull
#define LAPIC_VA  (APIC_WINDOW_BASE + 0x0000)
#define IOAPIC_VA (APIC_WINDOW_BASE + 0x1000)

#define IRQ0_VECTOR   (IRQ_BASE + 0)
#define IRQ1_VECTOR   (IRQ_BASE + 1)
#define IRQ12_VECTOR  (IRQ_BASE + 12)   /* PS/2 mouse */

static apic_status_t st;
static const char *apic_stage = "entry";   /* last init milestone (fault triage) */
static uint32_t ioapic_gsi_base;
static volatile uint32_t *lapic;
static volatile uint32_t *ioapic;

static inline uint32_t lapic_read(uint32_t reg)  { return lapic[reg / 4]; }
static inline void lapic_write(uint32_t reg, uint32_t v) { lapic[reg / 4] = v; }

/* IOAPIC MMIO layout: IOREGSEL at +0x00, the data window (IOWIN) at +0x10.
 * Unlike the LAPIC (registers every 16 bytes -> 4-byte array stride), the
 * window is NOT the next uint32 - it is index 4 of the uint32 array. */
#define IOAPIC_IOREGSEL 0u
#define IOAPIC_IOWIN    4u

static uint32_t ioapic_read(uint32_t reg) {
    ioapic[IOAPIC_IOREGSEL] = reg;
    return ioapic[IOAPIC_IOWIN];
}
static void ioapic_write(uint32_t reg, uint32_t v) {
    ioapic[IOAPIC_IOREGSEL] = reg;
    ioapic[IOAPIC_IOWIN] = v;
}

/* program one redirection entry (GSI -> vector, polarity/trigger from the
 * MADT override flags, physical destination = this LAPIC) */
static void ioapic_route(uint32_t gsi, uint8_t vector, uint16_t isa_flags,
                         bool masked) {
    if (gsi < ioapic_gsi_base)
        return;                                 /* GSI not on this IOAPIC */
    uint32_t pin = gsi - ioapic_gsi_base;
    uint32_t rte = 0x10 + 2 * pin;
    uint64_t low = 0, high = 0;
    low |= vector;
    if (ACPI_ISO_POLARITY(isa_flags) == 3)
        low |= 1u << 13;                        /* active low            */
    if (ACPI_ISO_TRIGGER(isa_flags) == 3)
        low |= 1u << 15;                        /* level triggered       */
    if (masked)
        low |= 1u << 16;
    high = (uint64_t)(lapic_read(LAPIC_ID) >> 24) << 56;  /* phys dest    */
    ioapic_write(rte, (uint32_t)low);
    ioapic_write(rte + 1, (uint32_t)(high >> 32));
}

/* spurious interrupts carry vector 0x1F, outside the IRQ window - without
 * a registered no-op the dispatcher would panic on them */
static void apic_spurious_handler(isr_frame_t *f) {
    (void)f;
}

/* one-shot MSR-probe guard (see apic_init): catches #GP raised by the
 * APIC-base RDMSR/WRMSR on hypervisors/firmware that restrict those MSRs */
static volatile bool apic_msr_faulted;
static void apic_msr_gpf_guard(isr_frame_t *f) {
    apic_msr_faulted = true;
    f->rip += 2;               /* resume after the 2-byte RDMSR/WRMSR */
}

bool apic_init(void) {
    memset(&st, 0, sizeof(st));
    lapic = 0;
    ioapic = 0;

    /* CPU support: leaf 1 EDX bit 9. An x2APIC in x2 mode would need the
     * MSR interface, not MMIO - decline and keep the PIC. */
    apic_stage = "cpuid";
    uint32_t r[4];
    cpu_cpuid(1, 0, r);
    if (!(r[3] & (1u << 9)))
        return false;
    apic_stage = "msr";
    /* MSR-probe GPF guard: some hypervisors reject RDMSR/WRMSR on the
     * APIC-base MSR with #GP(0) although the SDM mandates them (seen on a
     * family-6 model-58 guest). Probe under a one-shot guard; on fault,
     * decline the LAPIC gracefully and keep the PIT/PIC instead of dying. */
    apic_msr_faulted = false;
    idt_register_handler(13, apic_msr_gpf_guard);       /* #GP window open  */
    uint64_t base = cpu_rdmsr(MSR_APIC_BASE);
    if (!apic_msr_faulted && (base & APIC_BASE_X2APIC)) {
        /* firmware/hypervisors hand the LAPIC over in x2APIC mode on real
         * silicon; the MMIO window is reserved there. SDM transition:
         * x2APIC -> disabled -> xAPIC (never clear x2APIC while enabled). */
        cpu_wrmsr(MSR_APIC_BASE,
                  base & ~(APIC_BASE_ENABLE | APIC_BASE_X2APIC));
        cpu_wrmsr(MSR_APIC_BASE,
                  (base & ~(APIC_BASE_X2APIC)) | APIC_BASE_ENABLE);
        base = cpu_rdmsr(MSR_APIC_BASE);
    }
    if (!apic_msr_faulted && !(base & APIC_BASE_ENABLE)) {
        cpu_wrmsr(MSR_APIC_BASE,
                  (base & ~(APIC_BASE_X2APIC)) | APIC_BASE_ENABLE);
    }
    bool msr_ok = !apic_msr_faulted;
    idt_register_handler(13, NULL);                     /* window closed    */
    if (!msr_ok) {
        kprintf("[apic] MSR access rejected (#GP) - LAPIC declined, staying on PIT/PIC\n");
        return false;
    }
    st.lapic_paddr = base & APIC_BASE_ADDR_MASK;
    if (!st.lapic_paddr)
        st.lapic_paddr = 0xFEE00000ull;
    apic_stage = "enable";

    apic_stage = "madt";
    /* MADT supplies the IO-APIC address and the ISA->GSI overrides */
    const acpi_madt_info_t *madt = acpi_madt();
    if (!madt || !madt->madt_found || !madt->ioapic_found)
        return false;
    st.ioapic_paddr = madt->ioapic_paddr;
    ioapic_gsi_base = madt->ioapic_gsi_base;

    apic_stage = "map";
    /* map both MMIO pages (PCD set: device memory must not be cached) */
    if (!vmm_map(LAPIC_VA,  st.lapic_paddr,  PAGE_PRESENT | PAGE_WRITE | 0x10) ||
        !vmm_map(IOAPIC_VA, st.ioapic_paddr, PAGE_PRESENT | PAGE_WRITE | 0x10))
        return false;
    lapic  = (volatile uint32_t *)LAPIC_VA;
    ioapic = (volatile uint32_t *)IOAPIC_VA;

    /* real chipsets do not guarantee the reset state of the RTEs - mask
       every redirection entry first (count from the version register),
       then unmask exactly the two we route */
    apic_stage = "ioapic-mask";
    uint32_t max_pin = ((ioapic_read(0x01) >> 16) & 0xFF) + 1;
    if (max_pin > 120)
        max_pin = 120;
    for (uint32_t p = 0; p < max_pin; p++) {
        ioapic_write(0x10 + 2 * p, 1u << 16);   /* mask bit set        */
        ioapic_write(0x11 + 2 * p, 0);
    }

    apic_stage = "svr";
    /* spurious vector + LAPIC global enable through the SVR */
    idt_register_handler(LAPIC_SPURIOUS_VEC, apic_spurious_handler);
    lapic_write(LAPIC_SVR, LAPIC_SPURIOUS_VEC | LAPIC_SVR_ENABLE);

    apic_stage = "calib";
    /* ---- calibrate the LAPIC timer against the running PIT ticks ---- */
    lapic_write(LAPIC_TIMER_LVT, LAPIC_LVT_MASK);          /* masked       */
    lapic_write(LAPIC_TIMER_DCR, LAPIC_TIMER_DIV16);
    lapic_write(LAPIC_TIMER_ICR, 0xFFFFFFFFu);
    uint64_t t0 = timer_ticks();
    while (timer_ticks() - t0 < 100)                       /* 100 ms       */
        cpu_relax();
    uint32_t remain  = lapic_read(LAPIC_TIMER_CCR);
    uint32_t elapsed = 0xFFFFFFFFu - remain;
    uint64_t hz64    = (uint64_t)elapsed * 10;             /* -> per second*/
    if (hz64 > 0xFFFFFFF0ull)
        hz64 = 0xFFFFFFF0ull;
    st.lapic_timer_hz = (uint32_t)hz64;
    if (st.lapic_timer_hz < TIMER_FREQ_HZ ||
        st.lapic_timer_hz / TIMER_FREQ_HZ == 0)
        return false;

    apic_stage = "route";
    /* ---- switch the tick source: PIC off, IOAPIC on ---- */
    lapic_write(LAPIC_TIMER_ICR, st.lapic_timer_hz / TIMER_FREQ_HZ);
    lapic_write(LAPIC_TIMER_LVT, IRQ0_VECTOR | LAPIC_LVT_PERIODIC);
    irq_disable_all();                                     /* PIC retired  */

    st.gsi_timer = acpi_gsi_for_isa(0);
    st.gsi_kbd   = acpi_gsi_for_isa(1);
    uint32_t tflags = acpi_gsi_flags(0);
    ioapic_route(st.gsi_timer, IRQ0_VECTOR, tflags, false);

    /* the dispatch path must EOI the LAPIC from the very first tick, so
       the active flag goes on BEFORE verification - otherwise the first
       LAPIC-delivered tick sets an ISR bit that never clears and the
       timer wedges after one interrupt */
    st.active = true;

    /* verify ticks really advance through the new delivery path before
     * the migration is claimed; on failure fall back to the PIC */
    uint64_t v0 = timer_ticks();
    bool verified = false;
    for (volatile uint64_t i = 0; i < 40000000ull; i++)
        if (timer_ticks() != v0) { verified = true; break; }
    if (!verified) {
        st.active = false;
        lapic_write(LAPIC_TIMER_LVT, LAPIC_LVT_MASK);
        irq_clear_mask(0);                                 /* PIT again    */
        return false;
    }

    /* keyboard last: the RTEs reset masked, so between the PIC masks going
       on and this route there is no window with a double delivery */
    ioapic_route(st.gsi_kbd, IRQ1_VECTOR, acpi_gsi_flags(1), false);

    /* the mouse rides the same delivery path once its device side is up;
       with no AUX device present its IRQ stays masked and this is moot */
    st.gsi_mouse = acpi_gsi_for_isa(12);
    if (mouse_present())
        ioapic_route(st.gsi_mouse, IRQ12_VECTOR, acpi_gsi_flags(12), false);
    return true;
}

const apic_status_t *apic_status(void) { return &st; }
const char *apic_stage_get(void) { return apic_stage; }
bool apic_active(void) { return st.active; }

void apic_eoi(void) {
    if (lapic)
        lapic_write(LAPIC_EOI, 0);
}

/* ---- IPI primitives for smp/smp.c ---- */

bool apic_icr_idle(void) {
    return lapic && (lapic_read(LAPIC_ICR_LOW) & (1u << 12)) == 0;
}

static volatile uint32_t ipi_sends;         /* diagnostic */

uint32_t apic_ipi_sends(void) { return __atomic_load_n(&ipi_sends, __ATOMIC_RELAXED); }

void apic_send_ipi(uint8_t dest_apic_id, uint32_t icr_low) {
    if (!lapic)
        return;
    __atomic_fetch_add(&ipi_sends, 1u, __ATOMIC_RELAXED);
    /* non-blocking: an ICR still marked busy from the previous send must
     * NEVER spin here - this runs inside the master tick handler, and a
     * stuck spin would wedge the whole tick stream (the in-service 0x20
     * blocks further delivery). QEMU clears the send bit synchronously;
     * real hardware queues deep enough at TIMER_FREQ_HZ. */
    lapic_write(LAPIC_ICR_HIGH, (uint32_t)dest_apic_id << 24);
    lapic_write(LAPIC_ICR_LOW, icr_low);   /* write low last = send */
}

/* runs ON the AP itself: its LAPIC comes up disabled after INIT */
void apic_ap_online(void) {
    uint64_t base = cpu_rdmsr(MSR_APIC_BASE);
    if (!(base & APIC_BASE_ENABLE))
        cpu_wrmsr(MSR_APIC_BASE, (base & ~APIC_BASE_X2APIC) | APIC_BASE_ENABLE);
    lapic_write(LAPIC_SVR, LAPIC_SPURIOUS_VEC | LAPIC_SVR_ENABLE);
}

uint8_t apic_bsp_id(void) {
    return lapic ? (uint8_t)(lapic_read(LAPIC_ID) >> 24) : 0;
}

uint32_t apic_reg_read(uint32_t reg) {     /* diagnostic: raw LAPIC reg */
    return lapic ? lapic_read(reg) : 0;
}

/* run ON an AP: keep its timer LVT masked - scheduler ticks arrive as
 * broadcast IPIs from the master core instead (QEMU TCG delivers per-core
 * LAPIC timer expiries erratically; bare metal could re-enable these) */
void apic_ap_timer_mask(void) {
    if (lapic)
        lapic_write(LAPIC_TIMER_LVT, LAPIC_LVT_MASK);
}

/* run ON an AP: program its own LAPIC timer so this core gets its own
 * IRQ0/sched_tick stream (the BSP-measured frequency applies to sibling
 * cores of the same silicon) */
void apic_ap_timer_start(void) {
    if (!lapic || !st.active || !st.lapic_timer_hz)
        return;
    lapic_write(LAPIC_TIMER_DCR, LAPIC_TIMER_DIV16);
    lapic_write(LAPIC_TIMER_ICR, st.lapic_timer_hz / TIMER_FREQ_HZ);
    lapic_write(LAPIC_TIMER_LVT, IRQ0_VECTOR | LAPIC_LVT_PERIODIC);
}
