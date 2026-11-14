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
#include "ui/glyphs/glyphs.h"
#include "ui/glyphs/pad_art.h"
#include "platform/platform.h"

// ---------------------------------------------------------------- uploads
static uint32_t texel_alpha_one(int format, uint32_t *elem) {
    switch (format) {
    case 0x19: *elem = 1; return 0xFF;
    case 0x1A: *elem = 1; return 0x7F;
    case 0x1B: case 0x1C: *elem = 1; return 1;
    case 0x1D: *elem = 2; return 0x3C00;
    case 0x1E: *elem = 2; return 0xFFFF;
    case 0x1F: *elem = 2; return 0x7FFF;
    case 0x20: case 0x21: *elem = 2; return 1;
    case 0x22: *elem = 4; return 0x3F800000;
    default: *elem = 4; return 1;   // 0x23, 0x24
    }
}

// 3-component texels to 4 (n texels).
void expand_rgb(int format, const uint8_t *src, uint8_t *dst, size_t n) {
    uint32_t e, one = texel_alpha_one(format, &e);
    for (size_t i = 0; i < n; i++, src += 3 * e, dst += 4 * e) {
        memcpy(dst, src, 3 * e);
        memcpy(dst + 3 * e, &one, e);
    }
}

void shrink_rgb(int format, const uint8_t *src, uint8_t *dst, size_t n) {
    uint32_t e;
    texel_alpha_one(format, &e);
    for (size_t i = 0; i < n; i++, src += 4 * e, dst += 3 * e) memcpy(dst, src, 3 * e);
}

// MKW_ASTC=check: the compute decoder's texels of n regions (gpu: the regions one after the other) against
// astc_decode_ldr of the same raw blocks (raw: the staging bytes the regions point into).
static void astc_check(const Tex *e, const uint8_t *raw, const VkAstcRegion *ar, int n, const uint8_t *gpu) {
    static volatile int32_t n_bad;
    static uint64_t n_tex, n_texels, n_diff_tex;
    uint32_t bw = e->f.astc_bw, bh = e->f.astc_bh;
    uint64_t diff = 0, first = UINT64_MAX;
    uint32_t want = 0, got = 0;
    int first_k = 0;
    for (int k = 0; k < n; k++) {
        const VkAstcRegion *r = &ar[k];
        size_t sb = (size_t)((r->w + bw - 1) / bw) * ((r->h + bh - 1) / bh) * 16, st = (size_t)r->w * r->h * 4;
        uint8_t *cpu = malloc(st);
        for (uint32_t z = 0; z < r->slices; z++, gpu += st) {
            astc_decode_ldr(raw + r->src + z * sb, r->w, r->h, bw, bh, e->f.astc_srgb, cpu);
            if (!memcmp(cpu, gpu, st)) continue;
            for (size_t i = 0; i < st / 4; i++)
                if (memcmp(cpu + 4 * i, gpu + 4 * i, 4)) {
                    if (first == UINT64_MAX) {
                        first = i, first_k = k;
                        memcpy(&want, cpu + 4 * i, 4), memcpy(&got, gpu + 4 * i, 4);
                    }
                    diff++;
                }
        }
        free(cpu);
        n_texels += (uint64_t)r->w * r->h * r->slices;
    }
    n_tex++;
    if (diff) {
        n_diff_tex++;
        log_limited(&n_bad, "ASTC check: texture %#llx fmt %#x %ux%u: %llu texels differ, first region %d texel %llu "
                    "cpu %08x gpu %08x", (unsigned long long)e->pub.addr, e->t.d.format, bw, bh,
                    (unsigned long long)diff, first_k, (unsigned long long)first, want, got);
    }
    if (n_tex == 1 || !(n_tex & 63) || diff)
        rt_log("vk: ASTC check: %llu textures, %llu texels compared, %llu textures differ", (unsigned long long)n_tex,
               (unsigned long long)n_texels, (unsigned long long)n_diff_tex);
}

// An ASTC texture re-encoded as BC7: the BC7 encoded offline for these storage bytes (vk_texpre.c) straight into the
// image. Without one, the storage is recorded for the offline encoder and 0 sends the upload on through the GPU encoder.
static int upload_texpre(Tex *e, uint32_t levels, uint32_t layers) {
    const tex_t *t = &e->t;
    const nvn_texdesc *d = &t->d;
    int is3d = d->target == NVN_TEXTURE_TARGET_3D, one_d = e->pub.type == VK_IMAGE_TYPE_1D;
    uint32_t n = levels * layers, k = 0;
    VkTexpreRegion *pr = calloc(n, sizeof *pr);
    VkBufferImageCopy *rg = calloc(n, sizeof *rg);
    VkDeviceSize total = 0;
    for (uint32_t lv = 0; lv < levels; lv++)
        for (uint32_t ly = 0; ly < layers; ly++, k++) {
            uint32_t w = mip(d->width, lv), h = one_d ? 1 : mip(d->height, lv), sl = is3d ? mip(d->depth, lv) : 1;
            pr[k] = (VkTexpreRegion){w, h, sl, lv, ly};
            rg[k] = (VkBufferImageCopy){.bufferOffset = total, .imageSubresource = {e->pub.aspect, lv, ly, 1},
                                        .imageExtent = {w, h, sl}};
            total += vk_texpre_region_bytes(&pr[k]);
        }
    uint64_t h = vk_texpre_hash(t->mem, t->L.size);
    int ok = 0;
    if (vk_texpre_has(h)) {
        VkBuffer sb;
        uint8_t *stg;
        VkCommandBuffer cb = vk_upload_begin_staging(total, &sb, (void **)&stg);
        if (stg && vk_texpre_load(h, stg, total)) {
            barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            vkCmdCopyBufferToImage(cb, sb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, n, rg);
            barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
            ok = 1;
        }
        vk_upload_end();
    }
    if (!ok) vk_texpre_record(h, d, pr, (int)n, t->mem, t->L.size);
    free(pr), free(rg);
    return ok;
}

// The storage hash refresh took just before it calls upload (MKW_TEX_BAKED looks it up instead of hashing again).
static _Thread_local const Tex *up_hash_e;
static _Thread_local uint64_t up_hash;

// Copies the whole storage into the image (every level and layer the image has).
// MKW_TRACE_ADDR=<hex> (diagnosis): the texture whose storage starts there: its GPU writes (vk_texture_gpu_written),
// uploads and WriteTexels, the first 64 events.
uint64_t trace_addr = 1;
static volatile int32_t traced;
// MKW_TRACE_ADDR=all (diagnosis): every texture, up to 20 000 lines: two replays of a capture told apart by their
// uploads and GPU writes (tools/test: a recording order that changes the image).
int tracing(uint64_t addr) {
    if (trace_addr == 1) {
        const char *e = cfg_get("MKW_TRACE_ADDR");
        trace_addr = e && !strcmp(e, "all") ? UINT64_MAX : e && *e ? strtoull(e, NULL, 16) : 0;
    }
    if (trace_addr == UINT64_MAX) return plat_inc32(&traced) <= 20000;
    return trace_addr && addr == trace_addr && plat_inc32(&traced) <= 64;
}

// The button icon sheet (ui/glyphs/glyphs.c): its texture object and the icons it was drawn with. When they change it is
// uploaded again, redrawn, at the next present (vk_backend.c, the game thread, after the queued replays). Waiting for its next storage check was not enough: after the first
// upload the binding memos never check it again while its pages stay clean (gl4, gl5, 06/11/2026).
static uint64_t g_glyph_addr;
static int g_glyph_known;
static uint32_t g_glyph_gen;
static void upload(Tex *e);

int vk_glyphs_due(void) {
    if (!__atomic_load_n(&g_glyph_known, __ATOMIC_ACQUIRE)) return 0;
    static uint64_t last_ns;
    uint64_t now = plat_now_ns();
    if (now - last_ns < 100000000ull) return 0;   // ten times a second: a device switch shows within a few frames
    last_ns = now;
    return glyphs_generation() != g_glyph_gen;
}

// Every live entry at the sheet's address: the game samples it through more than one (another view of the same
// storage); uploading the one entry_of found again changed nothing on screen (gl6, 06/11/2026).
void vk_glyphs_redo(void) {
    lock();
    g_glyph_gen = glyphs_generation();
    for (Tex *e = entries_at(g_glyph_addr); e; e = e->next_at)
        if (e->uploaded && !e->released && e->pub.mirrored && !e->pub.gpu_owned) upload(e);
    unlock();
}

// One piece of an upload (MKW_STAGING_MAX_MIB): a whole level and layer, or (band) rows block rows of it from y0.
typedef struct { uint32_t lv, ly, y0, rows, w, h, sl; uint8_t band; VkDeviceSize bytes, off; } UpPiece;
static uint64_t up_banded, up_bands, up_chunks;   // uploads with bands, the extra pieces, chunks of split uploads

// The pieces of an upload (below): levels and layers, or bands of block rows of them where smax says so.
// drop: NVN level = image level + drop (vk_tex_image.c tex_drop); the pieces' lv are the image's.
static UpPiece *plan_pieces(const nvn_texdesc *d, uint32_t levels, uint32_t layers, int bw, int bh, int bpb, int is3d,
                            int one_d, int agpu, int astc, int rgb, int can_band, VkDeviceSize smax, uint32_t *np_out,
                            VkDeviceSize *decoded_out, uint32_t drop) {
    uint32_t n = levels * layers;
    VkDeviceSize decoded = 0;
    uint32_t np = 0, pcap = n + 16;
    UpPiece *pc = malloc(pcap * sizeof *pc);
    if (!pc) rt_fatal("vk: out of memory (upload pieces)");
    for (uint32_t lv = 0; lv < levels; lv++)
        for (uint32_t ly = 0; ly < layers; ly++) {
            uint32_t w = mip(d->width, lv + drop), h = one_d ? 1 : mip(d->height, lv + drop),
                     sl = is3d ? mip(d->depth, lv + drop) : 1;
            uint32_t rb = (w + (uint32_t)bw - 1) / (uint32_t)bw * (uint32_t)bpb, rows = (h + (uint32_t)bh - 1) / (uint32_t)bh;
            decoded += (uint64_t)w * h * sl * 4;
            uint32_t band = 0;
            if (can_band && sl == 1 && rows > 4) {
                uint64_t r = smax / rb;
                if (agpu) {   // the decoder's RGBA8 of a band fits one of its chunks, so its fixed scratch serves
                    uint64_t r2 = ASTC_CHUNK_OUT / ((uint64_t)w * (uint32_t)bh * 4);
                    if (r2 < r) r = r2;
                }
                r &= ~3ull;   // multiples of 4 block rows: a band starts on a 4-texel row, as BC blocks need
                if (r < 4) r = 4;
                if (r < rows) band = (uint32_t)r;
            }
            for (uint32_t y0 = 0; y0 < rows; y0 += band ? band : rows) {
                uint32_t nr = band && rows - y0 > band ? band : rows - y0;
                uint32_t ph = !band ? h : (y0 + nr) * (uint32_t)bh > h ? h - y0 * (uint32_t)bh : nr * (uint32_t)bh;
                uint64_t texels = (uint64_t)w * ph * sl, raw = (uint64_t)rb * nr * sl;
                uint64_t out = agpu ? raw : astc ? texels * 4 : rgb ? texels * (uint64_t)bpb / 3 * 4 : raw;
                if (np == pcap) {
                    pcap *= 2;
                    pc = realloc(pc, pcap * sizeof *pc);
                    if (!pc) rt_fatal("vk: out of memory (upload pieces)");
                }
                pc[np++] = (UpPiece){.lv = lv, .ly = ly, .y0 = y0, .rows = nr, .w = w, .h = ph, .sl = sl,
                                     .band = band != 0, .bytes = (out + 15) & ~15ull};
            }
        }
    *np_out = np, *decoded_out = decoded;
    return pc;
}

