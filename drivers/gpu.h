/* drivers/gpu.h - basic native GPU / display-controller driver.
 *
 * Scope (honest): this is the vendor-neutral first layer every real GPU
 * needs, NOT a modesetting driver for one chip family.
 *   - finds every PCI display controller (class 03h) on ALL buses, not
 *     just bus 0 where integrated GPUs live (discrete cards sit behind
 *     bridges),
 *   - identifies vendor/device, reads revision + subsystem IDs,
 *   - sizes all six BARs correctly (decode disabled while sizing, 64-bit
 *     BARs handled) and classifies them (MMIO / prefetchable / I/O),
 *   - finds which BAR holds the bootloader's linear framebuffer and makes
 *     sure memory decoding is enabled for that adapter,
 *   - hands the framebuffer description to the video layer, which draws
 *     through the BIOS-initialised VBE mode on any GPU.
 * Chip-specific display engines (Intel Gen, AMD DCN, NVIDIA) need vendor
 * documentation and real hardware to verify; they plug in later behind
 * gpu_info_t.family.
 */
#ifndef TAVRIX_DRIVERS_GPU_H
#define TAVRIX_DRIVERS_GPU_H

#include <stdint.h>
#include <stdbool.h>

#define GPU_MAX      4
#define GPU_BARS     6

typedef struct {
    uint64_t base;
    uint64_t size;              /* 0 = BAR not implemented              */
    bool     io;                /* I/O space BAR                        */
    bool     prefetch;
    bool     is64;
} gpu_bar_t;

typedef struct {
    uint8_t  bus, dev, fn;
    uint16_t vid, did;
    uint16_t subvid, subdid;
    uint8_t  rev;
    uint32_t classcode;         /* class<<16 | subclass<<8 | prog-if    */
    gpu_bar_t bar[GPU_BARS];
    int      fb_bar;            /* BAR holding the boot LFB, -1 = none  */
    bool     boot_vga;          /* this adapter drives the boot display */
    const char *vendor;
    const char *family;         /* "virtual", "integrated"/"discrete"…  */
} gpu_info_t;

/* scan + identify (idempotent); returns the number of adapters found */
unsigned           gpu_probe(void);
unsigned           gpu_count(void);
const gpu_info_t  *gpu_get(unsigned i);
const gpu_info_t  *gpu_boot_adapter(void);     /* NULL when unknown     */

/* the generic framebuffer the bootloader set up (VBE LFB) */
bool gpu_boot_fb(uint64_t *phys, uint32_t *w, uint32_t *h, uint32_t *pitch);

#endif /* TAVRIX_DRIVERS_GPU_H */
