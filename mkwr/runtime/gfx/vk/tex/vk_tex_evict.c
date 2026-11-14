#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_exec.h"
#include "vk_tex_internal.h"
#include "platform/platform.h"

// ---------------------------------------------------------------- released entries, eviction and the owned list
// Out of memory with no released entry left: live textures that mirror CPU-visible storage (uploaded again from it
// on their next use), that nothing looked up in the last EVICT_IDLE submissions and the GPU did not write, go oldest
// use first. By the draw bindings' check alone (checked), a texture the replay used only as a copy source
// (vk_texture_get) looked idle while a part being recorded could name it: the likely cause of a view destroyed with
// that part not yet sent (MKW_GPU_GUARD, tsvp1 frame 1 477 and tsvp2, 08/11/2026, both after evictions). The race's downscaled render targets (bloom, the final composite's inputs) found the heap full of decoded
// ASTC textures and got no image: a black race (run-race4, 31/10/2026).
#define EVICT_IDLE 64
static uint64_t n_evicted, evicted_bytes;
VkResult evict_idle(VkCtx *c, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *ai, VkImage *img,
                    VmaAllocation *alloc) {
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (int round = 0; r == VK_ERROR_OUT_OF_DEVICE_MEMORY && round < 4; round++) {
        Tex *cand[64];
        int n = 0;
        for (uint32_t i = 0; i < by_key.cap && n < 64; i++) {
            Tex *e = by_key.vals ? by_key.vals[i] : NULL;
            if (e && e->alloc && e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty && !e->released &&
                (uint32_t)(submit_epoch - e->seen) > EVICT_IDLE && !tex_lease_live(e))
                cand[n++] = e;
        }
        if (!n) break;
        for (int i = 0; i < n; i++) {
            VmaAllocationInfo vi = {0};
            vmaGetAllocationInfo(c->vma, cand[i]->alloc, &vi);
            n_evicted++, evicted_bytes += vi.size;
            destroy_idle(cand[i]);
        }
        vk_mem_collect();
        r = vma_image(c, ci, ai, img, alloc);
    }
    if (n_evicted && !(n_evicted & (n_evicted - 1)))
        rt_log("vk: %llu idle mirrored textures evicted for room (%.0f MiB)", (unsigned long long)n_evicted,
               evicted_bytes / 1048576.0);
    return r;
}

// vk_staging out of memory: released entries, oldest first (as create_tex), then idle mirrored textures (evict_idle's
// rule), worth at least bytes, when the texture lock is free or this thread's (a thread holding it may wait for the
// upload lock the caller holds). 1 if any went. tt4 (09/11/2026) died on a staging buffer with 1 249 released entries
// holding 946 MiB: the idle ones alone were looked at.
// D-094: released entries worth `want` bytes given back, those that can be made again exactly (their content is in
// their storage) first, oldest first, then those whose image alone holds what the GPU rendered (tex_unique_gpu).
// Texture lock held. The bytes given back; *n counts the entries.
uint64_t rel_give_back(uint64_t want, int *n) {
    VkCtx *c = vk_ctx();
    uint64_t freed = 0;
    for (int pass = 0; pass < 2 && freed < want; pass++)
        for (Tex *e = rel_head, *nx; e && freed < want; e = nx) {
            nx = e->rel_next;
            if (!pass && tex_unique_gpu(e)) continue;
            VmaAllocationInfo vi = {0};
            if (e->alloc) vmaGetAllocationInfo(c->vma, e->alloc, &vi);
            freed += vi.size;
            if (n) (*n)++;
            destroy_idle(e);
        }
    return freed;
}