// MKW_TEX_UP_UNLOCK (ours, D-115; PS5 1, elsewhere 0): an upload found by a storage check that hashes without tex_lock
// (MKW_TEX_HASH_UNLOCK) copies the storage into its staging in the same unlocked window: st5's lock report had the
// holds that made the draw threads sleep in `refresh` after the hash (6.8 k a minute, ~90 us each: the deswizzle and the
// staging buffer's allocation) and in lookups that reached it. Only GPU-decoded ASTC uploads of one staging chunk (the
// streamed course textures); the window reads guest memory and fills a buffer of our own, nothing of the cache. After
// the lock is taken again the copy is used only if the entry is the one it was made for (no destroy or registration:
// tex_unlock_mod; the same storage, image and shape) and no other thread uploaded it meanwhile (n_up); otherwise the
// upload is made under the lock as before. Recording the decode stays under the lock, as before.
typedef struct {
    int want, ok, known;
    uint64_t old_hash;
    nvn_texdesc d;
    const uint8_t *mem;
    uint64_t size;
    VkImage image;
    VkImageAspectFlags aspect;
    uint32_t n_up, levels, layers, astc_bw, astc_bh, astc_srgb, astc_bc7;
    int bw, bh, bpb, is3d, one_d;
    int raw;                      // D-119: a plain copy (no ASTC decode): BCn and the other block-linear formats
    uint64_t addr;                // the entry's address: the glyph sheet (glyphs_apply)
    VkBufferImageCopy *rg;        // raw: the copies
    UpPiece *pc;
    uint32_t np;
    VkDeviceSize total;
    VkAstcRegion *ar;
    VkBuffer sb;
    VmaAllocation sa;
} UpPre;
static int up_unlock = -1;
static uint64_t upu_n, upu_fell;   // uploads staged without the lock / staged but made under it after all

static int up_unlock_on(void) {
    if (up_unlock < 0) {
#ifdef __PROSPERO__
        up_unlock = rt_knob("TEX_UP_UNLOCK", "1");
#else
        up_unlock = rt_knob("TEX_UP_UNLOCK", "0");
#endif
        if (up_unlock > 0) rt_log("vk: uploads found by a hash without the texture lock copy their storage without it too "
                                  "(MKW_TEX_UP_UNLOCK)");
    }
    return up_unlock > 0;
}

// Under tex_lock: whether e's upload may be staged in the unlocked window, and what of e that needs.
static _Thread_local int plan_raw_job;   // D-124: pre_plan for an upload job takes BCn plain copies too
static void pre_plan(Tex *e, UpPre *p) {
    if (!up_unlock_on() || trace_addr != 0) return;   // MKW_TRACE_ADDR (or not yet read): the locked path logs
    const nvn_texdesc *d = &e->t.d;
    int bw, bh, bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    if (!bpb || !e->t.mem || nvn_tex_is_linear(d) || pad_art_candidate(d->width, d->height, bw, bh, bpb)) return;
    if (e->pub.drop) return;   // vk_tex_image.c tex_drop: the locked path maps the levels
    int raw = 0;
    if (e->f.astc_bw) {   // GPU-decoded ASTC, as before
        if (!vk_astc_gpu() || vk_astc_mode() == VK_ASTC_CHECK || vk_texbake_on() || (e->f.astc_bc7 == 1 && vk_texpre_on()))
            return;
    } else {              // D-119: a plain copy of block-compressed storage (BCn): never a render target, so no GPU write
        // can reach the image while the lock is dropped (r1: plain formats too re-uploaded render targets over what the
        // GPU drew, 48 000 uploads and another run of the game). Only for the upload workers' jobs: on the recording
        // threads it measured no gain (D-119, rwa/rwb: intro 11 and 10 slow frames against 11 and 13, laps within the
        // spread), and its switch MKW_TEX_UP_RAW is gone (D-136).
        if (!plan_raw_job || e->f.expand_rgb || bw < 4 || bh < 4 || e->gpu_dirty || e->pub.gpu_owned) return;
        raw = 1;
    }
    *p = (UpPre){.want = 1, .known = e->uploaded && e->hashed, .old_hash = e->hash, .d = *d, .mem = e->t.mem,
                 .size = e->t.L.size, .image = e->pub.image, .aspect = e->pub.aspect, .n_up = e->n_up,
                 .levels = e->pub.levels, .layers = e->pub.layers, .astc_bw = e->f.astc_bw, .astc_bh = e->f.astc_bh,
                 .astc_srgb = e->f.astc_srgb, .astc_bc7 = e->f.astc_bc7, .bw = bw, .bh = bh, .bpb = bpb,
                 .is3d = d->target == NVN_TEXTURE_TARGET_3D, .one_d = e->pub.type == VK_IMAGE_TYPE_1D, .raw = raw,
                 .addr = e->pub.addr};
}

// Without tex_lock: the pieces (as upload's), and the storage into a staging buffer of our own, as upload's GPU-decode
// path (or, raw, its plain-copy path) does.
static void pre_fill_body(UpPre *p);
static void pre_fill(UpPre *p) {   // D-122: timed for MKW_SLOW_REC_MS
    uint64_t f0 = plat_wait_track ? plat_now_ns() : 0;
    pre_fill_body(p);
    if (f0) vk_tex_work_ns[6] += plat_now_ns() - f0;
}
static void pre_fill_body(UpPre *p) {
    static volatile int32_t n_bad;
    VkDeviceSize smax = vk_staging_max(), decoded, limit = smax ? smax : 32ull << 20;
    int agpu = !p->raw;
    p->pc = plan_pieces(&p->d, p->levels, p->layers, p->bw, p->bh, p->bpb, p->is3d, p->one_d, agpu, agpu, 0, smax != 0,
                        smax, &p->np, &decoded, 0);   // pre_plan takes no texture with levels dropped
    p->total = 0;
    for (uint32_t k = 0; k < p->np; k++) p->pc[k].off = p->total, p->total += p->pc[k].bytes;
    if (p->total > limit) return;   // more than one chunk: the locked path sends batches in between
    if (p->raw) p->rg = calloc(p->np, sizeof *p->rg);
    else p->ar = calloc(p->np, sizeof *p->ar);
    uint8_t *stg = (p->raw ? (void *)p->rg : (void *)p->ar) ? vk_staging_try(p->total, &p->sb, &p->sa) : NULL;
    if (!stg) { p->sb = VK_NULL_HANDLE; return; }
    for (uint32_t k = 0; k < p->np; k++) {
        const UpPiece *q = &p->pc[k];
        uint32_t rb = (q->w + (uint32_t)p->bw - 1) / (uint32_t)p->bw * (uint32_t)p->bpb;
        uint8_t *dst = stg + q->off;
        int bad = q->band ? nvn_texels_box(&p->d, q->lv, q->ly, 0, q->y0, 0, rb, q->rows, (void *)(uintptr_t)p->mem, dst, rb, 1)
                          : nvn_deswizzle(&p->d, q->lv, q->ly, p->mem, dst, rb);
        if (bad) {
            log_limited(&n_bad, "texture %#llx fmt %#x target %d: level %u layer %u has no CPU layout; uploaded as zeros",
                        (unsigned long long)p->addr, p->d.format, p->d.target, q->lv, q->ly);
            memset(dst, 0, (size_t)rb * q->rows * q->sl);
        }
        if (!p->raw) {
            p->ar[k] = (VkAstcRegion){.src = q->off, .w = q->w, .h = q->h, .slices = q->sl, .level = q->lv, .layer = q->ly,
                                      .offset = {0, (int32_t)(q->y0 * (uint32_t)p->bh), 0}};
            continue;
        }
        p->rg[k] = (VkBufferImageCopy){.bufferOffset = q->off, .bufferRowLength = rb / (uint32_t)p->bpb * (uint32_t)p->bw,
                                       .bufferImageHeight = q->rows * (uint32_t)p->bh,
                                       .imageSubresource = {p->aspect, q->lv, q->ly, 1},
                                       .imageOffset = {0, (int32_t)(q->y0 * (uint32_t)p->bh), 0},
                                       .imageExtent = {q->w, q->h, q->sl}};
        // the button icon sheet, as upload's plain path (vk_glyphs_due)
        if (!bad && !q->band && q->lv == 0 && q->ly == 0 && q->sl == 1 &&
            glyphs_apply(p->addr, p->d.format, q->w, q->h, dst, rb)) {
            g_glyph_addr = p->addr;
            g_glyph_gen = glyphs_generation();
            __atomic_store_n(&g_glyph_known, 1, __ATOMIC_RELEASE);
        }
    }
    p->ok = 1;
}

static void pre_drop(UpPre *p) {
    if (p->sb) vmaDestroyBuffer(vk_ctx()->vma, p->sb, p->sa);   // never recorded: no GPU use to wait for
    free(p->pc), free(p->ar), free(p->rg);
    memset(p, 0, sizeof *p);
}

// Under tex_lock: the staged upload recorded into e, when it still is the entry it was made for. 1 done.
// D-132 (MKW_SLOW_REC_MS): a commit over 5 ms says where it went: the batch sent at 64 MiB, the batch's lock
// (vk_upload_begin), the recording (the copy or the ASTC decode). Sums every 5 s with the hold line.
static uint64_t cm_n, cm_flush, cm_begin, cm_rec, cm_max;
static void commit_note(uint64_t c0, uint64_t c1, uint64_t c2, int astc, uint64_t bytes) {
    if (!c0) return;
    uint64_t c3 = plat_now_ns(), tot = c3 - c0;
    if (tot < 1000000) return;
    cm_n++, cm_flush += c1 - c0, cm_begin += c2 - c1, cm_rec += c3 - c2;
    if (tot > cm_max) cm_max = tot;
    static int nl;
    if (tot >= 5000000 && nl++ < 24)
        rt_log("vk: slow upload commit %.1f ms: batch sent %.1f, batch lock %.1f, recording %.1f (%s, %.1f MiB)", tot / 1e6,
               (c1 - c0) / 1e6, (c2 - c1) / 1e6, (c3 - c2) / 1e6, astc ? "ASTC decode" : "copy", bytes / 1048576.0);
}
static int pre_commit(Tex *e, UpPre *p) {
    static volatile int32_t n_undecoded;
    if (!p || !p->ok) return 0;
    if (e->t.mem != p->mem || e->t.L.size != p->size || e->pub.image != p->image || e->n_up != p->n_up ||
        e->pub.levels != p->levels || e->pub.layers != p->layers || memcmp(&e->t.d, &p->d, sizeof p->d)) {
        upu_fell++;
        return 0;
    }
    uint64_t c0 = plat_wait_track ? plat_now_ns() : 0, c1 = 0, c2 = 0;   // D-132: where a long commit waits
    // D-132: under tex_lock the batch is not sent here (lk5a: every commit over 5 ms was this send, 5-44 ms, waiting
    // for the queue's lock while every chunk thread waited for tex_lock); the staging is allocated already, and the batch
    // goes out with the part's send (vk_upload_flush in split_with / submit). MKW_TEX_COMMIT_SEND=1: as before.
    static int commit_send = -1;
    if (commit_send < 0) {
        const char *cs = cfg_get("MKW_TEX_COMMIT_SEND");
        commit_send = cs && *cs ? atoi(cs) : 0;
    }
    if (commit_send || tex_lock.owner != plat_thread_id() || !tex_lock.depth) vk_upload_flush_over(64ull << 20);
    if (c0) c1 = plat_now_ns();
    VkCommandBuffer cb = vk_upload_begin();
    if (c0) c2 = plat_now_ns();
    vk_upload_adopt(p->sb, p->sa, p->total);
    VkBuffer sb = p->sb;
    p->sb = VK_NULL_HANDLE;   // the batch frees it now
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (p->raw) {   // D-119: a plain copy
        vkCmdCopyBufferToImage(cb, sb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, p->np, p->rg);
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
        vk_upload_end();
        commit_note(c0, c1, c2, 0, p->total);
        upu_n++;
        return 1;
    }
    uint64_t a0 = perf_begin();
    int checked = vk_astc_record(cb, sb, p->total, p->ar, (int)p->np, p->astc_bw, p->astc_bh, p->astc_srgb, e->pub.image,
                                 e->pub.aspect, p->astc_bc7, VK_NULL_HANDLE);
    perf_end(PERF_ASTC, a0);
    if (!checked)
        log_limited(&n_undecoded, "ASTC texture %#llx (fmt %#x %ux%u) not decoded on the GPU: left as it was",
                    (unsigned long long)e->pub.addr, p->d.format, p->d.width, p->d.height);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    vk_upload_end();
    commit_note(c0, c1, c2, 1, p->total);
    upu_n++;
    return 1;
}

