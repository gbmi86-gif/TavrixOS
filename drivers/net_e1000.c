/* drivers/net_e1000.c - Intel 82540EM (e1000) NIC driver.
 *
 * PCI memory-BAR device mapped through the vmm; reads the controller
 * status and station address and reports link state. Bring-up
 * milestone: identify + init + status (MAC, link) - descriptor rings
 * and packet I/O are the next step of the net plan.
 */
#include "driver.h"
#include "memory/vmm.h"
#include "memory/page.h"
#include "kernel/kprintf.h"

#define E1000_VBASE   0xFFFFC00200000000ull  /* heap window + 32 MB      */
#define E1000_PAGES   16                     /* 64 KiB of MMIO           */
#define REG(idx)      regs[idx]
#define R_EERD        (0x0014 / 4)
#define R_STATUS      (0x0008 / 4)
#define R_RAL         (0x5400 / 4)
#define R_RAH         (0x5404 / 4)

static volatile uint32_t *regs;

static bool e1000_probe(device_t *d) {
    return d->bus == BUS_PCI && d->vid == 0x8086 && d->did == 0x100E;
}

static bool e1000_start(device_t *d) {
    uint64_t phys = d->bar0 & ~0xFFFull;
    for (uint32_t i = 0; i < E1000_PAGES; i++)
        if (!vmm_map(E1000_VBASE + i * 4096ull, phys + i * 4096ull,
                     PAGE_WRITE))
            return false;
    regs = (volatile uint32_t *)(uintptr_t)E1000_VBASE;

    uint32_t status = REG(R_STATUS);
    bool link = (status & (1u << 1)) != 0;
    uint32_t ral = REG(R_RAL);
    uint32_t rah = REG(R_RAH);
    uint8_t mac[6] = {
        (uint8_t)ral, (uint8_t)(ral >> 8), (uint8_t)(ral >> 16),
        (uint8_t)(ral >> 24), (uint8_t)rah, (uint8_t)(rah >> 8)
    };
    bool mac_ok = ral || (rah & 0xFFFFu);
    d->priv = (void *)(uintptr_t)regs;
    kprintf("[drv] e1000: ctrl %08x link %s mac %02x:%02x:%02x:%02x:%02x:%02x\n",
            REG(0), link ? "up" : "down", mac[0], mac[1], mac[2],
            mac[3], mac[4], mac[5]);
    if (!mac_ok)
        kprintf("[drv] e1000: station address unset (no EEPROM data)\n");
    return true;
}

driver_t drv_e1000 = {
    "e1000", "Intel 82540EM NIC (init/status; rings pending)",
    DCLASS_NET, BUS_PCI, e1000_probe, e1000_start, 0
};
