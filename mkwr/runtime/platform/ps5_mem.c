// PS5 implementation of platform.h, virtual memory and the fault handler. Ours (D-054).
//
// A title gets ~420 MiB of flexible memory (anonymous mappings, libc) and ~12 GiB of direct memory, which must be
// mapped explicitly. So every range here is a sceKernelReserveVirtualRange reservation, and direct memory is mapped
// into it in 64 KiB units (the allocation granularity) the first time a unit is touched: by our code through the fault
// handler (as the earlier PS5 runtime's lazy heap did, D-050), by the kernel or the GPU through ps5_mem_touch first
// (the kernel answers EFAULT instead of faulting). A unit, once backed, stays backed: decommit zeroes it.
//
// Pages: the console's are 16 KiB, platform.h's 4 KiB. A byte per 4 KiB guest page (pstate, as on Linux) keeps the
// state the runtime asked for; each 16 KiB host page gets the most permissive state of its four, so a protection finer
// than a host page lets more through, never less (a write to a 4 KiB page made read-only next to a writable one is not
// caught). Only memory the GPU imports (ps5_mem_pin) is mapped for the GPU too: the console caps GPU-visible
// mappings, and RADV's own allocations take most of that budget.
//
// Not available: the write watch (plat_mem_written says untracked: the back end uploads whole ranges) and writes
// through the protection (plat_mem_poke fails: no read traps, GPU writes are copied back at the fence).
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include <ps5platform/kernel.h>

#include "platform.h"
#include "ps5_int.h"

#define PG 4096ull
#define HPG 0x4000ull                 // a host page
#define UNIT 0x10000ull               // direct memory's granularity
#define CHUNK 0x200000ull             // what one fault backs at most: the 2 MiB block around it
#define PS_LIMIT (1ull << 39)
#define VA_LIMIT (1ull << 47)
#define GIB_SHIFT 30
#define UNITS_PER_GIB (1u << (GIB_SHIFT - 16))
enum { PS_FREE, PS_RESERVED, PS_NONE, PS_READ, PS_RW };
#define GPU_RW (PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE)

// ---- the unit maps: for each GiB of the address space that holds a reservation of ours, two bits per 64 KiB unit,
// allowed (may be backed on a touch) and backed. A GiB's map is made when a reservation covers it, outside the handler.
typedef struct {
    uint8_t allowed[UNITS_PER_GIB / 8];
    uint8_t backed[UNITS_PER_GIB / 8];
    uint8_t pinned[UNITS_PER_GIB / 8];  // imported by the GPU (ps5_mem_pin): never given back
    uint32_t phys[UNITS_PER_GIB];       // the backing's direct memory offset >> 16, for giving it back
    uint8_t tracked;                    // a guest reservation (below PS_LIMIT, pstate applies)
} GibMap;
static GibMap *gib[VA_LIMIT >> GIB_SHIFT];
static uint8_t *pstate;                // PS_LIMIT / PG bytes, itself lazily backed
static PlatMutex vm_lock = PLAT_MUTEX_INIT;   // reservations, commits and protections
static volatile int32_t back_lock;     // backing: a spin lock, taken in the fault handler too
static int64_t dmem_end;
static volatile int64_t backed_bytes;
static uint64_t released_bytes;    // back_lock