static void upload_with(Tex *e, UpPre *pre);
static void upload(Tex *e) { upload_with(e, NULL); }

static void upload_with_body(Tex *e, UpPre *pre);
static int up_path;   // D-132: how upload_with_body went (tex_lock): 1 staged commit, 2 bake, 3 pre-decoded, 4 in pieces
static _Thread_local uint64_t pz_flush, pz_begin, pz_fill;   // MKW_SLOW_REC_MS: the pieces path's parts (ns)
static void upload_with(Tex *e, UpPre *pre) {   // D-122: timed for MKW_SLOW_REC_MS
    uint64_t u0 = plat_wait_track ? plat_now_ns() : 0, ph0 = tex_phase_begin();
    up_path = 0, pz_flush = pz_begin = pz_fill = 0;
    upload_with_body(e, pre);
    static const char *const names[2][5] = {
        {"upload-?", "upload-commit", "upload-bake", "upload-predecoded", "upload-pieces"},
        {"staged-upload-?", "staged-upload-commit", "staged-upload-bake", "staged-upload-predecoded", "staged-upload-pieces"}};
    tex_phase_end(names[pre != NULL][up_path & 7 ? (up_path < 5 ? up_path : 0) : 0], ph0);
    if (u0) {
        uint64_t took = plat_now_ns() - u0;
        vk_tex_work_ns[7] += took;
        static int nl;   // MKW_SLOW_REC_MS: which uploads take the long locked path in pieces, and why not staged
        if (up_path == 4 && took >= 5000000 && nl++ < 40)
            rt_log("vk: upload in pieces under the lock %.1f ms: %#llx %ux%ux%u fmt %#x levels %u layers %u, %s%s, staged "
                   "%s (planned %d, filled %d, %llu bytes); batch sent %.1f ms, batch lock and staging %.1f, storage copied %.1f",
                   took / 1e6, (unsigned long long)e->pub.addr, e->t.d.width, e->t.d.height, e->t.d.depth, e->t.d.format,
                   e->pub.levels, e->pub.layers, e->f.astc_bw ? "ASTC" : e->f.expand_rgb ? "RGB" : "plain",
                   nvn_tex_is_linear(&e->t.d) ? " linear" : "", pre ? "offered" : "not offered", pre ? pre->want : 0,
                   pre ? pre->ok : 0, pre ? (unsigned long long)pre->total : 0ull, pz_flush / 1e6, pz_begin / 1e6,
                   pz_fill / 1e6);
    }
}
static void upload_with_body(Tex *e, UpPre *pre) {
    static volatile int32_t n_bad, n_undecoded;
    tex_lease_drop(e->pub.addr);   // MKW_TEX_LEASE: the hash interval starts again
    if (tracing(e->pub.addr))
        rt_log("vk: trace %#llx: upload %u of entry %p (%ux%u target %d), submit epoch %u", (unsigned long long)e->pub.addr,
               e->n_up + 1, (void *)e, e->t.d.width, e->t.d.height, e->t.d.target, submit_epoch);
    const tex_t *t = &e->t;
    const nvn_texdesc *d = &t->d;
    int bw, bh, bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    if (!bpb || !t->mem) return;
    uint64_t p0 = perf_begin(), u0 = kern_now_ns();
    int linear = nvn_tex_is_linear(d), is3d = d->target == NVN_TEXTURE_TARGET_3D, one_d = e->pub.type == VK_IMAGE_TYPE_1D;
    uint32_t levels = linear ? 1 : e->pub.levels, layers = linear ? 1 : e->pub.layers;
    int astc = e->f.astc_bw != 0, rgb = e->f.expand_rgb;
    // MKW_ASTC=check stages a CPU decode beside the GPU one: textures over 16 MiB stay unchecked (a 357 MB staging
    // buffer failed at a course load, vis22; 64 MiB still failed with the mip levels, vis24).
    int agpu = astc && vk_astc_gpu(),
        acheck = agpu && vk_astc_mode() == VK_ASTC_CHECK && (uint64_t)e->pub.width * e->pub.height * e->pub.layers * 4 <= (16ull << 20);
    uint32_t n = levels * layers, k = 0;
    // MKW_TEX_BAKED (D-103): the bake's BC7 / BC1 / RGBA8 of this storage straight into the image, no GPU decode
    e->baked = 0, e->romfs = 0;
    uint32_t drop = e->pub.drop;   // NVN level = image level + drop (vk_tex_image.c tex_drop): only the pieces map it
    if (pre && pre->ok && !drop && (pre->raw ? !astc && !rgb && !linear : agpu && !acheck) && pre_commit(e, pre)) {
        up_path = 1;
        goto counted;   // MKW_TEX_UP_UNLOCK: staged without the lock (D-119: plain copies too)
    }
    if (agpu && !acheck && !linear && !drop && !pad_art_candidate(d->width, d->height, bw, bh, bpb) && vk_texbake_on() &&
        vk_texbake_upload(e, levels, layers, up_hash_e == e ? &up_hash : NULL)) {
        up_path = 2;
        goto counted;
    }
    if (agpu && e->f.astc_bc7 == 1 && !acheck && !linear && !drop && !pad_art_candidate(d->width, d->height, bw, bh, bpb) &&
        vk_texpre_on() && upload_texpre(e, levels, layers)) {
        up_path = 3;
        goto counted;
    }
    up_path = 4;
    // The upload in pieces (ours, D-064): a whole level and layer, or, where MKW_STAGING_MAX_MIB says so and the level
    // is larger than it (or its RGBA8 than one chunk of the ASTC decoder), bands of block rows of it. Pieces gather
    // into chunks of at most that much staging, each recorded on its own with the batch sent in between when it is
    // full, so one texture never needs its whole storage staged at once: an 8184x8168 BC6H texture of the Grand Prix
    // courses asked for 89 MB of staging, the 4096x4096 ASTC ones for 71-88 MB of decoder scratch each (gpc2, PS5).
    // 0 (elsewhere): one chunk of whole levels, as before. Bands: one slice deep, block-linear storage, raw copies
    // and the GPU decoder.
    VkDeviceSize smax = acheck ? 0 : vk_staging_max(), decoded = 0;
    int can_band = smax && !linear && (agpu || (!astc && !rgb));
    uint32_t np = 0;
    UpPiece *pc = plan_pieces(d, levels, layers, bw, bh, bpb, is3d, one_d, agpu, astc, rgb, can_band, smax, &np, &decoded, drop);
    VkBufferImageCopy *rg = calloc(np, sizeof *rg);
    VkAstcRegion *ar = agpu ? calloc(np, sizeof *ar) : NULL;
    if (!rg || (agpu && !ar)) rt_fatal("vk: out of memory (upload regions)");
    for (uint32_t i0 = 0, i1; i0 < np; i0 = i1) {
        VkDeviceSize total = 0;
        for (i1 = i0; i1 < np && (i1 == i0 || !smax || total + pc[i1].bytes <= smax); i1++)
            pc[i1].off = total, total += pc[i1].bytes;
        uint64_t z0 = plat_wait_track ? plat_now_ns() : 0;
        vk_upload_flush_over(64ull << 20);   // as vk_tex_texel.c: the load of a capture sent its textures in one batch
        uint64_t z1 = z0 ? plat_now_ns() : 0;
        VkBuffer sb, rbuf = VK_NULL_HANDLE;
        VmaAllocation ralloc = NULL;
        uint8_t *stg;
        VkCommandBuffer cb = vk_upload_begin_staging(total, &sb, (void **)&stg);
        if (z0) pz_flush += z1 - z0, pz_begin += plat_now_ns() - z1, z0 = plat_now_ns();
        uint8_t *rmap = acheck ? vk_staging(decoded, &rbuf, &ralloc) : NULL;   // acheck: one chunk (smax 0)
        for (k = i0; k < i1; k++) {
            const UpPiece *p = &pc[k];
            uint32_t lv = p->lv, ly = p->ly, w = p->w, h = p->h, sl = p->sl;
            uint32_t rb = (w + (uint32_t)bw - 1) / (uint32_t)bw * (uint32_t)bpb, rows = p->rows;
            size_t raw = (size_t)rb * rows * sl;
            uint8_t *dst = stg + p->off, *tmp = (astc && !agpu) || rgb ? malloc(raw) : NULL;
            int bad = p->band ? nvn_texels_box(d, lv + drop, ly, 0, p->y0, 0, rb, rows, (void *)(uintptr_t)t->mem, dst, rb, 1)
                              : nvn_deswizzle(d, lv + drop, ly, t->mem, tmp ? tmp : dst, rb);
            if (bad) {
                log_limited(&n_bad, "texture %#llx fmt %#x target %d: level %u layer %u has no CPU layout; uploaded as zeros",
                            (unsigned long long)e->pub.addr, d->format, d->target, lv, ly);
                memset(tmp ? tmp : dst, 0, raw);
            }
            // the controller guide pictures: a DualSense instead (ui/glyphs/pad_art.c), as blocks, before any decode
            if (!bad && !p->band && lv == 0 && ly == 0 && sl == 1)
                pad_art_apply(e->pub.addr, w, h, bw, bh, bpb, tmp ? tmp : dst, rb);
            rg[k] = (VkBufferImageCopy){.bufferOffset = p->off, .imageSubresource = {e->pub.aspect, lv, ly, 1},
                                        .imageOffset = {0, (int32_t)(p->y0 * (uint32_t)bh), 0}, .imageExtent = {w, h, sl}};
            if (agpu) {
                ar[k] = (VkAstcRegion){.src = p->off, .w = w, .h = h, .slices = sl, .level = lv, .layer = ly,
                                       .offset = {0, (int32_t)(p->y0 * (uint32_t)bh), 0}};
            } else if (astc) {
                uint64_t a0 = perf_begin();
                for (uint32_t z = 0; z < sl; z++)
                    astc_decode_ldr_mt(tmp + (size_t)z * rb * rows, w, h, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb,
                                       dst + (size_t)z * w * h * 4);
                perf_end(PERF_ASTC, a0);
                rg[k].bufferRowLength = w, rg[k].bufferImageHeight = h;
            } else if (rgb) {
                expand_rgb(d->format, tmp, dst, (size_t)w * h * sl);
                rg[k].bufferRowLength = w, rg[k].bufferImageHeight = h;
            } else {
                rg[k].bufferRowLength = rb / (uint32_t)bpb * (uint32_t)bw, rg[k].bufferImageHeight = rows * (uint32_t)bh;
                if (!p->band && lv == 0 && ly == 0 && sl == 1 && glyphs_apply(e->pub.addr, d->format, w, h, dst, rb)) {
                    g_glyph_addr = e->pub.addr;   // the button icon sheet (vk_glyphs_due)
                    g_glyph_gen = glyphs_generation();
                    __atomic_store_n(&g_glyph_known, 1, __ATOMIC_RELEASE);
                }
            }
            free(tmp);
        }
        if (z0) pz_fill += plat_now_ns() - z0;
        uint8_t *raw_copy = acheck ? malloc(total) : NULL;
        if (raw_copy) memcpy(raw_copy, stg, total);
        barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        int checked = 0;
        if (agpu) {
            uint64_t a0 = perf_begin();
            checked = vk_astc_record(cb, sb, total, ar + i0, (int)(i1 - i0), e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb,
                                     e->pub.image, e->pub.aspect, e->f.astc_bc7, rbuf);
            perf_end(PERF_ASTC, a0);
            if (!checked)
                log_limited(&n_undecoded, "ASTC texture %#llx (fmt %#x %ux%u) not decoded on the GPU: left as it was",
                            (unsigned long long)e->pub.addr, d->format, d->width, d->height);
        } else {
            vkCmdCopyBufferToImage(cb, sb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, i1 - i0, rg + i0);
        }
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
        vk_upload_end();
        if (acheck) {   // waits for the GPU
            vk_upload_flush(1);
            if (checked) {
                vmaInvalidateAllocation(vk_ctx()->vma, ralloc, 0, VK_WHOLE_SIZE);
                astc_check(e, raw_copy, ar, (int)np, rmap);
            }
            vmaDestroyBuffer(vk_ctx()->vma, rbuf, ralloc);
        }
        free(raw_copy);
        if (i1 - i0 < np) up_chunks++;
    }
    if (np > n) {
        up_bands += np - n;
        up_banded++;
        if (!(up_banded & (up_banded - 1)))
            rt_log("vk: %llu uploads split into bands so far (%llu more pieces, %llu chunks of split uploads; last "
                   "%#llx %ux%u fmt %#x, %u pieces; MKW_STAGING_MAX_MIB)", (unsigned long long)up_banded,
                   (unsigned long long)up_bands, (unsigned long long)up_chunks, (unsigned long long)e->pub.addr,
                   d->width, d->height, d->format, np);
    }
    free(ar);
    free(rg);
    free(pc);
counted:;
    uint64_t dt = kern_now_ns() - u0;
    if (e->uploaded) {
        n_reuploads++, perf_count(PERF_CNT_TEX_REUP);
        ru_n++, ru_bytes += t->L.size, ru_ns += dt;
        if (e->wt_n) {
            ru_wt_n++, ru_wt_bytes += t->L.size, ru_wt_ns += dt;
            if (rt_trace & RT_TRACE_PERF)
                rt_log("perf: frame %llu: re-upload after %u WriteTexels: texture %#llx fmt %#x %ux%u, %.1f KiB, %.3f ms",
                       (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), e->wt_n,
                       (unsigned long long)e->pub.addr, d->format, d->width, d->height, t->L.size / 1024.0, dt / 1e6);
        }
    } else {
        n_uploads++, perf_count(PERF_CNT_TEX_UP);
    }
    // MKW_TEX_UP_LOG=N (diagnosis): the first N uploads from frame MKW_TEX_UP_LOG_AT (2300) on, with how many submits
    // the game had made past the one being recorded: their storage is read now, from guest memory (Hookshot: MKW's
    // terrain height tiles, 68x68 RGBA16 at new addresses every frame, rewritten right after their submit).
    static int up_log = -1, up_at;
    if (up_log < 0) {
        up_log = cfg_get("MKW_TEX_UP_LOG") ? atoi(cfg_get("MKW_TEX_UP_LOG")) : 0;
        up_at = cfg_get("MKW_TEX_UP_LOG_AT") ? atoi(cfg_get("MKW_TEX_UP_LOG_AT")) : 2300;
    }
    uint64_t fr = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (up_log > 0 && fr >= (uint64_t)up_at) {
        up_log--;
        rt_log("vk: upload at frame %llu: %#llx %ux%ux%u fmt %#x levels %u, %.1f KiB%s, game %lld submits ahead",
               (unsigned long long)fr, (unsigned long long)e->pub.addr, d->width, d->height, d->depth, d->format,
               e->pub.levels, t->L.size / 1024.0, e->uploaded ? " (again)" : "",
               (long long)(nvn_submit_count() - __atomic_load_n(&vk_replay_submit, __ATOMIC_RELAXED)));
    }
    e->wt_n = 0;
    e->uploaded = 1;
    e->n_up++;
    perf_end(PERF_TEX, p0);
}

