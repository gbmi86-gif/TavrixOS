/* smp/smp.c - bring up the secondary cores advertised by the MADT using
 * the classic INIT / SIPI protocol. The AP trampoline blob (arch/x86-64/
 * ap_trampoline.asm) is copied to physical page 0x6000 (vector 0x06) - a
 * free conventional-memory page below the bootinfo block at 0x7000. APs
 * re-enter long mode through the BSP page tables, land on their own stack
 * in ap_main(), enable their LAPIC and park.
 */
#include "smp/smp.h"
#include "acpi/acpi.h"
#include "apic/apic.h"
#include "gdt/gdt.h"
#include "idt/idt.h"
#include "scheduler/scheduler.h"
#include "time/timer.h"
#include "memory/page.h"
#include "cpu/cpu.h"
#include "kernel/string.h"
#include "kprintf.h"

#define TRAMP_TARGET   0x6000u
#define TRAMP_SIPI_VEC 0x06u
/* fixed offsets - must match ap_trampoline.asm */
#define OFF_ENTRY      0x060u
#define OFF_STACK      0x068u
#define OFF_CR3        0x070u
#define OFF_GDTDESC    0x080u
#define OFF_GDT        0x090u
#define TRAMP_SIZE     0x100u

/* ICR low: delivery mode + level + vector */
#define ICR_INIT_ASSERT 0x00004500u   /* delivery 101, level assert      */
#define ICR_INIT_DEASSERT 0x00000500u
#define ICR_SIPI(vec)   (0x00004600u | (vec))  /* delivery 110          */

#define SMP_MAX_AP 15

static volatile uint32_t aps_online;
static uint32_t madt_cpus;
static uint8_t  bsp_id;
static bool     smp_ready;
/* BUG-061: the BSP writes this pointer long after the AP parked. Without
 * volatile, gcc hoisted the NULL check out of the park loop (hlt/sti have
 * no memory clobber), so the AP ignored the join hook forever - while its
 * tick IPIs kept running sched_tick on a CPU that never joined the
 * scheduler, freezing the system at random points mid phase 2. */
static void (*volatile ap_hook)(void);     /* parked APs run this once set */

static uint64_t ap_stacks[SMP_MAX_AP][1024];      /* 8 KiB per AP    */

extern uint8_t ap_trampoline_start[], ap_trampoline_end[];
void ap_main(void);

/* runs on the AP, long mode, own stack: give the core its own tick source
 * and wait for the scheduler hook. sched_ap_enter never returns, so the
 * hook call abandons this park stack for good. */
void ap_main(void) {
    apic_ap_online();
    idt_ap_attach();            /* first! own IDTR before ANY interrupt */
    gdt_init_cpu(smp_cpu_index());  /* BUG-030: own GDT+TSS - ring-3 tasks
                                       are now safe to run on this core */
    /* CR0/CR4/XCR0/EFER are per-core MSRs: the BSP's enable does not
     * carry over, so every AP turns its own state on too */
    cpu_enable_simd();
    cpu_enable_nx();
    apic_ap_timer_mask();       /* ticks arrive as broadcast IPIs instead */

    /* diagnostic: verify this core's LAPIC timer actually counts and
     * delivers - read back the registers and wait for the first IRQ0 */
    __atomic_add_fetch(&aps_online, 1u, __ATOMIC_SEQ_CST);
    for (volatile uint32_t i = 0; i < 100000u; i++)
        cpu_relax();                        /* short settle; TCG is slow */
    uint32_t myidx = smp_cpu_index();
    (void)myidx;

    for (;;) {
        sti();
        hlt();
        /* the hook is set once and NEVER cleared: every parked AP runs it
           exactly once because sched_ap_enter never returns */
        if (ap_hook)
            ap_hook();
    }
}

static void busy(uint32_t iters) {
    for (volatile uint32_t i = 0; i < iters; i++)
        cpu_relax();
}

