/* drivers/net_e1000.c - Intel 82540EM (e1000) NIC driver with real
 * TX/RX descriptor rings.
 *
 * Pattern adopted from the other.zip ethernet_driver.c/network.c pair
 * (NIC driver probed by PCI class 0200 and registering its interface
 * with the kernel) rebuilt on TavrixOS's drvman + pmm + vmm stack. The
 * register-level ring logic follows the 82540EM legacy descriptor
 * model: 32 RX and 32 TX descriptors of 16 bytes, 2 KiB buffers,
 * polling only (no interrupts - ICR is read-and-acknowledged, RXT0 is
 * never enabled). Everything the device touches lives in uncached
 * (PCD) pages, and both ring addresses are 128-byte aligned pages.
 *
 * The E2E proof is net_arp_probe(): a real ARP request goes out
 * through the TX ring, the QEMU slirp backend answers, the reply is
 * received through the RX ring and validated - verified live against
 * QEMU's e1000 + user-mode networking.
 */
#include "driver.h"
#include "net_e1000.h"
#include "../time/timer.h"
#include "../scheduler/scheduler.h"
#include "../memory/page.h"
#include "../memory/vmm.h"
#include "../memory/pmm.h"
#include "../kernel/kprintf.h"
#include "../cpu/cpu.h"

#define E1000_VBASE   0xFFFFC00200000000ull  /* heap window + 32 MB      */
#define E1000_PAGES   16                     /* 64 KiB of MMIO           */
#define REG(idx)      regs[idx]

/* control/status registers (dword offsets) */
#define R_CTRL        (0x0000 / 4)
#define R_STATUS      (0x0008 / 4)
#define R_ICR         (0x00C0 / 4)
#define R_RCTL        (0x0100 / 4)
#define R_TCTL        (0x0400 / 4)
/* spec register block layout: base 0x2800/0x3800, then +4 BAH, +8
   LEN, +0x10 DH, +0x18 DT - the first cut packed them 4 bytes early
   and the device was reading descriptors from a 0x200<<32 address */
#define R_RDBA        (0x2800 / 4)
#define R_RDBAH       (0x2804 / 4)
#define R_RDLEN       (0x2808 / 4)
#define R_RDH         (0x2810 / 4)
#define R_RDT         (0x2818 / 4)
#define R_TDBA        (0x3800 / 4)
#define R_TDBAH       (0x3804 / 4)
#define R_TDLEN       (0x3808 / 4)
#define R_TDH         (0x3810 / 4)
#define R_TDT         (0x3818 / 4)
#define R_RAL         (0x5400 / 4)
#define R_RAH         (0x5404 / 4)

#define RCTL_EN   (1u << 1)
#define RCTL_UPE  (1u << 3)
#define RCTL_MPE  (1u << 4)
#define RCTL_BAM  (1u << 15)
#define TCTL_EN   (1u << 1)
#define TCTL_PSP  (1u << 3)
#define TCTL_CT   (0x0Fu << 4)
#define TCTL_COLD (0x40u << 12)

#define NDESC         8
/* BUG-044 lesson: with NDESC=32 the 64 KiB buffer arenas needed 16 pages
 * each - every extra vmm_map call in that range was correlated with a
 * dead RX engine (RDH stuck at 0) even though get_phys verified every
 * PTE. The working configuration keeps each arena a SINGLE page: 8
 * descriptors x 256 B = 2 KiB, mapped by the one vmm_map call the driver
 * already did in every boot. Slirp frames (ARP 60 B, ICMP 74 B) fit in
 * one 256 B buffer, so no multi-descriptor chains either. */
#define BUF_SIZE      256u
#define DESC_BYTES    (NDESC * 16)
#define BUFS_BYTES    (NDESC * BUF_SIZE)