// A texture copy from an ASTC texture kept as RGBA8 (under 256x256) into one re-encoded as BC7: the source's own ASTC
// blocks, read from its storage, decoded and encoded straight into dst. MKW fills the small levels (5-11) of its sparse
// terrain arrays this way, from small ASTC textures; skipped, those levels read zero and the race's bushes and cacti,
// which take their colour from level 11, came out black (m16, 01/11/2026). 0 when it cannot (the caller skips).
int vk_texture_astc_copy(const tex_t *src, uint32_t level, uint32_t layer, uint32_t layers, uint32_t x, uint32_t y,
                         uint32_t w, uint32_t h, const VkTexImage *dst, VkImageAspectFlags aspect, uint32_t dlevel,
                         uint32_t dlayer, int32_t dx, int32_t dy, int bc7) {
    TexVkFormat f;
    if (!tex_vk_format(src->d.format, &f) || !f.astc_bw || !src->mem || x % f.astc_bw || y % f.astc_bh || dx % 4 || dy % 4)
        return 0;
    uint32_t rb = (w + f.astc_bw - 1) / f.astc_bw * 16, rows = (h + f.astc_bh - 1) / f.astc_bh;
    size_t per = (size_t)rb * rows;
    VkAstcRegion *ar = calloc(layers, sizeof *ar);
    if (!ar) return 0;
    vk_upload_flush_over(64ull << 20);
    VkBuffer sb;
    uint8_t *stg;
    VkCommandBuffer cb = vk_upload_begin_staging(per * layers, &sb, (void **)&stg);
    int ok = 1;
    for (uint32_t l = 0; l < layers && ok; l++) {
        ok = !nvn_texels_box(&src->d, level, layer + l, x / f.astc_bw * 16, y / f.astc_bh, 0, rb, rows, src->mem,
                             stg + l * per, rb, 1);
        ar[l] = (VkAstcRegion){.src = l * per, .w = w, .h = h, .slices = 1, .level = dlevel, .layer = dlayer + l,
                               .offset = {dx, dy, 0}, .lw = dst->width >> dlevel, .lh = dst->height >> dlevel};
    }
    // MKW_ASTC_PROBE_LEVEL=<n> (diagnosis): the first copies into level n read back the decoded texels and log them with
    // the source's first block (the bushes' level 11 of the terrain arrays sampled black, 01/11/2026).
    static int probe = -2;
    static volatile int32_t n_probed;
    if (probe == -2) probe = cfg_get("MKW_ASTC_PROBE_LEVEL") ? atoi(cfg_get("MKW_ASTC_PROBE_LEVEL")) : -1;
    VkBuffer rbuf = VK_NULL_HANDLE;
    VmaAllocation ralloc = NULL;
    uint8_t *rmap = NULL;
    if (ok && probe == (int)dlevel && layers == 1 && w * h <= 64 && plat_inc32(&n_probed) <= 6)
        rmap = vk_staging((VkDeviceSize)w * h * 4, &rbuf, &ralloc);
    if (ok) {
        barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        ok = vk_astc_record(cb, sb, per * layers, ar, (int)layers, f.astc_bw, f.astc_bh, f.astc_srgb, dst->image, aspect, bc7,
                            rbuf);
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    }
    uint8_t block[16];
    memcpy(block, stg, 16);
    vk_upload_end();
    if (rmap) {
        vk_upload_flush(1);
        vmaInvalidateAllocation(vk_ctx()->vma, ralloc, 0, VK_WHOLE_SIZE);
        uint32_t sum[4] = {0};
        for (uint32_t i = 0; i < w * h; i++)
            for (int k = 0; k < 4; k++) sum[k] += rmap[i * 4 + k];
        char hex[33];
        for (int k = 0; k < 16; k++) snprintf(hex + 2 * k, 3, "%02x", block[k]);
        rt_log("vk: ASTC probe: level %u -> %u layer %u %ux%u: block %s, mean RGBA %u %u %u %u", level, dlevel, dlayer,
               w, h, hex, sum[0] / (w * h), sum[1] / (w * h), sum[2] / (w * h), sum[3] / (w * h));
        vmaDestroyBuffer(vk_ctx()->vma, rbuf, ralloc);
    }
    free(ar);
    static volatile int32_t n_logged;
    if (plat_inc32(&n_logged) <= 8)
        rt_log("vk: ASTC %ux%u (fmt %#x) level %u layer %u x%u -> BC7 level %u layer %u at %d,%d: %s", w, h, src->d.format,
               level, layer, layers, dlevel, dlayer, dx, dy, ok ? "decoded" : "failed");
    return ok;
}

// vk_mem_changed over the pages wholly inside e's storage (all of its pages when it fills none): a neighbour that shares
// the first or last page does not count as a write to e.
int storage_rewritten(const Tex *e, uint32_t since, uint32_t *now) {
    uint64_t lo = (e->pub.addr + 0xfff) & ~0xfffull, hi = (e->pub.addr + e->t.L.size) & ~0xfffull;
    if (hi <= lo) lo = e->pub.addr, hi = e->pub.addr + e->t.L.size;
    return vk_mem_changed(lo, hi - lo, since, now);
}

// PS5 (D-054): no write watch, so every check of mirrored storage answers "not tracked" (-1), and each one uploaded
// the texture again: every bound texture at every submit, its ASTC decoded again each time (run 21: about 20 000
// regions and 750 M texels a frame during the world load, 0.09x). MKW_TEX_HASH=n (1 on the PS5, 0 elsewhere): an
// untracked check hashes the storage (XXH3) and uploads only when it differs from the hash taken before the last
// upload. n > 1 hashes at every n-th check only (the others count as unchanged, so a CPU write can show n submits late;
// WriteTexels still hashes at once). 0: upload at every untracked check, as before.
static void hash_backoff_cfg(int n);
static int hash_every(void) {
    static int n = -1;
    if (n < 0) {
        const char *s = cfg_get("MKW_TEX_HASH");
#ifdef __PROSPERO__
        n = s && *s ? atoi(s) : 1;
#else
        // upstream 68a0476 (#241; its MKW_TEX_HASH_UNTRACKED, merged 2026-11-14 into this setting): on by default
        // wherever the write watch is missing (a kernel or container without userfaultfd)
        uint64_t page;
        int no_watch = plat_mem_written(mem_layout()->heap.base, 0x1000, &page, 1, 0) == UINT64_MAX;
        n = s && *s ? atoi(s) : no_watch;
        if (no_watch)
            rt_log("vk: no write watch (on Linux, userfaultfd refused: in a container, allow it in its seccomp profile): "
                   "texture storage %s, much slower than with it (MKW_TEX_HASH)",
                   n ? "is hashed instead" : "is uploaded again at every check");
#endif
        if (n < 0) n = 0;
        if (n) rt_log("vk: MKW_TEX_HASH=%d: untracked texture storage hashed at every %d. check, uploaded only when changed", n, n);
        if (n) hash_backoff_cfg(n);
    }
    return n;
}

