/* kernel/power/power_callback.c - power event callbacks + the machine
 * check failure path.
 *
 * Rebuilt 0.20.3 from the power.zip skeleton's power_callback module:
 *   - the prototype's dro_call_on_power_failure + journaling_commit
 *     pair becomes a dedup-checked, bounded registry any subsystem can
 *     join (the failure dispatcher replaces the fixed two-call chain);
 *   - the prototype's "analyze the Machine Check error codes (from
 *     MSRs)" TODO is implemented: MCG_CAP bank count, then MCi_STATUS /
 *     MCi_ADDR / MCi_MISC per bank, VAL-bit guarded, bank count clamped;
 *   - the prototype's isr18 assembly stub is NOT carried over: TavrixOS
 *     already emits the identical stub in arch/x86-64/isr.asm
 *     (ISR_NOEC 18 pushes fake error code 0 + vector 18 - the exact
 *     frame shape power_failure.asm builds by hand), so a second isr18
 *     would be a duplicate symbol with no new behaviour.
 */
#include "power_callback.h"
#include "power.h"
#include "cpu/cpu.h"
#include "kernel/string.h"
#include "kprintf.h"
#include "../cpu/spinlock.h"

#define POWER_CB_MAX 8
#define MCG_CAP_MSR  0x179
#define MCI_STATUS_BASE 0x401      /* MCi_STATUS = 0x401 + 4*i         */
#define MCI_ADDR_BASE   0x402      /* MCi_ADDR   = 0x402 + 4*i         */
#define MCI_MISC_BASE   0x403      /* MCi_MISC   = 0x403 + 4*i         */
#define MCE_BANK_MAX    64         /* forensic walk cap (spec allows   */
                                   /* more; log is bounded anyway)     */

typedef struct {
    power_cb_fn fn;
    void       *arg;
    bool        used;
} cb_slot_t;

static cb_slot_t  shut_cbs[POWER_CB_MAX];
static cb_slot_t  fail_cbs[POWER_CB_MAX];
static spinlock_t cb_lock = SPINLOCK_INIT;

/* ---- registry (skeleton pattern: dedupe, bounds, NULL guards) ---- */

static bool cb_register(cb_slot_t *tab, power_cb_fn fn, void *arg) {
    if (!fn)
        return false;
    uint64_t fl = spin_lock_irqsave(&cb_lock);
    for (int i = 0; i < POWER_CB_MAX; i++) {
        if (tab[i].used && tab[i].fn == fn && tab[i].arg == arg) {
            spin_unlock_irqrestore(&cb_lock, fl);
            return false;              /* already registered            */
        }
    }
    for (int i = 0; i < POWER_CB_MAX; i++) {
        if (!tab[i].used) {
            tab[i].fn   = fn;
            tab[i].arg  = arg;
            tab[i].used = true;
            spin_unlock_irqrestore(&cb_lock, fl);
            return true;
        }
    }
    spin_unlock_irqrestore(&cb_lock, fl);
    return false;                      /* table full                    */
}

static bool cb_unregister(cb_slot_t *tab, power_cb_fn fn, void *arg) {
    uint64_t fl = spin_lock_irqsave(&cb_lock);
    for (int i = 0; i < POWER_CB_MAX; i++) {
        if (tab[i].used && tab[i].fn == fn && tab[i].arg == arg) {
            memset(&tab[i], 0, sizeof(tab[i]));
            spin_unlock_irqrestore(&cb_lock, fl);
            return true;
        }
    }
    spin_unlock_irqrestore(&cb_lock, fl);
    return false;
}

static uint32_t cb_dispatch(cb_slot_t *tab) {
    /* snapshot under the lock, run outside it: a callback that
     * registers or unregisters cannot corrupt the walk */
    power_cb_fn fn[POWER_CB_MAX];
    void       *arg[POWER_CB_MAX];
    uint32_t    n = 0;
    uint64_t    fl = spin_lock_irqsave(&cb_lock);
    for (int i = 0; i < POWER_CB_MAX; i++) {
        if (tab[i].used) {
            fn[n]  = tab[i].fn;
            arg[n] = tab[i].arg;
            n++;
        }
    }
    spin_unlock_irqrestore(&cb_lock, fl);
    for (uint32_t i = 0; i < n; i++)
        fn[i](arg[i]);
    return n;
}

bool power_on_shutdown(power_cb_fn fn, void *arg) {
    return cb_register(shut_cbs, fn, arg);
}

bool power_on_failure(power_cb_fn fn, void *arg) {
    return cb_register(fail_cbs, fn, arg);
}

bool power_cb_unregister(bool failure_table, power_cb_fn fn, void *arg) {
    return cb_unregister(failure_table ? fail_cbs : shut_cbs, fn, arg);
}

uint32_t power_shutdown_notify(void) {
    return cb_dispatch(shut_cbs);
}

uint32_t power_failure_notify(void) {
    return cb_dispatch(fail_cbs);
}