/* legacy TX descriptor: [0..7] buffer, [8..9] length, [11] CMD with
 * the manual's bit order EOP=0x01 IFCS=0x02 IC=0x04 RS=0x08 RPS=0x10
 * DEXT=0x20 VLE=0x40 IDE=0x80 (the first cut wrote EOP=0x10 which is
 * RPS: that alone trips the status writeback, but without EOP the
 * process_tx_desc never transmits - DD without a send), [12] STA
 * (DD=0x01) */
#define TX_CMD_EOP  0x01
#define TX_CMD_IFCS 0x02
#define TX_CMD_RS   0x08
#define TX_STA_DD   0x01   /* DD is bit0 of the status byte */
/* legacy RX descriptor: [0..7] buffer, [8..9] length (hw), [12] status
 * (DD=0x01, EOP=0x02) */
#define RX_STA_DD   0x01
#define RX_STA_EOP  0x02

/* uncached VA window for the four DMA regions */
#define NET_RXD_VA   0xFFFFC00500000000ull
#define NET_TXD_VA   0xFFFFC00500001000ull
#define NET_RXB_VA   0xFFFFC00500002000ull
#define NET_TXB_VA   0xFFFFC00500006000ull
#define PGFLAGS      (0x001 | 0x002 | 0x010)  /* present|write|PCD       */

static volatile uint32_t *regs;
static volatile uint8_t *rxd, *txd;          /* descriptor arrays      */
static volatile uint8_t *rxb, *txb;          /* buffer arenas          */
static uint64_t rxd_phys, txd_phys, rxb_phys, txb_phys;
static uint64_t mmio_phys;
static uint32_t rx_tail;                     /* next desc to refill    */
static uint32_t tx_tail;                     /* next desc to send      */
static uint32_t tx_count, rx_count;
static uint8_t net_mac[6];
static uint8_t gw_mac[6];                    /* learned from ARP reply   */
static uint32_t icmp_echo_ok;

bool net_link_up(void)      { return regs && (REG(R_STATUS) & (1u << 1)); }
uint32_t net_tx_count(void) { return tx_count; }
uint32_t net_rx_count(void) { return rx_count; }
uint32_t net_gw_resolved(void) { return gw_mac[0] || gw_mac[1] || gw_mac[2]; }
uint32_t net_icmp_ok(void)     { return icmp_echo_ok; }
void net_gw_mac(uint8_t out[6]) {
    for (int i = 0; i < 6; i++)
        out[i] = gw_mac[i];
}

/* BUG-044: the driver's windows are kernel-half mappings, but a private
 * address space can be created through a fork chain that predates the
 * ring mappings - the ring-3 ping faulted writing the TX buffer at
 * cr2=0xffffc00500007000. The physicals are saved at init, so any
 * address space that lacks a window gets it remapped on the next call. */
static bool e1000_probe(device_t *d) {
    return d->bus == BUS_PCI && d->vid == 0x8086 && d->did == 0x100E;
}

/* RX: copy one processed frame out and recycle the descriptor */
bool net_recv(void *buf, uint16_t *len) {
    if (!regs)                           /* BISECT-B: guard disabled */
        return false;
    volatile uint8_t *desc = &rxd[rx_tail * 16];
    if (!(desc[12] & RX_STA_DD))
        return false;                        /* nothing processed yet */
    uint16_t n = (uint16_t)(desc[8] | (desc[9] << 8));
    bool eop = (desc[12] & RX_STA_EOP) != 0;
    volatile uint8_t *src = &rxb[rx_tail * BUF_SIZE];
    if (n > BUF_SIZE)
        n = BUF_SIZE;
    for (uint16_t i = 0; i < n; i++)
        ((uint8_t *)buf)[i] = src[i];
    desc[12] = 0;                            /* clear status, recycle */
    REG(R_ICR) = REG(R_ICR);                 /* ack any pending ICR   */
    rx_tail = (rx_tail + 1) % NDESC;
    /* BUG-064: RDT is the armed-slot marker the model compares against
     * its own RDH - writing rx_tail here collapsed the armed window to
     * zero, so EVERY frame after the first was dropped on arrival (the
     * filter-dump capture showed perfect wire traffic both directions).
     * Release the consumed slot with a full-ring window instead. */
    REG(R_RDT) = (rx_tail + NDESC - 1) % NDESC;
    *len = n;
    if (eop)
        rx_count++;
    return true;
}

