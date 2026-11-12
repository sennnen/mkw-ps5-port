// MKW_LATE_READ_CMP=<MiB> (a measurement, default off; ours, D-093): what the replay and the GPU read of guest memory
// after the submit, checked against what the submit found there. NVN starts the GPU when nvnQueueSubmitCommands returns;
// here the replay records the submission later and the GPU reads vertex, index, storage, indirect and copy-source
// bytes from the game's memory when it runs the part. A byte the game rewrites in between, without waiting for the
// submission's sync, is drawn as the next frame's data: a mesh flashing for one frame. Uniform blocks are taken at the
// submit already (MKW_USNAP_AT_SUBMIT, D-085), indirect arguments without a count too (nvn_api_cmd.c), so they are not
// looked at here.
// At the submit, on the game's thread, the submission's ranges are collected from its commands, merged, cut into 64 KiB
// chunks and up to <MiB> of them hashed (chunks that changed before first, the rest in turn by address, so every
// chunk comes round); when the submission's fence is reached, on the completion thread before its waiters are
// released, those chunks are hashed again. A chunk that differs and that no GPU work in flight since the submit writes
// (vk_mem_gpu_pending, the submit's own listed destinations) was rewritten by the CPU while the submission could still
// read it: counted by kind and pool class, the first ones logged with their address. With MKW_SUBMIT_CATCHUP=prev a
// change can show only where the game rewrites bytes its own sync does not cover; with a relaxed catch-up it is the
// proof that the replay read nothing that changed (or the list of what does). A binding covers a whole buffer while a
// draw may read part of it, so a change found here is an upper bound: the chunk's address says which buffer.
// Textures the CPU rewrites (D-078's set, hashed at every check) are read when the replay records the submission, not
// at the submit: their storage is hashed at each submit as well and compared where the replay checks them.
// The census line also answers how many distinct bytes a submission references by kind (the size a per-submit copy of
// the dynamic ones would have to handle).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include "vk_exec.h"
#include "platform/platform.h"

#define CHUNK (64ull << 10)
#define NKIND 5
#define HOT_SLOTS 8192
#define GW_RING (1u << 16)
#define FIRST_LOGGED 8
#define LINE_SUBMITS 1500

static const char *const kind_name[NKIND] = {"vertex", "index", "storage", "indirect", "copy-src"};

typedef struct { uint64_t lo, hi; uint32_t kinds; } LRng;
typedef struct { uint64_t lo, hash; uint32_t len, kinds; int cls; } LChunk;
#define TEX_MAX 256
#define TSNAP 64
typedef struct { uint64_t fence; int n; uint64_t addr[TEX_MAX], hash[TEX_MAX]; } TexSnap;
typedef struct {
    uint64_t fence, done0, frame;
    TexSnap *tex;   // the CPU-rewritten textures as the submit found them (handed to tsnap once queued)
    int n;
    LChunk c[];
} LRec;
// The CPU-rewritten textures: storage and size (tl_lock); their hashes per submission by fence (ts_lock).
static struct { uint64_t addr, size; } tlist[TEX_MAX];
static int ntlist;
static PlatMutex tl_lock = PLAT_MUTEX_INIT, ts_lock = PLAT_MUTEX_INIT;
static TexSnap *tsnap[TSNAP];
static volatile uint64_t t_checks, t_changed, t_missing;
static volatile int32_t t_logged;

static int budget_mib = -1;   // 0: off
// The game's thread under the front end's submit lock (vk_be_submit): one submission at a time.
static LRng *col;
static int ncol, ccol;
static LChunk *pick;
static int cpick;
static uint64_t cursor;       // the rotation: the next chunk address to hash after the hot ones
static uint64_t hot[HOT_SLOTS];   // chunk addresses that changed once (open addressing, never forgotten)
static int nhot;
// GPU writes since the submits in flight (vk_mem_gpu_pending and the submits' listed destinations), newest last.
static struct { uint64_t lo, hi, fence; } gw[GW_RING];
static uint64_t gw_n;
static PlatMutex gw_lock = PLAT_MUTEX_INIT;
// The census since the last line (game thread) and the completions' counts (completion thread, atomics).
static uint64_t c_subs, c_ranges, c_regions, c_bytes[NKIND], c_unres, c_hashed, c_chunks, c_hot, c_ns;
static volatile uint64_t d_chunks, d_ns, d_changed, d_kind[NKIND], d_cls_cached, d_cls_unc, d_gpu, d_watched, d_ring,
    d_frames_late;
static volatile int32_t d_logged;
static volatile uint64_t d_last_frame;

