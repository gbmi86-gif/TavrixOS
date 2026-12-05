/* user/exec.c - the exec subsystem: program naming, the .tosr
 * registry and the .taex container loader/installer.
 *
 * The layers are named so the distinction is visible everywhere (task
 * manager, boot report, shell):
 *   - .tosr programs are the system layer: they live with the kernel
 *     and never appear in a user workspace (gem.tosr, tmr.tosr,
 *     exec.tosr).
 *   - .taex programs are user-space applications: a container file
 *     (header + payload) is validated - magic, version, sane size,
 *     CRC-32 of the payload, a link base inside the user region - and
 *     only then installed into a slot; running it maps the payload at
 *     its own link base in a fresh private address space (uload_exec_buf)
 *     and starts it at ring 3. Nothing is executed straight from the
 *     file bytes.
 */
#include "exec.h"
#include "lbt.h"
#include "uload.h"
#include "../crypto/crc32.h"
#include "../kernel/kprintf.h"
#include "../kernel/string.h"
#include "../fs/store.h"

/* ---- .tosr: system-layer program registry ---- */
typedef struct {
    char        name[16];
    const char *desc;
    const char *state;
} tosr_ent_t;
static tosr_ent_t tosr_tab[8];
static unsigned   tosr_n;

void exec_tosr_register(const char *name, const char *desc) {
    if (!name || tosr_n >= sizeof(tosr_tab) / sizeof(tosr_tab[0]))
        return;
    tosr_ent_t *e = &tosr_tab[tosr_n++];
    unsigned k = 0;
    for (; name[k] && k < sizeof(e->name) - 1; k++)
        e->name[k] = name[k];
    e->name[k] = 0;
    e->desc = desc;
    e->state = "resident";
}

void exec_tosr_set_state(const char *name, const char *state) {
    if (!name || !state)
        return;
    for (unsigned i = 0; i < tosr_n; i++)
        if (!strcmp(tosr_tab[i].name, name))
            tosr_tab[i].state = state;
}

unsigned exec_tosr_count(void) { return tosr_n; }

void exec_tosr_report(void (*emit)(const char *)) {
    char line[96];
    if (!emit)
        return;
    ksprintf(line, sizeof(line), "tosr: %u system program(s)", tosr_n);
    emit(line);
    for (unsigned i = 0; i < tosr_n; i++) {
        ksprintf(line, sizeof(line), "  %-10s %-32s [%s]",
                 tosr_tab[i].name, tosr_tab[i].desc, tosr_tab[i].state);
        emit(line);
    }
}

/* ---- .taex: installed user programs ---- */
typedef struct {
    bool     used;
    char     name[16];                 /* container file name key       */
    uint32_t size;                     /* payload bytes                 */
    uint32_t base;                     /* payload link base             */
    char     proc[16];                 /* process name from the header  */
    char     manifest[448];            /* optional manifest text        */
    char     libs[4][16];              /* manifest-declared books       */
    unsigned nlibs;
    uint8_t  payload[TAEX_MAX_PAYLOAD];
} taex_app_t;
static taex_app_t taex_app[TAEX_MAX_APPS];
static unsigned   taex_n;

/* strchr is not in the freestanding string lib - bounded splitter */
static char *taex_line_split(char *s, char c) {
    for (; *s; s++)
        if (*s == c) {
            *s = 0;
            return s + 1;
        }
    return 0;
}

static bool taex_name_ok(const char *s) {
    if (!s || !s[0])
        return false;
    for (unsigned i = 0; s[i]; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                  c == '_';
        if (!ok || i >= 12)
            return false;
    }
    return true;
}

/* 0.33.1: the C:\program tree gets the REAL containers. Every
 * ring-3 program embedded in USERARC is wrapped in a TAEX container
 * (magic/version/base/crc32 - same bytes the loader installs) and
 * stored under program/<app>/<app>.taex, so the files window shows
 * genuine installed programs, not placeholders. */
static const struct { const char *dir, *prog; } seed_taex[3] = {
    { "program/clock",    "clockdemo" },
    { "program/libapp",   "libdemo"   },
    { "program/icondemo", "icondemo"  },
};

