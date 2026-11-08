/* Guest address -> lifted (or native) function. Each module's generated table is registered at
 * the module's load address; native overrides replace entries by address. Indirect calls and
 * tail jumps (BLR, BR, PLT stubs through the GOT) all come here. An address with no function is a
 * fatal error naming the address: there is no interpreter fallback (brief, principle 1). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

typedef struct { uint64_t addr; GuestFn fn; const char *module; uint64_t base; int runtime; } Entry;
static uint64_t lifted_lo = ~0ull, lifted_hi;  /* host addresses of the lifted functions */
static Entry *tab;
static size_t ntab, cap;
static int sorted = 1;

typedef struct { char name[32]; uint64_t base, size; } ModRange;
static ModRange mods[16];
static int nmods;

void ft_register(const char *module, uint64_t base, const RtFunction *t, size_t n) {
    if (ntab + n > cap) {
        cap = (ntab + n) * 2;
        tab = realloc(tab, cap * sizeof *tab);
        if (!tab) rt_fatal("function table: out of memory");
    }
    uint64_t hi = 0;
    for (size_t i = 0; i < n; i++) {
        tab[ntab++] = (Entry){base + t[i].addr, t[i].fn, module, base, base == 0};
        if (base) {
            uint64_t h = (uint64_t)(uintptr_t)t[i].fn;
            if (h < lifted_lo) lifted_lo = h;
            if (h > lifted_hi) lifted_hi = h;
        }
        if (t[i].addr > hi) hi = t[i].addr;
    }
    (void)hi;
    sorted = 0;
}

void ft_module(const char *module, uint64_t base, uint64_t size) {
    if (nmods >= 16) return;
    strncpy(mods[nmods].name, module, sizeof mods[0].name - 1);
    mods[nmods].base = base;
    mods[nmods].size = size;
    nmods++;
}

static int cmp(const void *a, const void *b) {
    uint64_t x = ((const Entry *)a)->addr, y = ((const Entry *)b)->addr;
    return x < y ? -1 : x > y;
}

static Entry *find(uint64_t addr) {
    if (!sorted) { qsort(tab, ntab, sizeof *tab, cmp); sorted = 1; }
    size_t lo = 0, hi = ntab;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (tab[mid].addr < addr) lo = mid + 1; else hi = mid;
    }
    return lo < ntab && tab[lo].addr == addr ? &tab[lo] : 0;
}

void ft_override(uint64_t addr, GuestFn fn, const char *name) {
    Entry *e = find(addr);
    if (e) { e->fn = fn; e->runtime = 1; }
    else {
        ft_register(name, 0, &(RtFunction){addr, fn}, 1);
    }
}

GuestFn ft_lookup(uint64_t addr) {
    GuestFn n = native_lookup(addr);
    if (n) return n;
    Entry *e = find(addr);
    return e ? e->fn : 0;
}

int ft_is_runtime(uint64_t addr) {
    if (native_lookup_quiet(addr)) return 1;
    Entry *e = find(addr);
    return e && e->runtime;
}

/* The lifted modules are linked as one block of objects; the last function's size is unknown, so
 * the range ends 1 MiB past its start (boot.c checks that runtime code lies outside). */
int ft_host_pc_is_lifted(uint64_t pc) { return pc >= lifted_lo && pc < lifted_hi + (1u << 20); }

const char *ft_describe(uint64_t addr) {
    static _Thread_local char bufs[4][96];  /* rotating: several calls may share one printf */
    static _Thread_local int which;
    char *buf = bufs[which = (which + 1) & 3];
    for (int i = 0; i < nmods; i++)
        if (addr >= mods[i].base && addr - mods[i].base < mods[i].size) {
            snprintf(buf, sizeof bufs[0], "%s+0x%llx", mods[i].name, (unsigned long long)(addr - mods[i].base));
            return buf;
        }
    snprintf(buf, sizeof bufs[0], "0x%llx", (unsigned long long)addr);
    return buf;
}

/* MKW_TRACE=1 logs every indirect call and jump; MKW_TRACE=<thread handle, hex> only that thread's. */
static long trace = -1;
static void trace_jump(const char *kind, uint64_t target, uint64_t x30) {
    if (trace < 0) {
        const char *e = getenv("MKW_TRACE");
        trace = !e ? 0 : strtol(e, 0, 16);
    }
    if (trace > 1) {
        GuestThread *t = thread_current();
        if (!t || t->handle != (uint32_t)trace) return;
    }
    if (trace) {
        char a[96];
        snprintf(a, sizeof a, "%s", ft_describe(target));
        rt_log("%s %s (x30 %s)", kind, a, ft_describe(x30));
    }
}

/* Runtime code reached from lifted code: the thread is not preempted inside it. */
static void runtime_call(CpuState *c, GuestFn f) {
    GuestThread *t = thread_current();
    if (t) t->in_runtime++;
    f(c);
    if (t) t->in_runtime--;
}

void rt_call_indirect(CpuState *c, uint64_t target) {
    trace_jump("call", target, c->x[30]);
    c->pc = target;  /* native functions read which address they were called at */
    GuestFn f = ft_lookup(target);
    if (!f) rt_fatal("call to %s: no function there (from x30 = %s)", ft_describe(target), ft_describe(c->x[30]));
    if (ft_is_runtime(target)) { runtime_call(c, f); return; }
    f(c);
}

void rt_branch_indirect(CpuState *c, uint64_t target) {
    trace_jump("jump", target, c->x[30]);
    c->pc = target;
    GuestFn f = ft_lookup(target);
    if (!f) rt_fatal("jump to %s: no function there (x30 = %s)", ft_describe(target), ft_describe(c->x[30]));
    if (ft_is_runtime(target)) { runtime_call(c, f); return; }
    f(c);
}
