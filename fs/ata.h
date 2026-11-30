/* fs/ata.h - ATA PIO disk driver (primary master, LBA28, polling) */
#ifndef TAVRIX_FS_ATA_H
#define TAVRIX_FS_ATA_H

#include <stdint.h>
#include <stdbool.h>

/* IDENTIFY the primary master; true when an LBA-capable ATA disk answers */
bool ata_init(void);
bool ata_active(void);
uint32_t ata_sectors(void);       /* 512B sectors; 0 when absent          */
/* count <= 64 per call (chunked internally); polling, IRQ-free */
bool ata_read_sectors(uint32_t lba, uint32_t count, void *buf);
bool ata_write_sectors(uint32_t lba, uint32_t count, const void *buf);
void ata_flush_cache(void);

#endif /* TAVRIX_FS_ATA_H */