void exec_seed_program_folders(void) {
    static uint8_t img[16384];
    for (unsigned i = 0; i < 3; i++) {
        uint32_t sz = 0;
        uint64_t base = 0;
        const uint8_t *pay =
            uload_program_bytes(seed_taex[i].prog, &sz, &base);
        if (!pay || sz == 0 ||
            sz + sizeof(taex_hdr_t) > sizeof(img)) {
            kprintf("[exec] seed: %s payload missing - skipped\n",
                    seed_taex[i].prog);
            continue;
        }
        (void)store_mkdir(seed_taex[i].dir);   /* false = EEXIST, ok */
        taex_hdr_t *h = (taex_hdr_t *)img;
        h->magic = TAEX_MAGIC;
        h->version = TAEX_VERSION;
        h->size = sz;
        h->base = (uint32_t)base;
        h->crc32 = crc32(pay, sz);
        const char *nm = seed_taex[i].prog;
        unsigned k = 0;
        for (; nm[k] && k < 15; k++)
            h->name[k] = nm[k];
        h->name[k] = 0;
        for (unsigned b = 0; b < sz; b++)
            img[sizeof(taex_hdr_t) + b] = pay[b];
        char path[96];
        size_t o = 0;
        for (; seed_taex[i].dir[o]; o++)
            path[o] = seed_taex[i].dir[o];
        path[o++] = '/';
        for (const char *f = seed_taex[i].prog; *f && o + 1 < sizeof(path); f++, o++)
            path[o] = *f;
        for (const char *e = ".taex"; *e && o + 1 < sizeof(path); e++, o++)
            path[o] = *e;
        path[o] = 0;
        bool ok = store_put(path, img,
                            (uint32_t)(sizeof(taex_hdr_t) + sz));
        kprintf("[exec] seed: %s -> %s (%u B container)\n", path,
                ok ? "ok" : "REFUSED",
                (uint32_t)(sizeof(taex_hdr_t) + sz));
    }
}

bool exec_taex_install(const char *file, const void *buf, uint32_t size) {
    if (!taex_name_ok(file) || !buf || size < sizeof(taex_hdr_t) + 1)
        return false;
    const taex_hdr_t *h = (const taex_hdr_t *)buf;
    if (h->magic != TAEX_MAGIC || h->version != TAEX_VERSION)
        return false;                  /* not a taex container          */
    if (h->size == 0 || h->size > TAEX_MAX_PAYLOAD ||
        h->size + sizeof(taex_hdr_t) > size)
        return false;                  /* size lies about the payload   */
    if (crc32((const uint8_t *)buf + sizeof(taex_hdr_t),
              h->size) != h->crc32)
        return false;                  /* corrupt payload - refuse      */
    if (h->base < 0x10000000u ||
        h->base + h->size > 0x11000000u)
        return false;                  /* link base outside user region */
    for (unsigned i = 0; i < TAEX_MAX_APPS; i++)
        if (taex_app[i].used && !strcmp(taex_app[i].name, file))
            return false;              /* already installed             */
    /* 0.31.0: optional manifest - everything after the payload. Only
       known keys, printable ASCII, and every declared library must be
       a book the kernel already owns (lbt_find) - otherwise refuse.
       Validated BEFORE any slot is taken: a refused container leaves
       no half-filled entry behind (BUG found via the task manager's
       taex listing: count 3 but 4 names shown). */
    char mtext[448];
    unsigned mlen_st = 0, nlibs = 0, has_manifest = 0;
    char libs[4][16];
    uint32_t body_end = (uint32_t)sizeof(taex_hdr_t) + h->size;
    if (size > body_end) {
        uint32_t mlen = size - body_end;
        if (mlen > 448)
            return false;              /* manifest over-long: refuse    */
        char work[449];
        for (uint32_t k = 0; k < mlen; k++) {
            char c = ((const char *)buf)[body_end + k];
            if (c && c != '\n' && (c < 32 || c > 126))
                return false;          /* non-printable manifest        */
            work[k] = c;
        }
        work[mlen] = 0;
        char libs[4][16];
        unsigned nlibs = 0;
        char *save = work;
        for (;;) {
            if (!*save)
                break;                 /* trailing newline: done       */
            char *rest = taex_line_split(save, '\n');
            char *eq = taex_line_split(save, '=');
            if (!eq)
                return false;          /* malformed line                */
            const char *key = save, *val = eq;  /* splitter already
                                                   returned past '='   */
            if (!strcmp(key, "name") || !strcmp(key, "version") ||
                !strcmp(key, "vendor")) {
                if (!val[0])
                    return false;
            } else if (!strcmp(key, "libs")) {
                const char *p2 = val;
                while (*p2 && nlibs < 4) {
                    char one[16];
                    unsigned q = 0;
                    while (*p2 && *p2 != ',') {
                        if (q >= 15)
                            return false;
                        one[q++] = *p2++;
                    }
                    one[q] = 0;
                    if (!one[0])
                        return false;
                    if (lbt_find(one) < 0) {
                        kprintf("[exec] manifest: unknown library "
                                "'%s' - install refused\n", one);
                        return false;
                    }
                    strcpy(libs[nlibs], one);
                    nlibs++;
                    if (*p2 == ',')
                        p2++;
                }
                if (*p2)
                    return false;      /* more than 4 books             */
            } else {
                return false;          /* unknown manifest key          */
            }
            if (!rest)
                break;
            save = rest;
        }
        for (uint32_t k = 0; k < mlen && k < 447; k++)
            mtext[k] = ((const char *)buf)[body_end + k];
        mlen_st = mlen < 447 ? mlen : 447;
        mtext[mlen_st] = 0;
    }

    int slot = -1;
    for (unsigned i = 0; i < TAEX_MAX_APPS; i++)
        if (!taex_app[i].used) { slot = (int)i; break; }
    if (slot < 0)
        return false;                  /* table full                    */
    taex_app_t *a = &taex_app[slot];
    a->used = true;
    unsigned k = 0;
    for (; file[k] && k < sizeof(a->name) - 1; k++)
        a->name[k] = file[k];
    a->name[k] = 0;
    a->size = h->size;
    a->base = h->base;
    for (k = 0; h->name[k] && k < sizeof(a->proc) - 1; k++)
        a->proc[k] = h->name[k];
    a->proc[k] = 0;
    memcpy(a->payload, (const uint8_t *)buf + sizeof(taex_hdr_t),
           h->size);
    a->manifest[0] = 0;
    a->nlibs = 0;
    if (has_manifest) {
        memcpy(a->manifest, mtext, mlen_st + 1);
        a->nlibs = nlibs;
        for (unsigned i = 0; i < nlibs; i++)
            strcpy(a->libs[i], libs[i]);
    }
    taex_n++;
    kprintf("[exec] taex: '%s' installed (crc ok, %u B payload, "
            "process '%s' at %x%s%s)\n", file, (unsigned)a->size,
            a->proc, (unsigned)a->base,
            a->nlibs ? ", manifest libs=" : "",
            a->nlibs ? a->libs[0] : "");
    return true;
}