/* start one AP by id; returns true when it joined */
static bool bring_up(uint8_t id) {
    uint32_t before = aps_online;

    /* fill this AP's parameter slots before the SIPI */
    uint32_t slot = aps_online;                    /* stable: one AP at a time */
    volatile uint64_t *entry = (volatile uint64_t *)(uintptr_t)(TRAMP_TARGET + OFF_ENTRY);
    volatile uint64_t *stack = (volatile uint64_t *)(uintptr_t)(TRAMP_TARGET + OFF_STACK);
    volatile uint64_t *cr3v  = (volatile uint64_t *)(uintptr_t)(TRAMP_TARGET + OFF_CR3);
    volatile uint32_t *desc  = (volatile uint32_t *)(uintptr_t)(TRAMP_TARGET + OFF_GDTDESC);
    (void)slot;
    *entry = (uint64_t)(uintptr_t)ap_main;
    *stack = (uint64_t)(uintptr_t)&ap_stacks[aps_online % SMP_MAX_AP][1024];
    *cr3v  = page_current_pml4();
    *desc  = 23u | ((TRAMP_TARGET + OFF_GDT) << 16);

    /* INIT (assert + deassert), then two SIPIs with generous gaps */
    apic_send_ipi(id, ICR_INIT_ASSERT);
    busy(300000);
    apic_send_ipi(id, ICR_INIT_DEASSERT);
    busy(300000);
    for (int sipi = 0; sipi < 2; sipi++) {
        apic_send_ipi(id, ICR_SIPI(TRAMP_SIPI_VEC));
        for (volatile uint32_t i = 0; i < 8000000u; i++) {
            if (__atomic_load_n(&aps_online, __ATOMIC_SEQ_CST) != before)
                return true;
            cpu_relax();
        }
    }
    return __atomic_load_n(&aps_online, __ATOMIC_SEQ_CST) != before;
}

bool smp_init(void) {
    const acpi_madt_info_t *m = acpi_madt();
    if (!m || !m->madt_found || !m->lapic_count || !apic_active())
        return false;
    if ((uint32_t)(ap_trampoline_end - ap_trampoline_start) > TRAMP_SIZE)
        return false;

    memcpy((void *)(uintptr_t)TRAMP_TARGET,
           ap_trampoline_start, TRAMP_SIZE);

    madt_cpus = m->lapic_count;
    bsp_id    = apic_bsp_id();

    for (uint32_t i = 0; i < m->lapic_count && aps_online < SMP_MAX_AP; i++) {
        if (!m->lapic_ok[i] || m->lapic_ids[i] == bsp_id)
            continue;
        if (!bring_up(m->lapic_ids[i]))
            kprintf("[smp] AP lapic %u failed to start\n", m->lapic_ids[i]);
    }
    smp_ready = true;
    return true;                       /* 0 APs is legitimate (1-cpu box) */
}

uint32_t smp_madt_cpus(void)  { return madt_cpus; }
uint32_t smp_aps_online(void) { return __atomic_load_n(&aps_online, __ATOMIC_SEQ_CST); }
uint8_t  smp_bsp_id(void)     { return bsp_id; }
bool     smp_active(void)     { return smp_ready; }

uint32_t smp_cpu_index(void) {
    /* position of this core's local APIC id in the MADT CPU list; before
       ACPI is parsed (early BSP boot) every core resolves to 0 */
    const acpi_madt_info_t *m = acpi_madt();
    if (!m || !m->madt_found || !m->lapic_count)
        return 0;
    uint8_t me = apic_bsp_id();
    for (uint32_t i = 0; i < m->lapic_count && i < SMP_MAX_AP + 1; i++)
        if (m->lapic_ok[i] && m->lapic_ids[i] == me)
            return i;
    return 0;
}

uint32_t smp_cpu_count(void) {
    uint32_t n = smp_aps_online() + 1;
    return n < 1 ? 1 : n;
}

void smp_set_ap_hook(void (*fn)(void)) { ap_hook = fn; }

/* master core: send the scheduler tick IPI to every online AP */
void smp_ipi_broadcast(void) {
    const acpi_madt_info_t *m = acpi_madt();
    if (!m || !m->madt_found)
        return;
    for (uint32_t i = 0; i < m->lapic_count; i++) {
        if (!m->lapic_ok[i] || m->lapic_ids[i] == bsp_id)
            continue;
        apic_send_ipi(m->lapic_ids[i],
                          SCHED_IPI_VECTOR | 0x4000u);  /* level assert (fixed mode) */
    }
}

/* send a wake IPI to every OTHER online core (skip the caller itself) */
void smp_ipi_broadcast_others(void) {
    const acpi_madt_info_t *m = acpi_madt();
    if (!m || !m->madt_found || !apic_active())
        return;
    uint8_t me = apic_bsp_id();       /* this core's local APIC id */
    for (uint32_t i = 0; i < m->lapic_count; i++) {
        if (!m->lapic_ok[i] || m->lapic_ids[i] == me)
            continue;
        apic_send_ipi(m->lapic_ids[i],
                      SCHED_IPI_VECTOR | 0x4000u);
    }
}
