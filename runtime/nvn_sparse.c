/* Sparse (virtual) textures, D-051.
 *
 * What the game does (established from its calls, docs/DECISIONS.md D-051): its world textures
 * are NVN textures with flag 0x20 placed in virtual memory pools. A virtual pool has GPU addresses
 * and no memory; nvnMemoryPoolMapVirtual puts 64 KiB pages of physical pools at them. The SDK lays
 * a sparse texture out so that one block of its block-linear layout is exactly one 64 KiB page
 * (gfx/texture nvtex_desc_pick_sparse): a tile. Levels smaller than a tile (the mip tail) share
 * the last page(s) of each layer. The pages the game maps hold zeros and stay that way: it
 * fills its big arrays on the GPU, with nvnCommandBufferCopyTextureToTexture, one copy per mip
 * level and layer (replayed by nvn_vk.c), and draws into others.
 *
 * This file decides how a sparse texture's Vulkan image is made (nvn_vk.c makes it): an ordinary
 * image (no host has to offer sparse images) that starts at the first mip level whose whole chain
 * fits the memory budget; copies into the levels left out are dropped. It also keeps, per texture,
 * which pages are mapped and where, and looks at them: should the CPU ever write texels into a
 * mapped page (after a map, a pool flush, or unannounced: a slow sweep), the tile or mip tail is
 * uploaded into the image. Up to the title screen that never happens.
 *
 * Locks: sp_lock guards everything here; vk_lock may be taken before it, never after; nvn.c calls
 * in without its page-table lock. sync_lock makes nvnsp_sync single-file (its buffers are shared). */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn_sparse.h"
#include "nvtex.h"

#define SP_PAGE 0x10000ull
#define SP_MAX_LEVELS 16
#define SP_BATCH 32               /* tiles per upload batch */
#define SP_SWEEP 16               /* pages looked at per texture and frame for writes nobody announced */

enum { PG_DIRTY = 1, PG_UPLOADED = 2, PG_QUEUED = 4, PG_SEEN = 8, PG_FLUSHED = 16, PG_SWEPT = 32 };
enum { WHY_NONE, WHY_OFF, WHY_SHAPE, WHY_FORMAT, WHY_TARGET, WHY_BUDGET, WHY_GPU, WHY_COUNT };
static const char *const why_text[WHY_COUNT] = {"not asked for yet", "sparse path switched off", "3D, cube or multisample, or a layout the model does not cover",
                                                "format not uploadable on this host", "a render target too large to make whole", "over the memory budget",
                                                "filled on the GPU by draws or compute (no copy into it, no data in its pages) and too large to make whole"};

typedef struct {
    uint64_t tex, gpu, size;         /* the NVN texture, its virtual GPU range */
    uint32_t gen;                    /* changes when the slot is reused */
    TexInfo info;
    nvtex_desc d;
    nvtex_sparse_layout tl;          /* our model of the SDK's tile choice */
    int32_t sdk[4];                  /* the SDK's answer: tiled levels, tile width, height, depth */
    int model_ok;                    /* model == SDK answer and the storage sizes agree */
    uint32_t layers, npages, tail_page, tail_pages;  /* tail: first page of a layer's mip tail, and how many */
    uint64_t layer_stride;
    nvtex_level lv[SP_MAX_LEVELS];
    uint64_t *phys;                  /* per page: physical GPU address, 0 = not mapped */
    uint32_t *hash;                  /* per page: content sample when last looked at (0 = not looked at) */
    uint8_t *state;                  /* per page: PG_* */
    uint32_t *queue;                 /* pages with PG_QUEUED: to look at in the next sync */
    uint32_t nqueue, capqueue;
    uint32_t resident, sweep_pos;
    uint64_t sweep_frame;
    uint64_t maps, unmaps, remaps, flushes;
    uint64_t sampled, standins;      /* draws that sampled the image / the stand-in */
    uint64_t copies_into;            /* nvnCommandBufferCopyTextureToTexture calls with it as the destination */
    uint64_t copies_done, copies_dropped;  /* replayed into the image / dropped: their level is left out */
    int copy_hint;
    uint64_t as_target, as_storage;  /* times asked for as a colour target / a storage image */
    uint64_t up_tiles, up_tails, up_bytes, up_after_map, up_after_flush, up_after_sweep, skipped_levels, zero_looks;
    NvnspImage im;
    int have_im, why, used_as_target;
} SpTex;

static SpTex *sp;
static int nsp, capsp;
static uint32_t next_gen = 1;
static pthread_mutex_t sp_lock = PTHREAD_MUTEX_INITIALIZER, sync_lock = PTHREAD_MUTEX_INITIALIZER;
static int enabled = 1;
static uint64_t st_layout_calls, st_map_requests, st_unmap_requests, st_map_pages_other, st_flush_calls, st_flush_hits, st_flush_near;
static uint64_t phys_lo = ~0ull, phys_hi;        /* the physical GPU range that has backed sparse pages */
static uint64_t cur_frame, frame_ns, frame_budget_ns, late_frames, upload_ns;
static uint64_t image_bytes, budget_bytes, tex_cap_bytes, budget_refused;
static int verbose = -1;

static int sp_verbose(void) {
    if (verbose < 0) verbose = getenv("MKW_SPARSE_LOG") ? atoi(getenv("MKW_SPARSE_LOG")) : 0;
    return verbose;
}

/* The budget: MKW_SPARSE_BUDGET="<all sparse images, MB>[,<one image, MB>[,<upload ms per frame>]]"
 * (boot.c sets it from game/sparse.txt on the PS5). Defaults: 1536 MB in all, 128 MB per image
 * (the size up to which sparse textures were made whole before D-051), 8 ms of uploads a frame. */
static void budget_init(void) {
    if (budget_bytes) return;
    unsigned long v[3] = {1536, 128, 8};
    const char *e = getenv("MKW_SPARSE_BUDGET");
    for (int i = 0; e && *e && i < 3; i++) {
        char *end;
        unsigned long a = strtoul(e, &end, 10);
        if (a) v[i] = a;
        e = *end == ',' ? end + 1 : 0;
    }
    tex_cap_bytes = (uint64_t)v[1] << 20;
    frame_budget_ns = (uint64_t)v[2] * 1000000;
    budget_bytes = (uint64_t)v[0] << 20;
    rt_log("nvn-sparse: %s; budget %lu MB for all sparse images, %lu MB for one, %lu ms of uploads a frame", enabled ? "on" : "OFF (nosparse)", v[0], v[1], v[2]);
}

int nvnsp_enabled(void) { return enabled; }
void nvnsp_set_enabled(int on) { enabled = on; }

static SpTex *sp_find(uint64_t tex) {  /* sp_lock held */
    for (int i = 0; i < nsp; i++)
        if (sp[i].tex == tex) return &sp[i];
    return 0;
}

/* A cheap content sample of a 64 KiB page: 64 words spread over it (never 0). */
static uint32_t page_sample(const uint8_t *p) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t w;
        memcpy(&w, p + i * 1024 + (i * 52 & 0x3fc), 4);
        h = (h ^ w) * 16777619u;
    }
    return h ? h : 1;
}
static int page_is_zero(const uint8_t *p) {
    for (uint32_t i = 0; i < SP_PAGE; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        if (w) return 0;
    }
    return 1;
}

/* Where a page of the texture is: layer, level (>= tiled levels: the mip tail) and the tile's
 * index within the level. */