int vk_late_cmp_on(void) {
    if (budget_mib < 0) {
        const char *e = cfg_get("MKW_LATE_READ_CMP");
        int v = e ? atoi(e) : 0;
        budget_mib = v <= 0 ? 0 : v == 1 ? 4 : v;   // 1: the default budget, 4 MiB a submission
        if (budget_mib)
            rt_log("vk: late reads checked: vertex, index, storage, indirect and copy-source bytes hashed at the submit "
                   "and again when its fence is reached, %d MiB a submission (MKW_LATE_READ_CMP)", budget_mib);
    }
    return budget_mib > 0;
}

static void add(uint64_t a, uint64_t n, int kind) {
    if (!a || !n || nvn_gpu_only(a)) return;
    if (n > (256ull << 20)) n = 256ull << 20;
    if (ncol == ccol) {
        ccol = ccol ? ccol * 2 : 4096;
        if (!(col = realloc(col, sizeof *col * (size_t)ccol))) rt_fatal("vk_late_cmp: out of memory");
    }
    col[ncol++] = (LRng){a, a + n, 1u << kind};
}

static void walk(const op_hdr *h, int depth) {
    static const uint32_t isize[3] = {1, 2, 4};
    for (;;) {
        if (h->size < sizeof *h || (h->size & 7) || h->op >= OP_COUNT_)
            rt_fatal("vk_late_cmp: corrupt command record at %p: op %u size %u", (const void *)h, h->op, h->size);
        const void *a = nvn_op_payload(h);
        switch (h->op) {
        case OP_END: return;
        case OP_JUMP: h = (const op_hdr *)(uintptr_t)((const p_jump *)a)->target; continue;
        case OP_CALL:
            if (depth < 16) walk(nvn_op_first(((const p_jump *)a)->target), depth + 1);
            break;
        case OP_BIND_VBUF: {
            const p_bind_vbuf *b = a;
            for (int i = 0; i < b->n && i < 16; i++) add(b->r[i].address, b->r[i].size, 0);
            break;
        }
        case OP_DRAW_IDX: {
            const p_draw_idx *d = a;
            if (d->itype >= 0 && d->itype <= 2 && d->count > 0) add(d->ibuf, (uint64_t)d->count * isize[d->itype], 1);
            break;
        }
        case OP_DRAW_IDX_IND: {   // (its index range is not known before the GPU reads the arguments)
            const p_draw_idx_ind *d = a;
            if (!d->snapped && d->ind) {
                uint64_t n = d->count && d->max > 1 && d->stride > 0 ? (uint64_t)(d->max - 1) * (uint64_t)d->stride + 20 : 20;
                add(d->ind, n, 3);
            }
            if (d->count) add(d->count, 4, 3);
            break;
        }
        case OP_DISPATCH_IND: add(((const p_dispatch_ind *)a)->ind, 12, 3); break;
        case OP_BIND_SSBO: add(((const p_bind_buf *)a)->addr, ((const p_bind_buf *)a)->size, 2); break;
        case OP_COPY_B2B: add(((const p_copy_b2b *)a)->src, ((const p_copy_b2b *)a)->size, 4); break;
        case OP_COPY_B2T: {   // 16 bytes a texel at most, as nvn_api_cmd.c's early_op
            const p_copy_b2t *t = a;
            uint64_t n = (uint64_t)t->r.width * (uint64_t)t->r.height * (uint64_t)(t->r.depth > 0 ? t->r.depth : 1) * 16;
            add(t->src, n < (4u << 20) ? n : (4u << 20), 4);
            break;
        }
        default: break;
        }
        h = nvn_op_next(h);
    }
}

static int by_lo(const void *x, const void *y) {
    uint64_t a = ((const LRng *)x)->lo, b = ((const LRng *)y)->lo;
    return a < b ? -1 : a > b;
}

static uint32_t hot_slot(uint64_t c) { return (uint32_t)((c >> 16) * 0x9E3779B97F4A7C15ull >> 51) & (HOT_SLOTS - 1); }
static int hot_has(uint64_t c) {
    for (uint32_t k = hot_slot(c), i = 0; i < HOT_SLOTS; i++, k = (k + 1) & (HOT_SLOTS - 1)) {
        uint64_t v = __atomic_load_n(&hot[k], __ATOMIC_RELAXED);
        if (v == c) return 1;
        if (!v) return 0;
    }
    return 0;
}
static void hot_put(uint64_t c) {   // the completion thread only
    if (nhot >= HOT_SLOTS / 2) return;
    for (uint32_t k = hot_slot(c), i = 0; i < HOT_SLOTS; i++, k = (k + 1) & (HOT_SLOTS - 1)) {
        if (hot[k] == c) return;
        if (!hot[k]) {
            __atomic_store_n(&hot[k], c, __ATOMIC_RELAXED);
            nhot++;
            return;
        }
    }
}

