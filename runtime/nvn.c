#include <pthread.h>
#include <stdlib.h>
/* NVN (D-024). The game asks for every NVN function by name. Struct-only functions (builders and
 * state objects) are the SDK's own lifted code; everything that creates GPU objects, touches GPU
 * memory or submits work is native here. Native code reads builders through the SDK's own
 * builder getters (nvn_sdk), so it never depends on their layout.
 *
 * Backend: null. Objects are tracked, memory pools hand back their CPU storage, command buffers
 * record nothing, waits complete at once. This lets the game boot on the Mac; the Vulkan backend
 * replaces the bodies, not the boundary. Any NVN function not listed below is fatal on its first
 * call and names itself. */
#include <stdio.h>
#include <string.h>

#include "nvn_sparse.h"
#include "nvn_vk.h"
#include "rt.h"

#define OBJ_TAG 0x4a424f4c4c554eull  /* "NULLOBJ": marks objects the null backend initialised */

static GuestFn real_bootstrap_loader;
static uint64_t real_get_proc_address;

/* ---- the SDK's own functions, by NVN name ---- */
static uint64_t name_page;
static uint64_t sdk_fn(CpuState *c, const char *name) {
    static struct { char name[64]; uint64_t addr; } cache[256];
    static int n;
    for (int i = 0; i < n; i++) if (strcmp(cache[i].name, name) == 0) return cache[i].addr;
    if (!name_page) name_page = guest_alloc(0x1000);
    snprintf((char *)(uintptr_t)name_page, 0x1000, "%s", name);
    uint64_t a = GCALL(c, real_get_proc_address, 0, name_page);
    if (!a) rt_fatal("nvn: the SDK has no %s", name);
    if (n < 256) { snprintf(cache[n].name, sizeof cache[n].name, "%s", name); cache[n++].addr = a; }
    return a;
}
#define SDK(c, name, ...) GCALL((c), sdk_fn((c), (name)), __VA_ARGS__)

static void ret(CpuState *c, uint64_t v) { c->x[0] = v; }
static void *gptr(uint64_t a) { return (void *)(uintptr_t)a; }

/* ---- device ---- */
/* nvnDeviceInitialize(NVNdevice*, const NVNdeviceBuilder*) -> NVNboolean. The device struct
 * (0x3000 bytes, the game's allocation) is cleared and the fields the SDK's nvnDeviceGetInteger
 * reads are filled. The SDK copies those from a GPU-characteristics block it gets from the graphics
 * server (sdk+0x5bf100); the values below are placeholders, UNVERIFIED, to be replaced by what the
 * game is seen to query and what the PS5 backend needs. */
static void device_initialize(CpuState *c) {
    uint8_t *d = gptr(c->x[0]);
    memset(d, 0, 0x3000);
    struct { int off; uint32_t v; } f[] = {
        {40, 0},        /* property 43 = this << 10 */
        {176, 1},       /* count from the characteristics' unit list */
        {180, 8},       /* per-unit count (property 55 = [176] * [180]) */
        {196, 0x10000}, /* the SDK stores max(value, 0x10000) at 200 */
        {200, 0x10000},
        /* Read by the SDK's texture layout code (sdk+0x5c9800): storage sizes are rounded up to
         * [212] unless the chosen memory kind equals [7584]. The SDK's device init writes the
         * constant 6 to 7584 (sdk+0x5b5244), the same generic kind NvRmGpuDeviceChooseKind answers;
         * 212 comes from the GPU characteristics: 64 KiB assumed, UNVERIFIED. */
        {212, 0x10000},
        {7584, 6},
    };
    for (size_t i = 0; i < sizeof f / sizeof f[0]; i++) memcpy(d + f[i].off, &f[i].v, 4);
    rt_log("nvn: nvnDeviceInitialize (null device)");
    ret(c, 1);
}

/* nvnDeviceGetInteger(device, property, int* out): the SDK's own code (a constant table plus the
 * fields above), logged so the properties the game really uses are known. */
static void device_get_integer(CpuState *c) {
    uint64_t prop = c->x[1], out = c->x[2];
    SDK(c, "nvnDeviceGetInteger", c->x[0], prop, out);
    rt_vlog("nvn: nvnDeviceGetInteger(%llu) = %d", (unsigned long long)prop, *(int32_t *)gptr(out));
}

/* Device settings that only matter to the renderer: recorded nowhere yet (null backend). */
static void accept(CpuState *c) {
    rt_log("nvn: %s accepted", native_name(c->pc));
}

static void ret_true(CpuState *c) { ret(c, 1); }
static void ret_zero(CpuState *c) { ret(c, 0); }
static void ignored(CpuState *c) { (void)c; }

static void device_timestamp_ns(CpuState *c) { ret(c, host_ticks_ns()); }
/* Combined texture/sampler handles: texture id in the low 20 bits, sampler id above (the NVN 1
 * convention; the null backend only needs them unique and decodable). */
static void device_texture_handle(CpuState *c) { ret(c, (c->x[1] & 0xfffff) | (c->x[2] & 0xfff) << 20); }
static void device_single_handle(CpuState *c) { ret(c, c->x[1] & 0xfffff); }
static void device_sampler_handle(CpuState *c) { ret(c, (c->x[1] & 0xfff) << 20); }

/* ---- memory pools ----
 * State is kept where the SDK's own driver keeps it, because game code reads some NVN struct
 * fields inline instead of calling the accessors (seen: default textures). Layout from the SDK's
 * accessors: +16 u32 flags (low 22 bits; bit 0 set = no CPU mapping, Map returns NULL), +24 GPU
 * address (GetBufferAddress), +48 CPU pointer (Map), +56 size (GetSize). The runtime's own tag
 * sits at +0, which no accessor reads. GPU addresses come from a counter (null backend); pools are
 * also listed host-side for GPU -> CPU translation. */
#define POOL_TAG 0x4c4f4f504c4c554eull  /* "NULLPOOL" */
typedef struct { uint64_t tag, unused8; uint32_t flags, pad20; uint64_t gpu, unused32, unused40, storage, size; } Pool;
_Static_assert(__builtin_offsetof(Pool, flags) == 16 && __builtin_offsetof(Pool, gpu) == 24 &&
               __builtin_offsetof(Pool, storage) == 48 && __builtin_offsetof(Pool, size) == 56, "SDK pool layout");
static uint64_t next_gpu = 0x100000000ull;
/* Live pools, sorted by GPU address (addresses only grow, so new pools are appended). The game
 * creates and finalizes thousands: the list has no fixed size, and a finalized pool leaves it (a
 * table of 4,096 that only grew filled up on the PS5, after which buffers in new pools were read
 * from wrong memory and a compute shader looped on garbage until the GPU was lost, D-049). */
typedef struct { uint64_t gpu, size, storage; } PoolEnt;
static PoolEnt *pools;
static int npools, pools_cap;
/* The list has its own lock, held for a bisection or an append and never across a call. It used
 * to share the runtime's sync lock, which every thread-synchronisation SVC of the game's ~100
 * threads takes: on the PS5 a third of all running-thread samples were threads waiting for that
 * lock in WaitForAddress / SignalToAddress, and the render thread, which looks pools up several
 * times per draw, queued behind them (~225 us per recorded draw; D-052). */
static volatile char pools_busy;
static void pools_lock(void) {
    for (unsigned n = 0; __atomic_test_and_set(&pools_busy, __ATOMIC_ACQUIRE); n++) {
#if defined(__x86_64__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
        if ((n & 1023) == 1023) host_sleep_ns(1000);  /* the holder lost its CPU: do not burn ours */
    }
}
static void pools_unlock(void) { __atomic_clear(&pools_busy, __ATOMIC_RELEASE); }
/* The pool that contains the address, or NULL (pools_lock held). */
static PoolEnt *pool_find(uint64_t gpu) {
    int lo = 0, hi = npools;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (pools[mid].gpu <= gpu) lo = mid + 1; else hi = mid;
    }
    return lo && gpu - pools[lo - 1].gpu < pools[lo - 1].size ? &pools[lo - 1] : 0;
}

static void pool_initialize(CpuState *c) {  /* (pool, builder) -> bool */
    uint64_t b = c->x[1];
    Pool *p = gptr(c->x[0]);
    memset(p, 0, sizeof *p);
    p->tag = POOL_TAG;
    p->storage = SDK(c, "nvnMemoryPoolBuilderGetMemory", b);
    p->size = SDK(c, "nvnMemoryPoolBuilderGetSize", b);
    p->flags = (uint32_t)SDK(c, "nvnMemoryPoolBuilderGetFlags", b) & 0x3fffff;
    pools_lock();
    p->gpu = next_gpu;
    next_gpu += (p->size + 0xffff) & ~0xffffull;
    if (npools == pools_cap) {
        pools_cap = pools_cap ? pools_cap * 2 : 1024;
        pools = realloc(pools, (size_t)pools_cap * sizeof *pools);
        if (!pools) { pools_unlock(); rt_fatal("nvn: out of memory for the pool list"); }
    }
    pools[npools++] = (PoolEnt){p->gpu, p->size, p->storage};
    pools_unlock();
    nvnvk_pool_created(p->gpu, p->storage, p->size);
    rt_vlog("nvn: memory pool 0x%llx bytes at 0x%llx, flags 0x%x -> gpu 0x%llx", (unsigned long long)p->size,
           (unsigned long long)p->storage, p->flags, (unsigned long long)p->gpu);
    ret(c, 1);
}

/* A pool the game never initialised reads as zeros, as the SDK's own getters would; logged the
 * first few times. */
static const Pool zero_pool;
static const Pool *pool(CpuState *c) {
    const Pool *p = gptr(c->x[0]);
    if (p->tag != POOL_TAG) {
        static int warned;
        if (warned++ < 5) rt_log("nvn: %s on an uninitialised pool 0x%llx: zeros", native_name(c->pc), (unsigned long long)c->x[0]);
        return &zero_pool;
    }
    return p;
}
static void pool_map(CpuState *c) { const Pool *p = pool(c); ret(c, p->flags & 1 ? 0 : p->storage); }
static void pool_buffer_address(CpuState *c) { ret(c, pool(c)->gpu); }
static void pool_size(CpuState *c) { ret(c, pool(c)->size); }
static void pool_flags(CpuState *c) { ret(c, pool(c)->flags); }
/* ---- virtual pools (nvnMemoryPoolMapVirtual) ----
 * A virtual pool has GPU addresses but no storage of its own: pages of physical pools are mapped
 * into it. Kept as a page table, 64 KiB pages (NVN's pool granularity), virtual page -> physical GPU
 * address; resolved for CPU reads (gpu_cpu) and buffer bindings (nvn_vk.c). Request layout (40
 * bytes): physical pool, physical offset, virtual offset, size, storage class (NVN 1's
 * NVNmappingRequest; UNVERIFIED on NVN 2, checked against the pool tags on the first requests). */
#define VPAGE 0x10000ull
#define VMAP_CAP (1u << 20)
typedef struct { uint64_t vpage, pgpu; } VMap;  /* vpage 0 = empty, ~0 = deleted */
static VMap *vmap;
static uint32_t vmap_n;
static pthread_mutex_t vmap_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t vmap_slot(uint64_t vpage) { return (uint32_t)((vpage * 0x9e3779b97f4a7c15ull) >> 44) & (VMAP_CAP - 1); }
static void vmap_set(uint64_t vpage, uint64_t pgpu) {  /* pgpu 0 = unmap; vmap_lock held */
    if (!vmap) vmap = calloc(VMAP_CAP, sizeof *vmap);
    uint32_t h = vmap_slot(vpage), del = ~0u;
    for (uint32_t n = 0; n < VMAP_CAP; n++, h = (h + 1) & (VMAP_CAP - 1)) {
        if (vmap[h].vpage == vpage) { if (pgpu) vmap[h].pgpu = pgpu; else { vmap[h].vpage = ~0ull; vmap_n--; } return; }
        if (vmap[h].vpage == ~0ull && del == ~0u) del = h;
        if (!vmap[h].vpage) break;
    }
    if (!pgpu) return;
    if (vmap_n >= VMAP_CAP / 2) { static int full; if (!full++) rt_log("nvn: virtual page table full"); return; }
    if (del != ~0u) h = del;
    vmap[h] = (VMap){vpage, pgpu};
    vmap_n++;
}
static uint64_t vmap_get(uint64_t vpage) {  /* vmap_lock held */
    if (!vmap) return 0;
    uint32_t h = vmap_slot(vpage);
    for (uint32_t n = 0; n < VMAP_CAP; n++, h = (h + 1) & (VMAP_CAP - 1)) {
        if (vmap[h].vpage == vpage) return vmap[h].pgpu;
        if (!vmap[h].vpage) return 0;
    }
    return 0;
}
static int in_pool(uint64_t gpu, uint64_t size);
/* The address to use for [gpu, gpu + size): for a virtual pool's mapped pages (contiguous in one
 * physical range) the physical address; for an address in no pool whose 4 GiB-lower address is
 * in one, that address (index buffers of GPU-driven draws arrive with bit 32 added: why is
 * UNVERIFIED); 0 when nothing applies. */
