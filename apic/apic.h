/* apic/apic.h - x2APIC-aware LAPIC + IO-APIC driver and the PIC->APIC
 * migration entry point. If anything in the chain is missing or fails
 * verification, the legacy PIC path stays in charge (real hardware may
 * genuinely lack these; QEMU never does).
 */
#ifndef TAVRIX_APIC_APIC_H
#define TAVRIX_APIC_APIC_H

#include <stdint.h>
#include <stdbool.h>

typedef struct {
    bool     active;                /* LAPIC+IOAPIC now own IRQ0/IRQ1      */
    uint64_t lapic_paddr;
    uint64_t ioapic_paddr;
    uint32_t lapic_timer_hz;        /* calibrated frequency                */
    uint32_t gsi_timer;
    uint32_t gsi_kbd;
    uint32_t gsi_mouse;
} apic_status_t;

bool apic_init(void);               /* needs acpi_init + timer_init first  */
const apic_status_t *apic_status(void);
const char *apic_stage_get(void);      /* fault triage: last apic_init step */
bool apic_active(void);
void apic_eoi(void);                /* LAPIC end-of-interrupt              */

/* IPI primitives used by smp/smp.c (INIT/SIPI to the secondary cores)  */
bool    apic_icr_idle(void);        /* true when the ICR is free to send   */
void    apic_send_ipi(uint8_t dest_apic_id, uint32_t icr_low);
void    apic_ap_online(void);       /* runs ON the AP: enable its LAPIC    */
void    apic_ap_timer_start(void);
void    apic_ap_timer_mask(void);  /* runs ON the AP: own periodic timer  */
uint8_t apic_bsp_id(void);          /* BSP local APIC id                   */
uint32_t apic_reg_read(uint32_t reg);   /* diagnostic: raw LAPIC register  */
uint32_t apic_ipi_sends(void);          /* diagnostic: ICR writes issued   */

#endif /* TAVRIX_APIC_APIC_H */
