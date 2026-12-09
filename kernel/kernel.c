/* kernel/kernel.c - TavrixOS bootstrap: init order, banner, panic.
 * Init sequence is dependency-ordered: console -> cpu -> gdt/idt/irqs ->
 * pmm -> vmm(+heap) -> slab -> subsystems -> scheduler -> tests.
 */
#include "fs/tdf.h"
#include "kernel.h"
#include "gem/gem.h"
#include "user/exec.h"
#include "user/lbt.h"
#include "kprintf.h"
#include "string.h"
#include "cpu/cpu.h"
#include "gdt/gdt.h"
#include "idt/idt.h"
#include "power/power.h"
#include "time/hpet.h"
#include "time/clock.h"
#include "io/interrupts.h"
#include "io/io.h"
#include "video/video.h"
#include "io/mouse.h"
#include "fs/ata.h"
#include "fs/ramfs.h"
#include "fs/store.h"
#include "drivers/driver.h"
#include "user/syscall.h"
#include "ui/ui.h"
#include "ui/ui_gfx.h"
#include "memory/pmm.h"
#include "memory/page.h"
#include "memory/vmm.h"
#include "memory/heap.h"
#include "memory/slab.h"
#include "time/time.h"
#include "time/timer.h"
#include "threads/threads.h"
#include "scheduler/scheduler.h"
#include "process/process.h"
#include "users/user_accounts.h"
#include "process/session.h"
#include "crypto/crypto.h"
#include "ipc/pmitc.h"
#include "acpi/acpi.h"
#include "apic/apic.h"
#include "smp/smp.h"
#include "kernel/tests.h"

bootinfo_t g_bootinfo;
static bootinfo_memmap_t g_memmap[BOOTINFO_MM_MAX];

uint8_t  kernel_stack[KERNEL_STACK_SIZE] __attribute__((aligned(16)));
uint8_t *kernel_stack_top = kernel_stack + KERNEL_STACK_SIZE - 64;

void kernel_panic(const char *msg) {
    cli();
    serial_init();                   /* panic must reach the serial log */
    kprintf("\n!!! KERNEL PANIC: %s !!!\n", msg);
    console_vga_suppress(false);     /* BUG-046b: a silent black screen reads
                                        as a hang - panic must be visible  */
    vga_fill_all(0x4F);              /* white-on-red stop screen           */
    vga_set_color(0x0F, 0x04);
    kprintf("\n\n  KERNEL PANIC: %s\n\n  system halted - see serial COM1\n",
            msg);
    video_panic_screen(msg);         /* the visible plane is usually graphics */
    for (;;)
        hlt();
}

