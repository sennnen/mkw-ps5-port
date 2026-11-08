/* Guest address -> lifted (or native) function. Each module's generated table is registered at
 * the module's load address; native overrides replace entries by address, and native slots
 * (native.c) are added as they are handed out. Indirect calls and tail jumps (BLR, BR, PLT stubs
 * through the GOT) all come here. An address with no function is a fatal error naming the
 * address: there is no interpreter fallback (brief, principle 1).
 *
 * One open-addressing hash table (linear probing, at most half full) holds every entry. Keys are
 * guest addresses with bit 0 set for runtime code (overrides and native slots): lifted functions
 * start at 4-byte aligned addresses, so an odd target never matches and a lifted entry's key equals
 * its address. The table grows only while modules register (boot, one thread); later inserts
 * (native slots, overrides) go into room reserved for them and are published key-last, so lookups
 * take no lock. Lifted call sites cache a pointer to the entry they resolved (cpu.h,
 * RT_INLINE_CACHE), so once the first site is filled the table never moves (docs/PERF.md). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RT_INLINE_CACHE 1  /* for RtFtEntry: lifted code's inline caches point at these entries */
#include "rt.h"

typedef RtFtEntry Entry;
#define RUNTIME_BIT 1ull
#define SPARE (16384 + 4096)  /* room for native slots (NATIVE_SLOTS) and overrides after boot */

static uint64_t lifted_lo = ~0ull, lifted_hi;  /* host addresses of the lifted functions */
static Entry *tab;
static uint64_t mask;          /* capacity - 1 */
static int shift;              /* 64 - log2(capacity) */
static size_t used, spare_left;
static volatile int wlock;     /* writers: registration, overrides, native slots */
static int frozen;             /* an inline cache points into tab: it may not move */

typedef struct { char name[32]; uint64_t base, size; } ModRange;
static ModRange mods[16];
static int nmods;

static int trace;              /* MKW_TRACE (read at the first registration) */
static long trace_thread;
static int stats;              /* MKW_INDIRECT_STATS=1: count indirect transfers per target */
static uint64_t *stat_calls, *stat_jumps;  /* parallel to tab */
static uint64_t stat_misses;

static inline uint64_t slot_of(uint64_t addr) { return ((addr >> 2) * 0x9e3779b97f4a7c15ull) >> shift; }

static inline Entry *find(uint64_t addr) {
    if (!tab) return 0;
    for (uint64_t h = slot_of(addr);; h = (h + 1) & mask) {
        uint64_t k = __atomic_load_n(&tab[h].key, __ATOMIC_ACQUIRE);
        if ((k & ~RUNTIME_BIT) == addr && k) return &tab[h];
        if (!k) return 0;
    }
}

static void lock(void) { while (__atomic_exchange_n(&wlock, 1, __ATOMIC_ACQUIRE)) while (wlock) { } }
static void unlock(void) { __atomic_store_n(&wlock, 0, __ATOMIC_RELEASE); }

/* Writer lock held. Returns the existing entry for addr, or fills a new one. */
static Entry *insert(uint64_t addr, GuestFn fn, int runtime, int *existed) {
    if (!addr || (addr & RUNTIME_BIT)) rt_fatal("function table: cannot hold address 0x%llx", (unsigned long long)addr);
    uint64_t h = slot_of(addr);
    for (;; h = (h + 1) & mask) {
        uint64_t k = tab[h].key;
        if (!k) break;
        if ((k & ~RUNTIME_BIT) == addr) { *existed = 1; return &tab[h]; }
    }
    *existed = 0;
    tab[h].fn = fn;
    __atomic_store_n(&tab[h].key, addr | (runtime ? RUNTIME_BIT : 0), __ATOMIC_RELEASE);
    used++;
    return &tab[h];
}

