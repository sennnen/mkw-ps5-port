/* Guest memory map. The map covers the whole 64-bit space as sorted, non-overlapping regions
 * (rtld walks it with QueryMemory until base + size wraps to 0). Allocations come from one host
 * reservation and are given out at their host addresses (D-020). Permissions are recorded, not
 * enforced: host pages are 16 KiB against the guest's 4 KiB (EMULATION_LEDGER). */
#include <string.h>

#include "rt.h"

#define MAX_REGIONS 8192
#define SPACE_END (1ull << 47)   /* above this: one Inaccessible region up to 2^64 */

static MemRegion regions[MAX_REGIONS];
static int nregions;
static uint64_t pool_base, pool_size, pool_next;

typedef unsigned __int128 u128;
static u128 rend(const MemRegion *r) { return (u128)r->base + r->size; }  /* exact: the last region ends at 2^64 */

/* Replace [base, base+size) with one region: cut it out of every overlapping region, insert the
 * new one, merge equal neighbours. Region ends are computed in 128 bits so the last region, which
 * reaches 2^64, needs no special case. */
static void set_range(uint64_t base, uint64_t size, uint32_t state, uint32_t perm) {
    static MemRegion out[MAX_REGIONS];
    u128 b = base, e = (u128)base + size;
    int n = 0, inserted = 0;
    for (int i = 0; i < nregions; i++) {
        MemRegion r = regions[i];
        u128 rb = r.base, re = rend(&r);
        if (re <= b || rb >= e) {
            if (!inserted && rb >= e) { out[n++] = (MemRegion){base, size, state, 0, perm}; inserted = 1; }
            out[n++] = r;
            continue;
        }
        if (rb < b) out[n++] = (MemRegion){r.base, (uint64_t)(b - rb), r.state, r.attr, r.perm};
        if (!inserted) { out[n++] = (MemRegion){base, size, state, 0, perm}; inserted = 1; }
        if (re > e) out[n++] = (MemRegion){(uint64_t)e, (uint64_t)(re - e), r.state, r.attr, r.perm};
        if (n >= MAX_REGIONS - 3) rt_fatal("memory map: too many regions");
    }
    if (!inserted) out[n++] = (MemRegion){base, size, state, 0, perm};
    nregions = 0;
    for (int i = 0; i < n; i++) {
        MemRegion *p = nregions ? &regions[nregions - 1] : 0;
        if (p && p->state == out[i].state && p->perm == out[i].perm && p->attr == out[i].attr &&
            rend(p) == out[i].base && out[i].state != MS_INACCESSIBLE)
            p->size += out[i].size;
        else
            regions[nregions++] = out[i];
    }
}

Layout rt_layout;
static uint64_t heap_size_now;

/* The reservation is split the way Horizon describes a process: code (modules, then small
 * allocations), heap, alias, stack, and the rest for later mappings. Sizes are choices of ours;
 * the game is told them through svcGetInfo and only needs them consistent (D-020). */
void mem_init(uint64_t base, uint64_t size) {
    const uint64_t G = 1ull << 30;
    /* Horizon's address space is 39 bits: the game's HIPC descriptors drop higher address bits, so
     * a buffer above 2^39 reaches the services as another address (D-048). */
    if (base + size > GUEST_ADDR_LIMIT)
        rt_fatal("guest memory 0x%llx..0x%llx ends above 2^39 (Horizon's address space)", (unsigned long long)base,
                 (unsigned long long)(base + size));
    rt_layout = (Layout){base, 1 * G, base + 1 * G, 10 * G, base + 11 * G, 2 * G, base + 13 * G, 1 * G, base + 14 * G, size - 14 * G};
    pool_base = pool_next = base;
    pool_size = rt_layout.code_size;
    nregions = 2;
    regions[0] = (MemRegion){0, SPACE_END, MS_FREE, 0, MP_NONE};
    regions[1] = (MemRegion){SPACE_END, 0 - SPACE_END, MS_INACCESSIBLE, 0, MP_NONE};
}