int vk_texture_trim(uint64_t bytes) {
    VkCtx *c = vk_ctx();
    if (!c || !plat_rmutex_trylock(&tex_lock)) return 0;
    int dropped = 0;
    uint64_t freed = rel_give_back(bytes, &dropped);
    for (uint32_t i = 0; i < by_key.cap && freed < bytes; i++) {
        Tex *e = by_key.vals ? by_key.vals[i] : NULL;
        if (!e || !e->alloc || !e->pub.mirrored || e->pub.gpu_owned || e->gpu_dirty || e->released ||
            (uint32_t)(submit_epoch - e->seen) <= EVICT_IDLE || tex_lease_live(e))
            continue;
        VmaAllocationInfo vi = {0};
        vmaGetAllocationInfo(c->vma, e->alloc, &vi);
        freed += vi.size, n_evicted++, evicted_bytes += vi.size;
        destroy_idle(e);
        i--;   // the table shifted an entry into this slot
    }
    unlock();
    return freed > 0 || dropped;
}

// Once per present (ours, PS5 port, D-070): the platform's memory is short (plat_mem_short: the PS5's direct pool, which
// the game's memory, the heap and these images share). Level 1, little free: released entries kept for a re-use and not
// used lately go, oldest first, up to 32 MiB a present (they held 502 MiB when play1 ran the pool dry). Level 2, a thread of the game
// waits for a page it could not get: idle mirrored textures too (vk_texture_trim, 128 MiB a present), and what the GPU
// is done with is freed at once. Skipped when the texture lock is taken.
// MKW_GPU_TRIM_MIB (ours, perf D-075; PS5 default 256, elsewhere 0 = off): the GPU's own budget too. When the bytes
// allocated in a capped heap (MKW_GPU_MEM_LIMIT) come within this many MiB of its cap, a present counts as level 1
// (released entries idle for MKW_GPU_TRIM_IDLE submissions go), within a quarter of it as level 2 (idle mirrored textures
// too), so an image or staging allocation on the replay thread seldom finds the heap full: each such miss trims, sends
// the open uploads and waits for the whole GPU there (vk_mem_relieve: 60-123 ms, 17 in a 7-minute race at 60 fps,
// fs3; at least 32 in a Grand Prix at 30 fps, d72a, where its log stops counting).
// D-090: that was not enough at 60 fps with the game's dynamic resolution moving: perf-s1 spent every one of its 8 192
// presents within 256 MiB of the device-local heap's 3 072 MiB cap and still met it 28+ times on the replay's threads
// (1.5-27 ms each), and 123 physical pool chunks were refused (a chunk without memory resolves as unmapped: missing
// GPU data, not just time). The render targets the game makes at each new scale (22-44 MB each) are released within a
// few frames, and level 1 gave back only those idle for 64 submissions, 32 MiB a present. Now a present gives back what
// is missing to the margin (at least 32 MiB, at most 256 entries), released entries idle for MKW_GPU_TRIM_IDLE (PS5 16,
// ~3 frames; elsewhere 64) submissions; the image path already gives back released entries of any age when it fails
// (create_tex), so this changes when, not what. A refused physical chunk makes the next present a level-2 one.
#define TRIM_MAX_N 256
static int trim_idle = -1;
static uint64_t room_min = UINT64_MAX;   // the least room left in a capped heap at a present since the last line
static int gpu_budget_level(VkCtx *c, uint64_t *deficit) {
    static int trim_mib = -1;
    if (trim_mib < 0) {
        const char *e = cfg_get("MKW_GPU_TRIM_MIB");
#ifdef __PROSPERO__
        trim_mib = e && *e ? atoi(e) : 256;
#else
        trim_mib = e && *e ? atoi(e) : 0;
#endif
        if (trim_mib < 0) trim_mib = 0;
        const char *i = cfg_get("MKW_GPU_TRIM_IDLE");
#ifdef __PROSPERO__
        trim_idle = i && *i ? atoi(i) : 16;
#else
        trim_idle = i && *i ? atoi(i) : EVICT_IDLE;
#endif
        if (trim_idle < 1) trim_idle = 1;
        if (trim_mib)
            rt_log("vk: idle textures trimmed while a GPU heap has less than %d MiB left (MKW_GPU_TRIM_MIB), released ones "
                   "idle for %d submissions (MKW_GPU_TRIM_IDLE)", trim_mib, trim_idle);
    }
    if (!trim_mib) return 0;
    VmaBudget b[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(c->vma, b);
    uint64_t m = (uint64_t)trim_mib << 20;
    int level = 0;
    for (uint32_t h = 0; h < c->mem_props.memoryHeapCount; h++) {
        uint64_t used = b[h].statistics.allocationBytes, cap = b[h].budget;
        if (!cap) continue;
        uint64_t room = used < cap ? cap - used : 0;
        if (room < room_min) room_min = room;
        if (room >= m) continue;
        if (m - room > *deficit) *deficit = m - room;
        level = room < m / 4 ? 2 : level > 1 ? level : 1;
    }
    return level;
}

// MKW_GPU_TRIM_KEEP_GPU (ours, D-094; default 4800 submissions, ~20 s at 30 fps; 0 = trimmed like the others).
static uint32_t trim_keep_gpu(void) {
    static int64_t keep = -1;
    if (keep < 0) {
        const char *e = cfg_get("MKW_GPU_TRIM_KEEP_GPU");
        keep = e && *e ? atoll(e) : 4800;
        if (keep < 0) keep = 0;
        if (keep) rt_log("vk: released textures holding GPU-rendered content are trimmed only after %lld idle submissions "
                         "(MKW_GPU_TRIM_KEEP_GPU)", (long long)keep);
    }
    return (uint32_t)keep;
}

int tex_unique_gpu(const Tex *e) {
    return e->alloc && e->pub.gpu_owned && (!e->pub.mirrored || e->gpu_dirty);
}

// The keys of entries destroyed with content only their image held (D-094), and when: a texture made again at one of
// them started empty (GPU-only storage: cleared to zero) or from storage the GPU never wrote back. Logged as
// "lost GPU content" with the age, the first 32 and then every power of two; texture lock held.
#define LOST_N 1024
static struct { TexKey k; uint32_t epoch; uint8_t used, mirrored; } lost[LOST_N];
static uint64_t n_lost_drops, n_lost_back;

static uint32_t lost_slot(const TexKey *k) {
    uint64_t h = k->addr * 0x9E3779B97F4A7C15ull ^ (uint64_t)k->d.width << 20 ^ (uint64_t)k->d.height << 4 ^ (uint64_t)k->d.format;
    return (uint32_t)(h >> 40) % LOST_N;
}

void lost_note_drop(const Tex *e) {
    uint32_t i = lost_slot(&e->key);
    lost[i].k = e->key, lost[i].epoch = submit_epoch, lost[i].used = 1, lost[i].mirrored = e->pub.mirrored;
    n_lost_drops++;
}

void lost_note_create(const TexKey *k) {
    uint32_t i = lost_slot(k);
    if (!lost[i].used || memcmp(&lost[i].k, k, sizeof *k)) return;
    lost[i].used = 0;
    uint64_t n = ++n_lost_back;
    if (n <= 32 || !(n & (n - 1)))
        rt_log("vk: lost GPU content: texture %#llx (%ux%ux%u fmt %#x%s) made again %u submissions after its image was "
               "given back (%llu such, of %llu such images given back; MKW_GPU_TRIM_KEEP_GPU)", (unsigned long long)k->addr,
               k->d.width, k->d.height, k->d.depth, k->d.format, lost[i].mirrored ? ", mirrored: from stale storage"
               : ", GPU-only: starts cleared", submit_epoch - lost[i].epoch, (unsigned long long)n,
               (unsigned long long)n_lost_drops);
}

void vk_texture_pressure(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    int level = plat_mem_short();
    static uint64_t n_gpu, n_failed;
    uint64_t trim = 128ull << 20, deficit = 0, failed = vk_phys_failed_take(), goal = 32ull << 20;
    if (level < 2) {
        int g = gpu_budget_level(c, &deficit);
        if (failed) g = 2, n_failed++, deficit = deficit > 2 * failed ? deficit : 2 * failed;   // D-090: a chunk was refused
        if (g > level) {
            level = g, n_gpu++;
            goal = deficit > goal ? (deficit < (512ull << 20) ? deficit : 512ull << 20) : goal;
            trim = goal;   // the GPU's budget: what is missing to the margin a present
        }
    }
    static uint64_t n_calls, n_dropped, bytes_dropped, n_trims, line_ns, last_dropped, last_bytes, last_trims, n_kept,
        last_kept;
    if (level > 1) {
        n_trims += vk_texture_trim(trim) != 0;
        vk_mem_collect();
    } else if (level && plat_rmutex_trylock(&tex_lock)) {
        uint64_t freed = 0;
        uint32_t idle = trim_idle > 0 ? (uint32_t)trim_idle : EVICT_IDLE;
        // Not the ones used within the last `idle` submissions: the game finalizes and initializes transient
        // textures every frame, and those are taken back within frames (sweep_released).
        // D-094: an entry whose own image alone holds GPU-rendered content (tex_unique_gpu) stays until it has been
        // idle for MKW_GPU_TRIM_KEEP_GPU submissions: the game initializes such textures again at the same memory and
        // samples what it rendered there before (a view's buffers when the attract scene's camera cuts back to it);
        // made again it would start empty or from stale storage. The image path still gives them back when it fails.
        uint32_t keep = trim_keep_gpu();
        int n = 0;
        for (Tex *e = rel_head, *nx; e && freed < goal && n < TRIM_MAX_N; e = nx, n++) {
            nx = e->rel_next;
            uint32_t age = (uint32_t)(submit_epoch - e->seen);
            if (age <= idle) break;
            if (age <= keep && tex_unique_gpu(e)) { n_kept++; continue; }
            VmaAllocationInfo vi = {0};
            if (e->alloc) vmaGetAllocationInfo(c->vma, e->alloc, &vi);
            freed += vi.size, n_dropped++;
            destroy_idle(e);
        }
        bytes_dropped += freed;
        unlock();
    }
    if (level) {
        n_calls++;
        if (!(n_calls & (n_calls - 1)))   // at call 1, 2, 4, 8, ...
            rt_log("vk: memory short (level %d) at %llu presents so far (%llu by the GPU budget, MKW_GPU_TRIM_MIB): %llu "
                   "released textures given back (%.0f MiB), %llu trims of idle ones", level, (unsigned long long)n_calls,
                   (unsigned long long)n_gpu, (unsigned long long)n_dropped, bytes_dropped / 1048576.0,
                   (unsigned long long)n_trims);
    }
    // D-090: every 5 s, what the GPU's budget cost the replay: vk_mem_relieve's waits, refused physical chunks, the
    // presents' trims and the least room a capped heap had.
    uint64_t now = plat_now_ns();
    if (!line_ns) line_ns = now;
    if (now - line_ns >= 5000000000ull) {
        static uint64_t last_n, last_ns, last_failed;
        uint64_t rn = 0, rns = 0, rmax = 0;
        vk_mem_relief_stats(&rn, &rns, &rmax);
        if (rn != last_n || n_failed != last_failed || n_dropped != last_dropped || n_trims != last_trims)
            rt_log("vk: GPU memory in %.1f s: %llu reliefs on the replay's threads, %.1f ms (longest %.1f); %llu presents after "
                   "a refused physical chunk; presents gave back %llu released textures (%.0f MiB) and trimmed %llu times, "
                   "%llu times kept one holding GPU content (MKW_GPU_TRIM_KEEP_GPU); least room in a capped heap %.0f MiB "
                   "(MKW_GPU_MEM_LIMIT, MKW_GPU_TRIM_MIB)", (now - line_ns) / 1e9,
                   (unsigned long long)(rn - last_n), (rns - last_ns) / 1e6, rmax / 1e6,
                   (unsigned long long)(n_failed - last_failed), (unsigned long long)(n_dropped - last_dropped),
                   (bytes_dropped - last_bytes) / 1048576.0, (unsigned long long)(n_trims - last_trims),
                   (unsigned long long)(n_kept - last_kept), room_min == UINT64_MAX ? -1.0 : room_min / 1048576.0);
        last_n = rn, last_ns = rns, last_failed = n_failed, last_dropped = n_dropped, last_bytes = bytes_dropped;
        last_trims = n_trims, last_kept = n_kept, line_ns = now, room_min = UINT64_MAX;
    }
}

int owned_lower(uint64_t a) {
    int lo = 0, hi = nowned;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (owned[m]->pub.addr < a) lo = m + 1;
        else hi = m;
    }
    return lo;
}

