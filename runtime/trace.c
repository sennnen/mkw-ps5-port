/* Diagnostic wrappers around SDK functions: log the arguments, run the SDK's own (lifted) code,
 * log the result. Enabled per area by environment variables (MKW_TRACE_FS=1). */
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