/* seed text moved to fs/store.c (shared by both backends) */
void kmain(bootinfo_t *bi_phys) {
    /* copy the handoff struct out of low memory before anything else */
    memcpy(&g_bootinfo, bi_phys, sizeof(bootinfo_t));
    if (g_bootinfo.magic != BOOTINFO_MAGIC)
        kernel_panic("bad bootinfo magic");
    uint32_t count = g_bootinfo.memmap_count;
    if (count > BOOTINFO_MM_MAX)
        count = BOOTINFO_MM_MAX;
    memcpy(g_memmap, (void *)(uintptr_t)g_bootinfo.memmap_addr,
           count * sizeof(bootinfo_memmap_t));

    if (g_bootinfo.fb_present)           /* graphics backend (VBE LFB)    */
        ui_gfx_init(g_bootinfo.fb_phys, g_bootinfo.fb_width,
                    g_bootinfo.fb_height, g_bootinfo.fb_pitch);

    console_init();
    /* boot logs stay ON SCREEN (VGA text, or mirrored onto the VBE
       framebuffer) until Gem takes the display - a machine without a
       serial cable must still show where the boot stops. video.c turns
       the suppression on when the graphics canvas goes live. */
    console_vga_suppress(false);
    kprintf("TavrixOS %s (x86-64) modular kernel\n", TAVRIX_VERSION);
    kprintf("[boot] kernel %llu bytes at phys %p, media=%s block=%u\n",
            (unsigned long long)g_bootinfo.kernel_size,
            (void *)(uintptr_t)g_bootinfo.kernel_phys,
            g_bootinfo.media_type == BOOT_MEDIA_CDROM ? "cdrom" : "hdd",
            g_bootinfo.block_size);

    cpu_init();
    kprintf("[cpu] %s family %u model %u cores %u | %s\n",
            cpu_info()->vendor, cpu_info()->family, cpu_info()->model,
            cpu_info()->cores, cpu_features_str());
    uint32_t simd = cpu_enable_simd();     /* BSP core: CR0/CR4/XCR0     */
    bool     nx   = cpu_enable_nx();       /* BSP core: EFER.NXE         */
    if (simd || nx)
        kprintf("[cpu] hw state: simd=%s nxe=%s | %s\n",
                simd == 3 ? "sse+avx" : simd == 1 ? "sse" : "off",
                nx ? "on" : "off", cpu_info()->brand);

    gdt_init();
    idt_init();
    syscall_init();                      /* int 0x80 ring-3 gate (DPL 3) */
    interrupts_init();
    idt_register_handler(SCHED_IPI_VECTOR, sched_ipi_handler);   /* SMP tick */
    kprintf("[gdt] loaded (user segments + TSS ready), [idt] 256 gates, [pic] remapped\n");

    pmm_init(g_memmap, count, g_bootinfo.kernel_phys);
    kprintf("[pmm] %llu/%llu frames free (%llu MB)\n",
            (unsigned long long)pmm_free_frames(),
            (unsigned long long)pmm_total_frames(),
            (unsigned long long)pmm_free_frames() * 4 / 1024);

    vmm_init();
    heap_init();
    slab_init();
    kprintf("[vmm] recursive map + heap %u MB mapped\n",
            (unsigned)(KERNEL_HEAP_SIZE / (1024 * 1024)));

    threads_init();
    process_init();
    session_init();
    group_init();
    pmitc_init();
    crypto_init();
    kprintf("[ipc] pmitc pack/messenger/uuid/track/crc32 ready, [crypto] sha256 sha512 ed25519 ready\n");

    /* firmware tables before anything depends on them; failure is not
       fatal - the legacy PIC path remains fully operational */
    if (acpi_init()) {
        const acpi_madt_info_t *m = acpi_madt();
        kprintf("[acpi] rsdp rev %u, %s root, madt: %u lapic, ioapic gsi-base %u, %u overrides\n",
                m->rsdp_rev, m->root_sig, m->lapic_count,
                m->ioapic_gsi_base, m->iso_count);
    } else {
        kprintf("[acpi] no MADT found - legacy PIC stays in charge\n");
    }
    power_init();                          /* FACP capabilities log     */
    power_register_handlers();             /* vector 18 machine check   */

    time_init();
    hpet_init();                           /* high-res counter (if ACPI HPET) */
    clock_init();                          /* uniform time API (0.18.0) */
    {
        rtc_time_t t;
        time_get(&t);
        char buf[24];
        time_format(time_unix_boot(), buf, sizeof(buf));
        kprintf("[time] RTC %04u-%02u-%02u %02u:%02u:%02u (unix %s)\n",
                t.year, t.month, t.day, t.hour, t.minute, t.second, buf);
    }

    timer_init();
    timer_set_tick_handler(sched_tick);
    kprintf("[timer] PIT at %u Hz\n", TIMER_FREQ_HZ);

    kbd_init();
    mouse_init();
    kprintf("[io] serial COM1 + VGA 80x25 + keyboard IRQ1%s\n",
            mouse_present() ? " + PS/2 mouse IRQ12" : " (no PS/2 mouse)");

    ramfs_init();                        /* unit-test backend stays ready */
    ata_init();                          /* first block device: ATA PIO  */
    kprintf("[fs] ata: %s (%u sectors)\n",
            ata_active() ? "primary master LBA disk" : "no disk",
            ata_sectors());

    drvman_init();                       /* buses, drivers, block layer */

    /* the store mounts from the block layer, so it must wait until the
       drivers have registered their disks (tfsd mounts via blk_* -
       ata0 on this board, ahci0 wherever a controller exists) */
    tdf_select_boot_disk();              /* which disk holds TavrixOS?   */
    store_init();                        /* TavrixFS on disk, ramfs fallback */
    users_init();
    exec_init();                         /* 0.30.0: tosr/taex layers   */
    exec_seed_program_folders();         /* 0.33.1: real .taex copies   */
    lbt_init();                          /* 0.31.0: Linker Book loader */                        /* 0.24.0: account registry -
                                            before the self tests, the
                                            registry test needs the
                                            seeded owner (0.26.0 fix) */
    kprintf("[fs] store: %s, %u entries, %u B used\n",
            store_backend(), store_count(), store_used_bytes());

    /* interrupts on from here: the APIC calibration below measures the PIT
       tick source, and the pre-scheduler self tests sleep on timer_ms().
       sched_tick guards on !current, so IRQ0 firing early is safe. */
    sti();

    /* migrate the tick + keyboard to LAPIC/IOAPIC (needs the PIT running
       for calibration); on failure the PIT/PIC path stays untouched */
    if (apic_init()) {
        const apic_status_t *as = apic_status();
        kprintf("[apic] lapic %p ioapic %p, timer calibrated %u Hz -> periodic %u Hz (gsi %u->vec %u, kbd gsi %u->vec %u, mouse gsi %u->vec %u), pic masked\n",
                (void *)(uintptr_t)as->lapic_paddr,
                (void *)(uintptr_t)as->ioapic_paddr,
                as->lapic_timer_hz, TIMER_FREQ_HZ,
                as->gsi_timer, IRQ_BASE + 0,
                as->gsi_kbd, IRQ_BASE + 1,
                as->gsi_mouse, IRQ_BASE + 12);
        kprintf("[apic] migration verified: ticks now flow through the LAPIC\n");
    } else {
        kprintf("[apic] migration declined - tick stays on PIT/PIC\n");
    }

    /* bring the secondary cores up from the MADT list (INIT/SIPI); they
       enable their LAPIC and park until the SMP scheduler lands */
    if (smp_init()) {
        kprintf("[smp] madt cpus %u (bsp lapic %u), %u AP(s) online + parked\n",
                smp_madt_cpus(), smp_bsp_id(), smp_aps_online());
    } else {
        kprintf("[smp] single-cpu boot\n");
    }

    tests_run_pre_sched();                 /* synchronous self tests */

    sched_init();
    tests_launch();                        /* create scheduler test threads */
    sti();
    kprintf("[sched] fair-share (vruntime/weight) scheduler online\n");
    /* release the parked APs into the fairness queue: each core already
       runs its own LAPIC tick stream and enters sched_ap_enter on the
       next tick (their park stacks are abandoned there) */
    smp_set_ap_hook(sched_ap_enter);
    sched_start();                         /* park the boot context as main */
    /* BUG-066: the APs join from tests_finish() AFTER main's first real
       block - releasing them here could adopt main's virgin boot
       context (see scheduler.c BUG-066) and wedge the whole run queue */

    /* main resumes here whenever the fairness queue picks it again */
    tests_finish();                        /* polls tests, prints verdict */
    kprintf("\nTavrixOS idle - all subsystems alive, waiting on interrupts.\n");
    {   /* diagnostic: per-core IRQ0 delivery under the SMP scheduler.
         * BUG-072: composed into ONE line - multi-call kprintf lines
         * can tear against the other core's output */
        char lb[128];
        int ln = ksprintf(lb, sizeof(lb), "[diag] final irq0/ipi per core:");
        for (uint32_t c = 0; c < 4 && ln < (int)sizeof(lb) - 1; c++)
            ln += ksprintf(lb + ln, sizeof(lb) - (size_t)ln, " %u:%u/%u", c,
                           timer_irq0_count(c), sched_ipi_count(c));
        kprintf("%s\n", lb);
    }
    if (gem_start()) {                    /* Gem: graphical desktop v1 */
        for (;;) {
            sti();
            hlt();
            if (gem_take_welcome_request())
                gem_session_cycle();       /* Log out / Switch user     */
            int ch;
            while ((ch = kbd_getchar()) >= 0)
                if (ch == 0x1B) {          /* ESC: back to text UI      */
                    gem_stop();
                    int p, f, k;
                    tests_results(&p, &f, &k);
                    ui_desktop_show(p, f, k);
                    timer_add_periodic(1000, ui_desktop_tick, NULL);
                    timer_add_periodic(16, ui_mouse_tick, NULL);
                    for (;;) {
                        sti();
                        hlt();
                        int c2;
                        while ((c2 = kbd_getchar()) >= 0)
                            ui_desktop_key((char)c2);
                    }
                }
                else
                    gem_key((char)ch);     /* keys feed the Gem shell   */
        }
    } else {                               /* no dispi: text dashboard  */
        int p, f, k;
        tests_results(&p, &f, &k);
        ui_desktop_show(p, f, k);
        timer_add_periodic(1000, ui_desktop_tick, NULL);  /* live clock    */
        timer_add_periodic(16, ui_mouse_tick, NULL);      /* mouse + drag  */
        for (;;) {
            sti();
            hlt();
            int ch;
            while ((ch = kbd_getchar()) >= 0)
                ui_desktop_key((char)ch);  /* h/s/t desktop commands    */
        }
    }
}