void own_add(Tex *e) {
    if (e->listed) return;
    plat_mutex_lock(&owned_lock);
    if (nowned == cowned) {
        cowned = cowned ? 2 * cowned : 256;
        if (!(owned = realloc(owned, sizeof *owned * (size_t)cowned))) rt_fatal("vk: out of memory for the owned-texture list");
    }
    int i = owned_lower(e->pub.addr);
    memmove(owned + i + 1, owned + i, sizeof *owned * (size_t)(nowned - i));
    owned[i] = e;
    __atomic_store_n(&nowned, nowned + 1, __ATOMIC_RELEASE);
    if (e->t.L.size > max_owned) max_owned = e->t.L.size;
    e->listed = 1;
    plat_mutex_unlock(&owned_lock);
}

static void own_remove(Tex *e) {
    if (!e->listed) return;
    plat_mutex_lock(&owned_lock);
    for (int i = owned_lower(e->pub.addr); i < nowned && owned[i]->pub.addr == e->pub.addr; i++)
        if (owned[i] == e) {
            memmove(owned + i, owned + i + 1, sizeof *owned * (size_t)(nowned - i - 1));
            __atomic_store_n(&nowned, nowned - 1, __ATOMIC_RELEASE);
            break;
        }
    e->listed = 0;
    plat_mutex_unlock(&owned_lock);
}

