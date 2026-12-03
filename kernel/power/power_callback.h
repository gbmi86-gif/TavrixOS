/* kernel/power/power_callback.h - power event callbacks + the machine
 * check failure path. Rebuilt 0.20.3 from the power.zip skeleton's
 * power_callback module: the prototype's dro_call_on_power_failure +
 * journaling_commit pair becomes a general registry any subsystem can
 * join (block devices, filesystems, drivers), and the prototype's
 * unimplemented MCE MSR analysis TODO is now real code (MCG_CAP bank
 * walk via cpu_rdmsr). */
#ifndef TAVRIX_POWER_CALLBACK_H
#define TAVRIX_POWER_CALLBACK_H

#include <stdint.h>
#include <stdbool.h>
#include "idt/idt.h"

/* a power event callback: called with interrupts ON from a thread
 * context for shutdown events; from the machine check handler (IRQ
 * context, interrupts OFF) for failure events - keep both paths free
 * of sleeps, blocking I/O waits or scheduler calls */
typedef void (*power_cb_fn)(void *arg);

/* register a callback; the same fn+arg pair is rejected (idempotent),
 * NULL is rejected. Returns true when the callback is in the table. */
bool power_on_shutdown(power_cb_fn fn, void *arg);
bool power_on_failure(power_cb_fn fn, void *arg);

/* remove a previously registered pair; true when a slot was freed */
bool power_cb_unregister(bool failure_table, power_cb_fn fn, void *arg);

/* dispatch helpers: return how many callbacks ran. shutdown_notify is
 * the pre-hardware step of power_shutdown/power_reboot; failure_notify
 * runs inside the machine check handler right after the MSR forensics */
uint32_t power_shutdown_notify(void);
uint32_t power_failure_notify(void);

/* vector 18 handler: cli -> frame log -> MCG_CAP/MCi_STATUS bank walk ->
 * failure callbacks -> halt. Never returns. */
void power_mce_handler(isr_frame_t *f);

/* non-destructive selftest of the registry + state machine + MSR read;
 * leaves the registries exactly as it found them */
bool power_selftest(void);

#endif /* TAVRIX_POWER_CALLBACK_H */
