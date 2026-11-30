/* smp/smp.h - secondary-core bring-up (INIT/SIPI) based on the MADT list */
#ifndef TAVRIX_SMP_SMP_H
#define TAVRIX_SMP_SMP_H

#include <stdint.h>
#include <stdbool.h>

bool     smp_init(void);        /* needs acpi_init + apic_init first   */
uint32_t smp_madt_cpus(void);   /* CPUs advertised by the MADT (incl BSP) */
uint32_t smp_aps_online(void);  /* APs that reached ap_main            */
uint8_t  smp_bsp_id(void);      /* BSP local APIC id                   */
bool     smp_active(void);
uint32_t smp_cpu_index(void);   /* this core's 0-based index (MADT order) */
uint32_t smp_cpu_count(void);   /* BSP + online APs                    */
void     smp_set_ap_hook(void (*fn)(void));  /* what parked APs run next  */
void     smp_ipi_broadcast(void);            /* master: tick IPI to all APs */
void     smp_ipi_broadcast_others(void);     /* wake IPI to every OTHER core */

#endif /* TAVRIX_SMP_SMP_H */
