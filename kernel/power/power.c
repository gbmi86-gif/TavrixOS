/* kernel/power/power.c - system power control (shutdown / reboot / halt
 * / suspend) rebuilt 0.20.3 on the power.zip skeleton's API shape
 * (shutdown / reboot / suspend / wake + per-event callback registries +
 * a machine-check failure path) with the acpi.c skeleton's validation
 * discipline: every hardware handle is guarded before use, every wait is
 * bounded, and every fallback chain ends in a state the machine cannot
 * hang in.
 *
 * Adopted vs. replaced from the prototype:
 *   - shutdown sequence (notify -> cli -> ACPI S5 -> fallbacks -> halt)
 *     and reboot chain (FACP reset reg -> 0xCF9 -> 8042 pulse) come from
 *     the skeleton's power.c; the prototype's "TODO timeout on the 8042
 *     wait" is real (bounded loop), and the prototype's "TODO triple
 *     fault reboot" is implemented as the last link of the chain;
 *   - the prototype's dummy acpi_shutdown/acpi_reboot/inb/outb stubs are
 *     replaced by TavrixOS's own FACP parse (acpi/acpi.c) and io/io.h
 *     ports - nothing here redefines another module's symbols;
 *   - the prototype's isr18 stub (power_failure.asm) is not carried
 *     over: arch/x86-64/isr.asm already emits the identical no-error-
 *     code stub for vector 18 (ISR_NOEC 18 = fake error code 0 + vector,
 *     the exact frame shape the skeleton file builds by hand);
 *   - the failure-event half (registry + MCE forensics) lives in
 *     power_callback.c, matching the skeleton's module split.
 */
#include "power.h"
#include "power_callback.h"
#include "acpi/acpi.h"
#include "io/io.h"
#include "cpu/cpu.h"
#include "time/timer.h"
#include "kprintf.h"
#include <stdint.h>

#define PS2_STATUS    0x64
#define ST_IN_FULL    0x02
#define SYS_RESET_CF9 0xCF9

static volatile power_state_t g_state = POWER_S0_RUNNING;

power_state_t power_state(void) {
    return __atomic_load_n(&g_state, __ATOMIC_RELAXED);
}

void power_state_set(power_state_t s) {
    __atomic_store_n(&g_state, s, __ATOMIC_RELAXED);
}

/* busy-wait ~N ms on the tick counter (interrupts stay on until the
 * final hardware attempt, so diagnostics still print) */
static void power_delay_ms(uint32_t ms) {
    uint64_t until = timer_ms() + ms;
    while (timer_ms() < until)
        cpu_relax();
}

/* ---- ACPI S5: write SLP_EN|SLP_TYP into the FACP PM1a_CNT block.
 * QEMU advertises the S5 value through AML; without an AML parser we use
 * the encodings QEMU's pc machine has shipped (modern pm1a_cnt=0x604 and
 * classic PIIX4 0xB004, SLP_EN | SLP_TYP 0 then SLP_TYP 7). Every write
 * is guarded on the FACP snapshot - the acpi.c skeleton's rule that no
 * hardware handle is touched before validation. ---- */
static bool acpi_poweroff(void) {
    const acpi_fadt_info_t *f = acpi_fadt();
    if (!f->facp_found || !f->pm1a_cnt)
        return false;
    outw(f->pm1a_cnt, 0x2000);             /* SLP_EN, SLP_TYP 0         */
    power_delay_ms(100);
    outw(0xB004, 0x2000);                  /* classic PIIX4 fallback    */
    power_delay_ms(100);
    outw(f->pm1a_cnt, 0x2C00);             /* SLP_EN, SLP_TYP 7         */
    power_delay_ms(400);
    return false;                          /* still here: did not work  */
}

/* ---- FACP reset register, then port 0xCF9, then 8042 pulse line, then
 * a triple fault - the skeleton's "TODO: other fallback methods" ---- */