// MKW_TEX_HASH_MAX (ours, PS5 port; default 64 on the PS5, elsewhere the MKW_TEX_HASH interval itself, i.e. off): a
// texture whose hash came out unchanged k times in a row is hashed at every (n << k)-th check, at most every
// MKW_TEX_HASH_MAX-th, but always once MKW_TEX_HASH_MS (250) have passed since its last hash and n checks were made.
// A change puts it back to every n-th check. Why: in a 60 fps race the hash read 8.5-10 GiB per 5 s (~0.75 s of the
// replay thread, before the first chunk: ~4 ms a frame, fs3) of storage that came out the same 99.9% of the time
// (fs3: 30-250 uploads among ~35 000 hashes per 5 s). A CPU write to a long-unchanged texture shows at most
// ~MKW_TEX_HASH_MS (or MAX checks) late instead of n checks; WriteTexels still uploads at once.
static int hash_max, hash_ms;
static void hash_backoff_cfg(int n) {
    const char *s = cfg_get("MKW_TEX_HASH_MAX");
#ifdef __PROSPERO__
    hash_max = s && *s ? atoi(s) : 64;
#else
    hash_max = s && *s ? atoi(s) : n;
#endif
    if (hash_max < n) hash_max = n;
    s = cfg_get("MKW_TEX_HASH_MS");
    hash_ms = s && *s ? atoi(s) : 250;
    if (hash_max > n) rt_log("vk: texture hash backoff: unchanged storage hashed at most every %d checks or %d ms (MKW_TEX_HASH_MAX, _MS)", hash_max, hash_ms);
}

// MKW_TEX_HASH_EXACT_KIB (ours, D-078; default 8192 on the PS5, 0 = off elsewhere): textures the CPU rewrites in
// place are hashed at every check, whatever MKW_TEX_HASH and its backoff say, when their storage is at most that many
// KiB: a texture whose hash changed after its first upload (from then on) and a linear one (pitch storage, made for the
// CPU to write; from its first check). Why: the game's text comes from glyph caches the CPU fills while it runs
// (nn::font's scalable font; "ScalableFontEngine" in the binary; no WriteTexels in any PS5 log), and with the hash at
// every 8th check (1 a frame for a texture bound in one submit) a glyph written for a new menu showed up to 8 frames
// late, with the backoff (D-075) up to 250 ms: missing or wrong characters for a moment, "inconsistent text" (the user,
// play session 1). The first change of a texture still waits for its interval. The first 32 textures taken are logged.
static int exact_kib = -1;
static int hash_exact_kib(void) {
    if (exact_kib < 0) {
        const char *s = cfg_get("MKW_TEX_HASH_EXACT_KIB");
#ifdef __PROSPERO__
        exact_kib = s && *s ? atoi(s) : 8192;
#else
        exact_kib = s && *s ? atoi(s) : 0;
#endif
        if (exact_kib < 0) exact_kib = 0;
        if (exact_kib) rt_log("vk: textures the CPU rewrites (changed after their first upload, or linear) of up to %d KiB "
                              "are hashed at every check (MKW_TEX_HASH_EXACT_KIB)", exact_kib);
    }
    return exact_kib;
}

static void exact_take(Tex *e, uint8_t why) {
    uint8_t was = e->hash_exact;
    e->hash_exact |= why;
    if (was) return;
    tex_lease_drop(e->pub.addr);   // MKW_TEX_LEASE: hashed at every check from now on
    vk_late_cmp_tex_exact((uint64_t)(uintptr_t)e->t.mem, e->t.L.size);   // MKW_LATE_READ_CMP: hashed at each submit too
    vk_tex_at_submit_add((uint64_t)(uintptr_t)e->t.mem, e->t.L.size);   // MKW_TEX_AT_SUBMIT: taken at each submit
    static volatile int32_t n_taken;
    int32_t k = plat_inc32(&n_taken);
    const nvn_texdesc *d = &e->t.d;
    if (k <= 32 || !(k & (k - 1)))
        rt_log("vk: texture %#llx (fmt %#x target %d %ux%ux%u levels %u%s, %.1f KiB) hashed at every check from now on: "
               "%s (MKW_TEX_HASH_EXACT_KIB; %d so far)", (unsigned long long)e->pub.addr, d->format, d->target, d->width,
               d->height, d->depth, d->levels, nvn_tex_is_linear(d) ? ", linear" : "", e->t.L.size / 1024.0,
               why & 1 ? "its storage changed after its first upload" : "linear storage", k);
}

static struct { uint64_t checks, lazy, same, uploads, bytes, ns, log_ns, cold, paged, backed, exact, exact_bytes, exact_up, baked; } H;   // texture lock

// MKW_PS5_SWAP (ours, D-064; ps5_mem.c "cold memory"): the storage of an uploaded texture is cold. Its whole 64 KiB
// units are write-protected before it is hashed (cold_begin) and stamped once the hash is the image's content
// (cold_commit); while they keep the stamp (cold_check) nothing wrote to them, so a check hashes only the ends
// outside whole units, and under memory pressure the platform pages them out to its swap file: the guest's copy of a
// texture then costs no direct memory until something reads it again (an upload after an eviction, the game).
#ifdef __PROSPERO__
extern int ps5_mem_swap_on(void);
extern void ps5_mem_cold_begin(const void *p, size_t n);
extern uint32_t ps5_mem_cold_commit(const void *p, size_t n);
extern int ps5_mem_cold_check(const void *p, size_t n, uint32_t stamp);
#else
static int ps5_mem_swap_on(void) { return 0; }
static void ps5_mem_cold_begin(const void *p, size_t n) { (void)p, (void)n; }
static uint32_t ps5_mem_cold_commit(const void *p, size_t n) { (void)p, (void)n; return 0; }
static int ps5_mem_cold_check(const void *p, size_t n, uint32_t stamp) { (void)p, (void)n, (void)stamp; return 0; }
#endif
#define COLD_UNIT 0x10000ull   // ps5_mem.c UNIT: direct memory's granularity

// 1 when the storage has a whole 64 KiB unit inside; then *h is the hash of its two ends outside the whole units (what
// cold_begin cannot protect) and *n their bytes.
static int edge_hash(const uint8_t *mem, uint64_t size, uint64_t *h, uint64_t *n) {
    uint64_t a = (uint64_t)(uintptr_t)mem, lo = (a + COLD_UNIT - 1) & ~(COLD_UNIT - 1), hi = (a + size) & ~(COLD_UNIT - 1);
    if (hi <= lo) return 0;
    *n = (lo - a) + (a + size - hi);
    uint64_t h1 = lo > a ? vk_texpre_hash(mem, lo - a) : 0;
    uint64_t h2 = a + size > hi ? vk_texpre_hash(mem + (hi - a), a + size - hi) : 0;
    *h = h1 * 0x9E3779B97F4A7C15ull ^ h2;
    return 1;
}

static uint64_t hu_n, hu_redo;   // tex_lock: hashes made without the lock, and those whose lookup was made again
static void stale_log(void);   // MKW_TEX_STALE_CMP (below)
// D-125 (MKW_SLOW_REC_MS): uploads made inline on a recording thread, by refresh's site: 0 no hash, 1 at the submit's
// copy, 2 after a hash; count and ns (tex_lock)
static uint64_t inl_n[3], inl_ns[3];
static void inl_note(int site, uint64_t t0) {
    if (!t0 || !vk_mem_is_recording()) return;
    inl_n[site]++, inl_ns[site] += plat_now_ns() - t0;
}

static void hash_log(void) {
    uint64_t now = plat_now_ns();
    if (now - H.log_ns < 5000000000ull) return;
    if (H.log_ns)
        rt_log("vk: texture hash: %llu untracked checks, %llu unchanged (%llu not hashed), %llu uploaded; %.0f MiB "
               "hashed in %.1f ms; %llu by their ends alone, %llu of them paged out (MKW_PS5_SWAP); %llu checks left to "
               "the backoff (MKW_TEX_HASH_MAX); %llu checks of CPU-rewritten textures, %.0f MiB, %llu uploads of them "
               "(MKW_TEX_HASH_EXACT_KIB); %llu checks skipped as baked-static (MKW_TEX_BAKED_STATIC)",
               (unsigned long long)H.checks, (unsigned long long)(H.same + H.lazy),
               (unsigned long long)H.lazy, (unsigned long long)H.uploads, H.bytes / 1048576.0, H.ns / 1e6,
               (unsigned long long)H.cold, (unsigned long long)H.paged, (unsigned long long)H.backed,
               (unsigned long long)H.exact, H.exact_bytes / 1048576.0, (unsigned long long)H.exact_up,
               (unsigned long long)H.baked);
    if (H.log_ns) vk_texbake_log(), stale_log(), vk_tex_hold_log();
    if (H.log_ns && cm_n)
        rt_log("vk: upload commits over 1 ms in 5 s: %llu (batch sent %.1f ms, batch lock %.1f, recording %.1f, max %.1f) "
               "(D-132)", (unsigned long long)cm_n, cm_flush / 1e6, cm_begin / 1e6, cm_rec / 1e6, cm_max / 1e6);
    cm_n = cm_flush = cm_begin = cm_rec = cm_max = 0;
    if (H.log_ns && hu_n)
        rt_log("vk: texture hash: %llu hashes made without the texture lock, %llu lookups made again after one "
               "(MKW_TEX_HASH_UNLOCK); %llu uploads staged without it, %llu of them made under it after all "
               "(MKW_TEX_UP_UNLOCK)", (unsigned long long)hu_n, (unsigned long long)hu_redo, (unsigned long long)upu_n,
               (unsigned long long)upu_fell);
    hu_n = hu_redo = upu_n = upu_fell = 0;
    if (H.log_ns && (inl_n[0] | inl_n[1] | inl_n[2]))
        rt_log("vk: inline uploads on recording threads in 5 s: no hash %llu (%.1f ms), at the submit's copy %llu (%.1f ms), "
               "after a hash %llu (%.1f ms) (D-125)", (unsigned long long)inl_n[0], inl_ns[0] / 1e6,
               (unsigned long long)inl_n[1], inl_ns[1] / 1e6, (unsigned long long)inl_n[2], inl_ns[2] / 1e6);
    memset(inl_n, 0, sizeof inl_n), memset(inl_ns, 0, sizeof inl_ns);
    uint64_t t = now;
    memset(&H, 0, sizeof H);
    H.log_ns = t;
    static uint32_t n_logs;
    if (n_logs++ % 12 == 6) tex_storage_log();   // about once a minute, the first after half of one
}