void rel_append(Tex *e) {
    VkCtx *c = vk_ctx();
    VmaAllocationInfo vi = {0};
    if (e->alloc && c) vmaGetAllocationInfo(c->vma, e->alloc, &vi);
    e->rel_bytes = vi.size, released_bytes += vi.size;
    e->rel_next = NULL;
    e->rel_prev = rel_tail;
    if (rel_tail) rel_tail->rel_next = e;
    else rel_head = e;
    rel_tail = e;
}

void rel_unlink(Tex *e) {
    released_bytes -= e->rel_bytes, e->rel_bytes = 0;
    if (e->rel_prev) e->rel_prev->rel_next = e->rel_next;
    else rel_head = e->rel_next;
    if (e->rel_next) e->rel_next->rel_prev = e->rel_prev;
    else rel_tail = e->rel_prev;
    e->rel_prev = e->rel_next = NULL;
}

void destroy_tex(Tex *e) {
    if (e->upjob) tex_upjob_cancel(e);   // D-124
    tex_unlock_mod++;   // a storage hash made without the lock may have held e (MKW_TEX_HASH_UNLOCK)
    own_remove(e);
    tex_gen_bump(e->key.addr);
    nvn_hm_del(&by_key, &e->key);
    Tex *head = nvn_hm_get(&by_addr, &e->key.addr);
    if (head == e) {
        if (e->next_at) nvn_hm_put(&by_addr, &e->key.addr, e->next_at);
        else nvn_hm_del(&by_addr, &e->key.addr);
    } else {
        for (Tex *p = head; p; p = p->next_at)
            if (p->next_at == e) { p->next_at = e->next_at; break; }
    }
    if (e->released) {
        nreleased--, rel_unlink(e);
        if (tex_unique_gpu(e)) lost_note_drop(e);
    }
    vk_mem_defer_use(e->use);   // MKW_GPU_GUARD: the image and its views
    vk_exec_image_gone(e->pub.image);
    // A sparse image also waits for its binds: they are queue operations the parts sent do not cover (vk_sparse.c).
    uint64_t binds = e->sparse ? vk_sparse_destroy(e->pub.image) : 0, prev = 0;
    if (binds) prev = vk_mem_defer_fence(0), vk_mem_defer_fence(prev > binds ? prev : binds);
    vk_defer_image(e->pub.image, e->alloc);
    if (binds) vk_mem_defer_fence(prev);
    vk_mem_defer_use(0);
    free(e);
}