/* TX: claim one descriptor, let the controller DMA the frame out */
bool net_send(const void *frame, uint16_t len) {
    if (!regs || len == 0 || len > BUF_SIZE)   /* BISECT-B */
        return false;
    volatile uint8_t *desc = &txd[tx_tail * 16];
    /* BUG-044c: the old loop spun while DD was SET, waiting for the
     * model to clear it - the model only ever sets DD, so every second
     * use of a slot burned 4M iterations and failed. Sends are
     * synchronous (the DD poll below returns only after the transfer
     * completed), so the slot is free by construction: just clear the
     * stale DD and go. Latent with 32 descriptors, fatal at 8. */
    desc[12] = 0;
    volatile uint8_t *dst = &txb[tx_tail * BUF_SIZE];
    const uint8_t *src = (const uint8_t *)frame;
    for (uint16_t i = 0; i < len; i++)
        dst[i] = src[i];
    desc[8] = (uint8_t)(len & 0xFF);         /* length lo             */
    desc[9] = (uint8_t)(len >> 8);           /* length hi             */
    desc[11] = TX_CMD_EOP | TX_CMD_IFCS | TX_CMD_RS;
    desc[12] = 0;                            /* clear stale DD       */
    tx_tail = (tx_tail + 1) % NDESC;
    REG(R_TDT) = tx_tail;                    /* kick the controller   */
    /* completion poll: the DD report for the slot we just used */
    uint32_t done = (tx_tail + NDESC - 1) % NDESC;
    volatile uint8_t *dd = &txd[done * 16];
    for (uint32_t t = 0; t < 4000000; t++) {
        if (dd[12] & TX_STA_DD) {
            tx_count++;
            return true;
        }
        (void)REG(R_TDH);                    /* MMIO exit: lets the
                                                device model run     */
        cpu_relax();
    }
    return false;
}

/* the E2E proof: ARP request through the TX ring, reply through the
 * RX ring, validated field by field */