static GibMap *gm(uint64_t a) { return a < VA_LIMIT ? gib[a >> GIB_SHIFT] : NULL; }
static int unit_bit(const uint8_t *m, uint64_t a) { uint64_t u = (a >> 16) & (UNITS_PER_GIB - 1); return m[u >> 3] >> (u & 7) & 1; }
static void unit_set(uint8_t *m, uint64_t a) { uint64_t u = (a >> 16) & (UNITS_PER_GIB - 1); m[u >> 3] |= (uint8_t)(1u << (u & 7)); }
static void unit_clear(uint8_t *m, uint64_t a) { uint64_t u = (a >> 16) & (UNITS_PER_GIB - 1); m[u >> 3] &= (uint8_t)~(1u << (u & 7)); }
static uint32_t *unit_phys(uint64_t a) { return &gm(a)->phys[(a >> 16) & (UNITS_PER_GIB - 1)]; }
static int is_allowed(uint64_t a) { GibMap *g = gm(a); return g && unit_bit(g->allowed, a); }
static int is_backed(uint64_t a) { GibMap *g = gm(a); return g && unit_bit(g->backed, a); }
// GPU access only where the GPU imports memory (ps5_mem_pin): the console refuses CPU+GPU mappings past a budget
// (sceKernelMapDirectMemory ENOMEM at ~3 GiB of ours with RADV's own allocations; run 13, 2026-11-10).
static int gpu_of(uint64_t a) { GibMap *g = gm(a); return g && unit_bit(g->pinned, a) ? GPU_RW : 0; }

static int maps_for(uint64_t a, uint64_t n, int tracked) {   // vm_lock held
    for (uint64_t g = a >> GIB_SHIFT; g <= (a + n - 1) >> GIB_SHIFT; g++) {
        if (g >= VA_LIMIT >> GIB_SHIFT) return 0;
        if (!gib[g] && !(gib[g] = calloc(1, sizeof(GibMap)))) return 0;
        if (tracked) gib[g]->tracked = 1;
    }
    return 1;
}

static void allow(uint64_t a, uint64_t n) {   // vm_lock held; units covering [a, a + n)
    for (uint64_t u = a & ~(UNIT - 1); u < a + n; u += UNIT) unit_set(gm(u)->allowed, u);
}

// The CPU protection of the host page at h: the most permissive of its 4 KiB pages (untracked ranges: read-write).
static int host_prot(uint64_t h) {
    GibMap *g = gm(h);
    if (!g || !g->tracked || h >= PS_LIMIT) return PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE;
    int best = 0;
    for (uint64_t p = h; p < h + HPG; p += PG) {
        int s = pstate[p / PG];
        int v = s == PS_RW ? 2 : s == PS_READ ? 1 : 0;
        if (v > best) best = v;
    }
    return best == 2 ? PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE : best == 1 ? PS5_KERNEL_PROT_CPU_READ : 0;
}

static void apply_prot(uint64_t a, uint64_t n) {   // host pages over [a, a + n) that are backed
    a &= ~(HPG - 1);
    for (uint64_t h = a; h < a + n; h += HPG) {
        if (!is_backed(h)) {
            h = (h | (UNIT - 1)) + 1 - HPG;
            continue;
        }
        uint64_t e = h + HPG;
        int p = host_prot(h) | gpu_of(h);
        while (e < a + n && is_backed(e) && (host_prot(e) | gpu_of(e)) == p) e += HPG;
        sceKernelMprotect((void *)(uintptr_t)h, e - h, p);
        h = e - HPG;
    }
}

static void lock_back(void) { while (__atomic_exchange_n(&back_lock, 1, __ATOMIC_ACQUIRE)) plat_pause(); }
static void unlock_back(void) { __atomic_store_n(&back_lock, 0, __ATOMIC_RELEASE); }

