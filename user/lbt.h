/* user/lbt.h - the LBT (Linker Book Tavrix) loader.
 *
 * LBT is TavrixOS's shared-library format - the counterpart of a
 * Windows .dll or a Linux .so. A .lbt "book" is a linked, freestanding
 * binary bound to its link base (the library district at 0x14000000+)
 * with a named export table and a CRC-32 over the payload:
 *
 *   lbt_hdr_t (40 B): magic 'LBT\0', version, size, base,
 *                     exports_off (from payload start), exports_n,
 *                     crc32, name[12]
 *   payload           `size` bytes of linked code/data
 *   export table      exports_n x lbt_exp_t { offset, name[16] }
 *
 * One loader, both layers (the sync story):
 *   - the KERNEL owns the books: libfmt.lbt is embedded in the kernel
 *     image at build time (user/lbt_embed.h) and validated once at
 *     boot (magic/version/CRC/export table);
 *   - the KERNEL maps a book into any private address space on demand
 *     (lbt_map_into) - user programs ask through SYS_LBT (op 1), so
 *     userland and the system layer share exactly one loader and one
 *     book table.
 */
#ifndef TAVRIX_USER_LBT_H
#define TAVRIX_USER_LBT_H

#include <stdint.h>
#include <stdbool.h>

#define LBT_MAGIC   0x0054424Cu         /* 'LBT\0' little-endian        */
#define LBT_VERSION 1u
#define LBT_MAX_MODS 4u
#define LBT_DISTRICT_BASE 0x14000000ull /* library district             */
#define LBT_STRIDE        0x100000ull
/* district = [BASE, BASE + MAX_MODS*STRIDE) - book idx i lives at
   BASE + i*STRIDE: libfmt.lbt @0x14000000, libpgv.lbt @0x14100000,
   gem32.lbt @0x14200000 (the system icon pack)    */

struct process;                        /* SYS_LBT target (process.h)   */

typedef struct {
    uint32_t magic;                    /* LBT_MAGIC                    */
    uint32_t version;                  /* LBT_VERSION                  */
    uint32_t size;                     /* payload bytes                */
    uint32_t base;                     /* payload link base            */
    uint32_t exports_off;              /* table offset from payload    */
    uint32_t exports_n;
    uint32_t crc32;                    /* CRC-32 of the payload        */
    char     name[12];                 /* "libfmt.lbt"                 */
} lbt_hdr_t;                           /* 40 B, no padding             */

typedef struct {
    uint32_t offset;                   /* from payload start           */
    char     name[16];
} lbt_exp_t;                           /* 20 B, no padding             */

void     lbt_init(void);               /* validate the embedded book   */
unsigned lbt_count(void);
int      lbt_find(const char *name);   /* book index by name, -1 miss  */
uint64_t lbt_base(unsigned idx);
uint64_t lbt_export_addr(unsigned idx, const char *sym); /* 0 on miss */
long     lbt_export_global(const char *sym);  /* -1 on miss           */
bool     lbt_map_into(uint64_t pml4_phys, unsigned idx);
bool     lbt_kernel_map(unsigned idx); /* 0.32.0: map into kernel AS   */
/* SYS_LBT backend - name/sym are KERNEL copies (syscall.c guards the
 * user pointers), op: 1 load-by-name, 2 resolve-symbol, 3 info text  */
long     lbt_syscall(long op, const char *name, const char *sym,
                     void *buf, unsigned long cap, struct process *pr);
void     lbt_report(void (*emit)(const char *));

#endif /* TAVRIX_USER_LBT_H */