static void page_where(const SpTex *t, uint32_t page, uint32_t *layer, uint32_t *level, uint32_t *tile) {
    uint64_t off = (uint64_t)page * SP_PAGE;
    *layer = t->layer_stride ? (uint32_t)(off / t->layer_stride) : 0;
    uint64_t rem = t->layer_stride ? off % t->layer_stride : off;
    *level = t->tl.tiled_levels;
    *tile = 0;
    for (uint32_t l = 0; l < t->tl.tiled_levels && l < SP_MAX_LEVELS; l++)
        if (rem >= t->lv[l].offset && rem < t->lv[l].offset + t->lv[l].size) {
            *level = l;
            *tile = (uint32_t)((rem - t->lv[l].offset) / SP_PAGE);
            return;
        }
}

static void queue_page(SpTex *t, uint32_t pg) {  /* sp_lock held */
    if (t->state[pg] & PG_QUEUED) return;
    if (t->nqueue == t->capqueue) {
        uint32_t cap = t->capqueue ? t->capqueue * 2 : 256;
        uint32_t *q = realloc(t->queue, cap * sizeof *q);
        if (!q) return;
        t->queue = q;
        t->capqueue = cap;
    }
    t->queue[t->nqueue++] = pg;
    t->state[pg] |= PG_QUEUED;
}

/* ---- physical page -> the virtual pages that show it (for flushes) ----
 * Open addressing; entries are never removed, only checked against the page table when found, and
 * the table is rebuilt from the textures when it fills up. */
typedef struct { uint64_t key; uint32_t tex, page; } Rev;  /* key = physical page number + 1; 0 = empty */
static Rev *rev;
static uint32_t rev_cap, rev_n;
static uint32_t rev_slot(uint64_t key) { return (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 40) & (rev_cap - 1); }
static void rev_put(uint64_t key, uint32_t tex, uint32_t page) {
    uint32_t h = rev_slot(key);
    while (rev[h].key) {
        if (rev[h].key == key && rev[h].tex == tex && rev[h].page == page) return;
        h = (h + 1) & (rev_cap - 1);
    }
    rev[h] = (Rev){key, tex, page};
    rev_n++;
}
static void rev_add(uint64_t pgpu, uint32_t tex, uint32_t page) {  /* sp_lock held */
    if (!rev || rev_n * 2 >= rev_cap) {
        uint64_t live = 0;
        for (int i = 0; i < nsp; i++) if (sp[i].tex) live += sp[i].resident;
        uint32_t cap = 1u << 16;
        while (cap < live * 4 + 1024) cap <<= 1;
        Rev *n = calloc(cap, sizeof *n);
        if (!n) return;
        free(rev);
        rev = n;
        rev_cap = cap;
        rev_n = 0;
        for (int i = 0; i < nsp; i++)
            for (uint32_t pg = 0; sp[i].tex && pg < sp[i].npages; pg++)
                if (sp[i].phys[pg]) rev_put(sp[i].phys[pg] / SP_PAGE + 1, (uint32_t)i, pg);
    }
    rev_put(pgpu / SP_PAGE + 1, tex, page);
}

static void sp_release(SpTex *t) {  /* sp_lock held */
    if (t->have_im) image_bytes -= t->im.bytes;
    free(t->phys);
    free(t->hash);
    free(t->state);
    free(t->queue);
    memset(t, 0, sizeof *t);
}

void nvnsp_texture_created(uint64_t tex, const TexInfo *ti, uint64_t gpu, const int32_t sdk_layout[4]) {
    SpTex t = {.tex = tex, .gpu = gpu, .info = *ti};
    memcpy(t.sdk, sdk_layout, sizeof t.sdk);
    const nvtex_format_info *fi = nvtex_info(ti->format);
    nvtex_desc *d = &t.d;
    int is3d = ti->target == NVTEX_TARGET_3D;
    int layered = ti->target == NVTEX_TARGET_1D_ARRAY || ti->target == NVTEX_TARGET_2D_ARRAY || ti->target == NVTEX_TARGET_2D_MULTISAMPLE_ARRAY ||
                  ti->target == NVTEX_TARGET_CUBEMAP || ti->target == NVTEX_TARGET_CUBEMAP_ARRAY;
    d->format = ti->format;
    d->width = ti->w ? ti->w : 1;
    d->height = ti->h ? ti->h : 1;
    d->depth = is3d && ti->depth ? ti->depth : 1;
    d->layers = layered && ti->depth ? ti->depth : 1;
    d->levels = ti->levels ? ti->levels : 1;
    d->samples = ti->samples;
    uint32_t tiled = fi ? nvtex_desc_pick_sparse(d, ti->target, &t.tl) : 0;
    if (!tiled) {  /* no tiled level: laid out like any other texture */
        if (ti->packaged) nvtex_desc_set_packaged_layout(d, ti->layout);
        else nvtex_desc_pick_block_dims(d, ti->target);
    }
    t.layers = d->layers;
    t.layer_stride = fi ? nvtex_layer_stride(d) : 0;
    uint64_t model_size = fi ? (d->layers > 1 ? t.layer_stride * d->layers : nvtex_layer_size(d)) : 0;
    for (uint32_t l = 0; fi && l < d->levels && l < SP_MAX_LEVELS; l++) nvtex_level_info(d, l, &t.lv[l]);
    t.size = ti->storage_size ? ti->storage_size : model_size;
    t.npages = (uint32_t)((t.size + SP_PAGE - 1) / SP_PAGE);
    t.model_ok = tiled && (int32_t)t.tl.tiled_levels == t.sdk[0] && (int32_t)t.tl.tile_w == t.sdk[1] && (int32_t)t.tl.tile_h == t.sdk[2] &&
                 (int32_t)t.tl.tile_d == t.sdk[3] && ((model_size + SP_PAGE - 1) & ~(SP_PAGE - 1)) == ((t.size + SP_PAGE - 1) & ~(SP_PAGE - 1)) &&
                 t.layer_stride % SP_PAGE == 0 && d->levels <= SP_MAX_LEVELS;
    if (t.model_ok) {
        uint64_t tail_off = tiled < d->levels ? t.lv[tiled].offset : t.layer_stride;
        t.tail_page = (uint32_t)(tail_off / SP_PAGE);
        t.tail_pages = (uint32_t)((t.layer_stride - tail_off) / SP_PAGE);
        if (tail_off % SP_PAGE) t.model_ok = 0;
    }
    t.phys = calloc(t.npages ? t.npages : 1, sizeof *t.phys);
    t.hash = calloc(t.npages ? t.npages : 1, sizeof *t.hash);
    t.state = calloc(t.npages ? t.npages : 1, 1);
    if (!t.phys || !t.hash || !t.state) { free(t.phys); free(t.hash); free(t.state); return; }
    static int logged;
    if (logged++ < 40 || sp_verbose() || (tiled && !t.model_ok))
        rt_log("nvn-sparse: texture 0x%llx: %s %ux%u, depth/layers %u, %u levels, target %u, flags 0x%x, packaged %u/0x%x, gpu 0x%llx, storage %llu "
               "bytes (%u pages); SDK tile layout: %d tiled levels, tile %dx%dx%d; model: %u tiled, tile %ux%ux%u, block 2^(%u,%u,%u) GOBs, layer stride "
               "%llu, size %llu: %s",
               (unsigned long long)tex, fi ? fi->name : "?", ti->w, ti->h, ti->depth, ti->levels, ti->target, ti->flags, ti->packaged, ti->layout,
               (unsigned long long)gpu, (unsigned long long)t.size, t.npages, t.sdk[0], t.sdk[1], t.sdk[2], t.sdk[3], t.tl.tiled_levels, t.tl.tile_w,
               t.tl.tile_h, t.tl.tile_d, d->block_w_log2, d->block_h_log2, d->block_d_log2, (unsigned long long)t.layer_stride,
               (unsigned long long)model_size, t.model_ok ? "model agrees" : tiled ? "MODEL DISAGREES" : "no tiled level");
    pthread_mutex_lock(&sp_lock);
    SpTex *slot = sp_find(tex);  /* the same address again without a finalize in between */
    if (slot) sp_release(slot);
    for (int i = 0; i < nsp && !slot; i++)
        if (!sp[i].tex) slot = &sp[i];
    if (!slot) {
        if (nsp == capsp) {
            capsp = capsp ? capsp * 2 : 64;
            sp = realloc(sp, (size_t)capsp * sizeof *sp);
            if (!sp) rt_fatal("nvn-sparse: out of memory");
        }
        slot = &sp[nsp++];
    }
    t.gen = next_gen++;
    *slot = t;
    pthread_mutex_unlock(&sp_lock);
}