// Uploads e when it has never been or when ch (the write watch: 1 written, 0 clean, -1 not tracked) says so; with
// MKW_TEX_HASH an untracked answer goes through the storage hash first.
// MKW_TEX_HASH_UNLOCK=<KiB> (ours, D-084; default 256 on the PS5, 0 = off elsewhere): a draw binding's storage check
// (make_fresh_snap) of at least that many KiB drops tex_lock while it hashes. The hash only reads guest memory; under
// the lock it held every chunk thread of MKW_REPLAY_PAR that needed the lock (run m1: ~140 ms of tex_lock waits a
// second, about the 136 ms a second the hash took, m0). After the hash the lock is taken again; if an entry was destroyed
// or a slot registered meanwhile (tex_unlock_mod), e may be gone: the caller looks the slot up again and that check
// hashes under the lock. Two threads may hash one entry at once: the second compares with the hash the first stored.
static int unlock_kib = -1;
static int hash_unlock_kib(void) {
    if (unlock_kib < 0) {
        const char *s = cfg_get("MKW_TEX_HASH_UNLOCK");
#ifdef __PROSPERO__
        int v = s && *s ? atoi(s) : 16;   // D-109: 256 before; st3's holds were hashes below it on the chunk threads
#else
        int v = s && *s ? atoi(s) : 0;
#endif
        unlock_kib = v < 0 ? 0 : v;
        if (unlock_kib) rt_log("vk: texture storage of %d KiB or more is hashed without the texture lock (MKW_TEX_HASH_UNLOCK)", unlock_kib);
    }
    return unlock_kib;
}

// The storage hash, with tex_lock dropped when allowed: *gone set when e may no longer exist (nothing of it is read then).
// cold: D-064's write-protection of the storage's whole units goes before the hash (a write from then on opens them
// again); it is an mprotect when units were opened, so it goes into the unlocked window too (D-109: st3's holds of
// tex_lock were these hashes and mprotects on the chunk threads).
// pre (MKW_TEX_UP_UNLOCK): when the hash runs unlocked and finds the storage changed, the upload is staged there too.
static uint64_t storage_hash(Tex *e, int may_unlock, int *gone, int cold, UpPre *pre) {
    const void *mem = e->t.mem;
    uint64_t size = e->t.L.size;
    int k = may_unlock ? hash_unlock_kib() : 0;
    if (!k || size < (uint64_t)k << 10 || tex_lock.depth != 1 || tex_lock.owner != plat_thread_id()) {
        uint64_t ph0 = tex_phase_begin();
        if (cold) ps5_mem_cold_begin(mem, size);
        uint64_t hx0 = plat_wait_track ? plat_now_ns() : 0;
        uint64_t hx = vk_texpre_hash(mem, size);
        if (hx0) vk_tex_work_ns[5] += plat_now_ns() - hx0;   // D-122
        tex_phase_end("hash locked", ph0);
        return hx;
    }
    uint64_t mod = tex_unlock_mod;
    if (pre) pre_plan(e, pre);
    unlock();
    if (cold) ps5_mem_cold_begin(mem, size);
    uint64_t hx0 = plat_wait_track ? plat_now_ns() : 0;
    uint64_t h = vk_texpre_hash(mem, size);
    if (hx0) vk_tex_work_ns[5] += plat_now_ns() - hx0;   // D-122
    if (pre && pre->want && (!pre->known || h != pre->old_hash)) pre_fill(pre);
    lock();
    hu_n++;
    if (tex_unlock_mod != mod) *gone = 1, hu_redo++;
    return h;
}

// MKW_TEX_STALE_CMP=1 (a measurement, ours, D-109): which textures the hash interval shows late. Every check that does
// not hash the storage (the interval MKW_TEX_HASH, the backoff MKW_TEX_HASH_MAX/_MS, D-103's baked sample, D-064's cold
// stamp) hashes it anyway; storage that differs from what was uploaded is stale on screen from that submission until the
// check that uploads it. Logged with the hash line: per texture (format, size, layers, levels, linear, the largest pass
// it was checked in: a 3D scene's is the output size), the checks that missed a change, the uploads that came late and
// by how many submissions (about five a frame). Texture leases (D-105) are not granted meanwhile: a leased binding skips
// the check, which would hide the misses (a lease covers only checks the interval would skip: the same staleness).
// Costs the hashes the interval saves (~8x the texture hash's time).
static int stale_mode = -1;
int vk_tex_stale_cmp_on(void) {
    if (stale_mode < 0) {
        stale_mode = rt_knob("TEX_STALE_CMP", "0");
        if (stale_mode) rt_log("vk: texture checks that skip the hash hash anyway, to count what the interval shows late "
                               "(MKW_TEX_STALE_CMP; texture leases off)");
    }
    return stale_mode > 0;
}
typedef struct { uint64_t addr, size, missed, late, delay_sum, delay_max; uint32_t fmt, w, h, d, levels, pw, ph; uint8_t linear, why; } StaleRec;
#define STALE_RECS 48
static StaleRec srec[STALE_RECS];   // tex_lock
static int nsrec;
static uint64_t s_missed, s_late, s_delay_sum, s_delay_max, s_lost;
static StaleRec *stale_rec(const Tex *e) {
    for (int i = 0; i < nsrec; i++)
        if (srec[i].addr == e->pub.addr) return &srec[i];
    if (nsrec == STALE_RECS) { s_lost++; return NULL; }
    StaleRec *r = &srec[nsrec++];
    memset(r, 0, sizeof *r);
    const nvn_texdesc *d = &e->t.d;
    r->addr = e->pub.addr, r->size = e->t.L.size, r->fmt = d->format, r->w = d->width, r->h = d->height, r->d = d->depth;
    r->levels = d->levels, r->linear = (uint8_t)nvn_tex_is_linear(d);
    return r;
}
static void stale_skip(Tex *e, int why) {   // a check that does not hash
    if (!vk_tex_stale_cmp_on() || !e->uploaded || !e->hashed || !e->t.mem) return;
    if (vk_texpre_hash(e->t.mem, e->t.L.size) == e->hash) return;
    if (!e->stale_since) e->stale_since = submit_epoch ? submit_epoch : 1;
    e->stale_why |= (uint8_t)why;
    s_missed++;
    StaleRec *r = stale_rec(e);
    if (!r) return;
    uint32_t pw, ph;
    vk_exec_pass_size(&pw, &ph);
    r->missed++, r->why |= (uint8_t)why;
    if ((uint64_t)pw * ph > (uint64_t)r->pw * r->ph) r->pw = pw, r->ph = ph;
}
static void stale_seen(Tex *e, uint64_t h) {   // a check that hashed (h): the upload ends a pending staleness
    if (!e->stale_since) return;
    if (h != e->hash) {
        uint64_t dly = submit_epoch - e->stale_since;
        s_late++, s_delay_sum += dly;
        if (dly > s_delay_max) s_delay_max = dly;
        StaleRec *r = stale_rec(e);
        if (r) {
            r->late++, r->delay_sum += dly;
            if (dly > r->delay_max) r->delay_max = dly;
        }
    }
    e->stale_since = 0, e->stale_why = 0;
}
static void stale_log(void) {
    if (!vk_tex_stale_cmp_on()) return;
    rt_log("vk: stale textures: %llu checks skipped changed storage, %llu uploads came late (%.1f submissions on average, "
           "%llu at most), %d textures, %llu not listed (MKW_TEX_STALE_CMP)", (unsigned long long)s_missed,
           (unsigned long long)s_late, s_late ? (double)s_delay_sum / (double)s_late : 0.0,
           (unsigned long long)s_delay_max, nsrec, (unsigned long long)s_lost);
    for (int k = 0; k < 8; k++) {   // the most missed first
        int b = -1;
        for (int i = 0; i < nsrec; i++)
            if (srec[i].missed && (b < 0 || srec[i].missed > srec[b].missed)) b = i;
        if (b < 0) break;
        StaleRec *r = &srec[b];
        rt_log("vk: stale texture %#llx fmt %#x %ux%ux%u L%u%s %.0f KiB: %llu missed, %llu late (avg %.1f max %llu subm), "
               "why %#x, pass %ux%u", (unsigned long long)r->addr, r->fmt, r->w, r->h, r->d, r->levels,
               r->linear ? " linear" : "", r->size / 1024.0, (unsigned long long)r->missed, (unsigned long long)r->late,
               r->late ? (double)r->delay_sum / (double)r->late : 0.0, (unsigned long long)r->delay_max, r->why, r->pw, r->ph);
        r->missed = 0;
    }
    nsrec = 0, s_missed = s_late = s_delay_sum = s_delay_max = s_lost = 0;
}

// MKW_TEX_ROMFS_STATIC (ours, D-121; PS5 1, elsewhere 0): a texture whose storage, at an upload, hashes to a texture of
// the game's files (tex-known.bin, tools/ps5/alpha-seed.py from the texture bake's index) is checked by a 4 KiB sample of
// 64 spread pieces at its due checks instead of a hash of all of it, as D-103's baked textures are: the storage checks
// hashed ~1 GB of mostly unchanging course textures a second, 10-12 s of the replay threads' CPU in a race (cpa1). A
// texture whose sample another file texture shares is left out (the index's flag), so does one the CPU writes (exact
// hashing, WriteTexels); a take-back after a release (D-094) and any change the sample sees hash it all again.
static nvn_hmap known_map = {.klen = 8};
static int known_mode = -1;
static uint64_t known_n, known_marked;
static void known_load(void) {
#ifdef __PROSPERO__
    known_mode = rt_knob("TEX_ROMFS_STATIC", "1");
#else
    known_mode = rt_knob("TEX_ROMFS_STATIC", "0");
#endif
    if (known_mode <= 0) return;
    const char *dirs[2] = {NULL, NULL};
#ifdef __PROSPERO__
    dirs[0] = "/app0/game";
#endif
    char own[PLAT_PATH_MAX + 32];
    const char *pc = vk_pipeline_cache_file();
    if (pc && *pc) {
        snprintf(own, sizeof own, "%s", pc);
        char *cut = plat_last_sep(own);
        if (cut) *cut = 0, dirs[1] = own;
    }
    for (int i = 0; i < 2 && !known_n; i++) {
        if (!dirs[i]) continue;
        char p[PLAT_PATH_MAX + 64];
        snprintf(p, sizeof p, "%s/tex-known.bin", dirs[i]);
        uint64_t size = 0;
        uint8_t *d = plat_file_read(p, &size);
        if (d && size >= 8 && !memcmp(d, "MKWTKN01", 8))
            for (uint64_t at = 8; at + 16 <= size; at += 16) {
                uint64_t r[2];
                memcpy(r, d + at, 16);
                nvn_hm_put(&known_map, &r[0], (void *)(uintptr_t)(r[1] + 1)), known_n++;
            }
        free(d);
        if (known_n) rt_log("vk: %llu textures of the game's files known (%s): checked by a sample (MKW_TEX_ROMFS_STATIC)",
                            (unsigned long long)known_n, p);
    }
    if (!known_n) known_mode = 0;
}
// tex_lock held; h: the hash of e's storage just uploaded (or found the same as the upload's)
static void known_mark(Tex *e, uint64_t h) {
    if (known_mode < 0) known_load();
    if (known_mode <= 0 || e->romfs || e->baked || !e->t.mem) return;
    uint64_t k = h ^ e->t.L.size;
    uintptr_t v = (uintptr_t)nvn_hm_get(&known_map, &k);
    if (!v || ((v - 1) & 1)) return;   // not a file texture, or its sample is shared
    e->romfs = 1;
    e->bake_sample = vk_texbake_sample(e->t.mem, e->t.L.size);
    known_marked++;
}

