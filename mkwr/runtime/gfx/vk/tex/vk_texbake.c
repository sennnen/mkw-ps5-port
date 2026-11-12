// Baked textures (ours, D-103; docs/TEXTURE_BAKE.md). MKW_TEX_BAKED=1 (texbake.pak beside the RomFS image, or the
// executable) or =<file>; off by default. tools/ps5/bake-textures.sh encodes every ASTC texture of the RomFS's BNTX
// files offline into the form this GPU's upload would give it (vk_texbake.h: BC7, BC1 or RGBA8, the kind create_tex
// picks), each block the better of bc7enc's (every mode it has) and the runtime encoder's. At an upload of an ASTC
// texture the XXH3 of its storage (the hash MKW_TEX_HASH takes anyway) is looked up in the pack's index; a hit reads the
// texture's zstd frames into staging and copies them into the image: no ASTC decode or BC encode on the GPU. A miss
// (storage the game made or changed, a shape or kind other than the bake's) takes the GPU path as before.
//
// MKW_TEX_BAKED_STATIC (D-103 part B; default 1 when MKW_TEX_BAKED is on): an image whose last upload came from the bake
// holds file data the game loaded and does not write (the CPU-rewritten textures are glyph caches and generated maps,
// never ASTC from the RomFS). Its due storage checks (MKW_TEX_HASH and its backoff) hash 64 spread pieces of 64 bytes
// instead of all of it: a different texture streamed into the same storage changes them; equal, the check counts as
// unchanged. A different sample falls back to the full hash. WriteTexels, the take-back after a release (D-094) and the
// CPU-rewritten set (D-078) still hash all of it, and so do the 230 textures (of 57 073) whose sample another texture of
// the RomFS of the same shape shares (the bake flags them). 2: no sample at all (not recommended), 0: off.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>
#define XXH_INLINE_ALL
#include <xxhash.h>

#include "cfg.h"
#include "host.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_tex_internal.h"
#include "vk_texbake.h"
#include "platform/platform.h"

static struct {
    int on, stat;
    char path[PLAT_PATH_MAX + 32];
    PlatFile *f;
    TexBakeEntry *idx;
    uint32_t n;
    PlatMutex lock;    // the counters
    uint64_t hits, hit_bytes, hit_ns, miss, miss_shape, bad, samples, sample_diff;
    uint64_t log_hits, log_ns;
} B;
static PlatOnce b_once = PLAT_ONCE_INIT;

static int try_open(const char *path) {
    PlatFile *f = plat_file_open(path);
    if (!f) return 0;
    TexBakeFooter ft;
    int64_t size = plat_file_size(path);
    if (size < (int64_t)sizeof ft || plat_file_pread(f, &ft, sizeof ft, (uint64_t)size - sizeof ft) != sizeof ft ||
        ft.magic != TEXBAKE_MAGIC || ft.version != TEXBAKE_VERSION || ft.index_bytes != (uint64_t)ft.count * sizeof(TexBakeEntry) ||
        ft.index_off + ft.index_bytes + sizeof ft != (uint64_t)size) {
        rt_log("vk: %s is no texture pack of version %d: baked textures off", path, TEXBAKE_VERSION);
        plat_file_close(f);
        return -1;
    }
    TexBakeEntry *idx = malloc(ft.index_bytes ? ft.index_bytes : 1);
    for (uint64_t at = 0; idx && at < ft.index_bytes;) {   // pread takes at most 4 GiB - 1 at a time
        uint32_t n = ft.index_bytes - at > (1u << 30) ? (1u << 30) : (uint32_t)(ft.index_bytes - at);
        if (plat_file_pread(f, (uint8_t *)idx + at, n, ft.index_off + at) != n) { free(idx); idx = NULL; }
        at += n;
    }
    if (!idx) {
        rt_log("vk: %s: index unreadable: baked textures off", path);
        plat_file_close(f);
        return -1;
    }
    B.f = f, B.idx = idx, B.n = ft.count;
    snprintf(B.path, sizeof B.path, "%s", path);
    return 1;
}