void nvnsp_texture_finalized(uint64_t tex) {
    pthread_mutex_lock(&sp_lock);
    SpTex *t = sp_find(tex);
    if (t) {
        if (sp_verbose() > 1) rt_log("nvn-sparse: texture 0x%llx finalized: %u pages resident, %llu maps, %llu unmaps", (unsigned long long)tex, t->resident,
                                     (unsigned long long)t->maps, (unsigned long long)t->unmaps);
        sp_release(t);
    }
    pthread_mutex_unlock(&sp_lock);
}

void nvnsp_mapped(uint64_t vgpu, uint64_t size, uint64_t pgpu) {
    pthread_mutex_lock(&sp_lock);
    if (pgpu) st_map_requests++; else st_unmap_requests++;
    int hit = 0;
    for (int i = 0; i < nsp; i++) {
        SpTex *t = &sp[i];
        if (!t->tex || vgpu + size <= t->gpu || vgpu >= t->gpu + (uint64_t)t->npages * SP_PAGE) continue;
        hit = 1;
        uint64_t lo = vgpu > t->gpu ? vgpu : t->gpu, hi = vgpu + size < t->gpu + (uint64_t)t->npages * SP_PAGE ? vgpu + size : t->gpu + (uint64_t)t->npages * SP_PAGE;
        for (uint64_t a = lo & ~(SP_PAGE - 1); a < hi; a += SP_PAGE) {
            uint32_t pg = (uint32_t)((a - t->gpu) / SP_PAGE);
            uint64_t np = pgpu ? pgpu + (a - vgpu) : 0;
            if (t->phys[pg] == np && (t->state[pg] & PG_SEEN)) continue;
            if (np && !t->phys[pg]) { t->resident++; t->maps++; }
            else if (!np && t->phys[pg]) { t->resident--; t->unmaps++; }
            else if (np) t->remaps++;
            t->phys[pg] = np;
            /* What the image holds for the tile stays (PG_UPLOADED): a zero page mapped there next is then uploaded too. */
            t->state[pg] = (uint8_t)((t->state[pg] & (PG_QUEUED | PG_UPLOADED)) | PG_SEEN);
            t->hash[pg] = 0;
            if (np) {
                if (np < phys_lo) phys_lo = np;
                if (np + SP_PAGE > phys_hi) phys_hi = np + SP_PAGE;
                t->state[pg] |= PG_DIRTY;
                rev_add(np, (uint32_t)i, pg);
                queue_page(t, pg);
            }
            if (sp_verbose() > 2) {
                uint32_t layer, level, tile;
                page_where(t, pg, &layer, &level, &tile);
                rt_log("nvn-sparse: %s texture 0x%llx page %u: layer %u level %u tile %u <- 0x%llx", np ? "map" : "unmap", (unsigned long long)t->tex,
                       pg, layer, level, tile, (unsigned long long)np);
            }
        }
    }
    if (!hit) st_map_pages_other += (size + SP_PAGE - 1) / SP_PAGE;
    pthread_mutex_unlock(&sp_lock);
}