// A released entry is not named by the submission being recorded (taking one back clears released), nor an idle one:
// they go once the parts already sent are done (vk_mem_defer_idle).
// Not when the submission being recorded looked it up (seen): a released entry replaced at a new descriptor of its
// address (entry_of) was still named by the part being recorded, and its view went with the parts already sent only
// (MKW_GPU_GUARD stack, gstack1 08/11/2026). Then it waits for that submission (the replay records one at a time).
void destroy_idle(Tex *e) {
    if (e->seen == submit_epoch || tex_lease_live(e)) {   // MKW_TEX_LEASE: a chunk may bind it without a lookup
        vk_mem_defer_fence(vk_sync_issued() + 1);
        destroy_tex(e);
        vk_mem_defer_fence(0);
        return;
    }
    vk_mem_defer_idle(1);
    destroy_tex(e);
    vk_mem_defer_idle(0);
}

// Released entries with another descriptor at the same address are replaced; past RELEASED_MAX released entries the
// oldest one goes at each release (it comes back on demand, a mirrored one re-uploaded from its storage). TotK
// finalizes and initializes transient textures every frame, so a released entry is mostly taken back within frames.
// Dropping all of them at once when the count passed 4096 destroyed thousands of images in one frame: 333-422 ms
// frames every 40-50 s on a GTX 1050 Ti, then the textures still in use were created and uploaded again.
// The count alone let them hold 1 603 MiB on an 8 GB RTX 4070 Laptop (2 032 entries, at the character select after the
// title's menus, 12/11/2026): with the rest, 7 333 MiB against the driver's 7 180 MiB budget, so Windows moved memory
// out of the GPU and the game ran at 0.24x (the GPU 80-444 ms a frame at 33 W); the ctl "trim" of them brought it back
// to 1.00x at once, under the budget. Their memory is bounded too: MKW_TEX_RELEASED_MIB (default a twelfth of the
// device-local budget at start, 256 MiB to 2 GiB: ~600 MiB on 8 GB, 2 GiB from 24 GB), the oldest recreatable ones
// going first.
#define RELEASED_MAX 2048
static uint64_t released_cap(void) {
    static uint64_t cap;
    if (cap) return cap;
    const char *e = cfg_get("MKW_TEX_RELEASED_MIB");
    uint64_t used, budget;
    int exact;
    if (e && *e) cap = (uint64_t)atoll(e) << 20;
    else if (vk_mem_vram(&used, &budget, &exact) && budget) cap = budget / 12;
    else cap = 512ull << 20;
    if (!(e && *e)) cap = cap < (256ull << 20) ? 256ull << 20 : cap > (2048ull << 20) ? 2048ull << 20 : cap;
    if (!cap) cap = 1;   // MKW_TEX_RELEASED_MIB=0: none kept
    rt_log("vk: released textures keep at most %d entries and %llu MiB (MKW_TEX_RELEASED_MIB)", RELEASED_MAX,
           (unsigned long long)(cap >> 20));
    return cap;
}