bool exec_taex_run(const char *file) {
    if (!file)
        return false;
    for (unsigned i = 0; i < TAEX_MAX_APPS; i++) {
        if (!taex_app[i].used || strcmp(taex_app[i].name, file))
            continue;
        taex_app_t *a = &taex_app[i];
        if (a->nlibs) {
            char ml[96];
            unsigned mo = 0;
            for (unsigned li = 0; li < a->nlibs && mo < sizeof(ml); li++)
                mo += (unsigned)ksprintf(ml + mo, sizeof(ml) - mo,
                                         "%s%s", li ? "," : "",
                                         a->libs[li]);
            kprintf("[exec] manifest: '%s' needs %s - kernel-resident "
                    "book, ok\n", file, ml);
        }
        bool ok = uload_exec_buf(a->proc, a->payload, a->size,
                                 a->base, 10u + i);
        kprintf("[exec] taex: '%s' -> %s\n", file,
                ok ? "ring 3 started" : "launch refused");
        return ok;
    }
    kprintf("[exec] taex: '%s' not installed\n", file);
    return false;
}

/* 0.31.0: install from a TFS store file - the installer path users
   actually exercise: the container sits in the filesystem, store_get
   reads it back, the same validator gates it as raw installs */
bool exec_taex_install_store(const char *store_path,
                             const char *as_name) {
    static uint8_t buf[TAEX_MAX_PAYLOAD + 512];
    uint32_t len = 0;
    if (!store_path || !as_name)
        return false;
    if (!store_get(store_path, buf, sizeof(buf), &len))
        return false;
    return exec_taex_install(as_name, buf, len);
}

unsigned exec_taex_count(void) { return taex_n; }

const char *exec_taex_name(unsigned idx) {
    return idx < TAEX_MAX_APPS && taex_app[idx].used
               ? taex_app[idx].name : 0;
}

void exec_taex_report(void (*emit)(const char *)) {
    char line[96];
    if (!emit)
        return;
    ksprintf(line, sizeof(line), "taex: %u installed program(s)",
             taex_n);
    emit(line);
    for (unsigned i = 0; i < TAEX_MAX_APPS; i++) {
        if (!taex_app[i].used)
            continue;
        ksprintf(line, sizeof(line), "  %-14s proc '%s' %u B at %x",
                 taex_app[i].name, taex_app[i].proc,
                 (unsigned)taex_app[i].size,
                 (unsigned)taex_app[i].base);
        emit(line);
    }
}

void exec_report(void (*emit)(const char *)) {
    char line[96];
    if (!emit)
        return;
    ksprintf(line, sizeof(line),
             "exec: %u tosr program(s), %u taex installed", tosr_n,
             taex_n);
    emit(line);
}

void exec_init(void) {
    exec_tosr_register("gem.tosr",
                       "GUI compositor + desktop, kernel-resident");
    exec_tosr_register("tmr.tosr",
                       "task manager, live scheduler snapshot");
    exec_tosr_register("exec.tosr",
                       "exec subsystem (this module)");
    kprintf("[exec] ready: tosr %u program(s), taex %u installed\n",
            tosr_n, taex_n);
}