uint64_t nvn_gpu_resolve(uint64_t gpu, uint64_t size) {
    static int no4g = -1;
    if (no4g < 0) no4g = getenv("MKW_NO_4G") != 0;
    if (!no4g && gpu >= 0x100000000ull && !in_pool(gpu, size) && in_pool(gpu - 0x100000000ull, size)) {
        static uint64_t n;
        if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) <= 3) rt_log("nvn: GPU address 0x%llx in no pool: used 4 GiB lower", (unsigned long long)gpu);
        return gpu - 0x100000000ull;
    }
    if (!vmap_n) return 0;
    pthread_mutex_lock(&vmap_lock);
    uint64_t first = vmap_get(gpu / VPAGE), r = first ? first + gpu % VPAGE : 0;
    for (uint64_t pg = gpu / VPAGE + 1; r && size && pg <= (gpu + size - 1) / VPAGE; pg++)
        if (vmap_get(pg) != first + (pg - gpu / VPAGE) * VPAGE) r = 0;
    pthread_mutex_unlock(&vmap_lock);
    return r;
}
/* Sparse textures (nvn_sparse.c, D-051) are told of every change, in order: vmap_notify_lock is
 * held around a change of the table and its notification, and around the replay of the table for
 * a texture made after its pages were mapped. */
static pthread_mutex_t vmap_notify_lock = PTHREAD_MUTEX_INITIALIZER;
static void vmap_replay(uint64_t gpu, uint64_t size) {
    pthread_mutex_lock(&vmap_notify_lock);
    for (uint64_t a = gpu & ~(VPAGE - 1); a < gpu + size; a += VPAGE) {
        pthread_mutex_lock(&vmap_lock);
        uint64_t p = vmap_n ? vmap_get(a / VPAGE) : 0;
        pthread_mutex_unlock(&vmap_lock);
        if (p) nvnsp_mapped(a, VPAGE, p);
    }
    pthread_mutex_unlock(&vmap_notify_lock);
}
static void pool_map_virtual(CpuState *c) {  /* (virtual pool, int count, const NVNmappingRequest*) -> bool */
    const Pool *v = gptr(c->x[0]);
    const uint8_t *rq = gptr(c->x[2]);
    int n = (int)c->x[1];
    static int logged;
    if (v->tag != POOL_TAG || !rq) { ret(c, 0); return; }
    pthread_mutex_lock(&vmap_notify_lock);
    pthread_mutex_lock(&vmap_lock);
    for (int i = 0; i < n; i++) {
        uint64_t pp, size;
        int64_t poff, voff;
        memcpy(&pp, rq + 40 * i, 8);
        memcpy(&poff, rq + 40 * i + 8, 8);
        memcpy(&voff, rq + 40 * i + 16, 8);
        memcpy(&size, rq + 40 * i + 24, 8);
        const Pool *ph = pp ? gptr(pp) : 0;
        if (logged < 6) {
            logged++;
            rt_log("nvn: MapVirtual pool gpu 0x%llx: physical %s 0x%llx +0x%llx -> virtual +0x%llx, 0x%llx bytes", (unsigned long long)v->gpu,
                   !ph ? "(unmap)" : ph->tag == POOL_TAG ? "pool" : "NOT A POOL", ph ? (unsigned long long)ph->gpu : 0ull,
                   (unsigned long long)poff, (unsigned long long)voff, (unsigned long long)size);
        }
        if (ph && ph->tag != POOL_TAG) continue;
        for (uint64_t k = 0; k < (size + VPAGE - 1) / VPAGE; k++)
            vmap_set((v->gpu + (uint64_t)voff) / VPAGE + k, ph ? ph->gpu + (uint64_t)poff + k * VPAGE : 0);
    }
    pthread_mutex_unlock(&vmap_lock);
    for (int i = 0; i < n; i++) {  /* sparse textures (D-051): after the table, without its lock */
        uint64_t pp, size;
        int64_t poff, voff;
        int32_t sclass;
        memcpy(&pp, rq + 40 * i, 8);
        memcpy(&poff, rq + 40 * i + 8, 8);
        memcpy(&voff, rq + 40 * i + 16, 8);
        memcpy(&size, rq + 40 * i + 24, 8);
        memcpy(&sclass, rq + 40 * i + 32, 4);
        const Pool *ph = pp ? gptr(pp) : 0;
        if (ph && ph->tag != POOL_TAG) continue;
        static int plog;
        if (ph && plog < 12 && (plog++ < 4 || sclass))
            rt_log("nvn: MapVirtual physical pool gpu 0x%llx: flags 0x%x, size 0x%llx, storage 0x%llx; virtual pool flags 0x%x size 0x%llx; storage class %d",
                   (unsigned long long)ph->gpu, ph->flags, (unsigned long long)ph->size, (unsigned long long)ph->storage, v->flags,
                   (unsigned long long)v->size, sclass);
        nvnsp_mapped(v->gpu + (uint64_t)voff, (size + VPAGE - 1) & ~(VPAGE - 1), ph ? ph->gpu + (uint64_t)poff : 0);
    }
    pthread_mutex_unlock(&vmap_notify_lock);
    ret(c, 1);
}
/* nvnMemoryPoolFlushMappedRange(pool, offset, size): the CPU wrote that range (sparse textures
 * upload the pages again, D-051). Argument order as in NVN 1: UNVERIFIED for NVN 2. */
static void pool_flush(CpuState *c) {
    const Pool *p = gptr(c->x[0]);
    if (p->tag == POOL_TAG) nvnsp_flushed(p->gpu + c->x[1], c->x[2]);
}

static void pool_finalize(CpuState *c) {
    Pool *p = gptr(c->x[0]);
    if (p->tag == POOL_TAG) {
        nvnvk_pool_destroyed(p->gpu);
        pools_lock();
        PoolEnt *e = pool_find(p->gpu);
        if (e && e->gpu == p->gpu) {
            memmove(e, e + 1, (size_t)(pools + npools - (e + 1)) * sizeof *e);
            npools--;
        }
        pools_unlock();
    }
    p->tag = 0;
}

/* ---- queues, syncs, command buffers (null: nothing executes) ---- */
static uint64_t frames;
/* Execution lives in nvn_vk.c (D-029). */
#include "shaders.h"

static void queue_present(CpuState *c);  /* (queue, window, texture index), below the window code */
static void queue_submit(CpuState *c) {  /* (queue, int count, const NVNcommandHandle*) */
    static int bt = -1;
    if (bt < 0) bt = getenv("MKW_HANDLE_BT") ? atoi(getenv("MKW_HANDLE_BT")) : 0;
    if (bt > 0 && nvnvk_presents() > 1500) { bt--; rt_log("handle bt: submit (x30 %s)", ft_describe(c->x[30])); rt_backtrace(c); }
    uint32_t n = (uint32_t)c->x[1];
    uint64_t h[64];
    if (n > 64) n = 64;
    memcpy(h, gptr(c->x[2]), n * 8);
    nvnvk_submit(c, n, h);
}
/* Submitted work runs while the game continues (D-043): syncs and Finish wait for it. A sync the
 * game waits for is always reported as already signalled (NVN 1's 0), as before: the wait happens
 * here, whatever the timeout. */
static void queue_fence_sync(CpuState *c) {  /* (queue, sync, condition, flags) */
    static int nlog = -1;
    if (nlog < 0) nlog = getenv("MKW_SYNC_LOG") ? atoi(getenv("MKW_SYNC_LOG")) : 0;
    if (nlog > 0 && nvnvk_presents() > 300) {
        nlog--;
        rt_log("nvn: FenceSync 0x%llx from %s (thread 0x%x, present %llu)", (unsigned long long)c->x[1], ft_describe(c->x[30]),
               thread_current() ? thread_current()->handle : 0, (unsigned long long)nvnvk_presents());
    }
    nvnvk_fence_sync(c->x[1]);
}
static void queue_finish(CpuState *c) { (void)c; nvnvk_finish(); }
static void sync_initialize(CpuState *c) { nvnvk_sync_reset(c->x[0]); ret(c, 1); }  /* (sync, device) -> bool */
static void sync_wait(CpuState *c) {  /* (sync, timeout ns) -> NVNsyncWaitResult */
    static int nlog = -1;  /* MKW_SYNC_LOG=n: who waits for which sync (diagnostics) */
    if (nlog < 0) nlog = getenv("MKW_SYNC_LOG") ? atoi(getenv("MKW_SYNC_LOG")) : 0;
    if (nlog > 0 && nvnvk_presents() > 300) {
        nlog--;
        rt_log("nvn: SyncWait 0x%llx timeout %lld from %s (thread 0x%x, present %llu)", (unsigned long long)c->x[0], (long long)c->x[1],
               ft_describe(c->x[30]), thread_current() ? thread_current()->handle : 0, (unsigned long long)nvnvk_presents());
    }
    nvnvk_sync_wait(c->x[0]);
    ret(c, 0);
}
/* Command buffers: state in the object (every nvnCommandBuffer function is native). Nothing is
 * recorded, so memory handed in is never used: "used" is 0 and "free" is all of it. */
typedef struct { uint64_t tag, cmd_size, ctrl_size, callback, callback_data; uint32_t row_stride, image_stride, recording; void *rec; } Cmd;
static Cmd *cmd(CpuState *c) {
    Cmd *b = gptr(c->x[0]);
    if (b->tag != OBJ_TAG) rt_fatal("nvn: %s on an uninitialised command buffer", native_name(c->pc));
    return b;
}
static void cmd_initialize(CpuState *c) {  /* (cmd, device) -> bool */
    Cmd *b = gptr(c->x[0]);
    memset(b, 0, sizeof *b);
    b->tag = OBJ_TAG;
    ret(c, 1);
}
static void cmd_add_command_memory(CpuState *c) { cmd(c)->cmd_size += c->x[3]; }   /* (cmd, pool, offset, size) */
static void cmd_add_control_memory(CpuState *c) { cmd(c)->ctrl_size += c->x[2]; }   /* (cmd, memory, size) */
static void cmd_set_callback(CpuState *c) { cmd(c)->callback = c->x[1]; }
static void cmd_set_callback_data(CpuState *c) { cmd(c)->callback_data = c->x[1]; }
static void cmd_set_row_stride(CpuState *c) { cmd(c)->row_stride = (uint32_t)c->x[1]; }
static void cmd_set_image_stride(CpuState *c) { cmd(c)->image_stride = (uint32_t)c->x[1]; }
static void *rec(Cmd *b) { if (!b->rec) b->rec = calloc(1, NVNVK_REC_SIZE); return b->rec; }
static void cmd_begin_recording(CpuState *c) { Cmd *b = cmd(c); b->recording = 1; nvnvk_begin(rec(b)); }
static void cmd_end_recording(CpuState *c) {  /* -> NVNcommandHandle */
    Cmd *b = cmd(c);
    b->recording = 0;
    uint64_t h = nvnvk_end(rec(b));
    static int bt = -1;
    if (bt < 0) bt = getenv("MKW_HANDLE_BT") ? atoi(getenv("MKW_HANDLE_BT")) : 0;
    if (bt > 0 && nvnvk_last_ops() > 1000) { bt--; rt_log("handle bt: end 0x%llx (x30 %s)", (unsigned long long)h, ft_describe(c->x[30])); rt_backtrace(c); }
    ret(c, h);
}
/* (cmd, int n, const NVNtexture* const* colors, views, const NVNtexture* depth, depth view) */
static void cmd_set_render_targets(CpuState *c) {
    uint32_t n = (uint32_t)c->x[1];
    uint64_t col[8] = {0};
    if (n > 8) n = 8;
    if (c->x[2]) memcpy(col, gptr(c->x[2]), n * 8);
    for (uint32_t i = 0; i < n; i++) if (col[i]) nvnsp_used(col[i], 1);  /* sparse textures drawn into are counted (D-051) */
    if (c->x[4]) nvnsp_used(c->x[4], 1);
    nvnvk_targets(rec(cmd(c)), n, col, c->x[4]);
}
static void cmd_clear_color(CpuState *c) {  /* (cmd, int index, const float* rgba, int mask) */
    nvnvk_clear(rec(cmd(c)), (uint32_t)c->x[1], gptr(c->x[2]), (uint32_t)c->x[3]);
}
/* (cmd, src, src view, const NVNcopyRegion* src region, dst, dst view, dst region, int flags);
 * NVNcopyRegion = int x, y, z, width, height, depth. The views choose the mip level (and a first
 * layer, added to z): NVNtextureView word 1 bit 24 = levels set, bits 0-7 the first level; bit 25
 * = layers set, word 0 bits 0-15 the first layer (the SDK's setters, sdk+0x5c9570 and 0x5c95a0).
 * The game streams its world textures this way: one copy per level into a layer of a sparse array
 * (D-051). */