// Backs the allowed, unbacked units of [a, a + n) (64 KiB aligned): one direct allocation per run. 0 when direct
// memory ran out. Safe in the fault handler: no allocation, no lock but back_lock, no touch of lazy memory except
// pstate, which is backed wherever a page is committed.
static int back(uint64_t a, uint64_t n) {
    int ok = 1;
    lock_back();
    for (uint64_t u = a; u < a + n && ok;) {
        if (!is_allowed(u) || is_backed(u)) {
            u += UNIT;
            continue;
        }
        uint64_t v = u;
        while (v < a + n && is_allowed(v) && !is_backed(v) && gpu_of(v) == gpu_of(u)) v += UNIT;
        int64_t phys = 0;
        void *at = (void *)(uintptr_t)u;
        // A map can be refused (ENOMEM) for some physical ranges while others still map (run 15: 4.3 GiB free):
        // the next tries search above the refused range, keeping it allocated meanwhile so it is not found again.
        int ra = 0, rm = 0, tries = 0;
        int64_t from = 0, refused[4];
        int nref = 0;
        for (; tries < 4; tries++) {
            ra = sceKernelAllocateDirectMemory(from, dmem_end, v - u, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &phys);
            if (ra) break;
            rm = sceKernelMapDirectMemory(&at, v - u, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE | gpu_of(u),
                                          PS5_KERNEL_MAP_FIXED, phys, UNIT);
            if (!rm) break;
            refused[nref++] = phys;
            from = phys + (int64_t)(v - u);
            at = (void *)(uintptr_t)u;
        }
        static int said;
        if ((ra || rm || nref) && said++ < 12) {
            char line[240];
            int k = snprintf(line, sizeof line, "platform: backing %#llx+%#llx: allocate %#x, map %#x after %d tries; refused at",
                             (unsigned long long)u, (unsigned long long)(v - u), ra, rm, tries);
            for (int i = 0; i < nref; i++) k += snprintf(line + k, sizeof line - (size_t)k, " %#llx", (unsigned long long)refused[i]);
            ps5_log(line);
        }
        for (int i = 0; i < nref; i++) sceKernelReleaseDirectMemory(refused[i], v - u);
        if ((ra || rm) && v - u > UNIT) {   // refused as one piece: one unit at a time
            v = u + UNIT;
            at = (void *)(uintptr_t)u;
            ra = sceKernelAllocateDirectMemory(0, dmem_end, UNIT, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &phys);
            rm = ra ? 0 : sceKernelMapDirectMemory(&at, UNIT, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE | gpu_of(u),
                                                   PS5_KERNEL_MAP_FIXED, phys, UNIT);
            if (!ra && rm) sceKernelReleaseDirectMemory(phys, UNIT);
            if (said < 14) {
                char line[120];
                snprintf(line, sizeof line, "platform: one unit at %#llx instead: allocate %#x, map %#x", (unsigned long long)u, ra, rm);
                ps5_log(line);
                said++;
            }
        }
        if (ra || rm) {
            ok = 0;
            break;
        }
        memset(at, 0, v - u);
        for (uint64_t w = u; w < v; w += UNIT) unit_set(gm(w)->backed, w), *unit_phys(w) = (uint32_t)((phys + (int64_t)(w - u)) >> 16);
        __atomic_add_fetch(&backed_bytes, (int64_t)(v - u), __ATOMIC_RELAXED);
        apply_prot(u, v - u);
        u = v;
    }
    unlock_back();
    int64_t now = __atomic_load_n(&backed_bytes, __ATOMIC_RELAXED);
    static int64_t said_at;
    if (!ok || now >> 29 != said_at >> 29) {   // at the failure, and every 512 MiB backed
        said_at = now;
        int64_t st = 0;
        size_t avail = 0, flex = 0;
        sceKernelAvailableDirectMemorySize(0, dmem_end, UNIT, &st, &avail);
        sceKernelAvailableFlexibleMemorySize(&flex);
        char line[200];
        snprintf(line, sizeof line, "platform: %s%lld MiB backed by us, %llu MiB given back so far; direct memory: largest free "
                 "block %zu MiB; flexible free %zu MiB", ok ? "" : "out of direct memory: ", (long long)(now >> 20),
                 (unsigned long long)(released_bytes >> 20), avail >> 20, flex >> 20);
        ps5_log(line);
    }
    return ok;
}

