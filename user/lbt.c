/* user/lbt.c - the LBT loader: one book table, both layers.
 *
 * The kernel validates the embedded book once at boot, then serves it
 * to whoever asks: the task manager/boot report print the table
 * (kernel side), and ring-3 programs pull it into their own private
 * address space through SYS_LBT (user side). Mapping uses the same
 * copy-window dance as the ring-3 program loader, so the book's pages
 * are private per process - two programs loading libfmt each get
 * their own physical copies of the data pages (the book is linked
 * -fno-pic, position-fixed at its recorded base).
 */
#include "lbt.h"
#include "lbt_embed.h"
#include "../crypto/crc32.h"
#include "../memory/pmm.h"
#include "../memory/page.h"
#include "../process/process.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"
#include "../scheduler/scheduler.h"

typedef struct {
    bool        ok;
    const unsigned char *blob;     /* container start (kernel image) */
    uint32_t    size, base, exports_off, exports_n;
    char        name[12];
} lbt_mod_t;

static lbt_mod_t g_mods[LBT_MAX_MODS];
static unsigned  g_modn;

/* find an export in book idx: 0 on miss (0 is never a valid text
 * address in the district - every payload starts with code) */
uint64_t lbt_export_addr(unsigned idx, const char *sym) {
    if (idx >= g_modn || !g_mods[idx].ok || !sym)
        return 0;
    const uint8_t *blob = g_mods[idx].blob;
    const lbt_exp_t *tab = (const lbt_exp_t *)
        (blob + sizeof(lbt_hdr_t) + g_mods[idx].exports_off);
    for (uint32_t i = 0; i < g_mods[idx].exports_n; i++) {
        char nm[17];
        unsigned k = 0;
        for (; k < 16; k++)
            nm[k] = tab[i].name[k];
        nm[16] = 0;
        if (!strncmp(nm, sym, 16))
            return (uint64_t)g_mods[idx].base + tab[i].offset;
    }
    return 0;
}

long lbt_export_global(const char *sym) {
    for (unsigned i = 0; i < g_modn; i++) {
        uint64_t a = lbt_export_addr(i, sym);
        if (a)
            return (long)a;
    }
    return -1;
}

unsigned lbt_count(void) { return g_modn; }

int lbt_find(const char *name) {
    if (!name)
        return -1;
    for (unsigned i = 0; i < g_modn; i++)
        if (g_mods[i].ok && !strncmp(g_mods[i].name, name,
                                     sizeof(g_mods[i].name)))
            return (int)i;
    return -1;
}

uint64_t lbt_base(unsigned idx) {
    return idx < g_modn && g_mods[idx].ok ? g_mods[idx].base : 0;
}

/* map book idx into a target address space: page-by-page through the
 * copy window (BUG-024/BUG-066 rules - window lock held, interrupts
 * off, one page at a time) */
bool lbt_map_into(uint64_t pml4_phys, unsigned idx) {
    if (idx >= g_modn || !g_mods[idx].ok)
        return false;
    const lbt_mod_t *m = &g_mods[idx];
    uint32_t pages = (m->size + 4095) / 4096;
    for (uint32_t p = 0; p < pages; p++) {
        uint64_t fr = pmm_alloc();
        if (!fr)
            return false;
        uint64_t wl = spin_lock_irqsave(&page_window_lock);
        if (!page_map(PAGE_COPY_VA, fr, PAGE_PRESENT | PAGE_WRITE)) {
            spin_unlock_irqrestore(&page_window_lock, wl);
            pmm_free(fr);
            return false;
        }
        uint32_t n = m->size > p * 4096 ? m->size - p * 4096 : 0;
        if (n > 4096)
            n = 4096;
        uint8_t *w = (uint8_t *)(uintptr_t)PAGE_COPY_VA;
        if (n)
            memcpy(w, m->blob + sizeof(lbt_hdr_t) + p * 4096, n);
        for (uint32_t z = n; z < 4096; z++)
            w[z] = 0;
        page_unmap(PAGE_COPY_VA);
        spin_unlock_irqrestore(&page_window_lock, wl);
        if (!page_map_into(pml4_phys,
                           (uint64_t)m->base + p * 4096ull, fr,
                           PAGE_PRESENT | PAGE_USER)) {
            pmm_free(fr);
            return false;
        }
    }
    return true;
}