static void view_level_layer(uint64_t view, uint32_t *level, uint32_t *layer) {
    uint32_t w[2] = {0, 0};
    if (view) memcpy(w, gptr(view), 8);
    *level = w[1] >> 24 & 1 ? w[1] & 0xff : 0;
    *layer = w[1] >> 25 & 1 ? w[0] & 0xffff : 0;
}
static void cmd_copy_texture(CpuState *c) {
    if (!c->x[3] || !c->x[6]) return;
    nvnsp_copy_seen(c->x[1], c->x[2] ? gptr(c->x[2]) : 0, gptr(c->x[3]), c->x[4], c->x[5] ? gptr(c->x[5]) : 0, gptr(c->x[6]), (uint32_t)c->x[7]);
    int32_t sr[6], dr[6];
    uint32_t sl, sa, dl, da;
    memcpy(sr, gptr(c->x[3]), sizeof sr);
    memcpy(dr, gptr(c->x[6]), sizeof dr);
    view_level_layer(c->x[2], &sl, &sa);
    view_level_layer(c->x[5], &dl, &da);
    sr[2] += (int32_t)sa;
    dr[2] += (int32_t)da;
    nvnvk_copy(rec(cmd(c)), c->x[1], sr, sl, c->x[4], dr, dl);
}
static void cmd_call_commands(CpuState *c) {  /* (cmd, int n, const NVNcommandHandle*) */
    const uint64_t *h = gptr(c->x[2]);
    for (uint64_t i = 0; i < c->x[1] && i < 64; i++) nvnvk_call(rec(cmd(c)), h[i]);
}
static long mprobe_left;  /* MKW_MESH_PROBE (diagnostics, below) */
static struct MLast { uint64_t cmd, prog; uint32_t mask; } mlast[256];
static void mprobe_draw(CpuState *c);
static void cmd_draw(CpuState *c) { (void)c; nvnvk_count_draw(); }
/* Mesh-shader draws (D-045). DrawMeshTasks(cmd, first, count): the only one the game calls up to its
 * title screen (first 0, count 1 in every call seen). The indirect and 3D variants are counted, not
 * drawn, and logged once each so that a scene that uses them shows up. */
static void cmd_draw_mesh(CpuState *c) {
    if (mprobe_left > 0) mprobe_draw(c);
    nvnvk_draw_mesh(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)c->x[2]);
}
static void mesh_other(CpuState *c, const char *what, int *logged) {
    if (!(*logged)++) rt_log("nvn: %s(0x%llx, 0x%llx, 0x%llx, 0x%llx) is not drawn yet (D-045)", what, (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                             (unsigned long long)c->x[3], (unsigned long long)c->x[4]);
    nvnvk_count_draw();
}
static void cmd_mesh_indirect(CpuState *c) { static int l; mesh_other(c, "nvnCommandBufferDrawMeshTasksIndirect", &l); }
static void cmd_mesh_multi(CpuState *c) { static int l; mesh_other(c, "nvnCommandBufferMultiDrawMeshTasksIndirect", &l); }
static void cmd_mesh_multi_count(CpuState *c) { static int l; mesh_other(c, "nvnCommandBufferMultiDrawMeshTasksIndirectCount", &l); }
static void cmd_mesh_3d(CpuState *c) { static int l; mesh_other(c, "nvnCommandBufferDrawMeshTasks3D", &l); }
static void cmd_mesh_3d_indirect(CpuState *c) { static int l; mesh_other(c, "nvnCommandBufferDrawMeshTasks3DIndirect", &l); }

/* ---- draw state and draws (recorded for nvn_vk.c; argument orders are NVN 1's C API, and the
 * values the game passes are range-checked below as a sanity check of that assumption) ---- */
static float fv(CpuState *c, int i) { float f; memcpy(&f, c->vreg[i], 4); return f; }
static void cmd_clear_depth_stencil(CpuState *c) {  /* (cmd, float depth, bool depth mask, int stencil, int stencil mask) */
    nvnvk_clear_ds(rec(cmd(c)), fv(c, 0), (uint32_t)(c->x[1] & 0xff), (uint32_t)c->x[2], (uint32_t)c->x[3]);
}
static void cmd_set_recording_mode(CpuState *c) {
    static int n;
    if (n++ < 6) rt_log("nvn: SetRecordingMode(0x%llx, 0x%llx, 0x%llx)", (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3]);
}
/* MKW_COMPUTE_PROBE (diagnostics): per command buffer, the compute program and the compute-stage
 * (stage 5) bindings, logged once per distinct combination at each dispatch. */
typedef struct { uint64_t cmd, prog; uint32_t ssbo, tex, img; } CProbe;
static CProbe cprobes[512];
static pthread_mutex_t cprobe_lock = PTHREAD_MUTEX_INITIALIZER;
static int cprobe_on(void) { static int on = -1; if (on < 0) on = getenv("MKW_COMPUTE_PROBE") ? 1 : 0; return on; }
static void cprobe_note(uint64_t cmdp, int kind, uint64_t v, uint32_t slot) {
    if (!cprobe_on()) return;
    pthread_mutex_lock(&cprobe_lock);
    CProbe *e = &cprobes[(cmdp >> 4) % 512];
    if (e->cmd != cmdp) { memset(e, 0, sizeof *e); e->cmd = cmdp; }
    if (kind == 0) e->prog = v;
    else if (slot < 32) {
        uint32_t *m = kind == 1 ? &e->ssbo : kind == 2 ? &e->tex : &e->img;
        if (v) *m |= 1u << slot; else *m &= ~(1u << slot);
    }
    pthread_mutex_unlock(&cprobe_lock);
}
static void cprobe_dispatch(uint64_t cmdp, const char *what) {
    if (!cprobe_on()) return;
    static uint64_t seen[4096];
    pthread_mutex_lock(&cprobe_lock);
    CProbe e = cprobes[(cmdp >> 4) % 512];
    pthread_mutex_unlock(&cprobe_lock);
    if (e.cmd != cmdp) return;
    ShaderProgram sp;
    uint64_t hash = 0;
    if (e.prog && shader_program_get(e.prog, &sp)) for (uint32_t i = 0; i < sp.count; i++) if (sp.hash[i]) hash = sp.hash[i];
    uint64_t key = nvsh_cache_hash(&e.prog, 8) ^ hash ^ ((uint64_t)e.ssbo << 1) ^ ((uint64_t)e.tex << 20) ^ ((uint64_t)e.img << 40);
    uint32_t h = (uint32_t)(key % 4096);
    for (uint32_t k = 0; k < 4096; k++, h = (h + 1) % 4096) {
        if (seen[h] == key) return;
        if (!seen[h]) { seen[h] = key; break; }
    }
    rt_log("compute probe: %s program %016llx ssbo %08x tex %08x img %08x", what, (unsigned long long)hash, e.ssbo, e.tex, e.img);
}

/* MKW_MESH_PROBE=n (diagnostics): the first n programs bound with task/mesh stage bits (0x40,
 * 0x80): their shader data as given to nvnProgramSetShaders, program headers and control heads. */
typedef struct { uint64_t prog, sd[18]; uint32_t n, sw; } MProbe;
static MProbe *mprobes;
static pthread_mutex_t mprobe_lock = PTHREAD_MUTEX_INITIALIZER;
static void mprobe_set(uint64_t prog, uint32_t n, uint32_t sw, const uint64_t *sd) {
    static int init;
    if (!init) { init = 1; mprobe_left = getenv("MKW_MESH_PROBE") ? atol(getenv("MKW_MESH_PROBE")) : 0; }
    if (!mprobe_left) return;
    pthread_mutex_lock(&mprobe_lock);
    if (!mprobes) mprobes = calloc(8192, sizeof *mprobes);
    uint32_t h = (uint32_t)((prog >> 3) % 8192);
    while (mprobes[h].prog && mprobes[h].prog != prog) h = (h + 1) % 8192;
    mprobes[h].prog = prog; mprobes[h].n = n > 6 ? 6 : n; mprobes[h].sw = sw;
    memset(mprobes[h].sd, 0, sizeof mprobes[h].sd);
    memcpy(mprobes[h].sd, sd, (size_t)mprobes[h].n * sw * 8);
    pthread_mutex_unlock(&mprobe_lock);
}
static void *gpu_cpu(uint64_t gpu, uint64_t size);
static void mprobe_bind(uint64_t prog, uint32_t mask) {
    if (mprobe_left <= 0 || !(mask & 0xc0)) return;
    static uint64_t seen[1024];
    static int nseen;
    pthread_mutex_lock(&mprobe_lock);
    for (int k = 0; k < nseen; k++) if (seen[k] == prog) { pthread_mutex_unlock(&mprobe_lock); return; }
    if (nseen < 1024) seen[nseen++] = prog;
    MProbe e = {0};
    if (mprobes) {
        uint32_t h = (uint32_t)((prog >> 3) % 8192);
        while (mprobes[h].prog && mprobes[h].prog != prog) h = (h + 1) % 8192;
        e = mprobes[h];
    }
    mprobe_left--;
    pthread_mutex_unlock(&mprobe_lock);
    rt_log("mesh probe: program 0x%llx mask 0x%x, %u stages (stride %u words)", (unsigned long long)prog, mask, e.n, e.sw);
    for (uint32_t i = 0; i < e.n; i++) {
        const uint64_t *en = e.sd + i * e.sw;
        const uint32_t *code = gpu_cpu(en[0], 0x100);
        const uint32_t *ctl = gptr(en[1]);
        rt_log("  stage %u: code 0x%llx control 0x%llx third 0x%llx", i, (unsigned long long)en[0], (unsigned long long)en[1],
               (unsigned long long)(e.sw == 3 ? en[2] : 0));
        for (int k = 0; code && k < 64; k += 8)
            rt_log("  code +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", k * 4, code[k], code[k + 1], code[k + 2], code[k + 3], code[k + 4],
                   code[k + 5], code[k + 6], code[k + 7]);
        for (int k = 0; ctl && k < ((ctl[0x54 / 4] >> 16 & 0xff) >= 6 ? 512 : 64); k += 8)
            rt_log("  ctl +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", k * 4, ctl[k], ctl[k + 1], ctl[k + 2], ctl[k + 3], ctl[k + 4], ctl[k + 5],
                   ctl[k + 6], ctl[k + 7]);
        if (code) {
            MemRegion m;
            mem_query((uint64_t)(uintptr_t)code, &m);
            uint64_t lim = m.base + m.size > (uint64_t)(uintptr_t)code ? m.base + m.size - (uint64_t)(uintptr_t)code : 0;
            size_t size = nvsh_cache_program_size(code, lim > (4u << 20) ? (4u << 20) : lim);
            rt_log("  stage %u: program size %zu, hash %016llx", i, size, size ? (unsigned long long)nvsh_cache_hash(code, size) : 0ull);
        }
    }
}

static void mprobe_draw(CpuState *c) {
    static int n;
    int k = (int)((c->x[0] >> 4) % 256);
    if (n++ < 30) rt_log("mesh probe: DrawMeshTasks(%llu, %llu) program 0x%llx mask 0x%x", (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                         (unsigned long long)(mlast[k].cmd == c->x[0] ? mlast[k].prog : 0), mlast[k].mask);
    if (mlast[k].cmd == c->x[0]) mprobe_bind(mlast[k].prog, 0xc0);
}

static void cmd_bind_program(CpuState *c) {  /* (cmd, program, stage bits) */
    static uint64_t hist[64], n;
    hist[c->x[2] & 63]++;
    if (++n == 200000) {
        char b[512] = "";
        for (int i = 0, o = 0; i < 64; i++) if (hist[i]) o += snprintf(b + o, sizeof b - (size_t)o, " 0x%x:%llu", i, (unsigned long long)hist[i]);
        rt_log("nvn: BindProgram stage masks:%s", b);
    }
    if (c->x[2] & 0x20) cprobe_note(c->x[0], 0, c->x[1], 0);
    if (mprobe_left > 0) { int k = (int)((c->x[0] >> 4) % 256); mlast[k].cmd = c->x[0]; mlast[k].prog = c->x[1]; mlast[k].mask = (uint32_t)c->x[2]; }
    nvnvk_program(rec(cmd(c)), c->x[1], (uint32_t)c->x[2]);
}
static void cmd_bind_vattrib(CpuState *c) {  /* (cmd, int n, const NVNvertexAttribState*: 4 bytes each) */
    uint32_t n = (uint32_t)c->x[1] > 16 ? 16 : (uint32_t)c->x[1];
    uint32_t w[16] = {0};
    if (c->x[2]) memcpy(w, gptr(c->x[2]), n * 4);
    nvnvk_vattrib(rec(cmd(c)), n, w);
}
static void cmd_bind_vstream(CpuState *c) {  /* (cmd, int n, const NVNvertexStreamState*: stride, divisor) */
    uint32_t n = (uint32_t)c->x[1] > 16 ? 16 : (uint32_t)c->x[1];
    uint32_t w[32] = {0};
    if (c->x[2]) memcpy(w, gptr(c->x[2]), n * 8);
    nvnvk_vstream(rec(cmd(c)), n, w);
}
static void cmd_bind_vbuf(CpuState *c) { nvnvk_vbuf(rec(cmd(c)), (uint32_t)c->x[1], c->x[2], c->x[3]); }  /* (cmd, index, address, size) */
static void cmd_bind_vbufs(CpuState *c) {  /* (cmd, first, count, const NVNbufferRange*) */
    const uint64_t *r = gptr(c->x[3]);
    for (uint64_t i = 0; r && i < c->x[2] && i < 16; i++) nvnvk_vbuf(rec(cmd(c)), (uint32_t)(c->x[1] + i), r[2 * i], r[2 * i + 1]);
}
static uint64_t stage_hist[2][8];
static void stage_count(int kind, uint64_t stage) {
    __atomic_add_fetch(&stage_hist[kind][stage < 7 ? stage : 7], 1, __ATOMIC_RELAXED);
    static uint64_t n;
    if (__atomic_add_fetch(&n, 1, __ATOMIC_RELAXED) == 2000000)
        rt_log("nvn: stage values: BindTexture %llu %llu %llu %llu %llu %llu %llu %llu; BindUniformBuffer %llu %llu %llu %llu %llu %llu %llu %llu",
               (unsigned long long)stage_hist[0][0], (unsigned long long)stage_hist[0][1], (unsigned long long)stage_hist[0][2], (unsigned long long)stage_hist[0][3],
               (unsigned long long)stage_hist[0][4], (unsigned long long)stage_hist[0][5], (unsigned long long)stage_hist[0][6], (unsigned long long)stage_hist[0][7],
               (unsigned long long)stage_hist[1][0], (unsigned long long)stage_hist[1][1], (unsigned long long)stage_hist[1][2], (unsigned long long)stage_hist[1][3],
               (unsigned long long)stage_hist[1][4], (unsigned long long)stage_hist[1][5], (unsigned long long)stage_hist[1][6], (unsigned long long)stage_hist[1][7]);
}
static void cmd_bind_ubo(CpuState *c) { stage_count(1, c->x[1]); nvnvk_ubo(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)c->x[2], c->x[3], c->x[4]); }  /* (cmd, stage, index, address, size) */
static void cmd_bind_ubos(CpuState *c) {  /* (cmd, stage, first, count, const NVNbufferRange*) */
    const uint64_t *r = gptr(c->x[4]);
    for (uint64_t i = 0; r && i < c->x[3] && i < 18; i++) nvnvk_ubo(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)(c->x[2] + i), r[2 * i], r[2 * i + 1]);
}
static void cmd_bind_texture(CpuState *c) { stage_count(0, c->x[1]); if (c->x[1] == 5) cprobe_note(c->x[0], 2, c->x[3], (uint32_t)c->x[2]); nvnvk_tex(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)c->x[2], c->x[3]); }  /* (cmd, stage, index, handle) */
static void cmd_bind_textures(CpuState *c) {  /* (cmd, stage, first, count, const NVNtextureHandle*) */
    const uint64_t *h = gptr(c->x[4]);
    for (uint64_t i = 0; h && i < c->x[3] && i < 32; i++) {
        if (c->x[1] == 5) cprobe_note(c->x[0], 2, h[i], (uint32_t)(c->x[2] + i));
        nvnvk_tex(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)(c->x[2] + i), h[i]);
    }
}
static void cmd_bind_image(CpuState *c) {  /* (cmd, stage, index, image handle) */
    if (c->x[1] == 5) cprobe_note(c->x[0], 3, c->x[3], (uint32_t)c->x[2]);
    nvnvk_image(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)c->x[2], c->x[3]);
}
static void cmd_bind_images(CpuState *c) {  /* (cmd, stage, first, count, const NVNimageHandle*) */
    const uint64_t *h = gptr(c->x[4]);
    for (uint64_t i = 0; h && i < c->x[3] && i < 32; i++) {
        if (c->x[1] == 5) cprobe_note(c->x[0], 3, h[i], (uint32_t)(c->x[2] + i));
        nvnvk_image(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)(c->x[2] + i), h[i]);
    }
}
static uint32_t w32(uint64_t a, int i) { uint32_t v = 0; if (a) memcpy(&v, (const uint8_t *)gptr(a) + 4 * i, 4); return v; }
static void cmd_bind_blend(CpuState *c) { nvnvk_state(rec(cmd(c)), NVNVK_BLEND, w32(c->x[1], 0), w32(c->x[1], 1)); }
static void cmd_bind_color(CpuState *c) { nvnvk_state(rec(cmd(c)), NVNVK_COLOR, w32(c->x[1], 0), 0); }
static void cmd_bind_cmask(CpuState *c) { nvnvk_state(rec(cmd(c)), NVNVK_CMASK, w32(c->x[1], 0), 0); }
static void cmd_bind_depth(CpuState *c) { nvnvk_state(rec(cmd(c)), NVNVK_DEPTH, w32(c->x[1], 0), w32(c->x[1], 1)); }
static void cmd_bind_poly(CpuState *c) { nvnvk_state(rec(cmd(c)), NVNVK_POLY, w32(c->x[1], 0), 0); }
static void cmd_set_viewport(CpuState *c) {  /* (cmd, int x, y, w, h) */
    float v[4] = {(float)(int32_t)c->x[1], (float)(int32_t)c->x[2], (float)(int32_t)c->x[3], (float)(int32_t)c->x[4]};
    nvnvk_viewport(rec(cmd(c)), 0, v);
}
static void cmd_set_viewports(CpuState *c) {  /* (cmd, first, count, const float* xywh) */
    const float *v = gptr(c->x[3]);
    for (uint64_t i = 0; v && i < c->x[2] && i < 16; i++) nvnvk_viewport(rec(cmd(c)), (uint32_t)(c->x[1] + i), v + 4 * i);
}
static void cmd_set_scissor(CpuState *c) {  /* (cmd, int x, y, w, h) */
    int32_t s4[4] = {(int32_t)c->x[1], (int32_t)c->x[2], (int32_t)c->x[3], (int32_t)c->x[4]};
    nvnvk_scissor(rec(cmd(c)), 0, s4);
}
static void cmd_set_scissors(CpuState *c) {  /* (cmd, first, count, const int* xywh) */
    const int32_t *v = gptr(c->x[3]);
    for (uint64_t i = 0; v && i < c->x[2] && i < 16; i++) nvnvk_scissor(rec(cmd(c)), (uint32_t)(c->x[1] + i), v + 4 * i);
}
/* Blend colour and stencil values: arguments as in NVN 1 (UNVERIFIED for NVN 2): (cmd, const float
 * rgba[4]); (cmd, faces, value) with faces bit 0 front, bit 1 back. */