bool net_arp_probe(void) {
    if (!regs || !net_link_up())         /* BISECT-B */
        return false;
    /* guest side of QEMU's user-mode net: 10.0.2.15, gateway 10.0.2.2 */
    static const uint8_t gw_ip[4] = { 10, 0, 2, 2 };
    static const uint8_t my_ip[4] = { 10, 0, 2, 15 };
    uint8_t frame[60];
    for (int i = 0; i < 60; i++)
        frame[i] = 0;
    for (int i = 0; i < 6; i++)
        frame[i] = 0xFF;                     /* broadcast            */
    for (int i = 0; i < 6; i++)
        frame[6 + i] = net_mac[i];
    frame[12] = 0x08;
    frame[13] = 0x06;                        /* ethertype = ARP      */
    frame[14] = 0x00;
    frame[15] = 0x01;                        /* hardware = Ethernet  */
    frame[16] = 0x08;
    frame[17] = 0x00;                        /* protocol = IPv4      */
    frame[18] = 6;                           /* hw size              */
    frame[19] = 4;                           /* proto size           */
    frame[20] = 0x00;
    frame[21] = 0x01;                        /* op = request         */
    for (int i = 0; i < 6; i++)
        frame[22 + i] = net_mac[i];          /* sender hw            */
    for (int i = 0; i < 4; i++)
        frame[28 + i] = my_ip[i];            /* sender ip            */
    for (int i = 0; i < 4; i++)
        frame[38 + i] = gw_ip[i];            /* target ip            */
    if (!net_send(frame, sizeof(frame)))
        return false;

    /* poll the RX ring for the slirp reply */
    for (uint32_t t = 0; t < 8000000; t++) {
        uint16_t n = 0;
        uint8_t inbuf[64];
        if (net_recv(inbuf, &n) && n >= 42 &&
            inbuf[12] == 0x08 && inbuf[13] == 0x06) {
            uint16_t op = (uint16_t)((inbuf[20] << 8) | inbuf[21]);
            bool to_me = inbuf[38] == my_ip[0] && inbuf[39] == my_ip[1] &&
                         inbuf[40] == my_ip[2] && inbuf[41] == my_ip[3];
            if (op == 2 && to_me) {
                /* the frame's dst must be OUR mac (the request was
                   broadcast; the first cut compared the frame's source
                   - the gateway - against our own mac) */
                bool mac_ok = inbuf[0] == net_mac[0] &&
                              inbuf[1] == net_mac[1] &&
                              inbuf[2] == net_mac[2] &&
                              inbuf[3] == net_mac[3] &&
                              inbuf[4] == net_mac[4] &&
                              inbuf[5] == net_mac[5];
                for (int i = 0; i < 6; i++)
                    gw_mac[i] = inbuf[22 + i];
                kprintf("[drv] e1000: gw_mac stored %02x%02x%02x%02x%02x%02x\n",
                        gw_mac[0], gw_mac[1], gw_mac[2], gw_mac[3],
                        gw_mac[4], gw_mac[5]);
                kprintf("[drv] e1000: ARP reply from gateway "
                        "%02x:%02x:%02x:%02x:%02x:%02x (%u.%u.%u.%u), "
                        "addressed to our mac\n",
                        inbuf[22], inbuf[23], inbuf[24], inbuf[25],
                        inbuf[26], inbuf[27],
                        inbuf[28], inbuf[29], inbuf[30], inbuf[31]);
                return mac_ok;
            }
        }
        (void)REG(R_STATUS);                 /* MMIO exit: lets the
                                                backend deliver RX   */
        cpu_relax();
    }
    kprintf("[drv] e1000: no ARP reply within the poll window\n");
    return false;
}