// Gives back the backing of the units wholly inside [a, a + n) (64 KiB aligned) that are backed and not pinned: the
// mapping becomes a reservation again (a fixed reservation over it) and the direct memory is released, so a later
// touch backs the unit afresh with zeroes. vm_lock held; the pages are already reserved in pstate.
static void release(uint64_t a, uint64_t n) {
    lock_back();
    for (uint64_t u = a; u < a + n;) {
        GibMap *g = gm(u);
        if (!g || !unit_bit(g->backed, u) || unit_bit(g->pinned, u)) {
            u += UNIT;
            continue;
        }
        uint64_t v = u + UNIT;   // a run whose direct memory is contiguous too
        while (v < a + n && gm(v) && unit_bit(gm(v)->backed, v) && !unit_bit(gm(v)->pinned, v) &&
               *unit_phys(v) == *unit_phys(u) + (uint32_t)((v - u) >> 16))
            v += UNIT;
        void *at = (void *)(uintptr_t)u;
        if (sceKernelReserveVirtualRange(&at, v - u, PS5_KERNEL_MAP_FIXED, UNIT) || at != (void *)(uintptr_t)u) {
            static int said;
            if (!said++) ps5_log("platform: a decommitted range could not be given back (kept, zeroed)");
            memset((void *)(uintptr_t)u, 0, v - u);
        } else {
            sceKernelReleaseDirectMemory((int64_t)*unit_phys(u) << 16, v - u);
            for (uint64_t w = u; w < v; w += UNIT) unit_clear(gm(w)->backed, w);
            __atomic_sub_fetch(&backed_bytes, (int64_t)(v - u), __ATOMIC_RELAXED);
            released_bytes += v - u;
        }
        u = v;
    }
    unlock_back();
}

// The GPU will use [p, p + n) (a Vulkan import): backed now and never given back while the process runs.
void ps5_mem_pin(const void *p, size_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p, lo = a & ~(UNIT - 1), hi = (a + n + UNIT - 1) & ~(UNIT - 1);
    plat_mutex_lock(&vm_lock);
    for (uint64_t u = lo; u < hi; u += UNIT)
        if (gm(u)) unit_set(gm(u)->pinned, u);
    lock_back();
    apply_prot(lo, hi - lo);   // what was backed already gains GPU access
    unlock_back();
    plat_mutex_unlock(&vm_lock);
    ps5_mem_touch(p, n);       // the rest is backed with it
}

void ps5_mem_touch(const void *p, size_t n) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    if (!n || a >= VA_LIMIT) return;
    uint64_t lo = a & ~(UNIT - 1), hi = (a + n + UNIT - 1) & ~(UNIT - 1);
    for (uint64_t u = lo; u < hi; u += UNIT)
        if (is_allowed(u) && !is_backed(u)) {
            back(u, hi - u);
            break;
        }
}

int64_t ps5_mem_backed(void) { return __atomic_load_n(&backed_bytes, __ATOMIC_RELAXED); }

// A reservation at *addr exactly (fixed), or for untracked memory anywhere from 2^39 up (the guest's ranges lie below
// it). Hints are passed without the fixed flag and the answer checked, as vmprobe2 measured them (hints below 1 TiB are
// honoured); a range placed elsewhere is given back.
static uint64_t untracked_next = PS_LIMIT;   // vm_lock held

static int reserve(uint64_t *addr, uint64_t n, int fixed) {
    if (!dmem_end) dmem_end = sceKernelGetDirectMemorySize();
    for (int tries = 0; tries < 64; tries++) {
        uint64_t want = fixed ? *addr : untracked_next;
        void *p = (void *)(uintptr_t)want;
        if (sceKernelReserveVirtualRange(&p, n, 0, UNIT)) {
            if (fixed) return 0;
            untracked_next += (n + (1ull << GIB_SHIFT) - 1) & ~((1ull << GIB_SHIFT) - 1);
            continue;
        }
        uint64_t got = (uint64_t)(uintptr_t)p;
        if (fixed ? got == want : got >= PS_LIMIT && got + n <= VA_LIMIT) {
            if (!fixed && got + n > untracked_next) untracked_next = (got + n + UNIT - 1) & ~(UNIT - 1);
            *addr = got;
            return 1;
        }
        sceKernelMunmap(p, n);
        if (fixed) return 0;
        untracked_next += 1ull << GIB_SHIFT;
    }
    return 0;
}