/* PushGraphicsConstants(cmd, int slot, int offset, int size, const void *data) (sdk+0x5d34b0, per
 * kartnative's reading: bytes, clamped to 256, below 4 nothing). MKW pushes {1/W, 1/H, W, H} into
 * slot 0 for its five SMAA programs. */
static void cmd_push_graphics_constants(CpuState *c) {
    static int logged;
    if (logged++ < 4) {
        const float *f = gptr(c->x[4]);
        rt_log("nvn: PushGraphicsConstants slot %llu offset %llu size %llu: %g %g %g %g", (unsigned long long)c->x[1],
               (unsigned long long)c->x[2], (unsigned long long)c->x[3], f[0], f[1], f[2], f[3]);
    }
    nvnvk_push_constants(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)c->x[2], gptr(c->x[4]), (uint32_t)c->x[3]);
}
static void cmd_set_blend_color(CpuState *c) { nvnvk_blend_color(rec(cmd(c)), gptr(c->x[1])); }
static void cmd_set_stencil_ref(CpuState *c) { nvnvk_stencil(rec(cmd(c)), 0, (uint32_t)c->x[1], (uint32_t)c->x[2]); }
static void cmd_set_stencil_value_mask(CpuState *c) { nvnvk_stencil(rec(cmd(c)), 1, (uint32_t)c->x[1], (uint32_t)c->x[2]); }
static void cmd_set_stencil_mask(CpuState *c) { nvnvk_stencil(rec(cmd(c)), 2, (uint32_t)c->x[1], (uint32_t)c->x[2]); }
static void cmd_set_depth_range(CpuState *c) { nvnvk_depth_range(rec(cmd(c)), fv(c, 0), fv(c, 1)); }  /* (cmd, float near, float far) */
/* (cmd, buffer address, buffer size, update offset, update size, const void* data) */
static void cmd_update_ubo(CpuState *c) { nvnvk_ubo_update(rec(cmd(c)), c->x[1] + c->x[3], gptr(c->x[5]), (uint32_t)c->x[4]); }
/* (cmd, stage, index, address, size): recorded for the storage-buffer path (driver bank 0, D-038). */
static void cmd_bind_ssbo(CpuState *c) {
    static uint64_t hist[8][32], n;
    if (c->x[1] < 8 && c->x[2] < 32) hist[c->x[1]][c->x[2]]++;
    if (++n == 300000) {
        for (int st = 0; st < 8; st++) {
            char b[400] = "";
            for (int i = 0, o = 0; i < 32; i++) if (hist[st][i]) o += snprintf(b + o, sizeof b - (size_t)o, " %d:%llu", i, (unsigned long long)hist[st][i]);
            if (*b) rt_log("nvn: BindStorageBuffer stage %d:%s", st, b);
        }
    }
    if (c->x[1] == 5) cprobe_note(c->x[0], 1, c->x[3], (uint32_t)c->x[2]);
    nvnvk_ssbo(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)c->x[2], c->x[3], c->x[4]);
}
static void cmd_bind_ssbos(CpuState *c) {  /* (cmd, stage, first, count, const NVNbufferRange*) */
    const uint64_t *r = gptr(c->x[4]);
    for (uint64_t i = 0; r && i < c->x[3] && i < 32; i++) {
        if (c->x[1] == 5) cprobe_note(c->x[0], 1, r[2 * i], (uint32_t)(c->x[2] + i));
        nvnvk_ssbo(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)(c->x[2] + i), r[2 * i], r[2 * i + 1]);
    }
}
static void cmd_set_texture_pool(CpuState *c) { nvnvk_pool(rec(cmd(c)), 0, c->x[1]); }
static void cmd_set_sampler_pool(CpuState *c) { nvnvk_pool(rec(cmd(c)), 1, c->x[1]); }
static void draw_check(const NvnvkDraw *d, const char *what) {
    static int logged;
    if (d->mode > 14 || d->index_type > 2 || d->count > (1u << 26)) {
        if (logged++ < 8) rt_log("nvn: %s with implausible arguments (mode %u, type %u, count %u): argument order?", what, d->mode, d->index_type, d->count);
    }
}
static void cmd_draw_arrays(CpuState *c) {  /* (cmd, mode, first, count) */
    NvnvkDraw d = {.mode = (uint32_t)c->x[1], .first = (uint32_t)c->x[2], .count = (uint32_t)c->x[3], .instances = 1};
    draw_check(&d, "DrawArrays");
    nvnvk_draw(rec(cmd(c)), &d);
}
static void cmd_draw_arrays_instanced(CpuState *c) {  /* (cmd, mode, first, count, base instance, instance count) */
    NvnvkDraw d = {.mode = (uint32_t)c->x[1], .first = (uint32_t)c->x[2], .count = (uint32_t)c->x[3], .base_instance = (uint32_t)c->x[4],
                   .instances = (uint32_t)c->x[5]};
    draw_check(&d, "DrawArraysInstanced");
    nvnvk_draw(rec(cmd(c)), &d);
}
static void cmd_draw_elements(CpuState *c) {  /* (cmd, mode, type, count, index address) */
    NvnvkDraw d = {.mode = (uint32_t)c->x[1], .index_type = (uint32_t)c->x[2], .count = (uint32_t)c->x[3], .index_addr = c->x[4],
                   .indexed = 1, .instances = 1};
    draw_check(&d, "DrawElements");
    nvnvk_draw(rec(cmd(c)), &d);
}
static void cmd_draw_elements_base_vertex(CpuState *c) {  /* (cmd, mode, type, count, index address, base vertex) */
    NvnvkDraw d = {.mode = (uint32_t)c->x[1], .index_type = (uint32_t)c->x[2], .count = (uint32_t)c->x[3], .index_addr = c->x[4],
                   .base_vertex = (int32_t)c->x[5], .indexed = 1, .instances = 1};
    draw_check(&d, "DrawElementsBaseVertex");
    nvnvk_draw(rec(cmd(c)), &d);
}
/* Indirect draws (NVN 1 argument orders, UNVERIFIED): the arguments are read by the GPU. */
static void cmd_draw_arrays_indirect(CpuState *c) {  /* (cmd, mode, indirect address) */
    NvnvkDraw d = {.mode = (uint32_t)c->x[1], .indirect_addr = c->x[2], .max_draws = 1, .stride = 16, .instances = 1};
    nvnvk_draw(rec(cmd(c)), &d);
}
static void cmd_draw_elements_indirect(CpuState *c) {  /* (cmd, mode, type, index address, indirect address) */
    NvnvkDraw d = {.mode = (uint32_t)c->x[1], .index_type = (uint32_t)c->x[2], .index_addr = c->x[3], .indirect_addr = c->x[4], .indexed = 1,
                   .max_draws = 1, .stride = 20, .instances = 1};
    nvnvk_draw(rec(cmd(c)), &d);
}
/* (cmd, mode, type, index address, indirect address, parameter (count) address, int max draws, ptrdiff_t stride) */
static void cmd_multi_draw_elements_indirect_count(CpuState *c) {
    NvnvkDraw d = {.mode = (uint32_t)c->x[1], .index_type = (uint32_t)c->x[2], .index_addr = c->x[3], .indirect_addr = c->x[4],
                   .count_addr = c->x[5], .max_draws = (uint32_t)c->x[6], .stride = (uint32_t)c->x[7], .indexed = 1, .instances = 1};
    nvnvk_draw(rec(cmd(c)), &d);
}
static void cmd_draw_elements_instanced(CpuState *c) {  /* (cmd, mode, type, count, index address, base vertex, base instance, instances) */
    NvnvkDraw d = {.mode = (uint32_t)c->x[1], .index_type = (uint32_t)c->x[2], .count = (uint32_t)c->x[3], .index_addr = c->x[4],
                   .base_vertex = (int32_t)c->x[5], .base_instance = (uint32_t)c->x[6], .instances = (uint32_t)c->x[7], .indexed = 1};
    draw_check(&d, "DrawElementsInstanced");
    nvnvk_draw(rec(cmd(c)), &d);
}
static void device_set_origin(CpuState *c) { nvnvk_set_modes((int)c->x[1], -1); }
static void device_set_depth_mode(CpuState *c) { nvnvk_set_modes(-1, (int)c->x[1]); }
static void cmd_dispatch(CpuState *c) {  /* (cmd, x, y, z) */
    cprobe_dispatch(c->x[0], "DispatchCompute");
    nvnvk_count_dispatch();
    nvnvk_dispatch(rec(cmd(c)), (uint32_t)c->x[1], (uint32_t)c->x[2], (uint32_t)c->x[3], 0);
}
static void cmd_dispatch_indirect(CpuState *c) {  /* (cmd, GPU address of x, y, z) */
    cprobe_dispatch(c->x[0], "DispatchComputeIndirect");
    nvnvk_count_dispatch();
    nvnvk_dispatch(rec(cmd(c)), 0, 0, 0, c->x[1]);
}
static void cmd_command_size(CpuState *c) { ret(c, cmd(c)->cmd_size); }
static void cmd_control_size(CpuState *c) { ret(c, cmd(c)->ctrl_size); }
/* Memory "used" by what is recorded: the game skips command buffers that used none (D-035), and
 * waits for memory to be returned when they look full. Commands are not written to guest memory,
 * so the amount is nominal: one byte per recorded op, at most a quarter of the memory added. */
