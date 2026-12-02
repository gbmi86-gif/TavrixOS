/* drivers/net_e1000.h - Intel 82540EM (e1000) NIC driver with real
 * TX/RX descriptor rings. Pattern adopted from the other.zip
 * ethernet_driver.c/network.c pair (PCI class 0200 probe, NIC driver
 * registering its interface with the kernel) rebuilt on TavrixOS's
 * drvman + pmm + vmm conventions; the register-level ring logic
 * follows the 82540EM legacy descriptor model and was verified
 * against QEMU's e1000 device model. Polling only - no interrupts. */
#ifndef TAVRIX_DRIVERS_NET_E1000_H
#define TAVRIX_DRIVERS_NET_E1000_H

#include <stdint.h>
#include <stdbool.h>

bool     net_link_up(void);
bool     net_send(const void *frame, uint16_t len);
bool     net_recv(void *buf, uint16_t *len);   /* non-blocking, one frame */
uint32_t net_tx_count(void);
uint32_t net_rx_count(void);
/* E2E: broadcast an ARP request for the slirp gateway 10.0.2.2 and
 * verify the reply - needs a live NIC with a working backend */
bool     net_arp_probe(void);
/* 0.20.0 ring-3 reachability: gateway MAC from the ARP replies, and one
 * ARP request/reply round trip to 10.0.2.2 (rtt ms; -1 timeout). The
 * probe is ARP, not ICMP echo - slirp answers ARP for the router but
 * drops ICMP to it, and an unfalsifiable demo is worth nothing. */
void     net_gw_mac(uint8_t out[6]);
uint32_t net_gw_resolved(void);
long     net_gw_ping(uint32_t timeout_ms, uint16_t seq);

#endif /* TAVRIX_DRIVERS_NET_E1000_H */