void nvnsp_flushed(uint64_t gpu, uint64_t size) {
    __atomic_add_fetch(&st_flush_calls, 1, __ATOMIC_RELAXED);
    if (!size || gpu + size <= __atomic_load_n(&phys_lo, __ATOMIC_RELAXED) || gpu >= __atomic_load_n(&phys_hi, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&sp_lock);
    st_flush_near++;
    for (uint64_t pp = gpu / SP_PAGE; rev && pp <= (gpu + size - 1) / SP_PAGE; pp++) {
        uint64_t key = pp + 1;
        for (uint32_t h = rev_slot(key); rev[h].key; h = (h + 1) & (rev_cap - 1)) {
            if (rev[h].key != key || rev[h].tex >= (uint32_t)nsp) continue;
            SpTex *t = &sp[rev[h].tex];
            uint32_t pg = rev[h].page;
            if (!t->tex || pg >= t->npages || t->phys[pg] / SP_PAGE != pp) continue;
            t->state[pg] |= PG_DIRTY | PG_FLUSHED;
            t->flushes++;
            st_flush_hits++;
            queue_page(t, pg);
        }
    }
    pthread_mutex_unlock(&sp_lock);
}

void nvnsp_layout_asked(uint64_t tex, const int32_t a[4]) {
    if (__atomic_add_fetch(&st_layout_calls, 1, __ATOMIC_RELAXED) <= 4 || sp_verbose() > 1)
        rt_log("nvn-sparse: nvnTextureGetSparseTileLayout(0x%llx) = %d tiled levels, tile %dx%dx%d", (unsigned long long)tex, a[0], a[1], a[2], a[3]);
}

static uint64_t st_copies_into, st_copies_from;
void nvnsp_copy_seen(uint64_t src, const uint32_t *sview, const int32_t *sr, uint64_t dst, const uint32_t *dview, const int32_t *dr, uint32_t flags) {
    if (!nsp) return;
    pthread_mutex_lock(&sp_lock);
    SpTex *a = sp_find(src), *b = sp_find(dst);
    if (a) st_copies_from++;
    if (b) { st_copies_into++; b->copies_into++; }
    static int logged;
    if ((a || b) && (logged++ < 24 || sp_verbose() > 1)) {
        const nvtex_format_info *fa = a ? nvtex_info(a->info.format) : 0, *fb = b ? nvtex_info(b->info.format) : 0;
        rt_log("nvn-sparse: copy 0x%llx (%s %ux%u, view %08x %08x) region %d,%d,%d %dx%dx%d -> 0x%llx (%s %ux%u, view %08x %08x) region %d,%d,%d %dx%dx%d, flags 0x%x",
               (unsigned long long)src, a ? fa ? fa->name : "?" : "not sparse", a ? a->info.w : 0, a ? a->info.h : 0, sview ? sview[0] : 0, sview ? sview[1] : 0,
               sr[0], sr[1], sr[2], sr[3], sr[4], sr[5], (unsigned long long)dst, b ? fb ? fb->name : "?" : "not sparse", b ? b->info.w : 0, b ? b->info.h : 0,
               dview ? dview[0] : 0, dview ? dview[1] : 0, dr[0], dr[1], dr[2], dr[3], dr[4], dr[5], flags);
    }
    pthread_mutex_unlock(&sp_lock);
}

/* Which programs sample sparse textures (diagnostics): one line per (program, texture format). */
typedef struct { uint64_t hash, n, standin; uint32_t format, w, h; int stage, view; uint32_t smp[6], vw[2], layers_seen; } SpUse;
static SpUse uses[256];
static int nuses;
void nvnsp_sampled(uint64_t tex, uint64_t program_hash, int stage, int view_type, const uint32_t *sampler, const uint32_t *view) {
    pthread_mutex_lock(&sp_lock);
    SpTex *t = sp_find(tex);
    if (t) {
        if (sampler) t->sampled++; else t->standins++;
        SpUse *u = 0;
        for (int i = 0; sp_verbose() && i < nuses && !u; i++)  /* the per-program table only with MKW_SPARSE_LOG */
            if (uses[i].hash == program_hash && uses[i].format == t->info.format && uses[i].w == t->info.w) u = &uses[i];
        if (!u && sp_verbose() && nuses < 256) {
            u = &uses[nuses++];
            *u = (SpUse){.hash = program_hash, .format = t->info.format, .w = t->info.w, .h = t->info.h, .stage = stage, .view = view_type};
        }
        if (u) {
            if (view) {
                if (u->vw[0] != view[0] || u->vw[1] != view[1]) u->layers_seen++;  /* changes of view between draws */
                u->vw[0] = view[0];
                u->vw[1] = view[1];
            }
            u->n++;
            if (!sampler) u->standin++;
            else memcpy(u->smp, sampler, sizeof u->smp);
        }
    }
    pthread_mutex_unlock(&sp_lock);
}

/* The world shaders sample these textures with an explicit LOD they compute themselves (D-051),
 * which the sampler's bias shifts; minimum and maximum move with it. Implicit-LOD samples of such
 * an image come out `skip` levels too sharp (UNVERIFIED that none matter). */
const uint32_t *nvnsp_sampler(const uint32_t *words, uint32_t skip, uint32_t out[6]) {
    float f[3];
    memcpy(out, words, 6 * sizeof *out);
    memcpy(f, words, sizeof f);
    f[0] = f[0] > (float)skip ? f[0] - (float)skip : 0;
    f[1] = f[1] > (float)skip ? f[1] - (float)skip : 0;
    f[2] -= (float)skip;
    memcpy(out, f, sizeof f);
    return out;
}

/* ---- the image ---- */
/* Host bytes of levels [skip, levels) of all layers: host elements are bw x bh texels of bpb bytes. */
static uint64_t host_bytes(const SpTex *t, uint32_t skip, uint32_t bpb, uint32_t bw, uint32_t bh) {
    uint64_t n = 0;
    for (uint32_t l = skip; l < t->d.levels && l < SP_MAX_LEVELS; l++) {
        uint64_t w = t->d.width >> l ? t->d.width >> l : 1, h = t->d.height >> l ? t->d.height >> l : 1;
        n += ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bpb;
    }
    return n * t->layers;
}

/* Whether the CPU has put anything into the texture's mapped pages: up to 64 of them, spread
 * over the texture, are looked at (sp_lock held). */
static int pages_have_data(const SpTex *t) {
    uint32_t step = t->resident > 64 ? t->resident / 64 : 1, seen = 0;
    for (uint32_t pg = 0; pg < t->npages; pg++) {
        if (!t->phys[pg] || seen++ % step) continue;
        const uint8_t *p = nvn_gpu_cpu(t->phys[pg], SP_PAGE);
        if (p && !page_is_zero(p)) return 1;
    }
    return 0;
}

void nvnsp_copy_dst(uint64_t tex) {
    if (!nsp) return;
    pthread_mutex_lock(&sp_lock);
    SpTex *t = sp_find(tex);
    if (t && !t->have_im) t->copy_hint = 1;
    pthread_mutex_unlock(&sp_lock);
}
void nvnsp_used(uint64_t tex, int kind) {
    if (!nsp) return;
    pthread_mutex_lock(&sp_lock);
    SpTex *t = sp_find(tex);
    if (t) { if (kind == 1) t->as_target++; else t->as_storage++; }
    pthread_mutex_unlock(&sp_lock);
}
void nvnsp_copy_done(uint64_t tex, int done) {
    if (!nsp) return;
    pthread_mutex_lock(&sp_lock);
    SpTex *t = sp_find(tex);
    if (t) { if (done) t->copies_done++; else t->copies_dropped++; }
    pthread_mutex_unlock(&sp_lock);
}

int nvnsp_plan(uint64_t tex, int conv, int source, uint32_t *skip) {
    budget_init();
    int r = -1;
    pthread_mutex_lock(&sp_lock);
    SpTex *t = sp_find(tex);
    const nvtex_format_info *fi = t ? nvtex_info(t->info.format) : 0;
    if (t && fi) {
        if (!source && !t->copy_hint) t->used_as_target = 1;
        t->copy_hint = 0;
        uint32_t bpb = fi->bytes_per_block, bw = fi->block_w, bh = fi->block_h;
        if (conv == NVTEX_CONV_ASTC_RGBA8) { bpb = 16; bw = bh = 4; }  /* BC3 */
        int uploadable = (conv == NVTEX_CONV_NONE || conv == NVTEX_CONV_ASTC_RGBA8) && !(fi->flags & (NVTEX_F_DEPTH | NVTEX_F_STENCIL));
        int shape = t->info.samples <= 1 && (t->info.target == NVTEX_TARGET_2D || t->info.target == NVTEX_TARGET_2D_ARRAY) && t->tl.tile_d <= 1;
        uint64_t whole = host_bytes(t, 0, bpb, bw, bh);
        if (!enabled) t->why = WHY_OFF;
        else if (whole <= tex_cap_bytes && image_bytes + whole <= budget_bytes) { *skip = 0; r = 0; }  /* whole, whatever it is used for */
        else if (t->used_as_target) t->why = whole <= tex_cap_bytes ? WHY_BUDGET : WHY_TARGET;
        else if (!shape || !t->model_ok) t->why = WHY_SHAPE;
        else if (!uploadable) t->why = WHY_FORMAT;
        else if (!t->copies_into && !pages_have_data(t)) t->why = WHY_GPU;  /* an image without its top levels cannot be drawn or computed into */
        else {
            t->why = WHY_BUDGET;
            for (uint32_t s = 1; s < t->d.levels && s < SP_MAX_LEVELS; s++) {
                uint64_t n = host_bytes(t, s, bpb, bw, bh);
                if (n <= tex_cap_bytes && image_bytes + n <= budget_bytes) { *skip = s; r = 0; break; }
            }
        }
        if (r == 0) t->why = WHY_NONE;
        else if (t->why == WHY_BUDGET) budget_refused++;
    }
    pthread_mutex_unlock(&sp_lock);
    return r;
}

/* An upload buffer (vk_lock held): made for one batch and mapped; the copy that reads it is recorded
 * into the current frame, so the buffer lives until that frame completes (D-043): staging_release.
 * As for nvn_vk.c's uploads, the GPU is waited for when too many of them are outstanding. */
#define SP_UPLOAD_BUDGET (64ull << 20)
static VkBuffer stg;
static VkDeviceMemory stg_mem;
static uint8_t *stg_map;
static uint64_t stg_size, stg_pending;
static int staging(uint64_t need) {
    if (stg) return 0;  /* one at a time */
    need = (need + 0xffff) & ~0xffffull;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need,
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vkCreateBuffer(vk.dev, &bci, NULL, &stg)) { stg = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(vk.dev, stg, &mr);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    if (mai.memoryTypeIndex == ~0u || vkAllocateMemory(vk.dev, &mai, NULL, &stg_mem)) { vkDestroyBuffer(vk.dev, stg, NULL); stg = VK_NULL_HANDLE; return 0; }
    vkBindBufferMemory(vk.dev, stg, stg_mem, 0);
    if (vkMapMemory(vk.dev, stg_mem, 0, VK_WHOLE_SIZE, 0, (void **)&stg_map)) {
        vkDestroyBuffer(vk.dev, stg, NULL); vkFreeMemory(vk.dev, stg_mem, NULL); stg = VK_NULL_HANDLE;
        return 0;
    }
    stg_size = need;
    return 1;
}
/* now: nothing recorded reads it (it is destroyed at once); else when the frame recorded into completes. */
static void staging_release(int now) {
    if (!stg) return;
    if (now) {
        vkUnmapMemory(vk.dev, stg_mem);
        vkDestroyBuffer(vk.dev, stg, NULL);
        vkFreeMemory(vk.dev, stg_mem, NULL);
    } else {
        vk_defer(VK_DEAD_BUFFER, (uint64_t)stg);  /* the memory is unmapped when it is freed */
        vk_defer(VK_DEAD_MEMORY, (uint64_t)stg_mem);
        stg_pending += stg_size;
    }
    stg = VK_NULL_HANDLE;
    stg_map = 0;
    stg_size = 0;
    if (stg_pending > SP_UPLOAD_BUDGET) {  /* callers are outside replay: the frame may end here */
        vk_idle();
        stg_pending = 0;
    }
}

void nvnsp_image_made(uint64_t tex, const NvnspImage *im) {
    const nvtex_format_info *fi = 0;
    uint32_t w0 = 0, h0 = 0, levels = im->levels, layers = im->layers;
    pthread_mutex_lock(&sp_lock);
    SpTex *t = sp_find(tex);
    if (t) {
        fi = nvtex_info(t->info.format);
        w0 = t->d.width >> im->skip ? t->d.width >> im->skip : 1;
        h0 = t->d.height >> im->skip ? t->d.height >> im->skip : 1;
        if (t->have_im) image_bytes -= t->im.bytes;
        t->im = *im;
        t->have_im = 1;
        image_bytes += im->bytes;
        /* Everything mapped so far is looked at (again, for an image made anew). */
        for (uint32_t pg = 0; pg < t->npages; pg++) {
            t->state[pg] &= (uint8_t)~PG_UPLOADED;
            if (t->phys[pg]) { t->state[pg] |= PG_DIRTY; t->hash[pg] = 0; queue_page(t, pg); }
        }
        rt_log("nvn-sparse: image for texture 0x%llx: %s %ux%u x%u from level %u (%ux%u, %u levels), %llu MB; %u of %u pages mapped; sparse images hold "
               "%llu MB",
               (unsigned long long)tex, fi ? fi->name : "?", t->info.w, t->info.h, t->layers, im->skip, w0, h0, levels, (unsigned long long)(im->bytes >> 20),
               t->resident, t->npages, (unsigned long long)(image_bytes >> 20));
    }
    pthread_mutex_unlock(&sp_lock);
    if (!fi || !(fi->flags & NVTEX_F_COMPRESSED)) return;
    /* Compressed images cannot be cleared: every level of every layer is filled with blocks of
     * transparent black, so that tiles the game maps without data, or never maps, do not show
     * whatever the memory held. BC blocks of zeros are that; ASTC needs a void-extent block. */
    int astc = (fi->flags & NVTEX_F_ASTC) && im->conv != NVTEX_CONV_ASTC_RGBA8;
    uint32_t bw = im->conv == NVTEX_CONV_ASTC_RGBA8 ? 4 : fi->block_w, bh = im->conv == NVTEX_CONV_ASTC_RGBA8 ? 4 : fi->block_h;
    uint64_t one = (uint64_t)((w0 + bw - 1) / bw) * ((h0 + bh - 1) / bh) * 16;  /* at most 16 bytes per block */
    vk_lock();
    VkBufferImageCopy *rg = calloc((size_t)(levels ? levels : 1) * (layers ? layers : 1), sizeof *rg);
    if (rg && staging(one)) {
        static const uint8_t void_extent[16] = {0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0};
        if (astc) for (uint64_t o = 0; o < one; o += 16) memcpy(stg_map + o, void_extent, 16);
        else memset(stg_map, 0, one);
        uint32_t nrg = 0;
        for (uint32_t a = 0; a < layers; a++)  /* every level of every layer reads the same bytes */
            for (uint32_t l = 0; l < levels; l++)
                rg[nrg++] = (VkBufferImageCopy){.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, a, 1},
                                                .imageExtent = {w0 >> l ? w0 >> l : 1, h0 >> l ? h0 >> l : 1, 1}};
        /* Recorded into the frame, after the image's creation and before the copies and draws that use it (D-043). */
        VkCommandBuffer cb = vk_cmd();
        vkCmdCopyBufferToImage(cb, stg, im->img, VK_IMAGE_LAYOUT_GENERAL, nrg, rg);
        vk_barrier(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
        staging_release(0);
    }
    free(rg);
    vk_unlock();
}

/* One piece of work taken from a texture under the lock: a tile, or a layer's mip tail. */
typedef struct { uint32_t layer, level, tile, tail; int trigger; uint8_t *data; } Item;

/* Convert `lin` (linear rows of w x h texels of the level's elements) to the host format in the
 * staging buffer and add the copy region for (x, y, cw, ch) of the level. 0: staging full. */
static int stage_region(const NvnspImage *im, const nvtex_format_info *fi, const uint8_t *lin, uint32_t w, uint32_t h, uint32_t row_texels,
                        uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t cw, uint32_t ch, uint64_t *off, VkBufferImageCopy *rg,
                        uint32_t *nrg, uint8_t **rgba) {
    uint64_t n;
    if (im->conv == NVTEX_CONV_ASTC_RGBA8) {
        n = nvtex_bc3_size(w, h);
        if (*off + n > stg_size) return 0;
        uint8_t *px = realloc(*rgba, (size_t)w * h * 4);
        if (!px) return 0;
        *rgba = px;
        nvtex_decode_astc(lin, w, h, fi->block_w, fi->block_h, (fi->flags & NVTEX_F_SRGB) != 0, px, 0);
        nvtex_encode_bc3(px, w, h, 0, stg_map + *off);
        row_texels = (w + 3) & ~3u;
    } else {
        n = (uint64_t)((w + fi->block_w - 1) / fi->block_w) * ((h + fi->block_h - 1) / fi->block_h) * fi->bytes_per_block;
        if (*off + n > stg_size) return 0;
        memcpy(stg_map + *off, lin, n);
    }
    rg[(*nrg)++] = (VkBufferImageCopy){.bufferOffset = *off, .bufferRowLength = row_texels,
                                      .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - im->skip, layer, 1},
                                      .imageOffset = {(int32_t)x, (int32_t)y, 0}, .imageExtent = {cw, ch, 1}};
    *off += (n + 15) & ~15ull;
    return 1;
}

