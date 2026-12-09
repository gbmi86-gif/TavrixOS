/* drivers/driver.h - TavrixOS driver framework.
 *
 * Structure of the drivers/ tree:
 *   drvman.c     driver manager + loader: registry, probe loop, start
 *   devmgr.c     device manager: device table + legacy enumeration
 *   pci.c        PCI config-space bus enumerator
 *   blkdev.c     block device layer (read/write dispatch + stats)
 *   devtree.c    hardware tree dump for the shell (`drivers`)
 *   ata_drv.c    ATA PIO block driver        (fs/ata.c backend)
 *   serial_drv.c COM1 character driver       (io-owned port)
 *   monitor_drv.c VGA text display driver    (io-owned screen)
 *   net_e1000.c  Intel e1000 NIC driver      (PCI MMIO, init/status)
 *   sata_ahci.c  AHCI controller skeleton    (PCI probe, honest stub)
 *   usb_uhci.c   USB controller skeleton     (PCI probe, honest stub)
 *   gpu.c        display controller driver   (all-bus scan, BAR sizing, boot LFB)
 *
 * A driver claims a device via probe(), brings it online via start()
 * and may register itself with the block layer. The device manager
 * owns the device instances; the device tree prints the whole lot.
 */
#ifndef TAVRIX_DRIVERS_DRIVER_H
#define TAVRIX_DRIVERS_DRIVER_H

#include <stdint.h>
#include <stdbool.h>

typedef enum { BUS_LEGACY, BUS_PCI } drv_bus_t;

typedef enum {
    DCLASS_BRIDGE,     /* host / ISA bridge                     */
    DCLASS_STORAGE,    /* disk controllers (IDE/AHCI)           */
    DCLASS_BLOCK,      /* block devices (disks)                 */
    DCLASS_NET,        /* network interfaces                    */
    DCLASS_DISPLAY,    /* consoles / monitors                   */
    DCLASS_CHAR,       /* serial / input character devices      */
    DCLASS_USB,
    DCLASS_OTHER
} drv_class_t;

typedef struct device device_t;
typedef struct driver driver_t;

struct device {
    char        name[16];
    const char *desc;
    drv_bus_t   bus;
    uint8_t     slot, func;        /* PCI location (bus 0)              */
    uint32_t    vid, did;          /* PCI IDs (0 for legacy devices)    */
    uint32_t    classcode;         /* PCI (class<<16|sub<<8|iface)      */
    uint32_t    bar0;              /* base address (MMIO or IO)         */
    uint8_t     irq;
    driver_t   *drv;               /* attached driver, NULL = unclaimed */
    void       *priv;
    bool        active;            /* driver start() succeeded          */
};

struct driver {
    const char *name;
    const char *desc;
    drv_class_t class;
    drv_bus_t   bus;
    bool      (*probe)(device_t *d);   /* claim this device?            */
    bool      (*start)(device_t *d);   /* bring online                  */
    void      (*stop)(device_t *d);
    /* 0.19.0 module manifest (pattern from the 1HrL prototype's
     * driver_loader): every module carries a version and the module
     * names it needs attached before its own start() may claim a
     * device. NULL deps = standalone. */
    const char *mod_ver;
    const char *mod_deps;        /* comma-separated names, NULL = none */
};

/* 0.19.0: module report; emit() receives one line per module */
void drvman_modules_report(void (*emit)(const char *line));

/* ---- driver manager + loader (drvman.c) ---- */
void     drvman_init(void);              /* register builtins + load  */
unsigned drvman_register(driver_t *d);
unsigned drvman_count(void);             /* registered drivers        */
driver_t *drvman_driver_at(unsigned idx); /* indexed registry view     */
unsigned drvman_attached(void);          /* devices with a driver     */

/* ---- device manager (devmgr.c) ---- */
device_t *devmgr_add(const char *name, const char *desc, drv_bus_t bus,
                     uint8_t slot, uint8_t func, uint32_t vid,
                     uint32_t did, uint32_t classcode, uint32_t bar0,
                     uint8_t irq);
void      devmgr_legacy_init(void);    /* isa devices (ata0 iff disk) */
unsigned  devmgr_count(void);
device_t *devmgr_at(unsigned idx);
device_t *devmgr_find(const char *name);
device_t *devmgr_first(drv_class_t c);   /* first active of a class   */
void      devmgr_attach(device_t *d, driver_t *drv);

/* ---- buses ---- */
void pci_scan(void);                     /* pci.c: fills PCI devices  */
uint32_t pci_conf_read(uint8_t slot, uint8_t func, uint8_t off);
void pci_conf_write(uint8_t slot, uint8_t func, uint8_t off, uint32_t val);

/* ---- block device layer (blkdev.c) ---- */
typedef struct {
    bool     (*read)(uint32_t lba, uint32_t n, void *buf);
    bool     (*write)(uint32_t lba, uint32_t n, const void *buf);
    uint32_t nsectors;
} blk_ops_t;

bool     blk_register(device_t *d, const blk_ops_t *ops);
unsigned blk_count(void);
bool     blk_default(uint32_t idx);        /* retarget default device */
const char *blk_name(uint32_t idx);
uint32_t blk_sectors(uint32_t idx);        /* capacity in sectors     */
bool     blk_read(uint32_t lba, uint32_t n, void *buf);       /* default */
bool     blk_write(uint32_t lba, uint32_t n, const void *buf);
bool     blk_read_at(uint32_t idx, uint32_t lba, uint32_t n, void *buf);
bool     blk_write_at(uint32_t idx, uint32_t lba, uint32_t n,
                      const void *buf);
void     blk_stats(uint32_t *reads, uint32_t *writes);   /* default dev */

/* ---- device tree (devtree.c) ---- */
void devtree_dump(void (*emit)(const char *)); /* per-line renderer */

/* builtin drivers */
extern driver_t drv_ata;
extern driver_t drv_serial;
extern driver_t drv_monitor;
extern driver_t drv_e1000;
extern driver_t drv_ahci;
extern driver_t drv_usb;
extern driver_t drv_uvc;
extern driver_t drv_gpu;

#endif /* TAVRIX_DRIVERS_DRIVER_H */
