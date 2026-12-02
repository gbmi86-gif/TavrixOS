/* user/uload.c - loads the embedded userland programs (ring 3).
 *
 * The image carries a user archive at byte offset 48 MiB (LBA 0x18000
 * on 512-byte media, built by scripts/mkimage.py):
 *   sector 0 : header   - magic "TVRA", version 2, program count
 *   sector 1 : directory - 36-byte entries: name[16], size u32,
 *                          entry VA u64, payload offset (sectors) u32
 *   sector 2+: payloads, one flat binary per program
 * Programs are linked at 0x10000000 + i * 0x100000 by the build; the
 * archive carries the authoritative entry VA. Each program gets a
 * 16 KiB user stack at 0x11000000 + i * 0x100000, its own process
 * and a BSP-pinned ring-3 thread.
 */
#include "uload.h"
#include "../fs/ata.h"
#include "../memory/pmm.h"
#include "../memory/vmm.h"
#include "../memory/page.h"
#include "../process/process.h"
#include "../threads/threads.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"
#include "../video/video.h"

#define USER_IMG_LBA     0x18000ull      /* byte 48 MiB                    */
#define ULOAD_SECTORS    32              /* 16 KiB archive cap             */
#define ULOAD_MAGIC      0x41525654u     /* "TVRA" little-endian           */
#define ULOAD_VERSION    2
#define ULOAD_MAX_PROGS  8
#define STACK_BASE       0x11000000ull
#define STACK_STRIDE     0x100000ull
#define STACK_PAGES      4               /* 16 KiB per program             */

typedef struct {
    uint32_t magic, version, count, reserved;
} uload_hdr_t;                            /* 16 bytes, sector 0 */

/* MUST stay 36 bytes on disk: the u64 field would otherwise force 8-byte
   alignment (sizeof 40) and desynchronize the parser from mkimage.py,
   which writes a dense 36-byte stride - BUG-013 */
typedef struct __attribute__((packed)) {
    char     name[16];
    uint32_t size;
    uint64_t entry;
    uint32_t off_sectors;                 /* from archive start */
    uint32_t reserved;
} uload_ent_t;                            /* 36 bytes, sector 1 */

static uint8_t img[ULOAD_SECTORS * 512];
static bool img_loaded;

bool uload_available(void) {
    /* the archive is immutable once on disk: read it once and keep it
       (BUG-019 - every spawn used to re-read 16 KiB from ATA, racing
       tfsd journal flushes under SMP) */
    if (img_loaded)
        return true;
    if (!ata_active() || !ata_read_sectors(USER_IMG_LBA, ULOAD_SECTORS, img))
        return false;
    uload_hdr_t *h = (uload_hdr_t *)img;
    if (h->magic != ULOAD_MAGIC || h->version != ULOAD_VERSION ||
        h->count == 0 || h->count > ULOAD_MAX_PROGS)
        return false;
    img_loaded = true;
    return true;
}

/* load + launch archive program i (dir entry index) */
static bool uload_spawn_at(uint32_t i) {
    if (!uload_available())
        return false;
    uload_hdr_t *h = (uload_hdr_t *)img;
    if (i >= h->count)
        return false;
    {
        uload_ent_t *e = (uload_ent_t *)(img + 512 + i * sizeof(uload_ent_t));
        if (e->off_sectors >= ULOAD_SECTORS ||
            e->size == 0 || e->size > 15 * 512u ||
            e->off_sectors * 512ull + e->size > sizeof(img))
            return false;
        e->name[15] = 0;                  /* bounded print */

        /* every ring-3 program now runs in a PRIVATE address space:
         * process_create_user hands out an empty-user PML4 and we map
         * payload + stack into it through page_map_into; payload bytes
         * are staged through the kernel copy window (PAGE_COPY_VA) so
         * no CR3 dance is needed */
        process_t *pr = process_create_user(e->name, 0);
        if (!pr)
            return false;
        uint32_t pages = (e->size + 4095) / 4096;
        for (uint32_t p = 0; p < pages; p++) {
            uint64_t fr = pmm_alloc();
            if (!fr)
                return false;
            if (!page_map(PAGE_COPY_VA, fr, PAGE_PRESENT | PAGE_WRITE)) {
                pmm_free(fr);
                return false;
            }
            uint32_t off = e->off_sectors * 512 + p * 4096;
            uint32_t n = e->size - p * 4096;
            if (n > 4096)
                n = 4096;
            memcpy((void *)(uintptr_t)PAGE_COPY_VA, img + off, n);
            page_unmap(PAGE_COPY_VA);
            if (!page_map_into(pr->pml4_phys, e->entry + p * 4096ull, fr,
                               PAGE_PRESENT | PAGE_WRITE | PAGE_USER)) {
                pmm_free(fr);
                return false;
            }
        }
        uint64_t stack_lo = STACK_BASE + i * STACK_STRIDE;
        for (uint32_t p = 0; p < STACK_PAGES; p++) {
            uint64_t fr = pmm_alloc();
            if (!fr)
                return false;
            if (!page_map_into(pr->pml4_phys, stack_lo + p * 4096ull, fr,
                               PAGE_PRESENT | PAGE_WRITE | PAGE_USER)) {
                pmm_free(fr);
                return false;
            }
        }

        tcb_t *t = thread_create_user(e->name, e->entry,
                                      stack_lo + STACK_PAGES * 4096ull, 0);
        if (!t) {
            process_kill(pr);
            return false;
        }
        process_attach_thread(pr, t);
        thread_launch(t);
        kprintf("[user] %s: %u B loaded at %p (entry %p, private AS %x), ring-3 started\n",
                e->name, (unsigned)e->size,
                (void *)(uintptr_t)e->entry, (void *)(uintptr_t)e->entry,
                (unsigned)pr->pml4_phys);
        /* BUG-047: userland bring-up owns the 10-40% splash segment */
        video_boot_splash(12 + 28 * (int)(i + 1) / (int)h->count,
                          "loading OS");
    }
    return true;
}

bool uload_start(void) {
    if (!uload_available())
        return false;
    uload_hdr_t *h = (uload_hdr_t *)img;
    for (uint32_t i = 0; i < h->count; i++)
        if (!uload_spawn_at(i))
            return false;
    return true;
}

bool uload_spawn(const char *name) {
    if (!uload_available())
        return false;
    uload_hdr_t *h = (uload_hdr_t *)img;
    for (uint32_t i = 0; i < h->count; i++) {
        uload_ent_t *e = (uload_ent_t *)(img + 512 + i * sizeof(uload_ent_t));
        if (strncmp(e->name, name, 16) == 0)
            return uload_spawn_at(i);
    }
    return false;                       /* not in the archive */
}
