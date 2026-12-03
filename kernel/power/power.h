/* kernel/power/power.h - power control API, rebuilt 0.20.3 on the
 * power.zip skeleton's API shape (shutdown / reboot / suspend / wake +
 * per-event callback registries + a machine-check failure path) with the
 * acpi.c skeleton's validation discipline: every hardware handle is
 * guarded, every wait bounded, every fallback chain ends somewhere the
 * machine cannot hang in.
 *
 * The terminating calls (shutdown / reboot / halt) never return. The
 * query calls (state / suspend / wake) always return: suspend refuses
 * cleanly instead of faking a sleep, because faking power events is how
 * power code corrupts a running system. */
#ifndef TAVRIX_POWER_H
#define TAVRIX_POWER_H

#include <stdint.h>
#include <stdbool.h>

/* coarse power state, kept for the selftest and forensic logging */
typedef enum {
    POWER_S0_RUNNING = 0,                    /* normal operation         */
    POWER_S5_SHUTDOWN,                       /* shutdown/reboot sequence */
    POWER_FAILURE                            /* machine-check path       */
} power_state_t;

void power_init(void);                     /* snapshot + log FACP caps   */
void power_register_handlers(void);        /* vector 18 (MCE) handler    */

void power_shutdown(void) __attribute__((noreturn)); /* cb -> ACPI S5    */
void power_reboot(void)   __attribute__((noreturn)); /* cb -> FACP ->
                                                         CF9 -> 8042 ->
                                                         triple fault */
void power_halt(void)     __attribute__((noreturn)); /* cli + hlt        */

/* Suspend is a QUERY here, never a fake sleep: without an AML parser the
 * S3 SLP_TYP encoding is unknown, so the call validates support, touches
 * no hardware and reports refusal. wake() is the completion point a real
 * resume path would call; without a suspend it is a state query. */
int  power_suspend(void);                  /* 0 = entered, -1 = refused  */
int  power_wake(void);                     /* 0 = running, -1 = not in S0*/

power_state_t power_state(void);           /* current coarse state       */
void power_state_set(power_state_t s);     /* transition (MCE path,
                                               sequences, selftest)      */

#endif /* TAVRIX_POWER_H */