// 1: the hash ran without the lock and e may be gone (storage_hash): the caller looks it up again.
// ---- MKW_TEX_UPJOB (ours, D-124; PS5 1, elsewhere 0): a texture's first upload, met at a draw binding, goes to upload
// worker threads instead of being made by the recording thread that met it. The draw needs only the image (its
// descriptor), not its content; the content must be in the upload batch before the part with the draw reaches the
// queue, so every part's send (vk_sync.c) first waits for the queued uploads (vk_tex_upjobs_wait). The first-use work of
// the textures the game streams in (hash, deswizzle into staging, recording the decode: ~60% of a slow chunk, tma1)
// then runs on the workers while the recording threads go on with the draws; nothing is shown before its upload.
// GPU-decoded ASTC of one staging chunk only (pre_plan), never uploaded before, met with the lock to drop.
typedef struct UpJob { Tex *e; UpPre pre; int hash, again, have_h, check; uint64_t h0; const uint8_t *mem; uint64_t size; struct UpJob *next; } UpJob;   // again: taken back (hash_now); have_h: hashed by the caller (h0)
static PlatMutex uj_mx = PLAT_MUTEX_INIT;
static PlatCond uj_cv = PLAT_COND_INIT, uj_done = PLAT_COND_INIT;
static UpJob *uj_head, *uj_tail;
static int64_t uj_pending;   // queued or running (uj_mx)
static int uj_mode = -1;
static uint64_t uj_n, uj_cancelled, uj_wait_ns, uj_waits;
static _Thread_local int uj_worker;

// A storage check on a worker (D-124): the hash without the lock, then what refresh does with it: nothing when the same,
// else the upload (its copy into staging without the lock when pre_plan takes it) and the new hash.
static void check_job(UpJob *j) {
    uint64_t t0 = plat_now_ns();
    uint64_t h = vk_texpre_hash(j->mem, j->size);
    uint64_t dt = plat_now_ns() - t0;
    lock();
    Tex *e = j->e;
    if (!e) {
        uj_cancelled++;
        unlock();
        free(j);
        return;
    }
    H.bytes += j->size, H.ns += dt;
    e->hash_n = 0, e->hash_t = t0, e->hash_now = 0;
    int known = e->uploaded && e->hashed;
    if (known && h == e->hash) {
        H.same++;
        if (e->hash_same < 255) e->hash_same++;
        if (!e->romfs) known_mark(e, h);
    } else {
        H.uploads++;
        e->hash_same = 0;
        if (known) {
            int xk = hash_exact_kib();
            if (e->hash_changes < 0xffff) e->hash_changes++;
            if (xk && e->t.L.size <= (uint64_t)xk << 10) exact_take(e, 1);
        }
        UpPre pre = {0};
        plan_raw_job = 1;
        pre_plan(e, &pre);
        plan_raw_job = 0;
        if (pre.want) {   // the copy into staging without the lock; e->upjob stays set, so a destroy cancels
            unlock();
            pre_fill(&pre);
            lock();
            e = j->e;
        }
        if (e) {
            upload_with(e, &pre);
            e->hash = h, e->hashed = 1;
            known_mark(e, h);
        } else {
            uj_cancelled++;
        }
        pre_drop(&pre);
    }
    if (e) e->upjob = NULL;
    unlock();
    free(j);
}

static void uj_worker_main(void *arg) {
    (void)arg;
    uj_worker = 1;
    vk_replay_prio();
    for (;;) {
        plat_mutex_lock(&uj_mx);
        while (!uj_head) plat_cond_wait(&uj_cv, &uj_mx);
        UpJob *j = uj_head;
        uj_head = j->next;
        if (!uj_head) uj_tail = NULL;
        plat_mutex_unlock(&uj_mx);
        if (j->check) {   // D-124: a due storage check of an uploaded texture
            check_job(j);
            plat_mutex_lock(&uj_mx);
            if (--uj_pending == 0) plat_cond_broadcast(&uj_done);
            plat_mutex_unlock(&uj_mx);
            continue;
        }
        uint64_t h = j->h0;
        if (j->hash && !j->have_h) h = vk_texpre_hash(j->pre.mem, j->pre.size);   // the storage the fill below reads
        if (!j->pre.ok) pre_fill(&j->pre);
        lock();
        Tex *e = j->e;
        if (e) {
            e->upjob = NULL;
            if (j->again && e->hashed && h == e->hash) {   // taken back with the same content: nothing to upload
                e->hash_now = 0, e->hash_n = 0, e->hash_t = plat_now_ns();
            } else {
                upload_with(e, &j->pre);   // the staged copy, or (e changed) the locked upload as before
                if (j->hash || j->have_h) e->hash = h, e->hashed = 1, e->hash_now = 0, known_mark(e, h);
            }
        } else {
            uj_cancelled++;
        }
        unlock();
        pre_drop(&j->pre);
        free(j);
        plat_mutex_lock(&uj_mx);
        if (--uj_pending == 0) plat_cond_broadcast(&uj_done);
        plat_mutex_unlock(&uj_mx);
    }
}

static void uj_start(void *arg) {
    (void)arg;
    const char *e = cfg_get("MKW_TEX_UPJOB_THREADS");
    int n = e && atoi(e) > 0 ? atoi(e) : 3;
    if (n > 8) n = 8;
    for (int i = 0; i < n; i++)
        if (!plat_thread_spawn(uj_worker_main, NULL, "vk upjob", 0)) { if (!i) uj_mode = 0; break; }
    if (uj_mode > 0) rt_log("vk: first texture uploads made by %d upload workers, joined before each part is sent (MKW_TEX_UPJOB)", n);
}

static int upjob_on(void) {
    static PlatOnce once = PLAT_ONCE_INIT;
    if (uj_mode < 0) {
#ifdef __PROSPERO__
        uj_mode = rt_knob("TEX_UPJOB", "1");
#else
        uj_mode = rt_knob("TEX_UPJOB", "0");
#endif
    }
    if (uj_mode > 0) plat_once(&once, uj_start, NULL);
    return uj_mode > 0;
}

// tex_lock held: e's first upload queued (1) or not eligible (0, the caller uploads as before)
// written: the write watch says its storage was written since its upload (no hash: upload)
static int upjob_queue(Tex *e, int may_unlock, int hash, int written) {
    int again = e->uploaded && e->hash_now && hash;   // taken back after a release (D-094): likely another texture's data
    if (!may_unlock && !vk_mem_is_recording()) return 0;   // a draw binding, or anything a recording looks up
    if (uj_worker || (e->uploaded && !again && !written) || e->upjob || !upjob_on()) return 0;
    if (written && (e->wt_n || e->gpu_dirty || e->hash_exact)) return 0;   // WriteTexels, GPU content, exact: as before
    int k = hash_unlock_kib();
    if (!k || e->t.L.size < (uint64_t)k << 10) return 0;
    UpJob *j = calloc(1, sizeof *j);
    if (!j) return 0;
    plan_raw_job = 1;
    pre_plan(e, &j->pre);
    plan_raw_job = 0;
    if (!j->pre.want) { free(j); return 0; }
    j->e = e, j->hash = hash, j->again = again;
    e->upjob = j;
    plat_mutex_lock(&uj_mx);
    if (uj_tail) uj_tail->next = j;
    else uj_head = j;
    uj_tail = j;
    uj_pending++;
    plat_cond_signal(&uj_cv);
    plat_mutex_unlock(&uj_mx);
    uint64_t n = ++uj_n;
    if (!(n & (n - 1)) && n >= 64)
        rt_log("vk: %llu first texture uploads queued to the upload workers, %llu dropped with their texture; parts waited "
               "for them %llu times, %.1f ms in all (MKW_TEX_UPJOB)", (unsigned long long)n,
               (unsigned long long)uj_cancelled, (unsigned long long)uj_waits, uj_wait_ns / 1e6);
    return 1;
}

// tex_lock held, from the hash path: e's storage hashed (h) and found changed; pre: what storage_hash staged (taken over).
// 1 queued: the worker makes the upload and stores h; 0 the caller uploads as before.
// D-132: why a changed texture was not queued (MKW_SLOW_REC_MS: logged with the hold line): context, worker, queued,
// WriteTexels, GPU-written, small, other
uint64_t ujh_refused[8];
static int upjob_queue_hashed(Tex *e, int may_unlock, UpPre *pre, uint64_t h) {
    if (!may_unlock && !vk_mem_is_recording()) return ujh_refused[0]++, 0;
    if (uj_worker) return ujh_refused[1]++, 0;
    if (e->upjob) return ujh_refused[2]++, 0;
    if (e->wt_n) return ujh_refused[3]++, 0;
    if (e->gpu_dirty) return ujh_refused[4]++, 0;
    if (!upjob_on()) return ujh_refused[6]++, 0;
    int k = hash_unlock_kib();
    if (!k || e->t.L.size < (uint64_t)k << 10) return ujh_refused[5]++, 0;
    UpJob *j = calloc(1, sizeof *j);
    if (!j) return 0;
    if (pre->want && pre->ok) j->pre = *pre, memset(pre, 0, sizeof *pre);   // staged already: the worker commits it
    else {
        plan_raw_job = 1;
        pre_plan(e, &j->pre);
        plan_raw_job = 0;
        if (!j->pre.want) { free(j); return 0; }
    }
    j->e = e, j->have_h = 1, j->h0 = h;
    e->upjob = j;
    plat_mutex_lock(&uj_mx);
    if (uj_tail) uj_tail->next = j;
    else uj_head = j;
    uj_tail = j;
    uj_pending++;
    plat_cond_signal(&uj_cv);
    plat_mutex_unlock(&uj_mx);
    uj_n++;
    return 1;
}

// tex_lock held, a due hash check of an uploaded texture (refresh's hash path): queued (1) or made here (0).
static int checkjob_queue(Tex *e, int may_unlock) {
    if (!may_unlock && !vk_mem_is_recording()) return 0;
    if (uj_worker || e->upjob || e->wt_n || e->gpu_dirty || !e->uploaded || !e->t.mem || !upjob_on()) return 0;
    int k = hash_unlock_kib();
    if (!k || e->t.L.size < (uint64_t)k << 10) return 0;
    UpJob *j = calloc(1, sizeof *j);
    if (!j) return 0;
    j->e = e, j->check = 1, j->mem = e->t.mem, j->size = e->t.L.size;
    e->upjob = j;
    plat_mutex_lock(&uj_mx);
    if (uj_tail) uj_tail->next = j;
    else uj_head = j;
    uj_tail = j;
    uj_pending++;
    plat_cond_signal(&uj_cv);
    plat_mutex_unlock(&uj_mx);
    return 1;
}

void tex_upjob_cancel(Tex *e) { ((UpJob *)e->upjob)->e = NULL, e->upjob = NULL; }   // tex_lock held

// Before a part of the replay goes to the queue (vk_sync.c): every queued first upload is in the upload batch.
void vk_tex_upjobs_wait(void) {
    if (uj_mode <= 0 || uj_worker) return;
    if (__atomic_load_n(&tex_lock.owner, __ATOMIC_RELAXED) == plat_thread_id() && tex_lock.depth) return;
    plat_mutex_lock(&uj_mx);
    if (uj_pending) {
        uint64_t t0 = plat_now_ns();
        while (uj_pending) plat_cond_wait(&uj_done, &uj_mx);
        uj_wait_ns += plat_now_ns() - t0, uj_waits++;
    }
    plat_mutex_unlock(&uj_mx);
}

