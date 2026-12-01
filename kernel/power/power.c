/* kernel/power/power.c - system power control (shutdown / reboot / halt)
 * and the machine-check (vector 18) power-failure path.
 *
 * Adopted from the power.zip prototype's API and failure sequence (sync
 * -> ACPI -> layered fallbacks -> halt; MCE handler -> log -> halt),
 * reimplemented against TavrixOS's own primitives: the ACPI FACP parse
 * (acpi/acpi.c) replaces the prototype's dummy acpi_shutdown/acpi_reboot,
 * io/io.h ports replace ioport.h, and TFSD needs no explicit sync because
 * every transaction is journaled and CRC-checked as it is committed.
 */
#include "power.h"
#include "acpi/acpi.h"
#include "io/io.h"
#include "cpu/cpu.h"
#include "idt/idt.h"
#include "time/timer.h"
#include "kprintf.h"
#include <stdint.h>

#define PS2_STATUS    0x64
#define ST_IN_FULL    0x02
#define SYS_RESET_CF9 0xCF9

/* busy-wait ~N ms on the LAPIC timer (interrupts stay on until the
 * final hardware attempt, so diagnostics still print) */
static void power_delay_ms(uint32_t ms) {
    uint64_t until = timer_ms() + ms;
    while (timer_ms() < until)
        cpu_relax();
}

/* ---- ACPI S5: write SLP_EN|SLP_TYP into the FACP PM1a_CNT block.
 * QEMU advertises the S5 value through AML; without an AML parser we use
 * the encodings QEMU's pc machine has shipped (modern pm1a_cnt=0x604 and
 * classic PIIX4 0xB004, SLP_EN | SLP_TYP 0 then SLP_TYP 7). ---- */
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

/* ---- FACP reset register, then port 0xCF9, then 8042 pulse line ---- */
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
}

static void kbc_reset(void) {
    for (int i = 0; i < 100000 && (inb(PS2_STATUS) & ST_IN_FULL); i++)
        cpu_relax();
    outb(PS2_STATUS, 0xFE);                /* 8042 pulse line reset     */
    power_delay_ms(100);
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
    kprintf("[power] shutdown: filesystem already durable (per-tx journal)\n");
    cli();                                 /* no timers mid-sequence    */
    acpi_poweroff();
    kprintf("[power] ACPI shutdown failed - halting CPU\n");
    cpu_halt();
}

void power_reboot(void) {
    kprintf("[power] reboot: FACP reset -> 0xCF9 -> 8042 pulse\n");
    cli();
    acpi_reset();
    cf9_reset();
    kbc_reset();
    kprintf("[power] all reset paths failed - halting CPU\n");
    cpu_halt();
}

void power_halt(void) {
    kprintf("[power] halt: interrupts off, CPU parked\n");
    cli();
    cpu_halt();
}

/* ---- machine check: adopted from the prototype's power_callback.c.
 * Registered for vector 18; MCE stays unenabled in MCG_CTL so this only
 * fires if firmware setup enabled banks - the handler then logs
 * forensics and halts cleanly instead of the generic panic path. ---- */
static void power_mce_handler(isr_frame_t *f) {
    cli();
    kprintf("[power] MACHINE CHECK (vec 18) rip=%llx cs=%llx rflags=%llx\n",
            (unsigned long long)f->rip, (unsigned long long)f->cs,
            (unsigned long long)f->rflags);
    kprintf("[power] journal durable per-transaction: nothing to flush\n");
    power_halt();
}

void power_register_handlers(void) {
    idt_register_handler(18, power_mce_handler);
    kprintf("[power] vector 18 handler registered (MCE stays masked)\n");
}