static uint64_t used_of(Cmd *b, uint64_t size) {
    if (!rt_draws) return 0;  /* without draws the old answer (nothing used): see D-035 on the stall */
    uint64_t u = (uint64_t)nvnvk_rec_ops(rec(b));
    if (size && u > size / 4) u = size / 4;
    return u ? u : 0;
}
static void cmd_command_used(CpuState *c) { Cmd *b = cmd(c); ret(c, used_of(b, b->cmd_size)); }
static void cmd_command_free(CpuState *c) { Cmd *b = cmd(c); ret(c, b->cmd_size - used_of(b, b->cmd_size)); }
static void cmd_control_used(CpuState *c) { Cmd *b = cmd(c); ret(c, used_of(b, b->ctrl_size)); }
static void cmd_control_free(CpuState *c) { Cmd *b = cmd(c); ret(c, b->ctrl_size - used_of(b, b->ctrl_size)); }
static void cmd_get_callback(CpuState *c) { ret(c, cmd(c)->callback); }
static void cmd_get_callback_data(CpuState *c) { ret(c, cmd(c)->callback_data); }
static void cmd_row_stride(CpuState *c) { ret(c, cmd(c)->row_stride); }
static void cmd_image_stride(CpuState *c) { ret(c, cmd(c)->image_stride); }
static void cmd_is_recording(CpuState *c) { ret(c, cmd(c)->recording); }

/* ---- objects made from builders ----
 * The object's first 16 bytes hold a tag and a guest copy of the builder it was made from; its
 * getters forward to the SDK's builder getters on that copy ("nvnTextureGetWidth" ->
 * "nvnTextureBuilderGetWidth"), so values come back exactly as the SDK would compute them. */
typedef struct { uint64_t tag, builder; } Obj;

static void obj_from_builder(CpuState *c) {  /* (object, builder) -> bool */
    Obj *o = gptr(c->x[0]);
    o->tag = OBJ_TAG;
    o->builder = guest_alloc(256);
    memcpy(gptr(o->builder), gptr(c->x[1]), 256);  /* builders are under 0x70 bytes (their SetDefaults) */
    ret(c, 1);
}
static Obj *obj(CpuState *c) {
    Obj *o = gptr(c->x[0]);
    if (o->tag != OBJ_TAG) rt_fatal("nvn: %s on an uninitialised object", native_name(c->pc));
    return o;
}
static uint64_t builder_get(CpuState *c, const char *getter) {
    Obj *o = obj(c);
    return SDK(c, getter, o->builder, c->x[1], c->x[2], c->x[3]);
}
static void obj_get_from_builder(CpuState *c) {  /* nvnXGetY -> nvnXBuilderGetY on the copy */
    const char *n = native_name(c->pc), *g = strstr(n, "Get");
    char b[96];
    snprintf(b, sizeof b, "%.*sBuilder%s", (int)(g - n), n, g);
    ret(c, builder_get(c, b));
}
static void obj_finalize(CpuState *c) { ((Obj *)gptr(c->x[0]))->tag = 0; }
static TexInfo texture_info(CpuState *c, uint64_t tex);
static uint64_t pool_gpu(uint64_t pool_obj, uint64_t off);
/* nvnTextureInitialize. A sparse texture (builder flag 0x20, +32) is registered with nvn_sparse.c
 * (D-051) together with the SDK's own tile layout for it and the pages already mapped. */
static void texture_initialize(CpuState *c) {
    uint64_t tex = c->x[0];
    obj_from_builder(c);
    Obj *o = gptr(tex);
    uint32_t flags;
    memcpy(&flags, gptr(o->builder + 32), 4);
    if (!(flags & 0x20)) return;
    TexInfo ti = texture_info(c, tex);
    int32_t lay[4] = {0};
    SDK(c, "nvnTextureBuilderGetSparseTileLayout", o->builder, (uint64_t)(uintptr_t)lay);
    uint64_t gpu = pool_gpu(SDK(c, "nvnTextureBuilderGetMemoryPool", o->builder), SDK(c, "nvnTextureBuilderGetMemoryOffset", o->builder));
    nvnsp_texture_created(tex, &ti, gpu, lay);
    vmap_replay(gpu, ti.storage_size);
    c->x[0] = 1;
}
static void texture_sparse_layout(CpuState *c) {  /* (texture, NVNtextureSparseTileLayout* out): the SDK's builder getter on the copy */
    uint64_t tex = c->x[0], out = c->x[1], builder = obj(c)->builder;
    SDK(c, "nvnTextureBuilderGetSparseTileLayout", builder, out);
    if (out) nvnsp_layout_asked(tex, gptr(out));
}
static void texture_finalize(CpuState *c) { nvnsp_texture_finalized(c->x[0]); nvnvk_texture_finalized(c->x[0]); obj_finalize(c); }
static void texture_pool_register(CpuState *c) { nvnvk_register_texture(c->x[0], (uint32_t)c->x[1], c->x[2], c->x[3] ? gptr(c->x[3]) : 0); }  /* (pool, id, texture, view) */
static void sampler_pool_register(CpuState *c) {  /* (pool, id, sampler): the sampler's builder copy (nvn_vk.c) */
    Obj *o = gptr(c->x[2]);
    if (!o || o->tag != OBJ_TAG) return;
    uint32_t w[6];
    const uint8_t *b = gptr(o->builder);
    memcpy(w, b + 8, 16);
    memcpy(w + 4, b + 44, 8);
    nvnvk_register_sampler(c->x[0], (uint32_t)c->x[1], c->x[2], w);
}

/* GPU address of (pool, offset) and its CPU storage. */
static uint64_t pool_gpu(uint64_t pool_obj, uint64_t off) { Pool *p = gptr(pool_obj); return p ? p->gpu + off : 0; }
static uint64_t pool_cpu(uint64_t pool_obj, uint64_t off) { Pool *p = gptr(pool_obj); return p && p->storage ? p->storage + off : 0; }

static void buffer_address(CpuState *c) {
    ret(c, pool_gpu(builder_get(c, "nvnBufferBuilderGetMemoryPool"), builder_get(c, "nvnBufferBuilderGetMemoryOffset")));
}
static void buffer_map(CpuState *c) {
    ret(c, pool_cpu(builder_get(c, "nvnBufferBuilderGetMemoryPool"), builder_get(c, "nvnBufferBuilderGetMemoryOffset")));
}
static void texture_address(CpuState *c) {
    ret(c, pool_gpu(builder_get(c, "nvnTextureBuilderGetMemoryPool"), builder_get(c, "nvnTextureBuilderGetMemoryOffset")));
}
static uint64_t next_debug_id = 1;
static void debug_id(CpuState *c) { ret(c, __atomic_fetch_add(&next_debug_id, 1, __ATOMIC_RELAXED)); }

/* Texture and sampler pools: (pool, memory pool, offset, count) -> bool; state in the object. */
typedef struct { uint64_t tag, mem_pool, offset, count; } DescPool;
static void desc_pool_initialize(CpuState *c) {
    DescPool *p = gptr(c->x[0]);
    p->tag = OBJ_TAG; p->mem_pool = c->x[1]; p->offset = c->x[2]; p->count = (uint32_t)c->x[3];
    ret(c, 1);
}
static void desc_pool_mem_pool(CpuState *c) { ret(c, ((DescPool *)gptr(c->x[0]))->mem_pool); }
static void desc_pool_offset(CpuState *c) { ret(c, ((DescPool *)gptr(c->x[0]))->offset); }
static void desc_pool_size(CpuState *c) { ret(c, ((DescPool *)gptr(c->x[0]))->count); }

/* Programs: shaders are recorded for the shader translator (Phase 3); nothing runs. */
static uint64_t shader_sets;
static void *gpu_cpu(uint64_t gpu, uint64_t size);
/* (program, count, const NVNshaderData*) -> bool. NVNshaderData is {code GPU address, control}; the
 * Ext form's entries are 24 bytes {code, control, one more word} (stride read from the SDK's
 * nvnProgramSetShadersExt, sdk+0x5c03f0, which splits them into 16-byte entries plus the third word). */