static int pstate_init(void) {   // vm_lock held
    if (pstate) return 1;
    uint64_t at = 0;
    if (!reserve(&at, PS_LIMIT / PG, 0)) return 0;
    if (!maps_for(at, PS_LIMIT / PG, 0)) return 0;
    allow(at, PS_LIMIT / PG);
    pstate = (uint8_t *)(uintptr_t)at;
    return 1;
}

static void ps_set(uint64_t addr, uint64_t n, uint8_t v) {
    if (addr < PS_LIMIT) memset(pstate + addr / PG, v, (size_t)((n + PG - 1) / PG));   // faults pstate in: our code
}

int plat_mem_reserve(uint64_t addr, uint64_t n, int watch) {
    (void)watch;   // no write watch here
    plat_mutex_lock(&vm_lock);
    uint64_t at = addr;
    // Hints a reservation does not take exactly are refused: the address is the guest's (no MAP_FIXED over our own
    // mappings either: the fixed flag on a range already taken fails, which is what platform.h asks).
    int ok = addr + n <= PS_LIMIT && pstate_init() && maps_for(addr, n, 1) && reserve(&at, n, 1);
    if (ok) ps_set(addr, n, PS_RESERVED);
    plat_mutex_unlock(&vm_lock);
    return ok;
}

// Untracked memory anywhere (not below PS_LIMIT, where the guest's ranges go): read-write, backed on first touch.
static void *alloc_lazy(size_t n, int now) {
    n = (n + UNIT - 1) & ~(UNIT - 1);
    plat_mutex_lock(&vm_lock);
    uint64_t at = 0;
    int ok = reserve(&at, n, 0) && maps_for(at, n, 0);
    if (ok) allow(at, n);
    plat_mutex_unlock(&vm_lock);
    if (!ok) return NULL;
    if (now && !back(at, n)) return NULL;
    return (void *)(uintptr_t)at;
}

void *plat_mem_alloc(size_t n) { return alloc_lazy(n, 0); }

// ---- stacks: the lowest unit stays unbacked (an overflow faults), the top 1 MiB is backed at once (the kernel writes
// into stack buffers without faulting), the rest on touch. Freed stacks are kept for reuse by size: their direct
// memory has no record to be given back by.
#define STACK_TOP_NOW (1ull << 20)
#define STACK_FREE_MAX 256
static struct { void *p; size_t size; uint64_t after_ns; } stack_free[STACK_FREE_MAX];
static int nstack_free;
static PlatMutex stack_lock = PLAT_MUTEX_INIT;

void *ps5_stack_alloc(size_t size) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&stack_lock);
    for (int i = 0; i < nstack_free; i++)
        if (stack_free[i].size == size && stack_free[i].after_ns <= now) {
            void *p = stack_free[i].p;
            stack_free[i] = stack_free[--nstack_free];
            plat_mutex_unlock(&stack_lock);
            return p;
        }
    plat_mutex_unlock(&stack_lock);
    size = (size + UNIT - 1) & ~(UNIT - 1);
    if (size < 2 * UNIT) size = 2 * UNIT;
    plat_mutex_lock(&vm_lock);
    uint64_t at = 0;
    int ok = reserve(&at, size, 0) && maps_for(at, size, 0);
    if (ok) allow(at + UNIT, size - UNIT);
    plat_mutex_unlock(&vm_lock);
    if (!ok) return NULL;
    uint64_t top = size - UNIT < STACK_TOP_NOW ? size - UNIT : STACK_TOP_NOW;
    if (!back(at + size - top, top)) return NULL;
    return (void *)(uintptr_t)at;
}

void *ps5_stack_alloc_now(size_t size) { return alloc_lazy(size, 1); }