int nvnsp_sync(uint64_t tex) {
    if (!enabled || pthread_mutex_trylock(&sync_lock)) return 0;
    static uint8_t *work, *lin, *tailbuf, *rgba;
    static uint64_t tail_cap, lin_cap;
    int total = 0;
    if (!work) work = malloc(SP_BATCH * SP_PAGE);
    for (int round = 0; work && round < 64; round++) {
        Item items[SP_BATCH];
        int n = 0;
        /* Nothing queued and this frame's look done: out, without touching vk_lock (most calls). */
        pthread_mutex_lock(&sp_lock);
        SpTex *t = sp_find(tex);
        int work_todo = t && t->have_im && t->model_ok && (t->nqueue || (t->sweep_frame != cur_frame && t->resident));
        pthread_mutex_unlock(&sp_lock);
        if (!work_todo) break;
        /* vk_lock first: nvn_vk.c releases a texture's image under it, after nvnsp_texture_finalized
         * has removed the texture here, so an image found below is not released before the unlock
         * (and its Vulkan objects live until the frame recorded into completes, D-043). */
        vk_lock();
        pthread_mutex_lock(&sp_lock);
        t = sp_find(tex);
        if (!t || !t->have_im || !t->model_ok) { pthread_mutex_unlock(&sp_lock); vk_unlock(); break; }
        /* Writes nobody announced: a few mapped pages per frame are compared with their last sample. */
        if (t->sweep_frame != cur_frame && t->resident) {
            t->sweep_frame = cur_frame;
            for (uint32_t k = 0, looked = 0; k < t->npages && looked < SP_SWEEP; k++) {
                uint32_t pg = t->sweep_pos;
                t->sweep_pos = (t->sweep_pos + 1) % t->npages;
                if (!t->phys[pg] || (t->state[pg] & PG_QUEUED)) continue;
                looked++;
                const uint8_t *p = nvn_gpu_cpu(t->phys[pg], SP_PAGE);
                if (!p) continue;
                uint32_t h = page_sample(p);
                if (t->hash[pg] && h != t->hash[pg]) { t->state[pg] |= PG_DIRTY | PG_SWEPT; queue_page(t, pg); }
                else t->hash[pg] = h;
            }
        }
        /* Uploads stop for this frame when they have taken their time (the first batch of a frame always runs). */
        if (!t->nqueue || (frame_ns > frame_budget_ns && frame_budget_ns)) {
            if (t->nqueue) late_frames++;
            pthread_mutex_unlock(&sp_lock);
            vk_unlock();
            break;
        }
        const NvnspImage im = t->im;
        const nvtex_desc d = t->d;
        const nvtex_sparse_layout tl = t->tl;
        const uint32_t gen = t->gen, tail_page = t->tail_page, tail_pages = t->tail_pages;
        const uint64_t layer_stride = t->layer_stride;
        nvtex_level lvs[SP_MAX_LEVELS];
        memcpy(lvs, t->lv, sizeof lvs);
        uint32_t pages_per_layer = (uint32_t)(layer_stride / SP_PAGE), ntail = 0;
        int batch = im.conv == NVTEX_CONV_ASTC_RGBA8 ? 4 : SP_BATCH;  /* decoding and re-encoding takes milliseconds a tile */
        if (tail_pages && tail_cap < (uint64_t)tail_pages * SP_PAGE * SP_BATCH) {
            uint8_t *nb = realloc(tailbuf, (uint64_t)tail_pages * SP_PAGE * SP_BATCH);
            if (nb) { tailbuf = nb; tail_cap = (uint64_t)tail_pages * SP_PAGE * SP_BATCH; }
        }
        while (t->nqueue && n < batch) {
            uint32_t pg = t->queue[--t->nqueue];
            if (pg >= t->npages) continue;
            uint8_t s = t->state[pg];
            t->state[pg] = (uint8_t)(s & ~(PG_QUEUED | PG_DIRTY | PG_FLUSHED | PG_SWEPT));
            if (!(s & PG_DIRTY) || !t->phys[pg]) continue;
            uint32_t layer, level, tile;
            page_where(t, pg, &layer, &level, &tile);
            int trigger = s & PG_SWEPT ? 2 : s & PG_FLUSHED ? 1 : 0;
            if (level >= tl.tiled_levels) {
                /* The mip tail of this layer: all its pages together, when all are mapped. */
                uint32_t first = layer * pages_per_layer + tail_page;
                if (!tail_pages || tail_cap < (uint64_t)tail_pages * SP_PAGE * SP_BATCH || first + tail_pages > t->npages) continue;
                uint8_t *dst = tailbuf + (uint64_t)ntail * tail_pages * SP_PAGE;
                int ok = 1, zero = 1, had = 0;
                for (uint32_t k = 0; ok && k < tail_pages; k++) {
                    const uint8_t *p = t->phys[first + k] ? nvn_gpu_cpu(t->phys[first + k], SP_PAGE) : 0;
                    if (!p) { ok = 0; break; }
                    memcpy(dst + (uint64_t)k * SP_PAGE, p, SP_PAGE);
                    t->hash[first + k] = page_sample(p);
                    if (zero && !page_is_zero(p)) zero = 0;
                    had |= t->state[first + k] & PG_UPLOADED;
                }
                if (!ok) continue;
                for (uint32_t k = 0; k < tail_pages; k++) {
                    t->state[first + k] &= (uint8_t)~PG_DIRTY;  /* the other pages of this tail, if queued, find nothing to do */
                    if (!zero) t->state[first + k] |= PG_UPLOADED;
                }
                if (zero && !had) { t->zero_looks++; continue; }  /* mapped, not written yet: the image holds zeros there */
                items[n++] = (Item){.layer = layer, .level = level, .tail = 1, .trigger = trigger, .data = dst};
                ntail++;
                continue;
            }
            if (level < im.skip) { t->skipped_levels++; continue; }
            const uint8_t *p = nvn_gpu_cpu(t->phys[pg], SP_PAGE);
            if (!p) continue;
            t->hash[pg] = page_sample(p);
            if (!(s & PG_UPLOADED) && page_is_zero(p)) { t->zero_looks++; continue; }
            t->state[pg] |= PG_UPLOADED;
            uint8_t *dst = work + (uint64_t)n * SP_PAGE;
            memcpy(dst, p, SP_PAGE);
            items[n++] = (Item){.layer = layer, .level = level, .tile = tile, .trigger = trigger, .data = dst};
        }
        pthread_mutex_unlock(&sp_lock);
        if (!n) { vk_unlock(); continue; }  /* only pages without data in this round */

        /* Unswizzle, convert and copy into the image, without the lock on the textures. */
        uint64_t t0 = host_ticks_ns();
        const nvtex_format_info *fi = nvtex_info(d.format);
        nvtex_desc td = d;  /* one tile as a texture of its own: one block */
        td.width = tl.tile_w; td.height = tl.tile_h; td.depth = 1; td.layers = 1; td.levels = 1;
        uint64_t need_lin = (uint64_t)SP_PAGE * (tail_pages > 4 ? tail_pages : 4);
        if (lin_cap < need_lin) {
            uint8_t *nb = realloc(lin, need_lin);
            if (!nb) { vk_unlock(); break; }
            lin = nb;
            lin_cap = need_lin;
        }
        static VkBufferImageCopy rg[SP_BATCH * SP_MAX_LEVELS];
        uint32_t nrg = 0;
        uint64_t off = 0, tiles = 0, tails = 0, trig[3] = {0, 0, 0}, need_stg = SP_PAGE;
        for (int i = 0; i < n; i++)  /* a tile is 64 KiB, four times that as BC3 from ASTC 8x8; a tail at most its pages, times four */
            need_stg += 4 * (items[i].tail ? (uint64_t)tail_pages * SP_PAGE : im.conv == NVTEX_CONV_ASTC_RGBA8 ? nvtex_bc3_size(tl.tile_w, tl.tile_h) / 4 + SP_PAGE : SP_PAGE);
        if (staging(need_stg)) {
            for (int i = 0; i < n; i++) {
                const Item *it = &items[i];
                if (it->tail) {
                    /* The layer's start, were it all there: only the tail's bytes are read. */
                    const uint8_t *base = (const uint8_t *)((uintptr_t)it->data - (uintptr_t)tail_page * SP_PAGE);
                    int any = 0;
                    for (uint32_t l = tl.tiled_levels > im.skip ? tl.tiled_levels : im.skip; l < d.levels && l < SP_MAX_LEVELS && l < im.skip + im.levels; l++) {
                        const nvtex_level *lv = &lvs[l];
                        if ((uint64_t)lv->row_bytes * lv->blocks_y > lin_cap || nvtex_unswizzle(&d, l, 0, base, (size_t)layer_stride, lin, 0)) continue;
                        if (!stage_region(&im, fi, lin, lv->width, lv->height, lv->blocks_x * fi->block_w, l, it->layer, 0, 0, lv->width, lv->height, &off,
                                          rg, &nrg, &rgba))
                            break;
                        any = 1;
                    }
                    tails += (uint64_t)any;
                } else {
                    const nvtex_level *lv = &lvs[it->level];
                    uint32_t per_row = lv->gobs_x >> d.block_w_log2;  /* tiles across the level */
                    uint32_t x = (it->tile % per_row) * tl.tile_w, y = (it->tile / per_row) * tl.tile_h;
                    if (x >= lv->width || y >= lv->height) continue;  /* padding beyond the level */
                    uint32_t cw = lv->width - x < tl.tile_w ? lv->width - x : tl.tile_w, ch = lv->height - y < tl.tile_h ? lv->height - y : tl.tile_h;
                    if (nvtex_unswizzle(&td, 0, 0, it->data, SP_PAGE, lin, 0)) continue;
                    if (!stage_region(&im, fi, lin, tl.tile_w, tl.tile_h, tl.tile_w, it->level, it->layer, x, y, cw, ch, &off, rg, &nrg, &rgba)) break;
                    tiles++;
                }
                trig[it->trigger]++;
            }
            if (nrg) {  /* recorded into the frame ahead of the draws that sample it, after earlier frames' reads (D-043) */
                VkCommandBuffer cb = vk_cmd();
                vk_barrier(cb, im.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
                vkCmdCopyBufferToImage(cb, stg, im.img, VK_IMAGE_LAYOUT_GENERAL, nrg, rg);
                vk_barrier(cb, im.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
            }
            staging_release(nrg == 0);
        }
        vk_unlock();
        total += (int)(tiles + tails);
        uint64_t dt = host_ticks_ns() - t0;
        pthread_mutex_lock(&sp_lock);
        frame_ns += dt;
        upload_ns += dt;
        t = sp_find(tex);
        if (t && t->gen == gen) {
            t->up_tiles += tiles;
            t->up_tails += tails;
            t->up_bytes += off;
            t->up_after_map += trig[0];
            t->up_after_flush += trig[1];
            t->up_after_sweep += trig[2];
        }
        pthread_mutex_unlock(&sp_lock);
    }
    pthread_mutex_unlock(&sync_lock);
    return total;
}

/* MKW_SPARSE_DUMP=<dir> (diagnostics, where the host samples ASTC itself: the Mac): every 600
 * presents the 512-texel level of the first layers of the ASTC sparse images that copies went
 * into is read back from the GPU, decoded and written as PPM. Game-derived: outside the repository. */
static void sparse_dump(uint64_t presents) {
    const char *dir = getenv("MKW_SPARSE_DUMP");
    if (!dir || presents % 600 != 1) return;
    struct { VkImage img; uint32_t level, layers, w, h, bw, bh, srgb; uint64_t tex; } job[8];
    int n = 0;
    vk_lock();  /* before sp_lock: the images stay alive until the unlock (see nvnsp_sync) */
    vk_idle();  /* the GPU has done everything recorded so far (D-043): the read-back below is synchronous */
    pthread_mutex_lock(&sp_lock);
    for (int i = 0; i < nsp && n < 8; i++) {
        const SpTex *t = &sp[i];
        const nvtex_format_info *fi = t->tex ? nvtex_info(t->info.format) : 0;
        if (!fi || !t->have_im || !t->copies_done || !(fi->flags & NVTEX_F_ASTC) || t->im.conv != NVTEX_CONV_NONE) continue;
        uint32_t l = t->im.skip;
        while (l + 1 < t->d.levels && (t->d.width >> l) > 512) l++;
        if (l - t->im.skip >= t->im.levels) continue;
        job[n].img = t->im.img; job[n].level = l - t->im.skip; job[n].layers = t->layers < 6 ? t->layers : 6;
        job[n].w = t->d.width >> l ? t->d.width >> l : 1; job[n].h = t->d.height >> l ? t->d.height >> l : 1;
        job[n].bw = fi->block_w; job[n].bh = fi->block_h; job[n].srgb = (fi->flags & NVTEX_F_SRGB) != 0; job[n].tex = t->tex;
        n++;
    }
    pthread_mutex_unlock(&sp_lock);
    for (int i = 0; i < n; i++) {
        uint64_t one = (uint64_t)((job[i].w + job[i].bw - 1) / job[i].bw) * ((job[i].h + job[i].bh - 1) / job[i].bh) * 16;
        uint8_t *rgba = malloc((size_t)job[i].w * job[i].h * 4);
        if (!rgba || !staging(one * job[i].layers)) { free(rgba); continue; }
        VkBufferImageCopy rg[6];
        for (uint32_t a = 0; a < job[i].layers; a++)
            rg[a] = (VkBufferImageCopy){.bufferOffset = one * a, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, job[i].level, a, 1},
                                        .imageExtent = {job[i].w, job[i].h, 1}};
        VkCommandBuffer cb = vk_begin();
        vkCmdCopyImageToBuffer(cb, job[i].img, VK_IMAGE_LAYOUT_GENERAL, stg, job[i].layers, rg);
        vk_submit_wait(cb, VK_NULL_HANDLE, VK_NULL_HANDLE);
        for (uint32_t a = 0; a < job[i].layers; a++) {
            char path[512];
            snprintf(path, sizeof path, "%s/sparse-%06llu-%llx-layer%u-%ux%u.ppm", dir, (unsigned long long)presents, (unsigned long long)(job[i].tex & 0xffffff),
                     a, job[i].w, job[i].h);
            FILE *f = fopen(path, "wb");
            if (!f) continue;
            nvtex_decode_astc(stg_map + one * a, job[i].w, job[i].h, job[i].bw, job[i].bh, (int)job[i].srgb, rgba, 0);
            fprintf(f, "P6\n%u %u\n255\n", job[i].w, job[i].h);
            for (uint64_t q = 0; q < (uint64_t)job[i].w * job[i].h; q++) fwrite(rgba + 4 * q, 1, 3, f);
            fclose(f);
        }
        free(rgba);
        staging_release(1);
    }
    vk_unlock();
}

void nvnsp_present(uint64_t presents) {
    sparse_dump(presents);
    pthread_mutex_lock(&sp_lock);
    cur_frame = presents;
    frame_ns = 0;
    if (presents % (sp_verbose() ? 120 : 600) != 1 || !nsp) { pthread_mutex_unlock(&sp_lock); return; }
    uint64_t res = 0, total = 0, tiles = 0, tails = 0, bytes = 0, standins = 0, sampled = 0, am = 0, af = 0, as = 0, skl = 0, queued = 0, data_pages = 0;
    uint64_t cdone = 0, cdrop = 0;
    int n = 0, images = 0;
    uint64_t why_n[WHY_COUNT] = {0}, why_draws[WHY_COUNT] = {0};
    for (int i = 0; i < nsp; i++) {
        SpTex *t = &sp[i];
        if (!t->tex) continue;
        n++;
        res += t->resident;
        total += t->npages;
        queued += t->nqueue;
        tiles += t->up_tiles; tails += t->up_tails; bytes += t->up_bytes; standins += t->standins; sampled += t->sampled;
        am += t->up_after_map; af += t->up_after_flush; as += t->up_after_sweep; skl += t->skipped_levels;
        cdone += t->copies_done; cdrop += t->copies_dropped;
        images += t->have_im;
        if (t->standins && !t->have_im) { why_n[t->why]++; why_draws[t->why] += t->standins; }
        if (!t->have_im && !t->standins && !(sp_verbose() && t->resident)) continue;
        /* Residency per level. */
        uint32_t per[SP_MAX_LEVELS + 1] = {0}, data = 0, layers_res = 0, last_layer = ~0u;
        for (uint32_t pg = 0; pg < t->npages; pg++) {
            if (!t->phys[pg]) continue;
            uint32_t layer, level, tile;
            page_where(t, pg, &layer, &level, &tile);
            per[level < SP_MAX_LEVELS ? level : SP_MAX_LEVELS]++;
            if (layer != last_layer) { layers_res++; last_layer = layer; }
            if (t->state[pg] & PG_UPLOADED) data++;
        }
        data_pages += data;
        char b[256] = "";
        for (uint32_t l = 0, o = 0; l <= t->tl.tiled_levels && l <= SP_MAX_LEVELS && o < sizeof b - 24; l++) {
            if (l < t->tl.tiled_levels) o += (uint32_t)snprintf(b + o, sizeof b - o, " L%u:%u", l, per[l]);
            else o += (uint32_t)snprintf(b + o, sizeof b - o, " tail:%u", per[l]);
        }
        const nvtex_format_info *fi = nvtex_info(t->info.format);
        char ib[160];
        if (t->have_im) snprintf(ib, sizeof ib, "image from level %u (%u levels, %llu MB)", t->im.skip, t->im.levels, (unsigned long long)(t->im.bytes >> 20));
        else snprintf(ib, sizeof ib, "no image: %s", why_text[t->why]);
        rt_log("nvn-sparse: present %llu: texture 0x%llx %s %ux%u x%u: %u of %u pages mapped (%.1f%%) in %u layers, %u uploaded with data;%s; %llu maps, "
               "%llu unmaps, %llu remaps, %llu flushes; %s; uploads: %llu tiles, %llu tails, %llu KiB (%llu after a map, %llu after a flush, %llu found by "
               "the sweep), %llu tiles above the image's first level, %u queued; copies into it: %llu recorded, %llu done, %llu of left-out levels; draws: "
               "%llu sampled it, %llu the stand-in; asked for as a target %llu times, as a storage image %llu times%s",
               (unsigned long long)presents, (unsigned long long)t->tex, fi ? fi->name : "?", t->info.w, t->info.h, t->info.depth, t->resident, t->npages,
               t->npages ? 100.0 * t->resident / t->npages : 0.0, layers_res, data, b, (unsigned long long)t->maps, (unsigned long long)t->unmaps,
               (unsigned long long)t->remaps, (unsigned long long)t->flushes, ib, (unsigned long long)t->up_tiles, (unsigned long long)t->up_tails,
               (unsigned long long)(t->up_bytes >> 10), (unsigned long long)t->up_after_map, (unsigned long long)t->up_after_flush,
               (unsigned long long)t->up_after_sweep, (unsigned long long)t->skipped_levels, t->nqueue, (unsigned long long)t->copies_into,
               (unsigned long long)t->copies_done, (unsigned long long)t->copies_dropped, (unsigned long long)t->sampled,
               (unsigned long long)t->standins, (unsigned long long)t->as_target, (unsigned long long)t->as_storage,
               t->used_as_target ? "; first use: a render target" : "");
    }
    for (int i = 0; i < nuses && sp_verbose(); i++) {
        const nvtex_format_info *fi = nvtex_info(uses[i].format);
        float lod[4];
        memcpy(lod, uses[i].smp, 16);
        rt_log("nvn-sparse: program %016llx (stage %d, view type %d) samples %s %ux%u: %llu draws, %llu with the stand-in; sampler LOD %g..%g bias %g "
               "aniso %g word 0x%08x; last view %08x %08x, %u view changes",
               (unsigned long long)uses[i].hash, uses[i].stage, uses[i].view, fi ? fi->name : "?", uses[i].w, uses[i].h, (unsigned long long)uses[i].n,
               (unsigned long long)uses[i].standin, lod[0], lod[1], lod[2], lod[3], uses[i].smp[4], uses[i].vw[0], uses[i].vw[1], uses[i].layers_seen);
    }
    rt_log("nvn-sparse: present %llu: %d sparse textures, %llu of %llu pages mapped (%llu MiB of %llu MiB); %d images hold %llu MB (budget %llu MB, %llu "
           "refusals); uploads: %llu tiles, %llu tails, %llu MiB in %llu ms (%llu after a map, %llu after a flush, %llu found by the sweep), %llu tiles "
           "above an image's first level, %llu queued, %llu frames over the time budget; copies: %llu into sparse textures (%llu done, %llu of left-out "
           "levels), %llu from; draws: %llu sampled a sparse image, %llu a stand-in",
           (unsigned long long)presents, n, (unsigned long long)res, (unsigned long long)total, (unsigned long long)(res >> 4),
           (unsigned long long)(total >> 4), images, (unsigned long long)(image_bytes >> 20), (unsigned long long)(budget_bytes >> 20),
           (unsigned long long)budget_refused, (unsigned long long)tiles, (unsigned long long)tails, (unsigned long long)(bytes >> 20),
           (unsigned long long)(upload_ns / 1000000), (unsigned long long)am, (unsigned long long)af, (unsigned long long)as, (unsigned long long)skl,
           (unsigned long long)queued, (unsigned long long)late_frames, (unsigned long long)st_copies_into, (unsigned long long)cdone,
           (unsigned long long)cdrop, (unsigned long long)st_copies_from, (unsigned long long)sampled, (unsigned long long)standins);
    (void)data_pages;
    for (int w = 0; w < WHY_COUNT; w++)
        if (why_n[w]) rt_log("nvn-sparse:   stand-ins: %llu draws on %llu textures without an image: %s", (unsigned long long)why_draws[w],
                             (unsigned long long)why_n[w], why_text[w]);
    rt_log("nvn-sparse:   MapVirtual requests: %llu map, %llu unmap, %llu pages outside sparse textures; %llu layout queries; pool flushes: %llu calls, "
           "%llu in the physical range, %llu on mapped pages",
           (unsigned long long)st_map_requests, (unsigned long long)st_unmap_requests, (unsigned long long)st_map_pages_other,
           (unsigned long long)st_layout_calls, (unsigned long long)st_flush_calls, (unsigned long long)st_flush_near, (unsigned long long)st_flush_hits);
    pthread_mutex_unlock(&sp_lock);
}
