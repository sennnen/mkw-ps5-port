/* Diagnostic wrappers around SDK functions: log the arguments, run the SDK's own (lifted) code,
 * log the result. Enabled per area by environment variables (MKW_TRACE_FS=1). */
#include <stdio.h>
#include <stdlib.h>

#include "rt.h"

static GuestFn orig_open_file, orig_get_entry_type;

static void trace_open_file(CpuState *c) {  /* nn::fs::OpenFile(FileHandle*, const char* path, int mode) -> Result */
    const char *path = (const char *)(uintptr_t)c->x[1];
    uint64_t r = GCALLF(c, orig_open_file, c->x[0], c->x[1], c->x[2]);
    rt_log("fs: OpenFile(\"%s\", mode %llu) = 0x%llx", path, (unsigned long long)c->x[2], (unsigned long long)(uint32_t)r);
    c->x[0] = r;
}

static void trace_get_entry_type(CpuState *c) {  /* nn::fs::GetEntryType(DirectoryEntryType*, const char*) -> Result */
    const char *path = (const char *)(uintptr_t)c->x[1];
    uint64_t r = GCALLF(c, orig_get_entry_type, c->x[0], c->x[1]);
    rt_log("fs: GetEntryType(\"%s\") = 0x%llx", path, (unsigned long long)(uint32_t)r);
    c->x[0] = r;
}

static GuestFn wrap(const char *symbol, GuestFn fn) {
    GuestFn orig = ft_lookup(rt_export("sdk", symbol));
    if (!orig) rt_fatal("trace: no %s", symbol);
    native_override("sdk", symbol, fn);
    return orig;
}

/* MKW_HACK_INIT_A=1 (diagnostic, off by default; not faithful): before the root task's module 3
 * init (main+0xa1aa5c), call the never-run initialise method of the singleton at main+0x33ee128
 * (vtable slot 4, main+0x79ddc8) with a null heap, to see how far start-up gets with it set up.
 * See STATE.md "Where it stops". */
extern uint64_t mkw_base_main;
static GuestFn orig_module3_init;
static void hack_module3_init(CpuState *c) {
    uint64_t a = *(const uint64_t *)(uintptr_t)(mkw_base_main + 0x33ee128);
    if (a && !*(const uint64_t *)(uintptr_t)(a + 88)) {
        rt_log("hack: calling main+0x79ddc8(A=0x%llx, heap 0, 0, 0)", (unsigned long long)a);
        GCALL(c, mkw_base_main + 0x79ddc8, a, 0, 0, 0);
        rt_log("hack: A+88 now 0x%llx", (unsigned long long)*(const uint64_t *)(uintptr_t)(a + 88));
    }
    orig_module3_init(c);
}

void trace_install(void) {
    if (getenv("MKW_HACK_INIT_A")) {
        uint64_t f = mkw_base_main + 0xa1aa5c;
        orig_module3_init = ft_lookup(f);
        ft_override(f, hack_module3_init, "hack_module3_init");
    }
    if (getenv("MKW_TRACE_FS")) {
        orig_open_file = wrap("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", trace_open_file);
        orig_get_entry_type = wrap("_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc", trace_get_entry_type);
    }
}

/* Entry of a function lifted with --trace: its address, x0-x3, and any C strings they (or the
 * words they point at) refer to. */
static void show_string(const char *what, uint64_t p) {
    MemRegion r;
    mem_query(p, &r);
    if (!(r.perm & MP_R) || r.state == MS_FREE) return;
    const unsigned char *s = (const unsigned char *)(uintptr_t)p;
    int n = 0;
    while (n < 120 && s[n] >= 0x20 && s[n] < 0x7f) n++;
    if (n >= 3 && s[n] == 0) { rt_log("  %s -> \"%.*s\"", what, n, s); return; }
    rt_log("  %s -> bytes %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", what,
           s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], s[9], s[10], s[11], s[12], s[13], s[14], s[15]);
}

/* MKW_TRACE_MATCH=+offset (relative to the reservation) or an address: log only calls where one
 * of x0-x7 equals it. */
static int trace_match(const CpuState *c) {
    static uint64_t match = 1;
    if (match == 1) {
        const char *e = getenv("MKW_TRACE_MATCH");
        match = !e ? 0 : *e == '+' ? strtoull(e + 1, 0, 0) + rt_layout.code : strtoull(e, 0, 0);
    }
    if (!match) return 1;
    for (int i = 0; i < 8; i++) if (c->x[i] == match) return 1;
    return 0;
}