static void stack_keep(void *p, size_t size, uint64_t after_ns) {
    plat_mutex_lock(&stack_lock);
    if (nstack_free < STACK_FREE_MAX) stack_free[nstack_free++] = (__typeof__(stack_free[0])){p, size, after_ns};
    plat_mutex_unlock(&stack_lock);
}

void ps5_stack_free(void *p, size_t size) { if (p) stack_keep(p, size, 0); }

// A thread giving its own stack back: reused only after a second, when the thread is surely off it.
void ps5_stack_free_later(void *p, size_t size) { if (p) stack_keep(p, size, plat_now_ns() + 1000000000ull); }

// ---- commit, decommit, protect (tracked ranges); protect also works on plat_mem_alloc memory.
int plat_mem_commit(uint64_t addr, size_t n) {
    if (addr + n > PS_LIMIT || !pstate) return 0;
    plat_mutex_lock(&vm_lock);
    ps_set(addr, n, PS_RW);
    allow(addr, n);
    apply_prot(addr, n);
    plat_mutex_unlock(&vm_lock);
    return 1;
}

int plat_mem_decommit(uint64_t addr, uint64_t n) {
    if (addr + n > PS_LIMIT || !pstate) return 0;
    plat_mutex_lock(&vm_lock);
    ps_set(addr, n, PS_RESERVED);
    // Whole units go back to the system; the partial ones at the ends (and pinned ones) are zeroed where backed, in
    // runs: made writable for the clear, then their pages take their states again.
    uint64_t ulo = (addr + UNIT - 1) & ~(UNIT - 1), uhi = (addr + n) & ~(UNIT - 1);
    if (ulo < uhi) release(ulo, uhi - ulo);
    uint64_t lo = addr & ~(HPG - 1), hi = (addr + n + HPG - 1) & ~(HPG - 1);
    for (uint64_t h = lo; h < hi;) {
        if (!is_backed(h)) {
            h += HPG;
            continue;
        }
        uint64_t e = h + HPG;
        while (e < hi && is_backed(e)) e += HPG;
        sceKernelMprotect((void *)(uintptr_t)h, e - h, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE | gpu_of(h));
        uint64_t a = h > addr ? h : addr, b = e < addr + n ? e : addr + n;
        memset((void *)(uintptr_t)a, 0, b - a);
        apply_prot(h, e - h);
        h = e;
    }
    plat_mutex_unlock(&vm_lock);
    return 1;
}

int plat_mem_protect(uint64_t addr, uint64_t n, int prot) {
    if (!n) return 1;
    GibMap *g = gm(addr);
    if (!g) return 0;
    plat_mutex_lock(&vm_lock);
    if (g->tracked && addr + n <= PS_LIMIT) {
        ps_set(addr, n, (uint8_t)(PS_NONE + prot));
        apply_prot(addr, n);
    } else {
        // plat_mem_alloc memory: backed now, then the host pages wholly inside the range take the protection (the
        // partial ones stay read-write: more access, never less).
        plat_mutex_unlock(&vm_lock);
        ps5_mem_touch((void *)(uintptr_t)addr, n);
        plat_mutex_lock(&vm_lock);
        uint64_t lo = (addr + HPG - 1) & ~(HPG - 1), hi = (addr + n) & ~(HPG - 1);
        int p = prot == PLAT_PROT_RW ? PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE
              : prot == PLAT_PROT_READ ? PS5_KERNEL_PROT_CPU_READ : 0;
        if (prot == PLAT_PROT_RW) lo = addr & ~(HPG - 1), hi = (addr + n + HPG - 1) & ~(HPG - 1);
        if (lo < hi) sceKernelMprotect((void *)(uintptr_t)lo, hi - lo, p | gpu_of(lo));
    }
    plat_mutex_unlock(&vm_lock);
    return 1;
}

int plat_mem_replace_anon(uint64_t addr, uint64_t n) { (void)addr, (void)n; return 0; }   // placed maps: Linux only