/* Boot only (one thread, no lookups running): make room for n more entries plus the spare. */
static void reserve(size_t n) {
    size_t need = (used + n + SPARE) * 2, cap = mask + 1;
    if (tab && cap >= need) return;
    if (frozen) rt_fatal("function table: cannot grow after lifted code has run");
    int bits = 16;
    while ((1ull << bits) < need) bits++;
    Entry *old = tab;
    uint64_t oldcap = tab ? mask + 1 : 0;
    tab = calloc(1ull << bits, sizeof *tab);
    if (!tab) rt_fatal("function table: out of memory");
    mask = (1ull << bits) - 1;
    shift = 64 - bits;
    used = 0;
    for (uint64_t i = 0; i < oldcap; i++)
        if (old[i].key) {
            int e;
            insert(old[i].key & ~RUNTIME_BIT, old[i].fn, (int)(old[i].key & RUNTIME_BIT), &e);
        }
    free(old);
    if (stats) {
        free(stat_calls);
        free(stat_jumps);
        stat_calls = calloc(mask + 1, sizeof *stat_calls);
        stat_jumps = calloc(mask + 1, sizeof *stat_jumps);
    }
}

static void read_env(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *e = getenv("MKW_TRACE");
    trace_thread = e ? strtol(e, 0, 16) : 0;
    trace = trace_thread != 0;
    e = getenv("MKW_INDIRECT_STATS");
    stats = e && *e == '1';
}

void ft_register(const char *module, uint64_t base, const RtFunction *t, size_t n) {
    (void)module;
    read_env();
    lock();
    reserve(n);
    size_t dups = 0;
    for (size_t i = 0; i < n; i++) {
        int existed;
        insert(base + t[i].addr, t[i].fn, base == 0, &existed);  /* a duplicate keeps the first */
        dups += existed;
        if (base) {
            uint64_t h = (uint64_t)(uintptr_t)t[i].fn;
            if (h < lifted_lo) lifted_lo = h;
            if (h > lifted_hi) lifted_hi = h;
        }
    }
    spare_left = SPARE;
    unlock();
    if (dups) rt_log("function table: %s has %zu duplicate addresses (first kept)", module, dups);
}

void ft_module(const char *module, uint64_t base, uint64_t size) {
    if (nmods >= 16) return;
    strncpy(mods[nmods].name, module, sizeof mods[0].name - 1);
    mods[nmods].base = base;
    mods[nmods].size = size;
    nmods++;
}

/* Replace (or add) the function at addr with runtime code. Also used for native slots. */
void ft_override(uint64_t addr, GuestFn fn, const char *name) {
    (void)name;
    read_env();
    lock();
    if (!tab) reserve(0);
    int existed;
    Entry *e = insert(addr, fn, 1, &existed);
    if (existed) {
        __atomic_store_n(&e->fn, fn, __ATOMIC_RELEASE);
        __atomic_store_n(&e->key, addr | RUNTIME_BIT, __ATOMIC_RELEASE);
    } else if (!spare_left--) {
        rt_fatal("function table: no room for more overrides or native slots");
    }
    unlock();
}

GuestFn ft_lookup(uint64_t addr) {
    Entry *e = find(addr);
    if (!e) return 0;
    if (e->key & RUNTIME_BIT) {
        GuestThread *t = thread_current();
        native_count(addr, t ? t->run_core : 0);
    }
    return __atomic_load_n(&e->fn, __ATOMIC_ACQUIRE);
}

