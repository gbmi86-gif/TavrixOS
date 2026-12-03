/* fs/diskman.h - the Disk Management module (v2.1, 0.20.4).
 *
 * The façade over the per-disk TDF engine: enumerates every block
 * device on the bus, reports disks + partitions, and funnels the
 * create/delete/resize operations through one policy layer. The shell
 * and ring 3 reach it through SYS_PARTCTL; the kernel selftest drives
 * it directly. */
#ifndef TAVRIX_FS_DISKMAN_H
#define TAVRIX_FS_DISKMAN_H

#include <stdint.h>
#include <stdbool.h>
#include "tdf.h"

bool     diskman_scan(void);            /* probe every blk device      */
unsigned diskman_count(void);           /* disks on the bus            */
const char *diskman_name(unsigned dev); /* blk device name             */
uint32_t diskman_lbas(unsigned dev);    /* capacity in LBAs            */
bool     diskman_has_tdf(unsigned dev); /* valid TDF header            */
unsigned diskman_part_count(unsigned dev);
const tdf_part_t *diskman_part(unsigned dev, unsigned i);
const char *diskman_type_name(uint32_t type);   /* boot/krnl/uarc/...  */

/* operations (all validate the protection policy, see tdf.c) */
bool     diskman_create(unsigned dev, const char *label,
                        uint32_t size_lbas);
bool     diskman_delete(unsigned dev, const char *label);
bool     diskman_resize(unsigned dev, const char *label,
                        uint32_t size_lbas);

/* full dump into the kernel log (selftest + boot diagnostics) */
void     diskman_report(void);
#endif /* TAVRIX_FS_DISKMAN_H */