int plat_mem_poke(uint64_t addr, const void *src, size_t n) { (void)addr, (void)src, (void)n; return 0; }

int plat_mem_peek(void *dst, uint64_t addr, size_t n) { return plat_mem_read(addr, dst, n); }

int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end) {
    if (!pstate || addr >= PS_LIMIT || !gm(addr) || !gm(addr)->tracked) {
        *end = limit;
        return PLAT_MEM_FREE;
    }
    uint64_t lim = limit < PS_LIMIT ? limit : PS_LIMIT, i = addr / PG;
    uint8_t v = pstate[i];
    while ((i + 1) * PG < lim && pstate[i + 1] == v) i++;
    *end = (i + 1) * PG < lim ? (i + 1) * PG : lim;
    return v == PS_FREE ? PLAT_MEM_FREE : v == PS_RESERVED ? PLAT_MEM_RESERVED : v - PS_NONE;
}

uint64_t plat_mem_written(uint64_t addr, uint64_t n, uint64_t *pages, uint64_t max, int reset) {
    (void)addr, (void)pages, (void)reset;
    return !max || !n ? 0 : UINT64_MAX;
}

uint64_t plat_mem_populated(uint64_t addr, uint64_t n, uint64_t (*runs)[2], uint64_t max) {
    (void)addr, (void)runs;
    return !max || !n ? 0 : UINT64_MAX;
}

// ---- the fault handler (linux_mem.c's order): a first touch of lazy memory is backed and retried; then the write
// watch hook, the fault hook, the crash hook.
static int (*fault_hook)(uint64_t addr);
static int (*watch_fn)(uint64_t addr, uint64_t rip);
static void (*crash_fn)(const PlatCrash *c);

void plat_mem_watch_hook(int (*fn)(uint64_t addr, uint64_t rip)) { watch_fn = fn; }

_Thread_local int plat_fault_write;
_Thread_local uint64_t plat_fault_pc, plat_fault_ret;

// The access is allowed by the host page's protection now: another thread backed or opened it in between.
static int access_ok(uint64_t a, int write) {
    if (!is_backed(a)) return 0;
    int p = host_prot(a & ~(HPG - 1));
    return write ? (p & PS5_KERNEL_PROT_CPU_WRITE) != 0 : (p & PS5_KERNEL_PROT_CPU_READ) != 0;
}