void lbt_init(void) {
    /* 0.32.0: the embedded book table - every blob is validated the
       same way (magic, version, size, CRC-32, link-base window,
       export table in range) and registered under its own index */
    for (unsigned i = 0; i < LBT_BLOB_COUNT; i++) {
        const unsigned char *blob = lbt_blobs[i].data;
        long blen = (long)lbt_blobs[i].len;
        if (blen < (long)sizeof(lbt_hdr_t)) {
            kprintf("[lbt] book %u too small - skipped\n", i);
            continue;
        }
        const lbt_hdr_t *h = (const lbt_hdr_t *)blob;
        if (h->magic != LBT_MAGIC || h->version != LBT_VERSION) {
            kprintf("[lbt] book %u bad magic/version - skipped\n", i);
            continue;
        }
        if (h->size == 0 || h->size > 65536 ||
            h->size + sizeof(lbt_hdr_t) > (uint64_t)blen)
            continue;
        if (crc32(blob + sizeof(lbt_hdr_t), h->size) != h->crc32) {
            kprintf("[lbt] '%s': CRC mismatch - book refused\n",
                    h->name);
            continue;
        }
        if (h->base < LBT_DISTRICT_BASE ||
            h->base + h->size >
                LBT_DISTRICT_BASE + (uint64_t)LBT_MAX_MODS * LBT_STRIDE)
            continue;
        if (h->exports_off + (uint64_t)h->exports_n * sizeof(lbt_exp_t) >
            (uint64_t)blen - sizeof(lbt_hdr_t))
            continue;
        if (g_modn >= LBT_MAX_MODS)
            break;
        lbt_mod_t *m = &g_mods[g_modn++];
        m->ok = true;
        m->blob = blob;
        for (unsigned k = 0; k < sizeof(m->name); k++)
            m->name[k] = h->name[k];
        m->name[sizeof(m->name) - 1] = 0;
        m->size = h->size;
        m->base = h->base;
        m->exports_off = h->exports_off;
        m->exports_n = h->exports_n;
        kprintf("[lbt] '%s': %u B at %x, %u export(s), crc ok - "
                "kernel book ready\n", m->name, (unsigned)m->size,
                (unsigned)m->base, (unsigned)m->exports_n);
    }
}

/* 0.32.0: map a book into the KERNEL address space (the boot AS every
   kernel thread runs in) - gem renders desktop icons through the very
   same loader ring 3 uses via SYS_LBT. Idempotent. */
bool lbt_kernel_map(unsigned idx) {
    static bool mapped[LBT_MAX_MODS];  /* per book: several books share
                                          the kernel address space     */
    if (idx >= g_modn || !g_mods[idx].ok)
        return false;
    if (mapped[idx])
        return true;
    if (!lbt_map_into(page_current_pml4(), idx))
        return false;
    mapped[idx] = true;
    kprintf("[lbt] kernel space: '%s' mapped at %x (cr3 %llx)\n",
            g_mods[idx].name, (unsigned)g_mods[idx].base,
            (unsigned long long)page_current_pml4());
    return true;
}

/* SYS_LBT backend - pointers arrive as KERNEL copies made by
 * syscall.c's guarded helpers; nothing here trusts ring 3 directly */
long lbt_syscall(long op, const char *name, const char *sym,
                 void *buf, unsigned long cap, struct process *pr) {
    if (op == 1) {                     /* load a book into this AS     */
        if (!pr || !pr->user_as || !name)
            return -1;
        int idx = lbt_find(name);
        if (idx < 0)
            return -1;
        uint32_t bit = 1u << idx;
        if (pr->lbt_map_mask & bit)
            return (long)lbt_base((unsigned)idx);   /* already synced */
        if (!lbt_map_into(pr->pml4_phys, (unsigned)idx))
            return -1;
        pr->lbt_map_mask |= bit;
        kprintf("[lbt] '%s' mapped into pid %llu at %x (SYS_LBT)\n",
                name, (unsigned long long)pr->id,
                (unsigned)lbt_base((unsigned)idx));
        return (long)lbt_base((unsigned)idx);
    }
    if (op == 2)                       /* resolve an export            */
        return lbt_export_global(sym);
    if (op == 3) {                     /* info text, one line per book */
        if (!buf || !cap || cap > 1024)
            return -1;
        char *w = (char *)buf;
        unsigned long o = 0;
        for (unsigned i = 0; i < g_modn; i++) {
            if (!g_mods[i].ok)
                continue;
            int n = ksprintf(w + o, cap - o, "%s %u export(s)\n",
                             g_mods[i].name, (unsigned)g_mods[i].exports_n);
            if (n <= 0 || o + (unsigned long)n >= cap)
                break;
            o += (unsigned long)n;
        }
        return (long)g_modn;
    }
    return -1;
}

void lbt_report(void (*emit)(const char *)) {
    char line[96];
    if (!emit)
        return;
    ksprintf(line, sizeof(line), "lbt: %u book(s) resident", g_modn);
    emit(line);
    for (unsigned i = 0; i < g_modn; i++) {
        if (!g_mods[i].ok)
            continue;
        ksprintf(line, sizeof(line), "  %-12s %u B at %x, %u export(s)",
                 g_mods[i].name, (unsigned)g_mods[i].size,
                 (unsigned)g_mods[i].base, (unsigned)g_mods[i].exports_n);
        emit(line);
    }
}