/* ---- machine check forensics: the skeleton TODO, implemented ---- */

void power_mce_handler(isr_frame_t *f) {
    cli();
    power_state_set(POWER_FAILURE);
    kprintf("[power] MACHINE CHECK (vec 18) rip=%llx cs=%llx rflags=%llx\n",
            (unsigned long long)f->rip, (unsigned long long)f->cs,
            (unsigned long long)f->rflags);

    /* the bank walk runs only when the cpu actually implements MCA:
     * RDMSR of a missing MSR raises #GP, and #GP inside the machine
     * check handler is exactly the crash it exists to prevent. The
     * kernel keeps MCE masked in MCG_CTL, so on QEMU the walk usually
     * shows zero valid banks - the forensics exist for real iron. */
    if (!cpu_info()->mca) {
        kprintf("[power] MCA absent on this cpu - skipping MSR bank walk\n");
    } else {
        uint64_t cap = cpu_rdmsr(MCG_CAP_MSR);
        uint64_t banks = cap & 0xFF;
        if (banks > MCE_BANK_MAX)
            banks = MCE_BANK_MAX;
        kprintf("[power] MCG_CAP=%llx banks=%llu%s\n",
                (unsigned long long)cap, (unsigned long long)banks,
                (cap & (1ull << 8)) ? " (MCG_CTL present)" : "");
        for (uint64_t i = 0; i < banks; i++) {
            uint64_t status = cpu_rdmsr((uint32_t)(MCI_STATUS_BASE + 4 * i));
            if (!(status & (1ull << 63)))
                continue;                  /* VAL clear: nothing to report  */
            kprintf("[power] MC%llu STATUS=%llx%s\n", (unsigned long long)i,
                    (unsigned long long)status,
                    (status & (1ull << 61)) ? " (UNCORRECTED)" : " (corrected)");
            if (status & (1ull << 11))     /* ADDR-V */
                kprintf("[power] MC%llu ADDR=%llx\n", (unsigned long long)i,
                        (unsigned long long)cpu_rdmsr((uint32_t)(MCI_ADDR_BASE + 4 * i)));
            if (status & (1ull << 12))     /* MISC-V */
                kprintf("[power] MC%llu MISC=%llx\n", (unsigned long long)i,
                        (unsigned long long)cpu_rdmsr((uint32_t)(MCI_MISC_BASE + 4 * i)));
        }
    }

    uint32_t ran = power_failure_notify();
    kprintf("[power] failure callbacks ran: %u\n", ran);
    kprintf("[power] journal durable per-transaction: nothing to flush\n");
    power_halt();
}

/* ---- selftest: registry, state machine, MSR read - all reversible ---- */

static uint32_t st_hits[2];

static void st_cb0(void *arg) { (void)arg; st_hits[0]++; }
static void st_cb1(void *arg) { (void)arg; st_hits[1]++; }

bool power_selftest(void) {
    bool ok = true;
    memset(st_hits, 0, sizeof(st_hits));

    /* 1. state machine: a rolled-back S5 transition restores S0 */
    power_state_t before = power_state();
    ok = ok && before == POWER_S0_RUNNING;
    power_state_set(POWER_S5_SHUTDOWN);
    ok = ok && power_state() == POWER_S5_SHUTDOWN;
    power_state_set(before);
    ok = ok && power_state() == before;

    /* 2. suspend refuses cleanly and touches no state */
    ok = ok && power_suspend() == -1;
    ok = ok && power_state() == before;
    ok = ok && power_wake() == 0;      /* running: wake query is 0      */

    /* 3. registry: register both, dup rejected, NULL rejected, dispatch
     *    counts, unregister restores the table */
    ok = ok && power_on_shutdown(st_cb0, 0);
    ok = ok && power_on_shutdown(st_cb1, 0);
    ok = ok && !power_on_shutdown(st_cb0, 0);      /* duplicate         */
    ok = ok && !power_on_shutdown(0, 0);           /* NULL              */
    ok = ok && power_on_failure(st_cb1, 0);
    ok = ok && power_shutdown_notify() == 2 && st_hits[0] == 1 && st_hits[1] == 1;
    ok = ok && power_failure_notify() == 1 && st_hits[1] == 2;
    ok = ok && power_cb_unregister(false, st_cb0, 0);
    ok = ok && power_cb_unregister(false, st_cb1, 0);
    ok = ok && power_cb_unregister(true, st_cb1, 0);
    ok = ok && power_shutdown_notify() == 0;       /* tables clean again */
    ok = ok && power_failure_notify() == 0;

    /* 4. MCG_CAP must read without fault (only when the cpu implements
     *    MCA) and the bank count has to fit the 255-bank field */
    if (cpu_info()->mca) {
        uint64_t cap = cpu_rdmsr(MCG_CAP_MSR);
        ok = ok && (cap & 0xFF) <= 255;
    }

    return ok;
}