static void b_init(void *arg) {
    (void)arg;
    const char *e = cfg_get("MKW_TEX_BAKED");
    if (!e || !*e || !strcmp(e, "0")) return;
    int r = 0;
    if (strcmp(e, "1")) {
        r = try_open(e);
    } else {   // texbake.pak beside the RomFS image (the data folder; the build's default), else beside the executable or
               // in its game/ folder
        char dirs[4][PLAT_PATH_MAX + 8] = {{0}};
        const char *rom = cfg_get("MKW_ROMFS");
        if (rom && *rom) snprintf(dirs[0], sizeof dirs[0], "%s", rom);
        snprintf(dirs[1], sizeof dirs[1], "%s", rt_default_romfs);
        int n = plat_exe_path(dirs[2], sizeof dirs[2]);
        if (n && n < (int)sizeof dirs[2]) snprintf(dirs[3], sizeof dirs[3], "%s", dirs[2]);
        for (int i = 0; i < 4 && !r; i++) {
            char *cut = dirs[i][0] ? plat_last_sep(dirs[i]) : NULL;
            if (!cut) continue;
            *cut = 0;
            char p[PLAT_PATH_MAX + 64];
            snprintf(p, sizeof p, "%s%s/texbake.pak", dirs[i], i == 3 ? "/game" : "");
            if (plat_file_exists(p)) r = try_open(p);
        }
    }
    if (r <= 0) {
        if (!r) rt_log("vk: MKW_TEX_BAKED=%s: no texbake.pak found (beside the RomFS image or the executable): baked textures off", e);
        return;
    }
    const char *s = cfg_get("MKW_TEX_BAKED_STATIC");
    B.stat = s && *s ? atoi(s) : 1;
    B.on = 1;
    uint64_t raw = 0;
    for (uint32_t i = 0; i < B.n; i++) raw += B.idx[i].raw;
    rt_log("vk: baked textures: %u in %s (%.0f MiB decoded); storage checks of baked images by a sample: %s "
           "(MKW_TEX_BAKED, MKW_TEX_BAKED_STATIC)", B.n, B.path, raw / 1048576.0,
           B.stat == 2 ? "none at all" : B.stat ? "on" : "off");
}

int vk_texbake_on(void) {
    plat_once(&b_once, b_init, NULL);
    return B.on;
}

int vk_texbake_static(void) { return vk_texbake_on() ? B.stat : 0; }

uint64_t vk_texbake_sample(const void *mem, uint64_t size) {
    uint8_t buf[TEXBAKE_SAMPLE];
    return XXH3_64bits(buf, texbake_sample_gather(mem, size, buf));
}

void vk_texbake_count_sample(int same) {
    plat_mutex_lock(&B.lock);
    B.samples++, B.sample_diff += !same;
    plat_mutex_unlock(&B.lock);
}

static const TexBakeEntry *find(uint64_t h, const Tex *e, uint32_t levels, uint32_t layers) {
    uint32_t lo = 0, hi = B.n;
    while (lo < hi) {
        uint32_t m = lo + (hi - lo) / 2;
        if (B.idx[m].hash < h) lo = m + 1; else hi = m;
    }
    const nvn_texdesc *d = &e->t.d;
    int found = 0;
    for (uint32_t i = lo; i < B.n && B.idx[i].hash == h; i++) {
        const TexBakeEntry *x = &B.idx[i];
        found = 1;
        if (x->format == d->format && x->width == d->width && x->height == d->height && x->kind == e->f.astc_bc7 &&
            x->levels == levels && x->layers == layers && x->storage == e->t.L.size &&
            (d->target != NVN_TEXTURE_TARGET_3D || x->depth == d->depth))
            return x;
    }
    plat_mutex_lock(&B.lock);
    if (found) B.miss_shape++; else B.miss++;
    uint64_t k = B.miss + B.miss_shape;
    plat_mutex_unlock(&B.lock);
    if (k <= 16 || !(k & (k - 1)))
        rt_log("vk: baked textures: no %s for %#llx (fmt %#x %ux%ux%u, %u levels, %u layers, kind %d, %.1f KiB, hash %016llx; "
               "%llu misses so far)", found ? "entry of this shape" : "entry", (unsigned long long)e->pub.addr, d->format,
               d->width, d->height, d->depth, levels, layers, e->f.astc_bc7, e->t.L.size / 1024.0, (unsigned long long)h,
               (unsigned long long)k);
    return NULL;
}

// One frame of the blob: where its compressed bytes are, and the rows of which region it fills.
typedef struct { uint64_t zoff, roff; uint32_t zn, rn, lv, ly, y0, w, h, sl; } BFrame;
typedef struct { const uint8_t *z; uint8_t *dst; const BFrame *f; int n; volatile int32_t next, bad; uint64_t zbase, rbase; } BJob;