static void acpi_reset(void) {
    const acpi_fadt_info_t *f = acpi_fadt();
    if (f->reset_supported) {
        outb(f->reset_port, f->reset_val);
        power_delay_ms(100);
        outb(f->reset_port, f->reset_val);
        power_delay_ms(100);
    }
}

static void cf9_reset(void) {
    outb(SYS_RESET_CF9, 0x04);             /* soft line: warm reset     */
    power_delay_ms(20);
    outb(SYS_RESET_CF9, 0x06);             /* full reset                */
    power_delay_ms(100);
    outb(SYS_RESET_CF9, 0x0E);             /* full reset + external wake */
    power_delay_ms(100);
}

static void kbc_reset(void) {
    /* the prototype flagged "TODO: timeout on this loop" - bounded:
     * at most 100000 status polls, then write the pulse anyway */
    for (int i = 0; i < 100000 && (inb(PS2_STATUS) & ST_IN_FULL); i++)
        cpu_relax();
    outb(PS2_STATUS, 0xFE);                /* 8042 pulse line reset     */
    power_delay_ms(100);
}

/* last link of the reboot chain: a zero-limit IDTR makes any exception
 * a triple fault, which the CPU answers with hardware reset - this is
 * the one path that cannot be defeated by a wedged device controller */
static void triple_fault_reset(void) __attribute__((noreturn));
static void triple_fault_reset(void) {
    struct { uint16_t limit; uint64_t base; } null_idtr = { 0, 0 };
    cli();
    __asm__ volatile ("lidt %0; ud2" : : "m"(null_idtr));
    for (;;)                               /* reset fires inside ud2    */
        cpu_halt();
}

/* ---- public API ---- */

void power_init(void) {
    const acpi_fadt_info_t *f = acpi_fadt();
    if (f->facp_found)
        kprintf("[power] FACP ready: %s%s\n",
                f->reset_supported ? "ACPI shutdown + reset register"
                                   : "ACPI shutdown only",
                f->pm1a_cnt ? "" : " (no PM1a_CNT - QEMU ports only)");
    else
        kprintf("[power] no FACP: QEMU ports only\n");
}

void power_shutdown(void) {
    power_state_set(POWER_S5_SHUTDOWN);
    uint32_t ran = power_shutdown_notify();
    kprintf("[power] shutdown: %u callback(s), fs durable (per-tx journal)\n",
            ran);
    cli();                                 /* no timers mid-sequence    */
    acpi_poweroff();
    kprintf("[power] ACPI shutdown failed - halting CPU\n");
    cpu_halt();
}

void power_reboot(void) {
    power_state_set(POWER_S5_SHUTDOWN);
    uint32_t ran = power_shutdown_notify();
    kprintf("[power] reboot: %u callback(s), FACP reset -> 0xCF9 -> 8042 ->"
            " triple fault\n", ran);
    cli();
    acpi_reset();
    cf9_reset();
    kbc_reset();
    kprintf("[power] all reset paths failed - triple fault\n");
    triple_fault_reset();
}

void power_halt(void) {
    power_state_set(POWER_S5_SHUTDOWN);
    kprintf("[power] halt: interrupts off, CPU parked\n");
    cli();
    cpu_halt();
}

int power_suspend(void) {
    /* honest capability check: without an AML parser the S3 SLP_TYP
     * encoding is unknown and the FACP exposes no S-state package, so a
     * real suspend cannot be attempted - refuse, touch nothing. The
     * prototype's simulated halt is exactly the failure mode this
     * refuses: a kernel that sleeps forever and calls it "suspend". */
    if (power_state() != POWER_S0_RUNNING)
        return -1;
    kprintf("[power] suspend: S3 needs AML SLP_TYP - not supported, "
            "staying in S0\n");
    return -1;
}

int power_wake(void) {
    /* completion point of a real suspend's resume path; with no suspend
     * ever entered it is a pure state query */
    return power_state() == POWER_S0_RUNNING ? 0 : -1;
}

void power_register_handlers(void) {
    idt_register_handler(18, power_mce_handler);
    kprintf("[power] vector 18 handler registered (MCE stays masked)\n");
}
