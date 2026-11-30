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

#define USER_IMG_LBA     0x18000ull      /* byte 48 MiB                    */
#define ULOAD_SECTORS    32              /* 16 KiB archive cap             */
#define ULOAD_MAGIC      0x41525654u     /* "TVRA" little-endian           */
#define ULOAD_VERSION    2
#define ULOAD_MAX_PROGS  4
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

bool uload_available(void) {
    if (!ata_active() || !ata_read_sectors(USER_IMG_LBA, ULOAD_SECTORS, img))
        return false;
    uload_hdr_t *h = (uload_hdr_t *)img;
    return h->magic == ULOAD_MAGIC && h->version == ULOAD_VERSION &&
           h->count > 0 && h->count <= ULOAD_MAX_PROGS;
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

        uint32_t pages = (e->size + 4095) / 4096;
        for (uint32_t p = 0; p < pages; p++) {
            uint64_t fr = pmm_alloc();
            if (!fr)
                return false;
            if (!vmm_map(e->entry + p * 4096ull, fr,
                         PAGE_PRESENT | PAGE_WRITE | PAGE_USER)) {
                pmm_free(fr);
                return false;
            }
            uint32_t off = e->off_sectors * 512 + p * 4096;
            uint32_t n = e->size - p * 4096;
            if (n > 4096)
                n = 4096;
            memcpy((void *)(uintptr_t)(e->entry + p * 4096ull),
                   img + off, n);
        }
        uint64_t stack_lo = STACK_BASE + i * STACK_STRIDE;
        for (uint32_t p = 0; p < STACK_PAGES; p++) {
            uint64_t fr = pmm_alloc();
            if (!fr)
                return false;
            if (!vmm_map(stack_lo + p * 4096ull, fr,
                         PAGE_PRESENT | PAGE_WRITE | PAGE_USER)) {
                pmm_free(fr);
                return false;
            }
        }

        process_t *pr = process_create(e->name);
        if (!pr)
            return false;
        tcb_t *t = thread_create_user(e->name, e->entry,
                                      stack_lo + STACK_PAGES * 4096ull, 0);
        if (!t) {
            process_kill(pr);
            return false;
        }
        process_attach_thread(pr, t);
        thread_launch(t);
        kprintf("[user] %s: %u B loaded at %p (entry %p), ring-3 task started\n",
                e->name, (unsigned)e->size,
                (void *)(uintptr_t)e->entry, (void *)(uintptr_t)e->entry);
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