static void frame_worker(void *arg) {
    BJob *j = arg;
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    for (int i; (i = plat_inc32(&j->next) - 1) < j->n;) {
        const BFrame *f = &j->f[i];
        if (!dc || ZSTD_decompressDCtx(dc, j->dst + (f->roff - j->rbase), f->rn, j->z + (f->zoff - j->zbase), f->zn) != f->rn)
            plat_inc32(&j->bad);
    }
    ZSTD_freeDCtx(dc);
}

// The frames [0, n) of x mapped onto the regions of the upload; NULL when they do not tile them exactly.
static BFrame *map_frames(const TexBakeEntry *x, const Tex *e, const uint32_t *tab, uint32_t levels, uint32_t layers) {
    const nvn_texdesc *d = &e->t.d;
    int is3d = d->target == NVN_TEXTURE_TARGET_3D, one_d = e->pub.type == VK_IMAGE_TYPE_1D;
    uint32_t rt = texbake_row_texels(x->kind), k = 0;
    BFrame *f = malloc(sizeof *f * (x->nframes ? x->nframes : 1));
    uint64_t zo = x->off, ro = 0;
    for (uint32_t lv = 0; f && lv < levels; lv++)
        for (uint32_t ly = 0; ly < layers; ly++) {
            uint32_t w = mip(d->width, lv), h = one_d ? 1 : mip(d->height, lv), sl = is3d ? mip(d->depth, lv) : 1;
            uint64_t rowb = texbake_row_bytes(x->kind, w), rows = (h + rt - 1) / rt, left = rowb * rows * sl, y = 0;
            while (left) {
                if (k == x->nframes) goto bad;
                uint32_t zn = tab[2 * k], rn = tab[2 * k + 1];
                if (rn > left || (sl > 1 ? rn != left : rn % rowb)) goto bad;
                uint32_t r = sl > 1 ? (uint32_t)rows : (uint32_t)(rn / rowb), y0 = (uint32_t)y * rt;
                f[k] = (BFrame){zo, ro, zn, rn, lv, ly, y0, w, y0 + r * rt > h ? h - y0 : r * rt, sl};
                zo += zn, ro += rn, left -= rn, y += r, k++;
            }
        }
    if (f && k == x->nframes && ro == x->raw && zo + 8ull * x->nframes == x->off + x->zbytes) return f;
bad:
    free(f);
    return NULL;
}