static int gpu_wrote_since(uint64_t lo, uint64_t hi, uint64_t after, int *lost) {
    int hit = 0;
    plat_mutex_lock(&gw_lock);
    uint64_t i = gw_n, seen = 0;
    while (i > 0 && seen < GW_RING) {
        const __typeof__(gw[0]) *e = &gw[--i % GW_RING];
        seen++;
        if (e->fence + 64 < after) break;   // well before the window (ring order follows the fences, roughly)
        if (e->fence > after && e->lo < hi && e->hi > lo) {
            hit = 1;
            break;
        }
    }
    if (!hit && seen == GW_RING) *lost = 1;
    plat_mutex_unlock(&gw_lock);
    return hit;
}

static void gw_add(uint64_t a, uint64_t n, uint64_t fence) {
    plat_mutex_lock(&gw_lock);
    gw[gw_n % GW_RING].lo = a, gw[gw_n % GW_RING].hi = a + n, gw[gw_n % GW_RING].fence = fence;
    gw_n++;
    plat_mutex_unlock(&gw_lock);
}

void vk_late_cmp_gpu_write(uint64_t a, uint64_t n, uint64_t fence) {
    if (budget_mib > 0 && n && fence) gw_add(a, n, fence);
}

void vk_late_cmp_tex_exact(uint64_t storage, uint64_t size) {
    if (budget_mib <= 0 || !storage || !size) return;
    plat_mutex_lock(&tl_lock);
    int i = 0;
    while (i < ntlist && tlist[i].addr != storage) i++;
    if (i < TEX_MAX) {
        tlist[i].addr = storage, tlist[i].size = size;
        if (i == ntlist) ntlist++;
    }
    plat_mutex_unlock(&tl_lock);
}

void vk_late_cmp_tex_check(uint64_t storage, uint64_t hash) {
    uint64_t f = vk_exec_recording_fence();
    if (budget_mib <= 0 || !f) return;
    int found = 0, changed = 0;
    plat_mutex_lock(&ts_lock);
    const TexSnap *s = tsnap[f % TSNAP];
    if (s && s->fence == f)
        for (int i = 0; i < s->n; i++)
            if (s->addr[i] == storage) {
                found = 1, changed = s->hash[i] != hash;
                break;
            }
    plat_mutex_unlock(&ts_lock);
    __atomic_fetch_add(&t_checks, 1, __ATOMIC_RELAXED);
    if (!found) __atomic_fetch_add(&t_missing, 1, __ATOMIC_RELAXED);
    if (!changed) return;
    __atomic_fetch_add(&t_changed, 1, __ATOMIC_RELAXED);
    if (__atomic_add_fetch(&t_logged, 1, __ATOMIC_RELAXED) <= FIRST_LOGGED)
        rt_log("vk: late read: texture storage %#llx changed between the submit of fence %llu and its recording (GPU at %llu)",
               (unsigned long long)storage, (unsigned long long)f, (unsigned long long)vk_sync_fence_done());
}