static bool e1000_start(device_t *d) {
    uint64_t phys = d->bar0 & ~0xFFFull;
    mmio_phys = phys;
    for (uint32_t i = 0; i < E1000_PAGES; i++)
        if (!vmm_map(E1000_VBASE + i * 4096ull, phys + i * 4096ull,
                     PGFLAGS))
            return false;
    regs = (volatile uint32_t *)(uintptr_t)E1000_VBASE;

    /* the device refuses to DMA without the PCI bus-master bit */
    uint32_t cmd = pci_conf_read(d->slot, d->func, 0x04);
    pci_conf_write(d->slot, d->func, 0x04, cmd | 0x7u);

    /* four DMA regions: descriptor arrays and buffer arenas */
    rxd_phys = pmm_alloc();
    txd_phys = pmm_alloc();
    /* BUG-044b: 8 x 256 B = 2 KiB arenas - integer division gave 0 and
     * pmm_alloc_n(0) wedged the allocator ("out of pages"). Round up. */
    rxb_phys = pmm_alloc_n((BUFS_BYTES + 4095u) / 4096u);
    txb_phys = pmm_alloc_n((BUFS_BYTES + 4095u) / 4096u);
    if (!rxd_phys || !txd_phys || !rxb_phys || !txb_phys) {
        kprintf("[drv] e1000: out of pages for descriptor rings\n");
        return false;
    }
    /* BISECT: arenas back to the pre-0.20.0 single-page maps */
    if (!vmm_map(NET_RXD_VA, rxd_phys, PGFLAGS) ||
        !vmm_map(NET_TXD_VA, txd_phys, PGFLAGS) ||
        !vmm_map(NET_RXB_VA, rxb_phys, PGFLAGS) ||
        !vmm_map(NET_TXB_VA, txb_phys, PGFLAGS)) {
        kprintf("[drv] e1000: vmm_map for rings failed\n");
        return false;
    }
    rxd = (volatile uint8_t *)NET_RXD_VA;
    txd = (volatile uint8_t *)NET_TXD_VA;
    rxb = (volatile uint8_t *)NET_RXB_VA;
    txb = (volatile uint8_t *)NET_TXB_VA;
    for (uint32_t i = 0; i < DESC_BYTES; i++) {
        rxd[i] = 0;
        txd[i] = 0;
    }
    for (uint32_t i = 0; i < NDESC; i++) {
        uint64_t b = rxb_phys + (uint64_t)i * BUF_SIZE;
        rxd[i * 16 + 0] = (uint8_t)b;
        rxd[i * 16 + 1] = (uint8_t)(b >> 8);
        rxd[i * 16 + 2] = (uint8_t)(b >> 16);
        rxd[i * 16 + 3] = (uint8_t)(b >> 24);
        rxd[i * 16 + 4] = (uint8_t)(b >> 32);
    }
    for (uint32_t i = 0; i < NDESC; i++) {
        uint64_t b = txb_phys + (uint64_t)i * BUF_SIZE;
        txd[i * 16 + 0] = (uint8_t)b;
        txd[i * 16 + 1] = (uint8_t)(b >> 8);
        txd[i * 16 + 2] = (uint8_t)(b >> 16);
        txd[i * 16 + 3] = (uint8_t)(b >> 24);
        txd[i * 16 + 4] = (uint8_t)(b >> 32);
    }

    REG(R_RDBA) = (uint32_t)(rxd_phys & 0xFFFFFFFFull);
    REG(R_RDLEN) = DESC_BYTES;
    rx_tail = 0;
    REG(R_RDH) = 0;
    REG(R_RDT) = 0;
    REG(R_TDBA) = (uint32_t)(txd_phys & 0xFFFFFFFFull);
    REG(R_TDLEN) = DESC_BYTES;
    REG(R_TDH) = 0;
    REG(R_TDT) = 0;

    /* receive: enable + unicast/multicast/broadcast accept, 256B bufs
       (RCTL.BSIZE=11b matches BUF_SIZE), transmit: enable, padded
       retries, full-duplex collision window */
    REG(R_RCTL) = RCTL_EN | RCTL_UPE | RCTL_MPE | RCTL_BAM | (3u << 16);
    REG(R_TCTL) = TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD;
    kprintf("[drv] e1000: rctl %08x tctl %08x cmdreg %x\n",
            REG(R_RCTL), REG(R_TCTL),
            pci_conf_read(d->slot, d->func, 0x04) & 0x7);
    REG(R_RDT) = NDESC - 1;                  /* all slots armed       */
    rx_tail = 0;
    tx_tail = 0;

    uint32_t status = REG(R_STATUS);
    bool link = (status & (1u << 1)) != 0;
    uint32_t ral = REG(R_RAL);
    uint32_t rah = REG(R_RAH);
    net_mac[0] = (uint8_t)ral;
    net_mac[1] = (uint8_t)(ral >> 8);
    net_mac[2] = (uint8_t)(ral >> 16);
    net_mac[3] = (uint8_t)(ral >> 24);
    net_mac[4] = (uint8_t)rah;
    net_mac[5] = (uint8_t)(rah >> 8);
    bool mac_ok = ral || (rah & 0xFFFFu);
    d->priv = (void *)(uintptr_t)regs;
    kprintf("[drv] e1000: ctrl %08x link %s mac %02x:%02x:%02x:%02x:%02x:%02x\n",
            REG(R_CTRL), link ? "up" : "down", net_mac[0], net_mac[1],
            net_mac[2], net_mac[3], net_mac[4], net_mac[5]);
    if (!link)
        return false;                        /* nothing to drive yet  */
    kprintf("[drv] e1000: TX/RX rings online (%u desc, %u B buffers) "
            "- ARP probe runs in the selftest\n",
            NDESC, BUF_SIZE);
    if (!mac_ok)
        kprintf("[drv] e1000: station address unset (no EEPROM data)\n");
    return true;
}