extern uint64_t mkw_base_main;
uint64_t rt_last_trace_x0;  /* x0 at the latest traced entry (MKW_CRASH_LIST=t,...) */
void rt_trace_enter(CpuState *c, uint64_t addr) {
    if (!trace_match(c)) return;
    rt_last_trace_x0 = c->x[0];
    GuestThread *t = thread_current();
    const char *peek = getenv("MKW_TRACE_PEEK");  /* main offset of a global pointer: log it and its +88 field */
    if (peek) {
        uint64_t g = mkw_base_main + strtoull(peek, 0, 0), v = *(uint64_t *)(uintptr_t)g;
        rt_log("  peek main+%s = 0x%llx (reservation +0x%llx), [+88] = 0x%llx, [+0] = %s", peek, (unsigned long long)v,
               (unsigned long long)(v - rt_layout.code), (unsigned long long)(v ? *(uint64_t *)(uintptr_t)(v + 88) : 0),
               v ? module_symbolize(*(uint64_t *)(uintptr_t)v) : "-");
    }
    rt_log("trace [0x%x]: %s x0 %llx x1 %llx x2 %llx x3 %llx (lr %s)", t ? t->handle : 0, module_symbolize(addr), (unsigned long long)c->x[0],
           (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3], ft_describe(c->x[30]));
    if (getenv("MKW_TRACE_CHAIN")) {  /* x20 -> [+24] -> [+16] -> dump (default-texture investigation) */
        uint64_t a = c->x[20], b = 0, d = 0;
        MemRegion r;
        mem_query(a, &r);
        if ((r.perm & MP_R) && r.state != MS_FREE) b = *(uint64_t *)(uintptr_t)(a + 24);
        mem_query(b, &r);
        if (b && (r.perm & MP_R) && r.state != MS_FREE) d = *(uint64_t *)(uintptr_t)(b + 16);
        rt_log("  chain x20 %llx -> [+24] %llx -> [+16] %llx (%s)", (unsigned long long)a, (unsigned long long)b, (unsigned long long)d, module_symbolize(d ? *(uint64_t *)(uintptr_t)d : 0));
        uint64_t dump = getenv("MKW_TRACE_CHAIN_X20") ? a : b;
        mem_query(dump, &r);
        if (dump && (r.perm & MP_R) && r.state != MS_FREE)
            for (int k = 0; k < 0xc0; k += 32) {
                const uint64_t *q = (const uint64_t *)(uintptr_t)(dump + (uint64_t)k);
                rt_log("    +%03x: %016llx %016llx %016llx %016llx", k, (unsigned long long)q[0], (unsigned long long)q[1],
                       (unsigned long long)q[2], (unsigned long long)q[3]);
            }
    }
    if (getenv("MKW_TRACE_VT_X0")) {  /* the vtable of the object in x0 */
        MemRegion r;
        mem_query(c->x[0], &r);
        if ((r.perm & MP_R) && r.state != MS_FREE) rt_log("  x0 vtable %s", module_symbolize(*(uint64_t *)(uintptr_t)c->x[0]));
    }
    if (getenv("MKW_TRACE_DUMP_X1")) {
        MemRegion r;
        mem_query(c->x[1], &r);
        if ((r.perm & MP_R) && r.state != MS_FREE)
            for (int k = 0; k < 128; k += 32) {
                const uint64_t *q = (const uint64_t *)(uintptr_t)(c->x[1] + (uint64_t)k);
                rt_log("  x1+%3d: %016llx %016llx %016llx %016llx", k, (unsigned long long)q[0], (unsigned long long)q[1],
                       (unsigned long long)q[2], (unsigned long long)q[3]);
            }
    }
    for (int i = 0; i < 4; i++) {
        char w[16];
        snprintf(w, sizeof w, "x%d", i);
        show_string(w, c->x[i]);
        MemRegion r;
        mem_query(c->x[i], &r);
        if ((r.perm & MP_R) && r.state != MS_FREE && !(c->x[i] & 7)) {
            snprintf(w, sizeof w, "*x%d", i);
            show_string(w, *(uint64_t *)(uintptr_t)c->x[i]);
        }
    }
}

void rt_trace_exit(CpuState *c, uint64_t addr) {
    if (getenv("MKW_TRACE_MATCH")) return;  /* entries only when filtering */
    GuestThread *t = thread_current();
    rt_log("trace [0x%x]: %s returns x0 %llx", t ? t->handle : 0, module_symbolize(addr), (unsigned long long)c->x[0]);
}

#ifdef RT_STORE_WATCH
#include <dlfcn.h>
/* Store watch (lifted code built with -DRT_STORE_WATCH): MKW_STORE_WATCH=+offset,len (relative to
 * the reservation) or addr,len. The writer is named by its host symbol (lifted functions are named
 * after their guest address). */
uint64_t rt_watch_lo = ~0ull, rt_watch_len;
void store_watch_init(void) {
    const char *e = getenv("MKW_STORE_WATCH");
    if (!e) return;
    char *end;
    int rel = *e == '+';
    rt_watch_lo = strtoull(e + rel, &end, 0) + (rel ? rt_layout.code : 0);
    rt_watch_len = *end == ',' ? strtoull(end + 1, 0, 0) : 8;
    rt_log("store watch: 0x%llx + 0x%llx", (unsigned long long)rt_watch_lo, (unsigned long long)rt_watch_len);
}
__attribute__((noinline)) void rt_watch_store(uint64_t a, unsigned n, uint64_t v) {
    void *ra = __builtin_return_address(0);
    Dl_info info;
    const char *fn = dladdr(ra, &info) && info.dli_sname ? info.dli_sname : "?";
    GuestThread *t = thread_current();
    rt_log("store watch: %u bytes at 0x%llx = 0x%llx by %s (thread 0x%x)", n, (unsigned long long)a, (unsigned long long)v, fn, t ? t->handle : 0);
}
#else
void store_watch_init(void) {
    if (getenv("MKW_STORE_WATCH")) rt_log("store watch: not in this build (Mac: tools/boot/build-mac.sh --store-watch)");
}
#endif