static void done_cb(void *arg) {   // the completion thread, before the fence's waiters are released
    LRec *r = arg;
    uint64_t t0 = kern_now_ns(), frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    for (int i = 0; i < r->n; i++) {
        const LChunk *c = &r->c[i];
        if (mem_early_watched(c->lo, c->len) || !plat_mem_readable(c->lo, c->len)) {   // watched (a touch would lift
                                                                                    // it) or given back since: left alone
            __atomic_fetch_add(&d_watched, 1, __ATOMIC_RELAXED);
            continue;
        }
        if (vk_texpre_hash((const void *)(uintptr_t)c->lo, c->len) == c->hash) continue;
        int lost = 0;
        if (gpu_wrote_since(c->lo, c->lo + c->len, r->done0, &lost)) {
            __atomic_fetch_add(&d_gpu, 1, __ATOMIC_RELAXED);
            continue;
        }
        if (lost) __atomic_fetch_add(&d_ring, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&d_changed, 1, __ATOMIC_RELAXED);
        for (int k = 0; k < NKIND; k++)
            if (c->kinds >> k & 1) __atomic_fetch_add(&d_kind[k], 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(c->cls == VK_MCLS_HOST_CACHED ? &d_cls_cached : &d_cls_unc, 1, __ATOMIC_RELAXED);
        hot_put(c->lo & ~(CHUNK - 1));
        if (__atomic_exchange_n(&d_last_frame, r->frame, __ATOMIC_RELAXED) != r->frame)
            __atomic_fetch_add(&d_frames_late, 1, __ATOMIC_RELAXED);
        if (__atomic_add_fetch(&d_logged, 1, __ATOMIC_RELAXED) <= FIRST_LOGGED) {
            char kinds[64];
            int k0 = 0;
            kinds[0] = 0;
            for (int k = 0; k < NKIND; k++)
                if (c->kinds >> k & 1) k0 += snprintf(kinds + k0, sizeof kinds - (size_t)k0, "%s%s", k0 ? "+" : "", kind_name[k]);
            rt_log("vk: late read: %#llx+%#x (%s, %s pool) changed between the submit of fence %llu (frame %llu, GPU at "
                   "%llu) and its completion, %llu frames later%s",
                   (unsigned long long)c->lo, c->len, kinds, c->cls == VK_MCLS_HOST_CACHED ? "CPU_CACHED" : "CPU_UNCACHED",
                   (unsigned long long)r->fence, (unsigned long long)r->frame, (unsigned long long)r->done0,
                   (unsigned long long)(frame - r->frame), lost ? " (GPU-write ring overrun: may be the GPU's)" : "");
        }
    }
    __atomic_fetch_add(&d_chunks, (uint64_t)r->n, __ATOMIC_RELAXED);
    __atomic_fetch_add(&d_ns, kern_now_ns() - t0, __ATOMIC_RELAXED);
    free(r);
}

static void line(void) {
    double s = c_subs ? (double)c_subs : 1.0;
    rt_log("vk: late reads in %llu submits: per submit %.0f ranges in %.0f regions, MiB referenced: vertex %.2f index %.2f "
           "storage %.2f indirect %.3f copy-src %.2f (not in a host pool %.2f); hashed %.2f MiB (%.0f chunks, %.0f known "
           "to change) in %.3f ms at the submit; at the fence %.3f ms a submit; changed in between: %llu chunks in %llu "
           "frames (vertex %llu index %llu storage %llu indirect %llu copy-src %llu; CPU_CACHED %llu CPU_UNCACHED %llu), "
           "written by the GPU itself %llu, left alone while watched %llu, ring overruns %llu; CPU-rewritten textures "
           "checked at the recording %llu, changed since the submit %llu (not hashed at it %llu)",
           (unsigned long long)c_subs, c_ranges / s, c_regions / s, c_bytes[0] / s / 1048576.0, c_bytes[1] / s / 1048576.0,
           c_bytes[2] / s / 1048576.0, c_bytes[3] / s / 1048576.0, c_bytes[4] / s / 1048576.0, c_unres / s / 1048576.0,
           c_hashed / s / 1048576.0, c_chunks / s, c_hot / s, c_ns / s / 1e6,
           __atomic_exchange_n(&d_ns, 0, __ATOMIC_RELAXED) / s / 1e6,
           (unsigned long long)__atomic_exchange_n(&d_changed, 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_frames_late, 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_kind[0], 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_kind[1], 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_kind[2], 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_kind[3], 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_kind[4], 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_cls_cached, 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_cls_unc, 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_gpu, 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_watched, 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&d_ring, 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&t_checks, 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&t_changed, 0, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_exchange_n(&t_missing, 0, __ATOMIC_RELAXED));
    __atomic_store_n(&d_logged, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&t_logged, 0, __ATOMIC_RELAXED);
    c_subs = c_ranges = c_regions = c_unres = c_hashed = c_chunks = c_hot = c_ns = 0;
    memset(c_bytes, 0, sizeof c_bytes);
    __atomic_store_n(&d_chunks, 0, __ATOMIC_RELAXED);
}

// The submission's chunks as the submit finds them (before it is queued: the replay may start at once).
void *vk_late_cmp_take(const uint64_t *handles, int n) {
    if (!vk_late_cmp_on() || n <= 0) return NULL;
    uint64_t t0 = kern_now_ns(), done0 = vk_sync_fence_done();   // GPU work up to done0 wrote before the hashes
    ncol = 0;
    for (int i = 0; i < n; i++)
        if (handles[i]) walk(nvn_op_first(handles[i]), 0);
    c_subs++, c_ranges += (uint64_t)ncol;
    qsort(col, (size_t)ncol, sizeof *col, by_lo);
    int m = 0;   // merged in place: touching ranges join
    for (int i = 0; i < ncol; i++) {
        if (m && col[i].lo <= col[m - 1].hi) {
            if (col[i].hi > col[m - 1].hi) col[m - 1].hi = col[i].hi;
            col[m - 1].kinds |= col[i].kinds;
        } else {
            col[m++] = col[i];
        }
    }
    c_regions += (uint64_t)m;
    static int *rcls;   // each region's pool class from its first byte: host pools only (the GPU reads guest memory)
    static int crcls;
    if (m > crcls) {
        crcls = ccol;
        if (!(rcls = realloc(rcls, sizeof *rcls * (size_t)crcls))) rt_fatal("vk_late_cmp: out of memory");
    }
    for (int i = 0; i < m; i++) {
        for (int k = 0; k < NKIND; k++)
            if (col[i].kinds >> k & 1) c_bytes[k] += col[i].hi - col[i].lo;
        VkMemSpan sp;
        rcls[i] = vk_mem_resolve(col[i].lo, 1, &sp) && !sp.alloc && (sp.cls == VK_MCLS_HOST_CACHED || sp.cls == VK_MCLS_HOST_UNC)
                  ? sp.cls : 0;
        if (!rcls[i]) c_unres += col[i].hi - col[i].lo;
    }
    // Chunks: those known to change first, then from the cursor on, then from the lowest address, within the budget.
    uint64_t budget = (uint64_t)budget_mib << 20, used = 0;
    int np = 0;
    for (int pass = 0; pass < 3 && used < budget; pass++)
        for (int i = 0; i < m && used < budget; i++) {
            const LRng *g = &col[i];
            if (!rcls[i]) continue;
            for (uint64_t c = g->lo & ~(CHUNK - 1); c < g->hi && used < budget; c += CHUNK) {
                uint64_t lo = c > g->lo ? c : g->lo, hi = c + CHUNK < g->hi ? c + CHUNK : g->hi;
                int h = hot_has(c);
                if (pass == 0 ? !h : h || (pass == 1 ? c < cursor : c >= cursor)) continue;
                if (mem_early_watched(lo, hi - lo) || !plat_mem_readable(lo, hi - lo)) continue;
                if (np == cpick) {
                    cpick = cpick ? cpick * 2 : 256;
                    if (!(pick = realloc(pick, sizeof *pick * (size_t)cpick))) rt_fatal("vk_late_cmp: out of memory");
                }
                pick[np++] = (LChunk){lo, vk_texpre_hash((const void *)(uintptr_t)lo, hi - lo), (uint32_t)(hi - lo),
                                      g->kinds, rcls[i]};
                used += hi - lo;
                if (pass == 0) c_hot++;
                else cursor = c + CHUNK;
            }
        }
    if (used < budget) cursor = 0;   // all of it fitted: start over next time
    c_hashed += used, c_chunks += (uint64_t)np;
    LRec *r = malloc(sizeof *r + sizeof *r->c * (size_t)np);
    if (!r || !(r->tex = malloc(sizeof *r->tex))) rt_fatal("vk_late_cmp: out of memory");
    plat_mutex_lock(&tl_lock);
    r->tex->n = ntlist;
    for (int i = 0; i < ntlist; i++) r->tex->addr[i] = tlist[i].addr, r->tex->hash[i] = tlist[i].size;
    plat_mutex_unlock(&tl_lock);
    for (int i = 0; i < r->tex->n; i++)   // (a texture freed since is hashed for nothing: its check never comes)
        r->tex->hash[i] = vk_texpre_hash((const void *)(uintptr_t)r->tex->addr[i], r->tex->hash[i]);
    r->done0 = done0, r->frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), r->n = np;
    memcpy(r->c, pick, sizeof *r->c * (size_t)np);
    c_ns += kern_now_ns() - t0;
    if (c_subs >= LINE_SUBMITS) line();
    return r;
}

// Once the submission has its fence: its listed destinations count as GPU writes, and its chunks are checked again when
// the fence is reached.
void vk_late_cmp_queued(void *take, uint64_t fence) {
    LRec *r = take;
    if (!r) return;
    for (int i = 0; i < nvn_sub_ndst; i++) gw_add(nvn_sub_dst[i].addr, nvn_sub_dst[i].size, fence);
    r->fence = fence;
    r->tex->fence = fence;
    plat_mutex_lock(&ts_lock);
    TexSnap *old = tsnap[fence % TSNAP];
    tsnap[fence % TSNAP] = r->tex;
    plat_mutex_unlock(&ts_lock);
    free(old);
    r->tex = NULL;
    vk_completion_add(fence, done_cb, r);
}