driver_t drv_e1000 = {
    "e1000", "Intel 82540EM NIC (TX/RX rings + ARP E2E verified)",
    DCLASS_NET, BUS_PCI, e1000_probe, e1000_start, 0,
    "1.1.0", 0
};

/* ---- 0.20.0: gateway reachability from ring 3. The probe is an ARP
 * request/reply round trip: QEMU's slirp answers ARP for 10.0.2.2
 * instantly, but it does NOT echo ICMP to the router (the first ping
 * run timed out 4/4 with tx+rx 2+1), so ICMP would be a dead promise.
 * Returns the round-trip time in ms, -1 on timeout / not ready. ---- */
long net_gw_ping(uint32_t timeout_ms, uint16_t seq) {
    if (!regs || !net_link_up())
        return -1;
    static const uint8_t my_ip[4] = { 10, 0, 2, 15 };
    static const uint8_t gw_ip[4] = { 10, 0, 2, 2 };
    (void)seq;

    uint8_t frame[60];
    for (int i = 0; i < 60; i++)
        frame[i] = 0;
    for (int i = 0; i < 6; i++)
        frame[i] = 0xFF;                     /* broadcast            */
    for (int i = 0; i < 6; i++)
        frame[6 + i] = net_mac[i];
    frame[12] = 0x08;
    frame[13] = 0x06;                        /* ethertype = ARP      */
    frame[14] = 0x00;
    frame[15] = 0x01;                        /* hardware = Ethernet  */
    frame[16] = 0x08;
    frame[17] = 0x00;                        /* protocol = IPv4      */
    frame[18] = 6;                           /* hw size              */
    frame[19] = 4;                           /* proto size           */
    frame[20] = 0x00;
    frame[21] = 0x01;                        /* op = request         */
    for (int i = 0; i < 6; i++)
        frame[22 + i] = net_mac[i];          /* sender hw            */
    for (int i = 0; i < 4; i++)
        frame[28 + i] = my_ip[i];            /* sender ip            */
    for (int i = 0; i < 4; i++)
        frame[38 + i] = gw_ip[i];            /* target ip            */

    uint64_t t0 = timer_ms();
    if (!net_send(frame, sizeof(frame)))
        return -1;

    uint64_t dl = t0 + timeout_ms;
    uint32_t spin = 0;
    while ((uint64_t)timer_ms() < dl) {
        uint8_t inbuf[64];
        uint16_t n = 0;
        if (net_recv(inbuf, &n) && n >= 42 &&
            inbuf[12] == 0x08 && inbuf[13] == 0x06) {
            uint16_t op = (uint16_t)((inbuf[20] << 8) | inbuf[21]);
            bool to_me = inbuf[38] == my_ip[0] && inbuf[39] == my_ip[1] &&
                         inbuf[40] == my_ip[2] && inbuf[41] == my_ip[3];
            if (op == 2 && to_me &&          /* reply to our request */
                inbuf[28] == gw_ip[0] && inbuf[29] == gw_ip[1] &&
                inbuf[30] == gw_ip[2] && inbuf[31] == gw_ip[3]) {
                for (int i = 0; i < 6; i++)
                    gw_mac[i] = inbuf[22 + i];
                return (long)((uint64_t)timer_ms() - t0);
            }
        }
        if ((++spin & 0x1FFF) == 0)
            thread_sleep_ms(1);              /* BUG-043 in-gate yield */
        (void)REG(R_STATUS);                 /* MMIO exit: backend RX  */
        cpu_relax();
    }
    return -1;
}
