/* drivers/sata_ahci.h - real AHCI (SATA) controller driver.
 * Pattern adopted from the other.zip prototype's 786-line ahci_driver.c
 * (HBA registers, port command engines, H2D FIS, PRDT DMA tables),
 * rebuilt on TavrixOS's own drvman probe, pmm_alloc_n, vmm_map and
 * blkdev conventions. The legacy ATA PIO disk stays the boot disk;
 * this driver serves any SATA disk it can verify. */
#ifndef TAVRIX_DRIVERS_SATA_AHCI_H
#define TAVRIX_DRIVERS_SATA_AHCI_H

#include <stdint.h>
#include <stdbool.h>

/* initialized with a live, verified disk */
bool     ahci_active(void);
uint32_t ahci_sectors(void);     /* 512B sectors; 0 when absent */
/* <= 8 sectors per call (one 4KB DMA page, chunked by callers) */
bool     ahci_read_sectors(uint32_t lba, uint32_t count, void *buf);
bool     ahci_write_sectors(uint32_t lba, uint32_t count, const void *buf);

#endif /* TAVRIX_DRIVERS_SATA_AHCI_H */