static void program_set_shaders_n(CpuState *c, unsigned stride_words);
static void program_set_shaders(CpuState *c) { program_set_shaders_n(c, 2); }
static void program_set_shaders_ext(CpuState *c) { program_set_shaders_n(c, 3); }
static void program_set_shaders_n(CpuState *c, unsigned sw) {
    if (++shader_sets % 100 == 1) rt_log("nvn: nvnProgramSetShaders #%llu (%llu stages)", (unsigned long long)shader_sets, (unsigned long long)c->x[1]);
    /* MKW_SHADER_PROBE=n: describe the first n programs' shader data (code address, control section
     * head, and whether a SPIR-V module is inside the control section's first 256 KiB). */
    static long probe = -1;
    if (probe < 0) probe = getenv("MKW_SHADER_PROBE") ? atol(getenv("MKW_SHADER_PROBE")) : 0;
    if ((long)shader_sets <= probe) {
        const uint64_t *sd = gptr(c->x[2]);
        for (uint64_t i = 0; i < c->x[1] && i < 6; i++) {
            uint64_t code = sd[i * sw], ctrl = sd[i * sw + 1];
            const uint32_t *w = gptr(ctrl);
            long spirv = -1;
            MemRegion m;
            mem_query(ctrl, &m);
            uint64_t lim = m.base + m.size > ctrl ? m.base + m.size - ctrl : 0;
            if (lim > (256u << 10)) lim = 256u << 10;
            for (uint64_t k = 0; k + 4 <= lim; k += 4) if (w[k / 4] == 0x07230203u) { spirv = (long)k; break; }
            if (getenv("MKW_SHADER_DUMP") && shader_sets == (uint64_t)atol(getenv("MKW_SHADER_DUMP")) && lim) {
                char path[256];
                snprintf(path, sizeof path, "%s/shader-%llu-%llu.ctrl", getenv("MKW_SHADER_DUMP_DIR") ? getenv("MKW_SHADER_DUMP_DIR") : ".",
                         (unsigned long long)shader_sets, (unsigned long long)i);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(w, 1, lim > 0x4000 ? 0x4000 : lim, f); fclose(f); }
            }
            rt_log("  shader %llu: code 0x%llx control 0x%llx: %08x %08x %08x %08x %08x %08x %08x %08x; SPIR-V at %ld",
                   (unsigned long long)i, (unsigned long long)code, (unsigned long long)ctrl, w[0], w[1], w[2], w[3], w[4], w[5],
                   w[6], w[7], spirv);
        }
    }
    /* Each stage: its code's CPU address and how far it can be read (to the end of its memory
     * region), for the shader cache's hash (runtime/shaders.c). */
    uint64_t cpu[SHADER_MAX_STAGES] = {0}, lim[SHADER_MAX_STAGES] = {0};
    const uint64_t *sd = gptr(c->x[2]);
    mprobe_set(c->x[0], (uint32_t)c->x[1], sw, sd);
    uint32_t n = (uint32_t)(c->x[1] < SHADER_MAX_STAGES ? c->x[1] : SHADER_MAX_STAGES);
    for (uint32_t i = 0; i < n; i++) {
        void *p = gpu_cpu(sd[i * sw], 0x90);
        if (!p) continue;
        MemRegion m;
        cpu[i] = (uint64_t)(uintptr_t)p;
        mem_query(cpu[i], &m);
        lim[i] = m.base + m.size > cpu[i] ? m.base + m.size - cpu[i] : 0;
        if (lim[i] > (4u << 20)) lim[i] = 4u << 20;
    }
    /* MKW_COMPUTE_PROBE=n: describe the first n programs whose code has no program header
     * (compute): the shader-data words and the head of the control section. */
    static long cprobe = -1;
    if (cprobe < 0) cprobe = getenv("MKW_COMPUTE_PROBE") ? atol(getenv("MKW_COMPUTE_PROBE")) : 0;
    for (uint32_t i = 0; i < n && cprobe > 0; i++) {
        if (!cpu[i]) continue;
        uint32_t w0 = *(const uint32_t *)gptr(cpu[i]);
        if ((w0 & 0x1f) == 1 || (w0 & 0x1f) == 2) continue;  /* has a header */
        cprobe--;
        const uint64_t *e = sd + i * sw;
        const uint32_t *ctl = gptr(e[1]);
        const char *dir = getenv("MKW_COMPUTE_PROBE_DIR");
        size_t psize = nvsh_cache_program_size(gptr(cpu[i]), (size_t)lim[i]);
        if (dir && ctl && psize) {
            char path[512];
            snprintf(path, sizeof path, "%s/%016llx.ctrl", dir, (unsigned long long)nvsh_cache_hash(gptr(cpu[i]), psize));
            MemRegion m;
            mem_query(e[1], &m);
            uint64_t cl = m.base + m.size > e[1] ? m.base + m.size - e[1] : 0;
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(ctl, 1, cl > 0x2000 ? 0x2000 : cl, f); fclose(f); }
        }
        rt_log("compute probe: program 0x%llx stage %u: code 0x%llx control 0x%llx%s", (unsigned long long)c->x[0], i, (unsigned long long)e[0],
               (unsigned long long)e[1], sw == 3 ? "" : " (no third word)");
        if (sw == 3) rt_log("  third word 0x%llx", (unsigned long long)e[2]);
        for (int k = 0; ctl && k < 64; k += 8)
            rt_log("  ctl +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", k * 4, ctl[k], ctl[k + 1], ctl[k + 2], ctl[k + 3], ctl[k + 4], ctl[k + 5],
                   ctl[k + 6], ctl[k + 7]);
    }
    uint64_t ctl[SHADER_MAX_STAGES] = {0};
    for (uint32_t i = 0; i < n; i++) ctl[i] = sd[i * sw + 1] ? (uint64_t)(uintptr_t)gptr(sd[i * sw + 1]) : 0;
    shader_program_set(c->x[0], n, cpu, lim, ctl);
    ret(c, 1);
}

static uint64_t programs_built;
/* (program, builder) -> bool. The builder keeps the caller's NVNshaderData array (count at +0x28,
 * pointer at +0x30: nvnProgramBuilderSetShaders, sdk+0x5c09d0), registered here like
 * nvnProgramSetShaders. The title screen's final composite passes are built this way. */
static void program_from_builder(CpuState *c) {
    uint64_t prog = c->x[0], builder = c->x[1];
    uint64_t n = SDK(c, "nvnProgramBuilderGetShaderCount", builder);
    uint64_t sd = SDK(c, "nvnProgramBuilderGetShaders", builder);
    if (++programs_built % 100 == 1)
        rt_log("nvn: nvnProgramInitializeFromBuilder #%llu (%llu shaders)", (unsigned long long)programs_built, (unsigned long long)n);
    c->x[0] = prog;
    c->x[1] = builder;
    obj_from_builder(c);
    uint64_t r = c->x[0];
    if (n && n <= SHADER_MAX_STAGES && sd) {
        c->x[0] = prog; c->x[1] = n; c->x[2] = sd;
        program_set_shaders_n(c, 2);
    }
    c->x[0] = r;
}

/* Windows: textures rotate; acquisition always succeeds at once. */
typedef struct { uint64_t tag, builder; uint32_t next, interval, active; } Win;
static void window_initialize(CpuState *c) {
    Win *w = gptr(c->x[0]);
    obj_from_builder(c);
    w->next = 0;
    w->interval = (uint32_t)SDK(c, "nvnWindowBuilderGetPresentInterval", w->builder);
    w->active = (uint32_t)SDK(c, "nvnWindowBuilderGetNumActiveTextures", w->builder);
    rt_log("nvn: window with %llu textures", (unsigned long long)SDK(c, "nvnWindowBuilderGetNumTextures", w->builder));
    ret(c, 1);
}
static void window_acquire(CpuState *c) {  /* (window, sync, int* index) -> NVNwindowAcquireTextureResult */
    Win *w = gptr(c->x[0]);
    uint32_t n = (uint32_t)SDK(c, "nvnWindowBuilderGetNumTextures", w->builder);
    uint32_t active = w->active ? w->active : n;
    *(int32_t *)gptr(c->x[2]) = (int32_t)(w->next++ % (active ? active : 1));
    if (c->x[1]) nvnvk_sync_reset(c->x[1]);  /* the texture is available at once: its sync is signalled */
    ret(c, 0);  /* success (NVN 1 value) */
}
static void queue_present(CpuState *c) {  /* (queue, window, int texture index) */
    Win *w = gptr(c->x[1]);
    uint64_t tex = w && w->tag == OBJ_TAG ? SDK(c, "nvnWindowBuilderGetTexture", w->builder, c->x[2]) : 0;
    if (++frames % 120 == 1) rt_log("nvn: present, frame %llu", (unsigned long long)frames);
    nvnvk_present(c, tex);
}
/* An NVN texture's description for the backend, from its builder copy (nvn_vk.h). */
static TexInfo texture_info(CpuState *c, uint64_t tex) {
    TexInfo t = {0};
    Obj *o = gptr(tex);
    if (!o || o->tag != OBJ_TAG) return t;
    uint64_t b = o->builder;
    t.w = (uint32_t)SDK(c, "nvnTextureBuilderGetWidth", b);
    t.h = (uint32_t)SDK(c, "nvnTextureBuilderGetHeight", b);
    t.depth = (uint32_t)SDK(c, "nvnTextureBuilderGetDepth", b);
    t.levels = (uint32_t)SDK(c, "nvnTextureBuilderGetLevels", b);
    t.format = (uint32_t)SDK(c, "nvnTextureBuilderGetFormat", b);
    t.target = (uint32_t)SDK(c, "nvnTextureBuilderGetTarget", b);
    t.samples = (uint32_t)SDK(c, "nvnTextureBuilderGetSamples", b);
    t.flags = (uint32_t)SDK(c, "nvnTextureBuilderGetFlags", b);
    t.stride = (uint32_t)SDK(c, "nvnTextureBuilderGetStride", b);
    /* nvnTextureBuilderGetPackagedTextureLayout writes the value through a pointer and returns
     * whether one is set; the field it reads (+84) is read here directly (nvn_vk.h). */
    uint16_t pl;
    memcpy(&pl, gptr(b + 84), 2);
    t.packaged = (pl & 0xf) != 0;
    t.layout = pl >> 4;
    memcpy(t.swizzle, gptr(b + 64), 16);  /* nvnTextureBuilderGetSwizzle reads +64, +68, +72, +76 */
    t.storage = pool_cpu(SDK(c, "nvnTextureBuilderGetMemoryPool", b), SDK(c, "nvnTextureBuilderGetMemoryOffset", b));
    t.storage_size = SDK(c, "nvnTextureBuilderGetStorageSize", b);
    return t;
}
/* nvnTextureWriteTexels(texture, view, const NVNcopyRegion*, const void* data) and the Strided form
 * (..., ptrdiff_t row stride, ptrdiff_t image stride): the CPU writes texels into the texture's
 * memory, laid out as the GPU reads it (block-linear), as NVN does; the backend uploads the image
 * again at its next use. A view (level/layer selection) is not decoded yet: level 0, layer 0
 * (UNVERIFIED for views; logged). */
static void write_texels(CpuState *c, uint64_t row_stride, uint64_t image_stride) {
    uint64_t tex = c->x[0];
    const int32_t *r = gptr(c->x[2]);  /* x, y, z, width, height, depth */
    if (!r || !c->x[3]) return;
    static int view_logged;
    if (c->x[1] && !view_logged++) rt_log("nvn: WriteTexels with a texture view: level 0 / layer 0 assumed");
    TexInfo t = texture_info(c, tex);
    if (nvnvk_write_texels(&t, r, gptr(c->x[3]), row_stride, image_stride) == 0) nvnvk_texture_written(tex);
}
static void texture_write_texels(CpuState *c) { write_texels(c, 0, 0); }
static void texture_write_texels_strided(CpuState *c) { write_texels(c, c->x[4], c->x[5]); }
static void window_get_interval(CpuState *c) { ret(c, ((Win *)gptr(c->x[0]))->interval); }
static void window_set_interval(CpuState *c) { ((Win *)gptr(c->x[0]))->interval = (uint32_t)c->x[1]; }
static void window_get_active(CpuState *c) { Win *w = gptr(c->x[0]); ret(c, w->active ? w->active : SDK(c, "nvnWindowBuilderGetNumTextures", w->builder)); }
static void window_set_active(CpuState *c) { ((Win *)gptr(c->x[0]))->active = (uint32_t)c->x[1]; }

/* GPU address -> CPU pointer through the pool table (0 if not CPU-visible). */
static void *gpu_cpu_direct(uint64_t gpu, uint64_t size) {
    pools_lock();
    const PoolEnt *e = pool_find(gpu);
    uint64_t a = e && gpu + size <= e->gpu + e->size && e->storage ? e->storage + (gpu - e->gpu) : 0;
    pools_unlock();
    return a ? gptr(a) : 0;
}
static void *gpu_cpu(uint64_t gpu, uint64_t size) {
    void *p = gpu_cpu_direct(gpu, size);
    if (p) return p;
    uint64_t phys = nvn_gpu_resolve(gpu, size);  /* virtual pool pages; the 4 GiB rule */
    return phys ? gpu_cpu_direct(phys, size) : 0;
}
void *nvn_gpu_cpu(uint64_t gpu, uint64_t size) { return gpu_cpu(gpu, size); }
static int in_pool(uint64_t gpu, uint64_t size) {
    int r = 0;
    pools_lock();
    const PoolEnt *e = pool_find(gpu);
    r = e && gpu + size <= e->gpu + e->size;
    pools_unlock();
    return r;
}
/* Diagnostics: which pool a GPU address is in, and whether its virtual page is mapped. */
void nvn_gpu_describe(uint64_t gpu, char *out, size_t n) {
    snprintf(out, n, "in no pool");
    int mapped = nvn_gpu_resolve(gpu, 1) != 0;  /* takes the locks itself: not under host_sync_lock */
    pools_lock();
    const PoolEnt *e = pool_find(gpu);
    PoolEnt f = e ? *e : (PoolEnt){0, 0, 0};
    int index = e ? (int)(e - pools) : -1, count = npools;
    pools_unlock();
    if (index >= 0)
        snprintf(out, n, "pool %d of %d, gpu 0x%llx size 0x%llx storage 0x%llx, page %s", index, count, (unsigned long long)f.gpu,
                 (unsigned long long)f.size, (unsigned long long)f.storage, mapped ? "mapped" : "not mapped");
}
static void *gpu_cpu_or_die(CpuState *c, uint64_t gpu, uint64_t size) {
    void *p = gpu_cpu(gpu, size);
    if (!p) rt_fatal("nvn: %s: GPU address 0x%llx (+0x%llx) is not in a CPU-visible pool", native_name(c->pc),
                     (unsigned long long)gpu, (unsigned long long)size);
    return p;
}