// Past the count the oldest goes, as before. Past the memory only entries whose contents come back with them go: a
// mirror of CPU-visible storage the GPU never wrote, re-uploaded on demand (evict_idle's rule). A render target or
// another GPU-written image taken back at the same address would come back without what was drawn there, which the
// console keeps (the same memory); the count's rule takes that risk only past 2 048 entries. On the 8 GB laptop the
// recreatable ones were enough: the cap was never passed in two cups (no "over the cap" line).
static int recreatable(const Tex *e) { return e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty; }

void sweep_released(void) {
    while (nreleased > RELEASED_MAX && rel_head) destroy_idle(rel_head);
    if (released_bytes <= released_cap()) return;
    for (Tex *e = rel_head, *next; e && released_bytes > released_cap(); e = next) {
        next = e->rel_next;
        if (recreatable(e)) destroy_idle(e);
    }
    static uint64_t logged_at;   // what stays over the cap: released images the GPU wrote (render targets and such)
    if (released_bytes > released_cap() && released_bytes > logged_at + (256ull << 20)) {
        logged_at = released_bytes;
        rt_log("vk: released textures hold %llu MiB, over the %llu MiB cap: the rest are GPU-written, kept",
               (unsigned long long)(released_bytes >> 20), (unsigned long long)(released_cap() >> 20));
    }
}

