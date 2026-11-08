/* Native functions with guest addresses. Where the runtime replaces the SDK at the function level
 * (D-012, D-023: graphics, display), the game still needs addresses it can call: the NVN API, for
 * example, is a table of function pointers handed out at run time. Each native function gets a
 * 4-byte slot in a small code region; a guest call to a slot address runs the host function with the
 * guest's CpuState (arguments in x0-x7 / v0-v7, results in x0 / v0, as AAPCS64).
 * Each slot is entered in the function table (functable.c) before its address is handed out, so
 * indirect calls find it with the same lookup as lifted code. */
#include <stdio.h>
#include <string.h>

#include "rt.h"

#define NATIVE_SLOTS 16384
static uint64_t region;
static GuestFn fns[NATIVE_SLOTS];
#define COUNT_SHARDS 8                /* per guest core: cores do not contend for one counter */
static uint64_t calls[COUNT_SHARDS][NATIVE_SLOTS];  /* per-slot call counts (diagnostics) */
static char names[NATIVE_SLOTS][48];
static int nslots;

static void native_init(void) {
    region = mem_alloc(4ull * NATIVE_SLOTS, 0x1000, MS_CODE, MP_R | MP_X);
    uint32_t *w = (uint32_t *)(uintptr_t)region;
    for (int i = 0; i < NATIVE_SLOTS; i++) w[i] = 0x00000000u;  /* udf #0: never executed as code */
    ft_module("native", region, 4ull * NATIVE_SLOTS);
}

uint64_t native_function(const char *name, GuestFn fn) {
    host_sync_lock();
    if (!region) native_init();
    for (int i = 0; i < nslots; i++)
        if (fns[i] == fn && strcmp(names[i], name) == 0) { host_sync_unlock(); return region + 4ull * (uint64_t)i; }
    if (nslots >= NATIVE_SLOTS) rt_fatal("native function slots exhausted");
    int i = nslots;
    snprintf(names[i], sizeof names[i], "%s", name);
    __atomic_store_n(&fns[i], fn, __ATOMIC_RELEASE);
    __atomic_store_n(&nslots, i + 1, __ATOMIC_RELEASE);
    ft_override(region + 4ull * (uint64_t)i, fn, names[i]);
    host_sync_unlock();
    return region + 4ull * (uint64_t)i;
}

/* Count a call that reached runtime code at addr, if addr is a native slot (diagnostics). core:
 * the guest core the caller holds (any value works; it only picks a counter). */
void native_count(uint64_t addr, int core) {
    if (addr - region >= 4ull * NATIVE_SLOTS || !region) return;
    __atomic_add_fetch(&calls[(unsigned)core % COUNT_SHARDS][(addr - region) / 4], 1, __ATOMIC_RELAXED);
}

void native_dump_counts(void) {
    for (int i = 0; i < nslots; i++) {
        uint64_t n = 0;
        for (int k = 0; k < COUNT_SHARDS; k++) n += __atomic_load_n(&calls[k][i], __ATOMIC_RELAXED);
        if (n) rt_log("  native %-48s %llu", names[i], (unsigned long long)n);
    }
}

const char *native_name(uint64_t addr) {
    if (!region || addr < region || addr >= region + 4ull * NATIVE_SLOTS) return 0;
    int i = (int)((addr - region) / 4);
    return i < nslots ? names[i] : 0;
}

/* Replace an exported function of a loaded module (calls that arrive through PLT stubs or
 * pointers; direct calls inside that module still run the lifted code). */
void native_override(const char *module, const char *symbol, GuestFn fn) {
    uint64_t a = rt_export(module, symbol);
    if (!a) rt_fatal("native_override: %s has no export %s", module, symbol);
    ft_override(a, fn, symbol);
}

/* Zeroed guest memory for objects the runtime makes (display handles, strings for SDK calls). */
uint64_t guest_alloc(uint64_t size) {
    static uint64_t page, used, cap;
    size = (size + 15) & ~15ull;
    host_sync_lock();
    if (used + size > cap) {
        cap = size > 0x10000 ? (size + 0xfff) & ~0xfffull : 0x10000;
        page = mem_alloc(cap, 0x1000, MS_NORMAL, MP_R | MP_W);
        used = 0;
    }
    uint64_t a = page + used;
    used += size;
    host_sync_unlock();
    memset((void *)(uintptr_t)a, 0, size);
    return a;
}