/* Commands whose results the CPU can read: carried out when recorded (null backend). Reports
 * are 16 bytes {u64 value, u64 timestamp} (the NVN 1 counter layout; UNVERIFIED for NVN 2). */
static uint64_t report_types[16];
static void cmd_report_counter(CpuState *c) {  /* (cmd, counter type, buffer address) */
    uint64_t *r = gpu_cpu_or_die(c, c->x[2], 16);
    report_types[c->x[1] & 15]++;  /* 0x10 (TIMESTAMP_TOP) counts as 0 here */
    /* With draws executing, the report is written when the replay reaches it (D-053): a condition
     * recorded before it must not see it, and a command buffer submitted again writes it again. */
    if (rt_draws) { nvnvk_report(rec(cmd(c)), (uint32_t)c->x[1], c->x[2]); return; }
    r[0] = 0;
    r[1] = host_ticks_ns();
}
static void cmd_report_value(CpuState *c) {  /* (cmd, uint32 value, buffer address) */
    uint64_t *r = gpu_cpu_or_die(c, c->x[2], 16);
    static int logged;
    if (logged++ < 24) rt_log("nvn: ReportValue(%llu) at 0x%llx", (unsigned long long)c->x[1], (unsigned long long)c->x[2]);
    r[0] = (uint32_t)c->x[1];
    r[1] = host_ticks_ns();
}
/* Conditional rendering (diagnostics only so far: what the game compares, and how often each
 * outcome would switch drawing off). UNVERIFIED: mode 0 draws when the 64-bit values at the
 * address and 16 bytes after it are equal, mode 1 when they differ (the NVN 1 meaning). */
static uint64_t cond_stats[2][3];  /* [mode][equal, different, unreadable] */
static void cmd_render_enable_cond(CpuState *c) {  /* (cmd, mode, buffer address) */
    uint64_t *r = gpu_cpu(c->x[2], 32);
    int m = (int)(c->x[1] & 1), k = !r ? 2 : r[0] == r[2] ? 0 : 1;
    cond_stats[m][k]++;
    static int logged;
    if (logged++ < 12)
        rt_log("nvn: SetRenderEnableConditional mode %llu at 0x%llx: %llx (t %llx) against %llx (t %llx)", (unsigned long long)c->x[1],
               (unsigned long long)c->x[2], r ? (unsigned long long)r[0] : 0, r ? (unsigned long long)r[1] : 0,
               r ? (unsigned long long)r[2] : 0, r ? (unsigned long long)r[3] : 0);
    nvnvk_render_cond(rec(cmd(c)), (uint32_t)(c->x[1] & 1), c->x[2]);  /* evaluated at replay (D-053) */
}
static void cmd_render_enable(CpuState *c) {  /* (cmd, bool) */
    static uint64_t n[2];
    static int logged;
    n[c->x[1] & 1]++;
    if (logged++ < 8) rt_log("nvn: SetRenderEnable(%llu)", (unsigned long long)c->x[1]);
    nvnvk_render_cond(rec(cmd(c)), 2, c->x[1] & 1);
}
void nvn_report_conditional(void) {
    rt_log("nvn: conditional rendering: mode 0 %llu equal, %llu different, %llu unreadable; mode 1 %llu equal, %llu different, %llu unreadable",
           (unsigned long long)cond_stats[0][0], (unsigned long long)cond_stats[0][1], (unsigned long long)cond_stats[0][2],
           (unsigned long long)cond_stats[1][0], (unsigned long long)cond_stats[1][1], (unsigned long long)cond_stats[1][2]);
    for (int i = 0; i < 16; i++)
        if (report_types[i]) rt_log("nvn: ReportCounter type %d: %llu", i, (unsigned long long)report_types[i]);
}
static void cmd_copy_buffer(CpuState *c) {  /* (cmd, src address, dst address, size, flags) */
    if (!c->x[3]) return;
    memmove(gpu_cpu_or_die(c, c->x[2], c->x[3]), gpu_cpu_or_die(c, c->x[1], c->x[3]), c->x[3]);
}
static void cmd_clear_buffer(CpuState *c) {  /* (cmd, address, size, uint32 value) */
    uint32_t *d = gpu_cpu_or_die(c, c->x[1], c->x[2]), v = (uint32_t)c->x[3];
    for (uint64_t i = 0; i < c->x[2] / 4; i++) d[i] = v;
}

/* Events: a 32-bit value in a memory pool (builder storage: pool, offset). The null backend
 * applies command-buffer signals when they are recorded, so CPU waits on them complete. Signal
 * modes are the NVN 1 ones (0 write, 1 add): UNVERIFIED for NVN 2. */
static uint32_t *event_word(CpuState *c, uint64_t event) {
    Obj *o = gptr(event);
    if (o->tag != OBJ_TAG) rt_fatal("nvn: %s on an uninitialised event", native_name(c->pc));
    uint64_t pool_obj = SDK(c, "nvnEventBuilderGetMemoryPool", o->builder);
    uint64_t off = SDK(c, "nvnEventBuilderGetMemoryOffset", o->builder);
    uint64_t p = pool_cpu(pool_obj, off);
    if (!p) rt_fatal("nvn: event without CPU-visible storage");
    return gptr(p);
}
static void event_apply(uint32_t *w, uint64_t mode, uint32_t value) {
    if (mode == 1) __atomic_add_fetch(w, value, __ATOMIC_SEQ_CST);
    else __atomic_store_n(w, value, __ATOMIC_SEQ_CST);
}
static void event_get_value(CpuState *c) { ret(c, __atomic_load_n(event_word(c, c->x[0]), __ATOMIC_SEQ_CST)); }
static void event_signal(CpuState *c) {  /* (event, mode, value) */
    event_apply(event_word(c, c->x[0]), c->x[1], (uint32_t)c->x[2]);
}
static void cmd_signal_event(CpuState *c) {  /* (cmd, event, mode, location, flags, value) */
    event_apply(event_word(c, c->x[1]), c->x[2], (uint32_t)c->x[5]);
}

/* SDK builder functions run with their result logged (diagnostics). */
static void sdk_logged(CpuState *c) {
    const char *n = native_name(c->pc);
    uint64_t r = SDK(c, n, c->x[0], c->x[1], c->x[2], c->x[3]);
    static int logged;
    if (logged++ < 60) rt_log("nvn: %s -> 0x%llx (builder format %d, target %d, %dx%d)", n, (unsigned long long)r,
                              *(int32_t *)gptr(c->x[0] + 56), *(int32_t *)gptr(c->x[0] + 32), *(int32_t *)gptr(c->x[0] + 36), *(int32_t *)gptr(c->x[0] + 40));
    ret(c, r);
}

