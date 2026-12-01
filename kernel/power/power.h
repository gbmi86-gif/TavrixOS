/* kernel/power/power.h - power control API.
 * Adopted from the power.zip prototype (shutdown/reboot/failure paths),
 * reshaped for TavrixOS: the calls never return - every path ends in a
 * hardware reset, ACPI poweroff or a parked CPU. */
#ifndef TAVRIX_POWER_H
#define TAVRIX_POWER_H

void power_init(void);                     /* log the FACP capabilities  */
void power_register_handlers(void);        /* vector 18 (MCE) handler    */

void power_shutdown(void) __attribute__((noreturn)); /* ACPI S5 -> halt  */
void power_reboot(void)   __attribute__((noreturn)); /* FACP->CF9->8042  */
void power_halt(void)     __attribute__((noreturn)); /* cli + hlt        */

#endif /* TAVRIX_POWER_H */