int vk_texbake_upload(Tex *e, uint32_t levels, uint32_t layers, const uint64_t *hash) {
    if (!vk_texbake_on()) return 0;
    uint64_t t0 = plat_now_ns();
    uint64_t h = hash ? *hash : XXH3_64bits(e->t.mem, (size_t)e->t.L.size);
    const TexBakeEntry *x = find(h, e, levels, layers);
    if (!x) return 0;
    static volatile int32_t n_bad;
    uint32_t *tab = malloc(8ull * x->nframes);
    BFrame *f = NULL;
    if (!tab || plat_file_pread(B.f, tab, 8 * x->nframes, x->off + x->zbytes - 8ull * x->nframes) != (int64_t)(8 * x->nframes) ||
        !(f = map_frames(x, e, tab, levels, layers))) {
        free(tab);
        plat_mutex_lock(&B.lock);
        B.bad++;
        plat_mutex_unlock(&B.lock);
        log_limited(&n_bad, "baked texture %016llx (%ux%u fmt %#x) does not fit its upload: GPU path", (unsigned long long)h,
                    e->t.d.width, e->t.d.height, e->t.d.format);
        return 0;
    }
    free(tab);
    // chunks of whole frames, each at most MKW_STAGING_MAX_MIB of staging (0: one chunk)
    VkDeviceSize smax = vk_staging_max();
    int ok = 1;
    VkBufferImageCopy *rg = calloc(x->nframes, sizeof *rg);
    for (uint32_t i0 = 0, i1; ok && rg && i0 < x->nframes; i0 = i1) {
        uint64_t raw = 0, zn = 0;
        for (i1 = i0; i1 < x->nframes && (i1 == i0 || !smax || raw + f[i1].rn <= smax); i1++) raw += f[i1].rn, zn += f[i1].zn;
        uint8_t *z = malloc(zn ? zn : 1);
        ok = z && plat_file_pread(B.f, z, (uint32_t)zn, f[i0].zoff) == (int64_t)zn;
        vk_upload_flush_over(64ull << 20);
        VkBuffer sb;
        uint8_t *stg = NULL;
        VkCommandBuffer cb = ok ? vk_upload_begin_staging(raw, &sb, (void **)&stg) : VK_NULL_HANDLE;
        if (ok && stg) {
            BJob j = {z, stg, f + i0, (int)(i1 - i0), 0, 0, f[i0].zoff, f[i0].roff};
            // big chunks on helper threads too (a race's streamed textures are small; a menu load is ~1 GiB at once)
            PlatThread *th[3];
            int nt = raw >= (4u << 20) ? (int)(i1 - i0) - 1 : 0;
            if (nt > 3) nt = 3;
            for (int t = 0; t < nt; t++) th[t] = plat_thread_new(frame_worker, &j, "texbake");
            frame_worker(&j);
            for (int t = 0; t < nt; t++) if (th[t]) plat_thread_join(th[t]);
            ok = !j.bad;
            for (uint32_t k = i0; ok && k < i1; k++)
                rg[k] = (VkBufferImageCopy){.bufferOffset = f[k].roff - f[i0].roff,
                                            .imageSubresource = {e->pub.aspect, f[k].lv, f[k].ly, 1},
                                            .imageOffset = {0, (int32_t)f[k].y0, 0}, .imageExtent = {f[k].w, f[k].h, f[k].sl}};
            if (ok) {
                barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                vkCmdCopyBufferToImage(cb, sb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, i1 - i0, rg + i0);
                barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
            }
        } else {
            ok = 0;
        }
        if (cb) vk_upload_end();
        free(z);
    }
    free(rg);
    free(f);
    if (!ok) {   // a chunk may already be in the image: the GPU path writes every level and layer again
        plat_mutex_lock(&B.lock);
        B.bad++;
        plat_mutex_unlock(&B.lock);
        log_limited(&n_bad, "baked texture %016llx (%ux%u fmt %#x): read or decode failed: GPU path", (unsigned long long)h,
                    e->t.d.width, e->t.d.height, e->t.d.format);
        return 0;
    }
    e->baked = x->flags & TEXBAKE_F_SAMPLE_AMBIGUOUS ? 2 : 1;   // 2: the sample is not enough for this one
    e->bake_sample = vk_texbake_sample(e->t.mem, e->t.L.size);
    uint64_t dt = plat_now_ns() - t0;
    plat_mutex_lock(&B.lock);
    B.hits++, B.hit_bytes += x->raw, B.hit_ns += dt;
    uint64_t n = B.hits;
    plat_mutex_unlock(&B.lock);
    if (!(n & (n - 1)))
        rt_log("vk: baked textures: %llu uploads from the bake so far (%.0f MiB, %.0f ms), last %#llx %ux%u fmt %#x as %s",
               (unsigned long long)n, B.hit_bytes / 1048576.0, B.hit_ns / 1e6, (unsigned long long)e->pub.addr,
               e->t.d.width, e->t.d.height, e->t.d.format, x->kind == TEXBAKE_BC7 ? "BC7" : x->kind == TEXBAKE_BC1 ? "BC1" : "RGBA8");
    return 1;
}

// Every 5 s with the texture hash line (vk_tex_upload.c hash_log), when anything happened.
void vk_texbake_log(void) {
    if (!B.on) return;
    plat_mutex_lock(&B.lock);
    uint64_t hits = B.hits, bytes = B.hit_bytes, ns = B.hit_ns, miss = B.miss, shape = B.miss_shape, bad = B.bad;
    uint64_t s = B.samples, sd = B.sample_diff;
    B.hits = B.hit_bytes = B.hit_ns = B.miss = B.miss_shape = B.bad = B.samples = B.sample_diff = 0;
    plat_mutex_unlock(&B.lock);
    if (hits || miss || shape || bad || s)
        rt_log("vk: baked textures in 5 s: %llu uploads from the bake (%.0f MiB, %.1f ms), %llu ASTC uploads not in it, %llu "
               "of another shape or kind, %llu failed; %llu storage checks of baked images by a sample, %llu of them changed "
               "(MKW_TEX_BAKED_STATIC)", (unsigned long long)hits, bytes / 1048576.0, ns / 1e6, (unsigned long long)miss,
               (unsigned long long)shape, (unsigned long long)bad, (unsigned long long)s, (unsigned long long)sd);
}