int ft_is_runtime(uint64_t addr) {
    Entry *e = find(addr);
    return e && (e->key & RUNTIME_BIT);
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
static void trace_jump(const char *kind, uint64_t target, uint64_t x30) {
    if (trace_thread > 1) {
        GuestThread *t = thread_current();
        if (!t || t->handle != (uint32_t)trace_thread) return;
    }
    char a[96];
    snprintf(a, sizeof a, "%s", ft_describe(target));
    rt_log("%s %s (x30 %s)", kind, a, ft_describe(x30));
}

/* Runtime code reached from lifted code: the thread is not preempted inside it. */
static void runtime_call(CpuState *c, uint64_t target, GuestFn f) {
    GuestThread *t = thread_current();
    native_count(target, t ? t->run_core : 0);
    if (t) t->in_runtime++;
    f(c);
    if (t) t->in_runtime--;
}

static void count(Entry *e, int jump) {
    if (!e) { __atomic_add_fetch(&stat_misses, 1, __ATOMIC_RELAXED); return; }
    __atomic_add_fetch(&(jump ? stat_jumps : stat_calls)[e - tab], 1, __ATOMIC_RELAXED);
}

static inline void transfer(CpuState *c, uint64_t target, Entry *e, int jump) {
    if (__builtin_expect(stats, 0)) count(e, jump);
    if (__builtin_expect(!e, 0)) {
        if (jump) rt_fatal("jump to %s: no function there (x30 = %s)", ft_describe(target), ft_describe(c->x[30]));
        rt_fatal("call to %s: no function there (from x30 = %s)", ft_describe(target), ft_describe(c->x[30]));
    }
    GuestFn f = __atomic_load_n(&e->fn, __ATOMIC_ACQUIRE);
    if (__builtin_expect(e->key & RUNTIME_BIT, 0)) { runtime_call(c, target, f); return; }
    f(c);
}

void rt_call_indirect(CpuState *c, uint64_t target) {
    if (__builtin_expect(trace, 0)) trace_jump("call", target, c->x[30]);
    c->pc = target;  /* native functions read which address they were called at */
    transfer(c, target, find(target), 0);
}

void rt_branch_indirect(CpuState *c, uint64_t target) {
    if (__builtin_expect(trace, 0)) trace_jump("jump", target, c->x[30]);
    c->pc = target;
    transfer(c, target, find(target), 1);
}

/* Inline-cache misses from lifted code (cpu.h). An empty cache is filled with the entry when it is
 * a lifted function; a filled cache is never changed, so a site that reaches several targets keeps
 * its first and takes this path for the others (no cache-line traffic between cores). With
 * tracing or statistics on, nothing is cached and every transfer is seen here. */
static inline Entry *resolve(uint64_t target, const Entry **ic) {
    Entry *e = find(target);
    if (e && e->key == target && !trace && !stats && !__atomic_load_n(ic, __ATOMIC_RELAXED)) {
        frozen = 1;
        __atomic_store_n(ic, e, __ATOMIC_RELAXED);
    }
    return e;
}

void rt_call_cached(CpuState *c, uint64_t target, const Entry **ic) {
    if (__builtin_expect(trace, 0)) trace_jump("call", target, c->x[30]);
    c->pc = target;
    transfer(c, target, resolve(target, ic), 0);
}

void rt_branch_cached(CpuState *c, uint64_t target, const Entry **ic) {
    if (__builtin_expect(trace, 0)) trace_jump("jump", target, c->x[30]);
    c->pc = target;
    transfer(c, target, resolve(target, ic), 1);
}

/* MKW_INDIRECT_STATS=1: the most frequent targets of indirect calls and jumps (watchdog end). */
static int stat_cmp(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[1], y = ((const uint64_t *)b)[1];
    return x < y ? 1 : x > y ? -1 : 0;
}
void ft_dump_stats(void) {
    if (!stats || !tab) return;
    uint64_t (*top)[3] = malloc((mask + 1) * sizeof *top);
    if (!top) return;
    size_t n = 0;
    uint64_t calls = 0, jumps = 0, targets = 0;
    for (uint64_t i = 0; i <= mask; i++) {
        uint64_t s = stat_calls[i] + stat_jumps[i];
        calls += stat_calls[i];
        jumps += stat_jumps[i];
        if (!s) continue;
        targets++;
        top[n][0] = i; top[n][1] = s; top[n][2] = stat_calls[i];
        n++;
    }
    qsort(top, n, sizeof top[0], stat_cmp);
    rt_log("indirect: %llu calls, %llu jumps, %llu targets, %llu misses; top targets (calls/jumps):",
           (unsigned long long)calls, (unsigned long long)jumps, (unsigned long long)targets, (unsigned long long)stat_misses);
    uint64_t cum = 0;
    for (size_t i = 0; i < n && i < 60; i++) {
        uint64_t addr = tab[top[i][0]].key & ~RUNTIME_BIT;
        cum += top[i][1];
        rt_log("  ind %6.2f%% (cum %5.1f%%) %10llu/%-10llu %s%s", 100.0 * (double)top[i][1] / (double)(calls + jumps),
               100.0 * (double)cum / (double)(calls + jumps), (unsigned long long)top[i][2],
               (unsigned long long)(top[i][1] - top[i][2]), tab[top[i][0]].key & RUNTIME_BIT ? "R " : "", module_symbolize(addr));
    }
    free(top);
}
