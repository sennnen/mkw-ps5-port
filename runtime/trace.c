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

void trace_install(void) {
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

void rt_trace_enter(CpuState *c, uint64_t addr) {
    GuestThread *t = thread_current();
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
    GuestThread *t = thread_current();
    rt_log("trace [0x%x]: %s returns x0 %llx", t ? t->handle : 0, module_symbolize(addr), (unsigned long long)c->x[0]);
}