static int refresh(Tex *e, int ch) {
    int may_unlock = tex_hash_may_unlock;   // for this check only: not for what an upload below may check
    tex_hash_may_unlock = 0;
    int n = ch < 0 && e->t.mem ? hash_every() : 0;
    if (e->upjob) return 0;   // D-124: its first upload is queued
    if (!n) {
        if ((!e->uploaded || ch > 0) && upjob_queue(e, may_unlock, 0, ch > 0 && e->uploaded)) return 0;   // D-124
        if (ch || !e->uploaded) {
            // D-117: no hash, but the upload's copy into staging still without the lock (as MKW_TEX_UP_UNLOCK after a
            // hash): the first upload of a texture the game streamed in, made by whichever thread meets it
            UpPre pre = {0};
            int k = may_unlock ? hash_unlock_kib() : 0;
            if (k && e->t.L.size >= (uint64_t)k << 10 && tex_lock.depth == 1 && tex_lock.owner == plat_thread_id()) {
                pre_plan(e, &pre);
                if (pre.want) {
                    uint64_t mod = tex_unlock_mod;
                    unlock();
                    pre_fill(&pre);
                    lock();
                    if (tex_unlock_mod != mod) {   // e may be gone: the caller looks the slot up again
                        pre_drop(&pre);
                        hu_redo++;
                        return 1;
                    }
                }
            }
            uint64_t it0 = plat_wait_track ? plat_now_ns() : 0;
            upload_with(e, &pre);
            inl_note(0, it0);
            pre_drop(&pre);
        }
        return 0;
    }
    int known = e->uploaded && e->hashed;
    H.checks++;
    uint64_t t0 = 0;
    int xk = hash_exact_kib();
    int fits = xk && e->t.L.size <= (uint64_t)xk << 10;
    if (fits && !(e->hash_exact & 2) && nvn_tex_is_linear(&e->t.d)) exact_take(e, 2);
    if (e->hash_exact && fits) H.exact++, H.exact_bytes += e->t.L.size;
    // MKW_TEX_AT_SUBMIT (D-109, vk_tex_atsubmit.c): the content the submit of the submission being recorded saw.
    if (e->hash_exact && fits && e->t.L.size <= (uint64_t)vk_tex_at_submit_kib() << 10) {
        uint64_t addr = (uint64_t)(uintptr_t)e->t.mem, sh = 0;
        vk_tex_at_submit_add(addr, e->t.L.size);
        const uint8_t *src = vk_tex_at_submit_get(addr, e->t.L.size, __atomic_load_n(&vk_replay_submit, __ATOMIC_RELAXED), &sh);
        if (src) {
            t0 = plat_now_ns();
            e->hash_n = 0, e->hash_t = t0, e->hash_now = 0;
            vk_late_cmp_tex_check(addr, sh);   // MKW_LATE_READ_CMP: the same as the submit's, by construction
            stale_seen(e, sh);                 // MKW_TEX_STALE_CMP
            if (known && sh == e->hash) {
                H.same++;
                if (e->hash_same < 255) e->hash_same++;
                hash_log();
                return 0;
            }
            H.uploads++, H.exact_up += known;
            e->hash_same = 0;
            vk_tex_at_submit_heat(addr, e->t.L.size);
            if (known && e->hash_changes < 0xffff) e->hash_changes++;
            uint8_t *live = e->t.mem;
            e->t.mem = (uint8_t *)(uintptr_t)src;   // upload() reads the storage through t.mem only
            up_hash_e = e, up_hash = sh;
            uint64_t it1 = plat_wait_track ? plat_now_ns() : 0;
            upload(e);
            inl_note(1, it1);
            up_hash_e = NULL;
            e->t.mem = live;
            e->hash = sh, e->hashed = 1;
            vk_tex_at_submit_hit();
            hash_log();
            return 0;
        }
    }
    if (known && n > 1 && !e->wt_n && !e->hash_now && !(e->hash_exact && fits)) {
        uint32_t c = ++e->hash_n, eff = (uint32_t)n << (e->hash_same < 6 ? e->hash_same : 6);
        if (eff > (uint32_t)hash_max) eff = (uint32_t)hash_max;
        int due = c >= eff;
        if (!due && c >= (uint32_t)n) {   // past the base interval: the time limit decides
            t0 = plat_now_ns();
            due = t0 - e->hash_t >= (uint64_t)hash_ms * 1000000u;
            if (!due) H.backed++;
        }
        if (!due) {
            H.lazy++;
            stale_skip(e, c < (uint32_t)n ? 1 : 2);   // MKW_TEX_STALE_CMP
            // MKW_TEX_LEASE: the next eff - 1 - c checks are lazy too, and none is due by time before hash_t + hash_ms:
            // the slot may skip them, which are counted now (a lease ends at a submission, not at a binding, so the
            // hash comes at the same binding or earlier than counted one by one). Under MKW_TEX_BIND_CHECK the checks
            // still run, so nothing is counted ahead.
            if (tex_lease_want && eff > c + 1 && e->hash_t) {
                uint32_t k = eff - 1 - c;
                if (k > 32) k = 32;
                if (tex_lease_mode == 1) e->hash_n += k;
                tex_lease_k = k, tex_lease_tms = (uint32_t)((e->hash_t + (uint64_t)hash_ms * 1000000u) / 1000000u);
                if (!tex_lease_tms) tex_lease_tms = 1;
            }
            hash_log();
            return 0;
        }
    }
    // MKW_TEX_BAKED_STATIC (D-103, vk_texbake.c): storage that matched the bake at its last upload is the game's file
    // data; a due check compares a 4 KiB sample of it instead of hashing all of it (2: not even that).
    int bst = known && (e->baked == 1 || e->romfs) && !e->wt_n && !e->hash_now && !(e->hash_exact && fits)
                  ? (e->baked == 1 ? vk_texbake_static() : known_mode > 0) : 0;   // D-121: e->romfs
    if (bst) {
        if (!t0) t0 = plat_now_ns();
        int same = bst == 2 || vk_texbake_sample(e->t.mem, e->t.L.size) == e->bake_sample;
        vk_texbake_count_sample(same);
        if (same) {
            stale_skip(e, 4);
            H.ns += plat_now_ns() - t0, H.bytes += bst == 2 ? 0 : 4096;
            e->hash_n = 0, e->hash_t = t0, e->hash_now = 0;
            if (e->hash_same < 255) e->hash_same++;
            H.same++, H.baked++;
            hash_log();
            return 0;
        }
    }
    int cold_cand = ps5_mem_swap_on() && e->t.L.size >= COLD_UNIT;
    if (e->uploaded && !e->hash_now && !cold_cand && checkjob_queue(e, may_unlock)) {   // D-124: the hash on a worker
        // (uploaded but never hashed, after a write-watch upload, too: the worker uploads it again and keeps the hash)
        H.checks--;   // counted by the worker's check instead (same, uploads)
        hash_log();
        return 0;
    }
    if ((!known || e->hash_now) && !cold_cand && upjob_queue(e, may_unlock, 1, 0)) {   // D-124
        hash_log();
        return 0;
    }
    // D-064: storage with whole 64 KiB units inside, when the platform pages cold memory out (MKW_PS5_SWAP)
    uint64_t en = 0, he = 0;
    if (!t0) t0 = plat_now_ns();
    int cold = ps5_mem_swap_on() && e->t.L.size >= COLD_UNIT && !nvn_tex_is_linear(&e->t.d) &&
               edge_hash(e->t.mem, e->t.L.size, &he, &en);   // the ends first: see the commit below
    if (cold && known && e->cold_id) {
        int c = ps5_mem_cold_check(e->t.mem, e->t.L.size, e->cold_id);
        if (c && he == e->hash_edge) {   // no write reached its units since the last hash, and its ends are the same
            stale_skip(e, 8);
            H.bytes += en, H.ns += plat_now_ns() - t0;
            e->hash_n = 0, e->hash_t = t0, e->hash_now = 0;
            if (e->hash_same < 255) e->hash_same++;
            H.same++, H.cold++, H.paged += c > 1;
            hash_log();
            return 0;
        }
    }
    int gone = 0;
    UpPre pre = {0};
    uint64_t h = storage_hash(e, may_unlock, &gone, cold, &pre);   // before the upload reads the storage (cold: units protected first)
    if (gone) {
        pre_drop(&pre);
        return 1;
    }
    known = e->uploaded && e->hashed;      // (another thread may have checked it while the lock was dropped)
    H.bytes += e->t.L.size + en, H.ns += plat_now_ns() - t0;
    e->hash_n = 0, e->hash_t = t0, e->hash_now = 0;
    if (e->hash_exact && fits) vk_late_cmp_tex_check((uint64_t)(uintptr_t)e->t.mem, h);   // MKW_LATE_READ_CMP
    stale_seen(e, h);   // MKW_TEX_STALE_CMP
    if (known && h == e->hash) {
        H.same++;
        if (e->hash_same < 255) e->hash_same++;
        if (!e->romfs) known_mark(e, h);   // D-121
    } else {
        H.uploads++;
        e->hash_same = 0;
        if (known) {   // changed after its first upload: the CPU rewrites it in place
            if (e->hash_changes < 0xffff) e->hash_changes++;
            if (fits) exact_take(e, 1);
            if (e->hash_exact && fits) vk_tex_at_submit_heat((uint64_t)(uintptr_t)e->t.mem, e->t.L.size);   // D-109
            if (e->hash_exact) H.exact_up++;
        }
        // D-124: the upload on a worker (not cold storage: its stamp is committed after the upload below; handing it to a
        // worker measured no gain, D-132)
        if (!cold && upjob_queue_hashed(e, may_unlock, &pre, h)) {
            pre_drop(&pre);
            hash_log();
            return 0;
        }
        up_hash_e = e, up_hash = h;
        uint64_t it2 = plat_wait_track ? plat_now_ns() : 0;
        upload_with(e, &pre);
        inl_note(2, it2);
        up_hash_e = NULL;
        e->hash = h, e->hashed = 1;
        known_mark(e, h);   // D-121
    }
    pre_drop(&pre);   // not used: the storage was the same, or the entry changed while the lock was dropped
    // The ends were hashed before the whole: a write to them since shows at the next check as a different end hash.
    if (cold) e->hash_edge = he, e->cold_id = ps5_mem_cold_commit(e->t.mem, e->t.L.size);
    hash_log();
    return 0;
}

// A mirrored texture is uploaded on first use and again when its storage pages carry a newer write generation.
void make_fresh(Tex *e) {
    if (!e->pub.mirrored || e->pub.gpu_owned) return;
    uint64_t size = e->t.L.size;
    if (!e->uploaded) {
        refresh(e, vk_mem_changed(e->pub.addr, size, 0, &e->wgen));   // resets the write bits before the storage is read
        return;
    }
    uint32_t now;
    int ch = vk_mem_changed(e->pub.addr, size, e->wgen, &now);
    e->wgen = now;
    e->last_ch = ch;
    refresh(e, ch);   // 1 written, -1 not tracked: both upload again (untracked: unless the hash is the same)
}

// make_fresh for draw bindings: the page check answers from this submission's write-watch snapshot (vk_memory.c
// vk_mem_changed_snap) instead of a system call per texture. A write the snapshot of the texture's region missed (made
// after it, during this replay) keeps its write-watch bit and is caught by the next submission's snapshot.
int make_fresh_snap(Tex *e) {
    if (!e->pub.mirrored || e->pub.gpu_owned) {   // never uploaded from storage: nothing to check, ever
        if (tex_lease_want) tex_lease_k = 32, tex_lease_tms = 0;
        return 0;
    }
    uint32_t now;
    n_checks++;
    int ch = vk_mem_changed_snap(e->pub.addr, e->t.L.size, e->uploaded ? e->wgen : 0, submit_epoch, &now);
    e->wgen = now;
    if (e->uploaded) e->last_ch = ch;
    return refresh(e, ch);
}