static void fault_handler(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = uc;
    uint64_t a = (uint64_t)(uintptr_t)si->si_addr;
    long err = (long)u->uc_mcontext.mc_err;
    int write = (err & 2) != 0;
    uintptr_t rip = (uintptr_t)u->uc_mcontext.mc_rip;
    if (sig == SIGSEGV || sig == SIGBUS) {
        if (is_allowed(a) && !is_backed(a)) {
            uint64_t lo = a & ~(CHUNK - 1);
            if (back(lo, CHUNK)) return;
        }
        static _Thread_local uint64_t seen;   // a second fault at the same address is a fault of its own
        if (access_ok(a, write) && seen != a) {
            seen = a;
            return;
        }
        seen = 0;
    }
    if (sig == SIGSEGV && watch_fn && write && watch_fn(a, (uint64_t)rip)) return;
    plat_fault_write = write, plat_fault_pc = (uint64_t)rip;
    plat_fault_ret = *(const uint64_t *)(uintptr_t)u->uc_mcontext.mc_rsp;
    if ((sig == SIGSEGV || sig == SIGBUS) && fault_hook && fault_hook(a)) return;
    Dl_info at = {0}, self = {0};
    int in_module = dladdr((void *)rip, &at) != 0, ours = 0;
    if (in_module && dladdr((void *)plat_crash_hook, &self)) ours = at.dli_fbase == self.dli_fbase;
    if (crash_fn && (!in_module || ours)) {
        PlatCrash c = {sig == SIGSEGV ? "access violation" : sig == SIGBUS ? "bus error"
                       : sig == SIGILL ? "illegal instruction" : "arithmetic exception",
                       (uint32_t)sig, rip, in_module ? rip - (uintptr_t)at.dli_fbase : rip, -1, 0,
                       !in_module ? "no module" : "mkw", 0};
        uintptr_t sp = (uintptr_t)u->uc_mcontext.mc_rsp;
        if (!in_module && sp && !(sp & 7) && plat_mem_readable(sp, 8)) c.ret = *(const uintptr_t *)sp;
        if (sig == SIGSEGV || sig == SIGBUS) c.access = (err & 16) ? 8 : write ? 1 : 0, c.addr = a;
        crash_fn(&c);
    } else {
        char line[512];
        uint64_t sp = (uint64_t)u->uc_mcontext.mc_rsp, bp = (uint64_t)u->uc_mcontext.mc_rbp, r[6] = {0};
        for (int i = 0; i < 6 && bp > sp && bp < sp + (1u << 20) && !(bp & 7); i++) {
            r[i] = ((const uint64_t *)(uintptr_t)bp)[1];
            bp = ((const uint64_t *)(uintptr_t)bp)[0];
        }
        snprintf(line, sizeof line,
                 "[host] fatal signal %d at %#lx (%s+%#lx, %s) addr %#llx err %#lx; frames %#llx %#llx %#llx %#llx %#llx %#llx",
                 sig, (unsigned long)rip, at.dli_fname ? at.dli_fname : "?", (unsigned long)(rip - (uintptr_t)at.dli_fbase),
                 at.dli_sname ? at.dli_sname : "?", (unsigned long long)a, (unsigned long)err, (unsigned long long)r[0],
                 (unsigned long long)r[1], (unsigned long long)r[2], (unsigned long long)r[3], (unsigned long long)r[4],
                 (unsigned long long)r[5]);
        ps5_log(line);
    }
    signal(sig, SIG_DFL);
}

static void fault_install(void) {
    static int done;
    if (done) return;
    done = 1;
    alt_stack();
    struct sigaction sa = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}

void ps5_mem_init(void) { fault_install(); }   // early in main: lazy memory works before any hook is set

void plat_mem_fault_hook(int (*fn)(uint64_t addr)) {
    fault_hook = fn;
    fault_install();
}

void plat_crash_hook(void (*fn)(const PlatCrash *c)) {
    crash_fn = fn;
    fault_install();
}

_Noreturn void plat_reexec(void) {
    ps5_log("platform: a re-run was asked for (an address range was taken); the console cannot re-run a title");
    plat_exit(70);
}

// Readable: committed (or untracked and backed) and not inaccessible; other memory through the kernel's answer.
int plat_mem_readable(uint64_t addr, uint64_t n) {
    uint64_t end = addr + (n ? n : 1);
    for (uint64_t a = addr & ~(HPG - 1); a < end; a += HPG) {
        GibMap *g = gm(a);
        if (g && (unit_bit(g->allowed, a) || unit_bit(g->backed, a))) {
            if (!is_backed(a) || !(host_prot(a) & PS5_KERNEL_PROT_CPU_READ)) return 0;
            continue;
        }
        void *s = NULL, *e = NULL;
        uint32_t prot = 0;
        if (sceKernelQueryMemoryProtection((void *)(uintptr_t)a, &s, &e, &prot) || !(prot & PS5_KERNEL_PROT_CPU_READ))
            return 0;
    }
    return 1;
}

int plat_mem_read(uint64_t addr, void *out, size_t n) {
    if (!plat_mem_readable(addr, n)) return 0;
    memcpy(out, (const void *)(uintptr_t)addr, n);
    return 1;
}

void *plat_aligned_alloc(size_t size, size_t align) {
    void *p = NULL;
    return posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, size) ? NULL : p;
}

void plat_aligned_free(void *p) { free(p); }