/* ---- the table ---- */
typedef struct { const char *name; GuestFn fn; } NvnNative;
static const NvnNative natives[] = {
    {"nvnDeviceInitialize", device_initialize},
    {"nvnTextureBuilderGetStorageSize", sdk_logged},
    {"nvnTextureBuilderGetStorageAlignment", sdk_logged},
    {"nvnDeviceGetInteger", device_get_integer},
    {"nvnDeviceSetWindowOriginMode", device_set_origin},
    {"nvnDeviceSetDepthMode", device_set_depth_mode},
    {"nvnDeviceSetDebugLabel", ignored},
    {"nvnDeviceSetIntermediateShaderCache", accept},
    {"nvnDeviceInstallDebugCallback", accept},
    {"nvnDeviceGetCurrentTimestampInNanoseconds", device_timestamp_ns},
    {"nvnDeviceGetTimestampInNanoseconds", ret_zero},  /* 0: GPU time reads as zero (the game paces on it; see D-035) */
    {"nvnDeviceGetTextureHandle", device_texture_handle},
    {"nvnDeviceGetTexelFetchHandle", device_single_handle},
    {"nvnDeviceGetImageHandle", device_single_handle},
    {"nvnDeviceGetSeparateTextureHandle", device_single_handle},
    {"nvnDeviceGetSeparateSamplerHandle", device_sampler_handle},
    {"nvnDeviceRegisterFastClearColor", ret_true},
    {"nvnDeviceRegisterFastClearColorIndex", ret_true},
    {"nvnDeviceRegisterFastClearColori", ret_true},
    {"nvnDeviceRegisterFastClearColoriIndex", ret_true},
    {"nvnDeviceRegisterFastClearColorui", ret_true},
    {"nvnDeviceRegisterFastClearColoruiIndex", ret_true},
    {"nvnDeviceRegisterFastClearDepth", ret_true},
    {"nvnDeviceRegisterFastClearStencil", ret_true},
    {"nvnDeviceSetAutomaticCheckpointsEnable", ignored},
    {"nvnDeviceSetAutomaticCheckpointsMask", ignored},
    {"nvnDeviceSetAutomaticCheckpointsSamplingInterval", ignored},
    {"nvnDeviceSetAutomaticCheckpointsByDebugGroup", ignored},
    {"nvnDeviceSetCheckpointCallStacksEnable", ignored},
    {"nvnDeviceSetCheckpointMaxCallStacksDepth", ignored},
    {"nvnMemoryPoolInitialize", pool_initialize},
    {"nvnMemoryPoolSetDebugLabel", ignored},
    {"nvnMemoryPoolFinalize", pool_finalize},
    {"nvnMemoryPoolMap", pool_map},
    {"nvnMemoryPoolFlushMappedRange", pool_flush},
    {"nvnMemoryPoolInvalidateMappedRange", ignored},
    {"nvnMemoryPoolGetBufferAddress", pool_buffer_address},
    {"nvnMemoryPoolMapVirtual", pool_map_virtual},
    {"nvnMemoryPoolGetSize", pool_size},
    {"nvnMemoryPoolGetFlags", pool_flags},
    {"nvnQueueInitialize", ret_true},
    {"nvnQueueFinalize", ignored},
    {"nvnQueueSetDebugLabel", ignored},
    {"nvnQueueSubmitCommands", queue_submit},
    {"nvnQueueFlush", ignored},
    {"nvnQueueFinish", queue_finish},
    {"nvnQueuePresentTexture", queue_present},
    {"nvnQueueGetError", ret_zero},
    {"nvnQueueGetTotalCommandMemoryUsed", ret_zero},
    {"nvnQueueGetTotalControlMemoryUsed", ret_zero},
    {"nvnQueueGetTotalComputeMemoryUsed", ret_zero},
    {"nvnQueueGetTotalRayTracingMemoryUsed", ret_zero},
    {"nvnQueueResetMemoryUsageCounts", ignored},
    {"nvnQueueFenceSync", queue_fence_sync},
    {"nvnQueueWaitSync", ignored},
    {"nvnSyncInitialize", sync_initialize},
    {"nvnSyncFinalize", ignored},
    {"nvnSyncSetDebugLabel", ignored},
    {"nvnSyncWait", sync_wait},
    {"nvnCommandBufferInitialize", cmd_initialize},
    {"nvnCommandBufferAddCommandMemory", cmd_add_command_memory},
    {"nvnCommandBufferAddControlMemory", cmd_add_control_memory},
    {"nvnCommandBufferSetMemoryCallback", cmd_set_callback},
    {"nvnCommandBufferSetMemoryCallbackData", cmd_set_callback_data},
    {"nvnCommandBufferSetCopyRowStride", cmd_set_row_stride},
    {"nvnCommandBufferSetCopyImageStride", cmd_set_image_stride},
    {"nvnCommandBufferBeginRecording", cmd_begin_recording},
    {"nvnCommandBufferGetCommandMemorySize", cmd_command_size},
    {"nvnCommandBufferGetCommandMemoryUsed", cmd_command_used},
    {"nvnCommandBufferGetCommandMemoryFree", cmd_command_free},
    {"nvnCommandBufferGetControlMemorySize", cmd_control_size},
    {"nvnCommandBufferGetControlMemoryUsed", cmd_control_used},
    {"nvnCommandBufferGetControlMemoryFree", cmd_control_free},
    {"nvnCommandBufferGetMemoryCallback", cmd_get_callback},
    {"nvnCommandBufferGetMemoryCallbackData", cmd_get_callback_data},
    {"nvnCommandBufferGetCopyRowStride", cmd_row_stride},
    {"nvnCommandBufferGetCopyImageStride", cmd_image_stride},
    {"nvnCommandBufferIsRecording", cmd_is_recording},
    {"nvnEventInitialize", obj_from_builder},
    {"nvnEventFinalize", obj_finalize},
    {"nvnEventGetValue", event_get_value},
    {"nvnEventSignal", event_signal},
    {"nvnCommandBufferSignalEvent", cmd_signal_event},
    {"nvnCommandBufferReportCounter", cmd_report_counter},
    {"nvnCommandBufferReportValue", cmd_report_value},
    {"nvnCommandBufferSetRenderEnableConditional", cmd_render_enable_cond},
    {"nvnCommandBufferSetRenderEnable", cmd_render_enable},
    {"nvnCommandBufferCopyBufferToBuffer", cmd_copy_buffer},
    {"nvnCommandBufferClearBuffer", cmd_clear_buffer},
    {"nvnSamplerPoolInitialize", desc_pool_initialize},
    {"nvnTexturePoolInitialize", desc_pool_initialize},
    {"nvnSamplerPoolGetMemoryPool", desc_pool_mem_pool},
    {"nvnTexturePoolGetMemoryPool", desc_pool_mem_pool},
    {"nvnSamplerPoolGetMemoryOffset", desc_pool_offset},
    {"nvnTexturePoolGetMemoryOffset", desc_pool_offset},
    {"nvnSamplerPoolGetSize", desc_pool_size},
    {"nvnTexturePoolGetSize", desc_pool_size},
    {"nvnSamplerPoolRegisterSampler", sampler_pool_register},
    {"nvnSamplerPoolRegisterSamplerBuilder", ignored},
    {"nvnTexturePoolRegisterTexture", texture_pool_register},
    {"nvnTexturePoolRegisterImage", texture_pool_register},  /* same pool entries as textures (images share the descriptor table) */
    {"nvnSamplerPoolSetDebugLabel", ignored}, {"nvnTexturePoolSetDebugLabel", ignored},
    {"nvnSamplerPoolFinalize", ignored}, {"nvnTexturePoolFinalize", ignored},
    {"nvnTextureInitialize", texture_initialize},
    {"nvnTextureGetSparseTileLayout", texture_sparse_layout},
    {"nvnTextureFinalize", texture_finalize},
    {"nvnTextureSetDebugLabel", ignored},
    {"nvnTextureGetTextureAddress", texture_address},
    {"nvnTextureGetDebugID", debug_id},
    {"nvnTextureFlushTexels", ignored},
    {"nvnTextureWriteTexels", texture_write_texels},
    {"nvnTextureWriteTexelsStrided", texture_write_texels_strided},
    {"nvnTextureInvalidateTexels", ignored},
    {"nvnSamplerInitialize", obj_from_builder},
    {"nvnSamplerFinalize", obj_finalize},
    {"nvnSamplerSetDebugLabel", ignored},
    {"nvnSamplerGetDebugID", debug_id},
    {"nvnBufferInitialize", obj_from_builder},
    {"nvnBufferFinalize", obj_finalize},
    {"nvnBufferSetDebugLabel", ignored},
    {"nvnBufferGetAddress", buffer_address},
    {"nvnBufferMap", buffer_map},
    {"nvnBufferFlushMappedRange", ignored},
    {"nvnBufferInvalidateMappedRange", ignored},
    {"nvnBufferGetDebugID", debug_id},
    {"nvnProgramInitialize", ret_true},
    {"nvnProgramInitializeFromBuilder", program_from_builder},
    {"nvnProgramFinalize", ignored},
    {"nvnProgramSetDebugLabel", ignored},
    {"nvnProgramSetShaders", program_set_shaders},
    {"nvnProgramSetShadersExt", program_set_shaders_ext},
    {"nvnProgramSetSampleShading", ignored},
    {"nvnWindowInitialize", window_initialize},
    {"nvnWindowFinalize", obj_finalize},
    {"nvnWindowSetDebugLabel", ignored},
    {"nvnWindowAcquireTexture", window_acquire},
    {"nvnWindowGetPresentInterval", window_get_interval},
    {"nvnWindowSetPresentInterval", window_set_interval},
    {"nvnWindowGetNumActiveTextures", window_get_active},
    {"nvnWindowSetNumActiveTextures", window_set_active},
    {"nvnWindowSetCrop", ignored},
    {"nvnWindowSetHdrDisplayMetadata", ignored},
    {"nvnWindowSetHdrContentMetadata", ignored},
    {"nvnCommandBufferEndRecording", cmd_end_recording},
    {"nvnCommandBufferSetRenderTargets", cmd_set_render_targets},
    {"nvnCommandBufferClearDepthStencil", cmd_clear_depth_stencil},
    {"nvnCommandBufferSetRecordingMode", cmd_set_recording_mode},
    {"nvnCommandBufferBindProgram", cmd_bind_program},
    {"nvnCommandBufferBindVertexAttribState", cmd_bind_vattrib},
    {"nvnCommandBufferBindVertexStreamState", cmd_bind_vstream},
    {"nvnCommandBufferBindVertexBuffer", cmd_bind_vbuf},
    {"nvnCommandBufferBindVertexBuffers", cmd_bind_vbufs},
    {"nvnCommandBufferBindUniformBuffer", cmd_bind_ubo},
    {"nvnCommandBufferBindUniformBuffers", cmd_bind_ubos},
    {"nvnCommandBufferBindTexture", cmd_bind_texture},
    {"nvnCommandBufferBindTextures", cmd_bind_textures},
    {"nvnCommandBufferBindImage", cmd_bind_image},
    {"nvnCommandBufferBindImages", cmd_bind_images},
    {"nvnCommandBufferDispatchCompute", cmd_dispatch},
    {"nvnCommandBufferDispatchComputeIndirect", cmd_dispatch_indirect},
    {"nvnCommandBufferBindBlendState", cmd_bind_blend},
    {"nvnCommandBufferBindColorState", cmd_bind_color},
    {"nvnCommandBufferBindChannelMaskState", cmd_bind_cmask},
    {"nvnCommandBufferBindDepthStencilState", cmd_bind_depth},
    {"nvnCommandBufferBindPolygonState", cmd_bind_poly},
    {"nvnCommandBufferSetViewport", cmd_set_viewport},
    {"nvnCommandBufferSetViewports", cmd_set_viewports},
    {"nvnCommandBufferSetScissor", cmd_set_scissor},
    {"nvnCommandBufferSetScissors", cmd_set_scissors},
    {"nvnCommandBufferSetDepthRange", cmd_set_depth_range},
    {"nvnCommandBufferSetBlendColor", cmd_set_blend_color},
    {"nvnCommandBufferPushGraphicsConstants", cmd_push_graphics_constants},
    {"nvnCommandBufferSetStencilRef", cmd_set_stencil_ref},
    {"nvnCommandBufferSetStencilValueMask", cmd_set_stencil_value_mask},
    {"nvnCommandBufferSetStencilMask", cmd_set_stencil_mask},
    {"nvnCommandBufferSetTexturePool", cmd_set_texture_pool},
    {"nvnCommandBufferBindStorageBuffer", cmd_bind_ssbo},
    {"nvnCommandBufferBindStorageBuffers", cmd_bind_ssbos},
    {"nvnCommandBufferUpdateUniformBuffer", cmd_update_ubo},
    {"nvnCommandBufferSetSamplerPool", cmd_set_sampler_pool},
    {"nvnCommandBufferDrawArrays", cmd_draw_arrays},
    {"nvnCommandBufferDrawArraysInstanced", cmd_draw_arrays_instanced},
    {"nvnCommandBufferDrawElements", cmd_draw_elements},
    {"nvnCommandBufferDrawElementsBaseVertex", cmd_draw_elements_base_vertex},
    {"nvnCommandBufferDrawElementsInstanced", cmd_draw_elements_instanced},
    {"nvnCommandBufferDrawArraysIndirect", cmd_draw_arrays_indirect},
    {"nvnCommandBufferDrawElementsIndirect", cmd_draw_elements_indirect},
    {"nvnCommandBufferMultiDrawElementsIndirectCount", cmd_multi_draw_elements_indirect_count},
    {"nvnCommandBufferClearColor", cmd_clear_color},
    {"nvnCommandBufferCopyTextureToTexture", cmd_copy_texture},
    {"nvnCommandBufferCallCommands", cmd_call_commands},
    {"nvnCommandBufferDrawMeshTasks", cmd_draw_mesh}, {"nvnCommandBufferDrawMeshTasksIndirect", cmd_mesh_indirect},
    {"nvnCommandBufferMultiDrawMeshTasksIndirect", cmd_mesh_multi}, {"nvnCommandBufferMultiDrawMeshTasksIndirectCount", cmd_mesh_multi_count},
    {"nvnCommandBufferDrawMeshTasks3D", cmd_mesh_3d}, {"nvnCommandBufferDrawMeshTasks3DIndirect", cmd_mesh_3d_indirect},
    {0, 0},
};

/* Struct-only families: the lifted SDK implementation is used (setters and getters on the
 * caller's struct; read from their SDK code). */
static const char *const lifted_prefixes[] = {
    "nvnDeviceBuilder", "nvnQueueBuilder", "nvnTextureBuilder", "nvnSamplerBuilder", "nvnBufferBuilder",
    "nvnMemoryPoolBuilder", "nvnWindowBuilder", "nvnBlendState", "nvnChannelMaskState", "nvnColorState",
    "nvnDepthStencilState", "nvnMultisampleState", "nvnPolygonState", "nvnVertexAttribState",
    "nvnVertexStreamState", "nvnTextureView", "nvnProgramBuilder", "nvnEventBuilder", "nvnRayTracing", 0,
};

static void unimplemented(CpuState *c) {
    const char *name = native_name(c->pc);
    rt_backtrace(c);
    rt_fatal("NVN function %s not implemented (from %s)", name ? name : "?", ft_describe(c->x[30]));
}

static uint64_t resolve(CpuState *c, const char *name, uint64_t name_addr) {
    for (int i = 0; natives[i].name; i++)
        if (strcmp(natives[i].name, name) == 0) return native_function(name, natives[i].fn);
    /* Command-buffer recording with nothing to return: nothing to do in the null backend. Getters
     * and anything returning a value stay fatal until written. */
    if (strncmp(name, "nvnCommandBufferDraw", 20) == 0 || strncmp(name, "nvnCommandBufferMultiDraw", 25) == 0)
        return native_function(name, cmd_draw);
    if (strncmp(name, "nvnCommandBufferDispatch", 24) == 0) return native_function(name, cmd_dispatch);
    if (strncmp(name, "nvnCommandBuffer", 16) == 0 && !strstr(name, "Get") && !strstr(name, "Is"))
        return native_function(name, ignored);
    /* Object getters with a builder getter of the same name read the builder copy. */
    static const char *const from_builder[] = {"nvnTextureGet", "nvnSamplerGet", "nvnBufferGet", "nvnWindowGet", "nvnEventGet", 0};
    for (int i = 0; from_builder[i]; i++)
        if (strncmp(name, from_builder[i], strlen(from_builder[i])) == 0) return native_function(name, obj_get_from_builder);
    for (int i = 0; lifted_prefixes[i]; i++)
        if (strncmp(name, lifted_prefixes[i], strlen(lifted_prefixes[i])) == 0) {
            uint64_t real = GCALL(c, real_get_proc_address, 0, name_addr);
            if (real) return real;
        }
    return native_function(name, unimplemented);
}

static void get_proc_address(CpuState *c) {  /* (NVNdevice*, const char* name) -> function pointer */
    const char *name = gptr(c->x[1]);
    uint64_t f = resolve(c, name, c->x[1]);
    rt_log("nvn: %s -> %s", name, module_symbolize(f));
    ret(c, f);
}

static void bootstrap_loader(CpuState *c) {  /* (const char* name) -> function pointer */
    const char *name = gptr(c->x[0]);
    if (!real_get_proc_address) {
        uint64_t s = guest_alloc(64);
        strcpy(gptr(s), "nvnDeviceGetProcAddress");
        real_get_proc_address = GCALLF(c, real_bootstrap_loader, s);
    }
    rt_log("nvn: nvnBootstrapLoader(\"%s\")", name);
    if (strcmp(name, "nvnDeviceGetProcAddress") == 0) ret(c, native_function(name, get_proc_address));
    else ret(c, resolve(c, name, c->x[0]));
}

/* NvRmGpuDeviceChooseKind(device, const attributes*, uint32_t* kind) -> error: the driver layer
 * under NVN, called by the SDK's own texture-layout code (sdk+0x5bee00). Answering it natively
 * lets that code compute storage sizes and alignments as on the console. The kind is the GPU's
 * page "kind" (memory layout/compression class); 0x06 is the generic kind on Ampere-class GPUs
 * (UNVERIFIED for this GPU; only the null backend sees it). */
static void nvrm_choose_kind(CpuState *c) {
    static int logged;
    const uint32_t *a = gptr(c->x[1]);
    if (logged++ < 3) rt_log("nvn: NvRmGpuDeviceChooseKind(attributes %08x %08x %08x %08x %08x %08x)", a[0], a[1], a[2], a[3], a[4], a[5]);
    *(uint32_t *)gptr(c->x[2]) = 0x06;
    ret(c, 0);
}

void nvn_install(void) {
    nvnvk_set_tex_info(texture_info);
    native_override("sdk", "NvRmGpuDeviceChooseKind", nvrm_choose_kind);
    real_bootstrap_loader = ft_lookup(rt_export("sdk", "nvnBootstrapLoader"));
    native_override("sdk", "nvnBootstrapLoader", bootstrap_loader);
}
