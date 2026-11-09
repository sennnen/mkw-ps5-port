/* boottest: run the game's own dynamic linker (rtld, lifted) on the Mac against the real modules,
 * the way Horizon starts a process, and check its work.
 *
 *   boottest <exefs dir>
 *
 * The runtime places rtld, main, subsdk0 and sdk contiguously in guest memory (main right after
 * rtld, which rtld assumes), calls rtld's entry with x0 = 0 and x1 = a thread handle, answers its
 * SVCs, and catches its call to nn::init::Start in sdk (the hand-over to the SDK). It then checks
 * every GOT slot of main against symbols looked up independently, and that main's relative
 * relocations were applied. Only rtld is lifted here; nothing of main or sdk runs. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

uintptr_t rt_mem_offset = 0;
uint64_t rt_image_base = 0;

extern const RtFunction mkw_functable_rtld[];
extern const unsigned long mkw_functable_rtld_count;
extern uint64_t mkw_base_rtld;

static jmp_buf done;
static CpuState start;

static void probe_init_start(CpuState *c) {
    start = *c;
    longjmp(done, 1);
}

static Module load(const char *dir, const char *name, uint64_t at) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    size_t len;
    void *f = host_read_file(path, &len);
    if (!f) rt_fatal("cannot read %s", path);
    Module m;
    if (nso_load(f, len, at, name, &m)) rt_fatal("cannot load %s", path);
    free(f);
    rt_log("loaded %-8s at 0x%llx size 0x%llx", name, (unsigned long long)m.base, (unsigned long long)m.size);
    return m;
}

static uint64_t file_size(const char *dir, const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    size_t len;
    void *f = host_read_file(path, &len);
    if (!f) rt_fatal("cannot read %s", path);
    uint64_t s = nso_image_size(f, len);
    free(f);
    return s;
}

static uint32_t u32(uint64_t a) { uint32_t v; memcpy(&v, (void *)(uintptr_t)a, 4); return v; }
static uint64_t u64(uint64_t a) { uint64_t v; memcpy(&v, (void *)(uintptr_t)a, 8); return v; }

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: boottest <exefs dir>\n"); return 2; }
    const char *dir = argv[1];
    const uint64_t span = 16ull << 30;  /* what a PS5 title can reserve (HARDWARE.md) */
    uint8_t *res = host_reserve(span);
    if (!res) rt_fatal("cannot reserve 16 GiB below 2^39");
    mem_init((uint64_t)(uintptr_t)res, span);

    /* Contiguous modules, as Horizon lays them out: rtld, main, subsdk0, sdk. */
    uint64_t sizes[4], total = 0;
    const char *names[4] = {"rtld", "main", "subsdk0", "sdk"};
    for (int i = 0; i < 4; i++) total += sizes[i] = file_size(dir, names[i]);
    uint64_t at = mem_alloc(total, 0x200000, MS_FREE, MP_NONE);  /* commit host pages; regions set per module */
    Module mods[4];
    for (int i = 0; i < 4; i++) { mods[i] = load(dir, names[i], at); at += sizes[i]; }
    Module *rtld = &mods[0], *mainm = &mods[1], *sdk = &mods[3];
    if (mainm->base != rtld->base + 0x20000) rt_fatal("main is not at rtld + 0x20000");

    mkw_base_rtld = rtld->base;
    ft_register("rtld", rtld->base, mkw_functable_rtld, mkw_functable_rtld_count);
    for (int i = 1; i < 4; i++) ft_register(mods[i].name, mods[i].base, NULL, 0);
    uint64_t init_start = module_export(sdk, "_ZN2nn4init5StartEmmPFvvES2_S2_");
    if (!init_start) rt_fatal("sdk does not export nn::init::Start");
    ft_override(init_start, probe_init_start, "probe");

    uint64_t stack = mem_alloc(1u << 20, 0x4000, MS_STACK, MP_R | MP_W);
    uint64_t tlr = mem_alloc(0x4000, 0x4000, MS_THREADLOCAL, MP_R | MP_W);
    CpuState c;
    memset(&c, 0, sizeof c);
    c.x[0] = 0;              /* normal start (not an exception) */
    c.x[1] = 0x10001;        /* main thread handle (any value: rtld passes it on) */
    c.sp = stack + (1u << 20);
    c.tpidrro_el0 = tlr;
    rt_thread_enter(&c);

    if (!setjmp(done)) {
        GuestFn entry = ft_lookup(rtld->base);
        if (!entry) rt_fatal("no lifted function at rtld's entry");
        rt_log("calling rtld entry");
        entry(&c);
        rt_fatal("rtld returned without calling nn::init::Start");
    }
    rt_log("rtld called nn::init::Start(0x%llx, %s, ...)", (unsigned long long)start.x[0], ft_describe(start.x[1]));
    for (int i = 2; i <= 4; i++) rt_log("  callback %d: %s", i - 1, ft_describe(start.x[i]));  /* one per call: static buffer */

    /* Symbol relocations, checked against addresses looked up here independently of rtld.
     * GLOB_DAT and ABS64 are resolved at load time; JUMP_SLOT too for bind-now modules (DT_FLAGS
     * BIND_NOW: sdk, subsdk0), while main binds lazily (its slots point back into its PLT until
     * first use). */
    unsigned bad_total = 0;
    for (int mi = 1; mi < 4; mi++) {
        Module *m = &mods[mi];
        uint64_t mod0 = m->base + u32(m->base + 4), dyn = mod0 + (int32_t)u32(mod0 + 4);
        uint64_t rela = 0, relasz = 0, jmprel = 0, pltsz = 0, symtab = 0, strtab = 0, flags = 0;
        for (uint64_t d = dyn; u64(d); d += 16) {
            uint64_t tag = u64(d), val = u64(d + 8);
            if (tag == 7) rela = val; else if (tag == 8) relasz = val; else if (tag == 23) jmprel = val;
            else if (tag == 2) pltsz = val; else if (tag == 6) symtab = val; else if (tag == 5) strtab = val;
            else if (tag == 30) flags = val;
        }
        if (symtab >= m->base) { rela -= m->base; jmprel -= m->base; symtab -= m->base; strtab -= m->base; }
        int bind_now = (flags & 8) != 0;
        unsigned ok = 0, bad = 0, lazy = 0;
        for (int pass = 0; pass < 2; pass++) {
            uint64_t tab = pass ? jmprel : rela, sz = pass ? pltsz : relasz;
            for (uint64_t r = 0; r < sz; r += 24) {
                uint64_t off = u64(m->base + tab + r), info = u64(m->base + tab + r + 8), add = u64(m->base + tab + r + 16);
                uint32_t type = (uint32_t)info, sym = (uint32_t)(info >> 32);
                if (!sym || (type != 257 && type != 1025 && type != 1026)) continue;
                const char *name = (const char *)(uintptr_t)(m->base + strtab + u32(m->base + symtab + 24 * sym));
                uint64_t s = 0;
                for (int i = 1; i < 4 && !s; i++) s = module_export(&mods[i], name);
                uint64_t got = u64(m->base + off), want = s + add;
                if (type == 1026 && !bind_now) {
                    if (got >= m->base && got < m->base + m->text_size) lazy++;
                    else if (got == want) ok++;
                    else if (bad++ < 3) rt_log("  %s: lazy slot for %s holds 0x%llx", m->name, name, (unsigned long long)got);
                    continue;
                }
                if (got == want) ok++;  /* includes weak symbols nobody defines: 0 */
                else if (bad++ < 3) rt_log("  %s: %s (type %u) holds 0x%llx, expected 0x%llx", m->name, name, type,
                                           (unsigned long long)got, (unsigned long long)want);
            }
        }
        rt_log("%s symbol relocations: %u correct, %u lazy (pointing into its PLT), %u wrong%s", m->name, ok, lazy, bad,
               bind_now ? " (bind now)" : "");
        bad_total += bad;
    }

    /* Relative relocations (RELR): every target must now hold an address inside the modules. */
    uint64_t relr = 0, relrsz = 0;
    {
        uint64_t mod0 = mainm->base + u32(mainm->base + 4), dyn = mod0 + (int32_t)u32(mod0 + 4);
        for (uint64_t d = dyn; u64(d); d += 16) {
            if (u64(d) == 36) relr = u64(d + 8);
            else if (u64(d) == 35) relrsz = u64(d + 8);
        }
        if (relr >= mainm->base) relr -= mainm->base;
    }
    unsigned inside = 0, outside = 0;
    uint64_t where = 0, lo = rtld->base, hi = at;
    for (uint64_t k = 0; k < relrsz; k += 8) {
        uint64_t e = u64(mainm->base + relr + k);
        if (!(e & 1)) { where = e; uint64_t v = u64(mainm->base + where); (v >= lo && v < hi) ? inside++ : outside++; where += 8; }
        else {
            for (int b = 0; b < 63; b++)
                if (e >> (b + 1) & 1) { uint64_t v = u64(mainm->base + where + 8 * b); (v >= lo && v < hi) ? inside++ : outside++; }
            where += 63 * 8;
        }
    }
    rt_log("main RELR targets: %u inside the modules, %u outside", inside, outside);
    return bad_total || outside ? 1 : 0;
}