/* The map is shared by all guest threads: every entry point holds the (recursive) map lock. */
void mem_set(uint64_t base, uint64_t size, uint32_t state, uint32_t perm) {
    if (!size) return;
    host_map_lock();
    set_range(base, size, state, perm);
    host_map_unlock();
}

uint64_t mem_alloc(uint64_t size, uint64_t align, uint32_t state, uint32_t perm) {
    if (align < 0x4000) align = 0x4000;  /* host page */
    host_map_lock();
    uint64_t a = (pool_next + align - 1) & ~(align - 1);
    size = (size + 0x3fff) & ~0x3fffull;
    if (a + size > pool_base + pool_size) rt_fatal("guest memory exhausted: %llu bytes wanted", (unsigned long long)size);
    if (host_commit((void *)(uintptr_t)a, size) != 0) rt_fatal("host commit of %llu bytes failed", (unsigned long long)size);
    pool_next = a + size;
    mem_set(a, size, state, perm);
    host_map_unlock();
    return a;
}

void mem_query(uint64_t addr, MemRegion *out) {
    host_map_lock();
    for (int i = 0; i < nregions; i++)
        if (addr >= regions[i].base && (u128)addr < rend(&regions[i])) { *out = regions[i]; host_map_unlock(); return; }
    rt_fatal("memory map: no region holds 0x%llx", (unsigned long long)addr);
}

int rt_eager_heap;
uint64_t mem_heap_set(uint64_t size) {
    host_map_lock();
    if (size > rt_layout.heap_size) rt_fatal("heap of %llu MiB requested; region is %llu MiB",
                                             (unsigned long long)(size >> 20), (unsigned long long)(rt_layout.heap_size >> 20));
    if (size > heap_size_now) {
        /* The game asks for all the memory it may ever use (7.4 GiB) and touches about half of it
         * by the title screen: on the PS5, where committed memory is taken from the same 12 GiB as
         * the GPU's, the heap is committed as it is touched (D-050). */
        void *at = (void *)(uintptr_t)(rt_layout.heap + heap_size_now);
        if (rt_eager_heap ? host_commit(at, size - heap_size_now) : host_commit_lazy(at, size - heap_size_now))
            rt_fatal("host commit for the heap failed");
        mem_set(rt_layout.heap + heap_size_now, size - heap_size_now, MS_NORMAL, MP_R | MP_W);
    } else if (size < heap_size_now) {
        mem_set(rt_layout.heap + size, heap_size_now - size, MS_FREE, MP_NONE);  /* host pages kept */
    }
    heap_size_now = size;
    host_map_unlock();
    return rt_layout.heap;
}

int mem_set_perm(uint64_t base, uint64_t size, uint32_t perm) {
    /* Keep each covered region's state; only the permission changes. */
    host_map_lock();
    u128 a = base, end = (u128)base + size;
    while (a < end) {
        MemRegion r;
        mem_query((uint64_t)a, &r);
        u128 re = rend(&r), stop = re < end ? re : end;
        set_range((uint64_t)a, (uint64_t)(stop - a), r.state, perm);
        a = stop;
    }
    host_map_unlock();
    return 0;
}

void mem_dump(void) {
    for (int i = 0; i < nregions; i++)
        rt_log("  region %016llx +%016llx state 0x%02x perm %c%c%c", (unsigned long long)regions[i].base,
               (unsigned long long)regions[i].size, regions[i].state, regions[i].perm & MP_R ? 'r' : '-',
               regions[i].perm & MP_W ? 'w' : '-', regions[i].perm & MP_X ? 'x' : '-');
}

/* Committed guest memory: modules and small allocations in the code region, plus the heap. */
uint64_t mem_used(void) { return (pool_next - pool_base) + heap_size_now; }
