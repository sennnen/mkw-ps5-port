// The texture baker (ours, D-103; docs/TEXTURE_BAKE.md): the GPU-ready form of every ASTC texture in the RomFS's BNTX
// files, in the form the PS5 runtime would make of it at upload (vk_texbake.h: BC7, BC1 or RGBA8 as create_tex picks),
// keyed by the XXH3 of the texture's storage, into one pack file the runtime reads with MKW_TEX_BAKED. Run by
// tools/ps5/bake-textures.sh (which builds it); everything it writes is game-derived and stays out of the repository.
//
//   bake-textures verify PAK
//       reads the pack back as the runtime does (index, frame tables, every frame decoded and matched to its region)
//   bake-textures scan --romfs DIR [--filter S]... [--jobs N]
//       counts: textures, formats, the kind each ASTC texture gets, texels and bytes (ASTC in, baked out)
//   bake-textures bake --romfs DIR --out PAK [--filter S]... [--step N] [--jobs N] [--uber N] [--zstd N] [--psnr TSV]
//       encodes and appends to PAK; sources already in PAK.done are skipped (incremental, resumable); --psnr writes
//       one line per texture: the PSNR of the baked data and of the runtime's GPU encoders (ported to C) against the
//       ASTC decode
//
// Sources: .bntx(.zs) files, SARC archives (.sarc.zs, .blarc.zs) and the BNTX inside Effect/ and Font/ files. The
// decode is the runtime's own (mkwr/runtime/gfx/nvn/tex: nvn_tex_layout, nvn_deswizzle, astc_decode_ldr), so the texels
// are those the GPU decoder would make (bit-exact: --probe-astc).
#define _DARWIN_C_SOURCE
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zstd.h>
#define XXH_INLINE_ALL
#include <xxhash.h>

#include "nvn_tex.h"
#include "tex.h"
#include "vk_texbake.h"

// bake-textures-bc.cpp
void bake_bc7_init(int uber);
uint64_t bake_bc7(uint8_t out[16], const uint8_t px[64], uint64_t *gpu_err);
uint64_t bake_bc1(uint8_t out[8], const uint8_t px[64], uint64_t *gpu_err);

// nvn_tex.c reads MKW_MINIMAL_LAYOUT through cfg_get: the environment, as on the console without a setting
const char *cfg_get(const char *name) { return getenv(name); }

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "bake-textures: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}
static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }
static int ends(const char *s, const char *e) { size_t a = strlen(s), b = strlen(e); return a >= b && !strcmp(s + a - b, e); }

static uint8_t *read_file(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(sz > 0 ? (size_t)sz : 1);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}
static uint8_t *unzstd(const uint8_t *z, size_t zn, size_t *n) {
    unsigned long long r = ZSTD_getFrameContentSize(z, zn);
    if (r == ZSTD_CONTENTSIZE_ERROR || r == ZSTD_CONTENTSIZE_UNKNOWN) return NULL;
    uint8_t *b = malloc(r ? r : 1);
    if (b && ZSTD_decompress(b, r, z, zn) != r) { free(b); return NULL; }
    *n = (size_t)r;
    return b;
}

// ---- a small thread pool: run(n, fn, ctx) calls fn(ctx, i) for every i < n on all workers and waits
typedef void (*JobFn)(void *ctx, uint32_t i);
static struct {
    pthread_mutex_t m;
    pthread_cond_t go, done;
    JobFn fn;
    void *ctx;
    uint32_t n, next, busy, gen;
    int nthreads;
} P = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};

static void *pool_main(void *arg) {
    (void)arg;
    uint32_t seen = 0;
    pthread_mutex_lock(&P.m);
    for (;;) {
        while (P.gen == seen) pthread_cond_wait(&P.go, &P.m);
        seen = P.gen;
        P.busy++;
        while (P.next < P.n) {
            uint32_t i = P.next++;
            pthread_mutex_unlock(&P.m);
            P.fn(P.ctx, i);
            pthread_mutex_lock(&P.m);
        }
        if (--P.busy == 0) pthread_cond_broadcast(&P.done);
    }
    return NULL;
}
static void pool_start(int n) {
    P.nthreads = n;
    for (int i = 0; i < n; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, pool_main, NULL)) die("no threads");
        pthread_detach(t);
    }
}
static void run(uint32_t n, JobFn fn, void *ctx) {
    if (n <= 1 || P.nthreads <= 1) {
        for (uint32_t i = 0; i < n; i++) fn(ctx, i);
        return;
    }
    pthread_mutex_lock(&P.m);
    P.fn = fn, P.ctx = ctx, P.n = n, P.next = 0, P.gen++;
    pthread_cond_broadcast(&P.go);
    while (P.next < P.n || P.busy) pthread_cond_wait(&P.done, &P.m);
    pthread_mutex_unlock(&P.m);
}

// ---- the game's nn::gfx ImageFormat -> NVN format table (main+0x299e18c; the copy gfx/texture/tools/textool.c checks)
static const uint16_t gfx2nvn[][2] = {
    {0x0201, 1}, {0x0202, 2}, {0x0203, 3}, {0x0204, 4}, {0x0301, 57}, {0x0501, 59}, {0x0601, 152},
    {0x0701, 60}, {0x0801, 149}, {0x0901, 13}, {0x0902, 14}, {0x0903, 15}, {0x0904, 16}, {0x0a01, 6},
    {0x0a02, 7}, {0x0a03, 8}, {0x0a04, 9}, {0x0a05, 5}, {0x0a07, 50}, {0x0b01, 37}, {0x0b02, 38},
    {0x0b03, 39}, {0x0b04, 40}, {0x0b06, 56}, {0x0c01, 154}, {0x0c06, 156}, {0x0d05, 64}, {0x0e01, 61},
    {0x0e03, 62}, {0x0f05, 63}, {0x1201, 18}, {0x1202, 19}, {0x1203, 20}, {0x1204, 21}, {0x1205, 17},
    {0x1307, 53}, {0x1403, 11}, {0x1404, 12}, {0x1405, 10}, {0x1407, 52}, {0x1501, 42}, {0x1502, 43},
    {0x1503, 44}, {0x1504, 45}, {0x1505, 41}, {0x1607, 54}, {0x1703, 23}, {0x1704, 24}, {0x1705, 22},
    {0x1803, 35}, {0x1804, 36}, {0x1805, 34}, {0x1903, 47}, {0x1904, 48}, {0x1905, 46}, {0x1a01, 66},
    {0x1a06, 70}, {0x1b01, 67}, {0x1b06, 71}, {0x1c01, 68}, {0x1c06, 72}, {0x1d01, 73}, {0x1d02, 74},
    {0x1e01, 75}, {0x1e02, 76}, {0x1f05, 79}, {0x1f0a, 80}, {0x2001, 77}, {0x2006, 78}, {0x2d01, 121},
    {0x2d06, 135}, {0x2e01, 122}, {0x2e06, 136}, {0x2f01, 123}, {0x2f06, 137}, {0x3001, 124},
    {0x3006, 138}, {0x3101, 125}, {0x3106, 139}, {0x3201, 126}, {0x3206, 140}, {0x3301, 127},
    {0x3306, 141}, {0x3401, 128}, {0x3406, 142}, {0x3501, 129}, {0x3506, 143}, {0x3601, 130},
    {0x3606, 144}, {0x3701, 131}, {0x3706, 145}, {0x3801, 132}, {0x3806, 146}, {0x3901, 133},
    {0x3906, 147}, {0x3a01, 134}, {0x3a06, 148}, {0x3b01, 151},
};
static int nvn_of_gfx(uint32_t g) {
    for (size_t i = 0; i < sizeof gfx2nvn / sizeof *gfx2nvn; i++)
        if (gfx2nvn[i][0] == g) return gfx2nvn[i][1];
    return 0;
}
// nn::gfx ImageDimension -> NVNtextureTarget
static int target_of(uint32_t dim) {
    static const int t[9] = {0, 1, 2, 8, 3, 4, 5, 6, 9};
    return dim < 9 ? t[dim] : -1;
}

// ---- statistics
enum { K_RGBA_SMALL, K_RGBA_UI, K_BC7, K_BC1, K_N };
static const char *k_name[K_N] = {"RGBA8 (under 256x256)", "RGBA8 (UI: one level, <= 1 Mtexel)", "BC7", "BC1"};
typedef struct {
    uint64_t files, bntx, textures, astc, bc, other, odd_layout, dup, unreadable;
    uint64_t n[K_N], texels[K_N], astc_bytes[K_N], out_bytes[K_N], ui_texels_bc7;   // ui: as BC7 instead of RGBA8
    uint64_t z_in[K_N], z_out[K_N];                                                   // bake: raw and zstd bytes
    uint64_t other_bytes, bc_bytes;
    double psnr_worst, psnr_worst_gpu, delta_worst;
    char worst[256];
    uint64_t worse_than_gpu;
} Stats;
static Stats S = {.psnr_worst = 1e9, .delta_worst = 1e9};
static pthread_mutex_t S_lock = PTHREAD_MUTEX_INITIALIZER;

// ---- the pack being written
typedef struct { TexBakeEntry *v; size_t n, cap; } Entries;
static Entries E;
static FILE *pak;
static uint64_t pak_end;
static int zlevel = 12, do_bake;
static FILE *psnr_out;

// scan: the MKW_TEX_BAKED_STATIC sample of every distinct texture, to count shapes whose sample does not tell two apart
typedef struct { uint64_t hash, sample; uint16_t format, width, height, depth, levels, layers; uint32_t storage; } Sample;
static Sample *smp;
static size_t nsmp, csmp;
static int cmp_sample(const void *a, const void *b) {
    const Sample *x = a, *y = b;
    int c = memcmp(&x->format, &y->format, 6 * sizeof(uint16_t));
    if (c) return c;
    if (x->storage != y->storage) return x->storage < y->storage ? -1 : 1;
    if (x->sample != y->sample) return x->sample < y->sample ? -1 : 1;
    return x->hash < y->hash ? -1 : x->hash > y->hash;
}

// bake: storage hashes whose sample is ambiguous (the pre-pass over the whole RomFS), sorted
static uint64_t *amb;
static size_t namb;
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
// Sorts the samples; counts (and with keep, lists in amb) the textures that share shape and sample with other content.
static uint64_t sample_collisions(int keep, int print) {
    qsort(smp, nsmp, sizeof *smp, cmp_sample);
    uint64_t coll = 0;
    for (size_t i = 1; i < nsmp; i++) {
        if (memcmp(&smp[i].format, &smp[i - 1].format, 6 * sizeof(uint16_t)) || smp[i].storage != smp[i - 1].storage ||
            smp[i].sample != smp[i - 1].sample || smp[i].hash == smp[i - 1].hash)
            continue;
        if (print && coll < 4)
            printf("  sample collision: fmt %#x %ux%u, %u levels: storage %016llx and %016llx\n", smp[i].format,
                   smp[i].width, smp[i].height, smp[i].levels, (unsigned long long)smp[i - 1].hash, (unsigned long long)smp[i].hash);
        coll++;
        if (keep) {
            if (!(namb & 1023) && !(amb = realloc(amb, (namb + 1024) * sizeof *amb))) die("memory");
            amb[namb++] = smp[i - 1].hash;
            if (!(namb & 1023) && !(amb = realloc(amb, (namb + 1024) * sizeof *amb))) die("memory");
            amb[namb++] = smp[i].hash;
        }
    }
    if (keep) qsort(amb, namb, sizeof *amb, cmp_u64);
    return coll;
}

static int same_entry(const TexBakeEntry *a, const TexBakeEntry *b) {
    return a->hash == b->hash && a->format == b->format && a->width == b->width && a->height == b->height &&
           a->depth == b->depth && a->levels == b->levels && a->layers == b->layers && a->kind == b->kind &&
           a->target == b->target && a->storage == b->storage;
}
// a hash set of the entries (index into E.v + 1), for the duplicates
static uint32_t *hs;
static size_t hs_cap;
static int hs_find(const TexBakeEntry *k, int insert, uint32_t idx) {
    if (insert && (E.n + 1) * 2 > hs_cap) {
        size_t nc = hs_cap ? hs_cap * 2 : 1 << 16;
        uint32_t *n = calloc(nc, sizeof *n);
        for (size_t i = 0; i < hs_cap; i++)
            if (hs[i]) {
                size_t j = E.v[hs[i] - 1].hash & (nc - 1);
                while (n[j]) j = (j + 1) & (nc - 1);
                n[j] = hs[i];
            }
        free(hs), hs = n, hs_cap = nc;
    }
    if (!hs_cap) return 0;
    for (size_t j = k->hash & (hs_cap - 1);; j = (j + 1) & (hs_cap - 1)) {
        if (!hs[j]) {
            if (insert) hs[j] = idx + 1;
            return 0;
        }
        if (same_entry(&E.v[hs[j] - 1], k)) return 1;
    }
}

// ---- one texture
typedef struct {
    const uint8_t *blocks;   // linear ASTC blocks of the region (all slices)
    uint8_t *rgba;           // w x h x slices
    uint32_t w, h, bw, bh, rb, rows, slices, strip;
    int srgb;
} DecodeJob;
static void decode_strip(void *ctx, uint32_t i) {   // ASTC block rows [i*strip, ...) of every slice
    DecodeJob *j = ctx;
    uint32_t per = (j->rows + j->strip - 1) / j->strip, z = i / per, r0 = i % per * j->strip;
    uint32_t r1 = r0 + j->strip < j->rows ? r0 + j->strip : j->rows;
    uint32_t y0 = r0 * j->bh, y1 = r1 * j->bh < j->h ? r1 * j->bh : j->h;
    astc_decode_ldr(j->blocks + ((size_t)z * j->rows + r0) * j->rb, j->w, y1 - y0, j->bw, j->bh, j->srgb,
                    j->rgba + ((size_t)z * j->h + y0) * j->w * 4);
}

typedef struct {
    const uint8_t *rgba;
    uint8_t *out;
    uint32_t w, h, bx, by;   // blocks per row, block rows (per slice)
    int kind;
    uint64_t err[64], gerr[64];   // per worker slot: summed by row
    uint64_t *row_err, *row_gerr;
} EncodeJob;
static void encode_row(void *ctx, uint32_t i) {   // block row i (over every slice)
    EncodeJob *j = ctx;
    uint32_t y = i % j->by, z = i / j->by, bb = j->kind == TEXBAKE_BC1 ? 8 : 16;
    uint64_t e = 0, ge = 0;
    for (uint32_t x = 0; x < j->bx; x++) {
        uint8_t px[64];
        for (uint32_t r = 0; r < 4; r++)   // edge texels repeat past the image, as the runtime's encoders read them
            for (uint32_t c = 0; c < 4; c++) {
                uint32_t sx = x * 4 + c < j->w ? x * 4 + c : j->w - 1, sy = y * 4 + r < j->h ? y * 4 + r : j->h - 1;
                memcpy(px + 4 * (4 * r + c), j->rgba + (((size_t)z * j->h + sy) * j->w + sx) * 4, 4);
            }
        uint8_t *o = j->out + (((size_t)z * j->by + y) * j->bx + x) * bb;
        uint64_t g = 0;
        // edge blocks: the error of the texels inside only (the copies past the edge are not sampled)
        e += j->kind == TEXBAKE_BC1 ? bake_bc1(o, px, &g) : bake_bc7(o, px, &g);
        ge += g;
    }
    j->row_err[i] = e, j->row_gerr[i] = ge;
}

typedef struct { const uint8_t *raw; size_t n; uint8_t *z; size_t zn; } Frame;
typedef struct { Frame *f; int level; } FrameJob;
static void compress_frame(void *ctx, uint32_t i) {
    FrameJob *j = ctx;
    Frame *f = &j->f[i];
    size_t cap = ZSTD_compressBound(f->n);
    f->z = malloc(cap);
    f->zn = ZSTD_compress(f->z, cap, f->raw, f->n, j->level);
    if (ZSTD_isError(f->zn)) die("zstd: %s", ZSTD_getErrorName(f->zn));
}

static int kind_slot(int kind, uint32_t w, uint32_t h) {
    if (kind == TEXBAKE_BC7) return K_BC7;
    if (kind == TEXBAKE_BC1) return K_BC1;
    return (uint64_t)w * h < 256u * 256u ? K_RGBA_SMALL : K_RGBA_UI;
}

static void one_texture(const char *src, uint32_t ti, const uint8_t *b, size_t n, const uint8_t *r) {
    uint32_t levels = u16(r + 0x16), gfmt = u32(r + 0x1c), w = u32(r + 0x24), h = u32(r + 0x28), dz = u32(r + 0x2c);
    uint32_t layers = u32(r + 0x30), layout = u32(r + 0x34), isz = u32(r + 0x50), dim = u32(r + 0x5c);
    uint64_t ptrs = u64(r + 0x70), nm = u64(r + 0x60);
    char name[160] = "?";
    if (nm && nm + 2 < n) {
        uint32_t l = u16(b + nm);
        if (nm + 2 + l <= n) snprintf(name, sizeof name, "%.*s", (int)(l < 150 ? l : 150), (const char *)b + nm + 2);
    }
    int fmt = nvn_of_gfx(gfmt), target = target_of(dim), bw, bh;
    int bpb = fmt ? nvn_fmt_bpb(fmt, &bw, &bh) : 0;
    pthread_mutex_lock(&S_lock);
    S.textures++;
    int astc = fmt >= 0x79 && fmt <= 0x94;
    if (!astc) {
        if (fmt >= 0x41 && fmt <= 0x50) S.bc++, S.bc_bytes += isz;
        else S.other++, S.other_bytes += isz;
    } else {
        S.astc++;
    }
    pthread_mutex_unlock(&S_lock);
    if (!astc || target < 0 || !levels || !bpb || ptrs + 8ull * levels > n) return;
    uint64_t data = u64(b + ptrs);
    nvn_texdesc d = {.target = target, .format = fmt, .width = w, .height = h, .levels = levels};
    d.depth = target == 2 ? dz : target == 4 || target == 3 || target == 9 ? layers : target == 8 ? 6 : 1;
    if (target == 3) d.height = layers;   // 1D array: layers in height (nvn_tex.c shape)
    d.pkg_block_h = (int)(layout & 0xff) + 1;
    nvn_texlayout L;
    nvn_tex_layout(&d, &L);
    int odd = L.size != isz || data + isz > n;
    for (uint32_t lv = 0; !odd && lv < levels; lv++) odd = u64(b + ptrs + 8 * lv) - data != nvn_tex_level_offset(&d, lv);
    if (odd) {
        pthread_mutex_lock(&S_lock);
        if (S.odd_layout++ < 8)
            fprintf(stderr, "bake-textures: %s texture %u %s: layout differs from the runtime's (size %#x, model %#llx); not baked\n",
                    src, ti, name, isz, (unsigned long long)L.size);
        pthread_mutex_unlock(&S_lock);
        return;
    }
    const uint8_t *mem = b + data;
    int one_d = target == 0 || target == 3;
    uint32_t vw = w, vh = one_d ? 1 : h, vd = target == 2 ? dz : 1, most = 1;
    uint32_t s0 = vw > vh ? vw : vh;   // create_tex: levels at most log2 of the largest side + 1
    for (uint32_t s = s0 > vd ? s0 : vd; s > 1; s >>= 1) most++;
    uint32_t ilv = levels > most ? most : levels, ily = L.layers;
    int kind = texbake_kind(target, w, h, levels, mem, isz, bw, bh);
    TexBakeEntry e = {.hash = XXH3_64bits(mem, isz), .storage = isz, .format = (uint16_t)fmt, .width = (uint16_t)w,
                      .height = (uint16_t)h, .depth = (uint16_t)d.depth, .levels = (uint16_t)ilv, .layers = (uint16_t)ily,
                      .kind = (uint8_t)kind, .target = (uint8_t)target};
    // what the upload holds
    uint64_t texels = 0, out = 0;
    for (uint32_t lv = 0; lv < ilv; lv++) {
        uint32_t lw = vw >> lv ? vw >> lv : 1, lh = vh >> lv ? vh >> lv : 1, ls = target == 2 ? (vd >> lv ? vd >> lv : 1) : 1;
        uint32_t rt = texbake_row_texels(kind);
        texels += (uint64_t)lw * lh * ls * ily;
        out += (uint64_t)texbake_row_bytes(kind, lw) * ((lh + rt - 1) / rt) * ls * ily;
    }
    int slot = kind_slot(kind, w, h);
    pthread_mutex_lock(&S_lock);
    int dup = hs_find(&e, 0, 0);
    if (!dup && !do_bake) {   // scan: the set alone (bake: added once written)
        if (E.n == E.cap && !(E.v = realloc(E.v, (E.cap = E.cap ? 2 * E.cap : 4096) * sizeof *E.v))) die("memory");
        E.v[E.n] = e;
        hs_find(&e, 1, (uint32_t)E.n);
        E.n++;
        uint8_t buf[TEXBAKE_SAMPLE];
        if (nsmp == csmp && !(smp = realloc(smp, (csmp = csmp ? 2 * csmp : 4096) * sizeof *smp))) die("memory");
        smp[nsmp++] = (Sample){e.hash, XXH3_64bits(buf, texbake_sample_gather(mem, isz, buf)), e.format, e.width, e.height,
                               e.depth, e.levels, e.layers, e.storage};
    }
    if (dup) S.dup++;
    else {
        S.n[slot]++, S.texels[slot] += texels, S.astc_bytes[slot] += isz, S.out_bytes[slot] += out;
        if (slot == K_RGBA_UI) S.ui_texels_bc7 += texels;
    }
    pthread_mutex_unlock(&S_lock);
    if (dup || !do_bake) return;

    // ---- bake: every region, decoded, encoded, cut into frames of whole block rows
    Frame *fr = NULL;
    size_t nfr = 0, cfr = 0;
    uint8_t **bufs = NULL;
    size_t nbufs = 0;
    uint64_t err = 0, gerr = 0, raw = 0;
    for (uint32_t lv = 0; lv < ilv; lv++)
        for (uint32_t ly = 0; ly < ily; ly++) {
            uint32_t lw = vw >> lv ? vw >> lv : 1, lh = vh >> lv ? vh >> lv : 1, ls = target == 2 ? (vd >> lv ? vd >> lv : 1) : 1;
            uint32_t rb = (lw + bw - 1) / bw * 16, rows = (lh + bh - 1) / bh;
            uint8_t *lin = malloc((size_t)rb * rows * ls), *px = malloc((size_t)lw * lh * ls * 4);
            if (!lin || !px) die("memory (%ux%ux%u)", lw, lh, ls);
            if (nvn_deswizzle(&d, lv, ly, mem, lin, rb)) die("%s %s: level %u layer %u: no deswizzle", src, name, lv, ly);
            DecodeJob dj = {lin, px, lw, lh, (uint32_t)bw, (uint32_t)bh, rb, rows, ls, 8, d.format >= 0x87};
            run(ls * ((rows + dj.strip - 1) / dj.strip), decode_strip, &dj);
            free(lin);
            uint8_t *enc = px;
            size_t enc_n = (size_t)lw * lh * ls * 4;
            if (kind == TEXBAKE_RGBA8 && psnr_out) {   // --psnr: what BC7 would give these (not stored)
                uint32_t bx = (lw + 3) / 4, by = (lh + 3) / 4;
                EncodeJob ej = {px, malloc((size_t)bx * by * ls * 16), lw, lh, bx, by, TEXBAKE_BC7};
                ej.row_err = calloc((size_t)by * ls, 8), ej.row_gerr = calloc((size_t)by * ls, 8);
                run(by * ls, encode_row, &ej);
                for (uint32_t i = 0; i < by * ls; i++) err += ej.row_err[i], gerr += ej.row_gerr[i];
                free(ej.row_err), free(ej.row_gerr), free(ej.out);
            }
            if (kind != TEXBAKE_RGBA8) {
                uint32_t bx = (lw + 3) / 4, by = (lh + 3) / 4, bb = kind == TEXBAKE_BC1 ? 8 : 16;
                enc_n = (size_t)bx * by * ls * bb;
                enc = malloc(enc_n);
                EncodeJob ej = {px, enc, lw, lh, bx, by, kind};
                ej.row_err = calloc((size_t)by * ls, 8), ej.row_gerr = calloc((size_t)by * ls, 8);
                run(by * ls, encode_row, &ej);
                for (uint32_t i = 0; i < by * ls; i++) err += ej.row_err[i], gerr += ej.row_gerr[i];
                free(ej.row_err), free(ej.row_gerr), free(px);
            }
            if (nbufs % 64 == 0) bufs = realloc(bufs, (nbufs + 64) * sizeof *bufs);
            bufs[nbufs++] = enc;
            // frames: whole rows of blocks of this region, at most TEXBAKE_FRAME bytes (a 3D level: one frame)
            size_t rowb = texbake_row_bytes(kind, lw), per = target == 2 ? enc_n : (TEXBAKE_FRAME / rowb) * rowb;
            if (!per) per = rowb;
            for (size_t at = 0; at < enc_n; at += per) {
                if (nfr == cfr) fr = realloc(fr, (cfr = cfr ? 2 * cfr : 16) * sizeof *fr);
                fr[nfr++] = (Frame){enc + at, enc_n - at < per ? enc_n - at : per};
            }
            raw += enc_n;
        }
    if (raw != out) die("%s %s: %llu bytes made, %llu expected", src, name, (unsigned long long)raw, (unsigned long long)out);
    FrameJob fj = {fr, zlevel};
    run((uint32_t)nfr, compress_frame, &fj);
    e.off = pak_end, e.raw = (uint32_t)raw, e.nframes = (uint32_t)nfr;
    if (namb && bsearch(&e.hash, amb, namb, sizeof *amb, cmp_u64)) e.flags |= TEXBAKE_F_SAMPLE_AMBIGUOUS;
    uint64_t zb = 0;
    for (size_t i = 0; i < nfr; i++) {
        if (fwrite(fr[i].z, 1, fr[i].zn, pak) != fr[i].zn) die("write failed (disk full?)");
        zb += fr[i].zn;
    }
    for (size_t i = 0; i < nfr; i++) {
        uint32_t t[2] = {(uint32_t)fr[i].zn, (uint32_t)fr[i].n};
        if (fwrite(t, 1, 8, pak) != 8) die("write failed (disk full?)");
        free(fr[i].z);
    }
    zb += 8 * nfr;
    e.zbytes = (uint32_t)zb;
    pak_end += zb;
    free(fr);
    for (size_t i = 0; i < nbufs; i++) free(bufs[i]);
    free(bufs);
    if (E.n == E.cap && !(E.v = realloc(E.v, (E.cap = E.cap ? 2 * E.cap : 4096) * sizeof *E.v))) die("memory");
    E.v[E.n] = e;
    hs_find(&e, 1, (uint32_t)E.n);
    E.n++;
    S.z_in[slot] += raw, S.z_out[slot] += zb;
    if (psnr_out) {
        // PSNR over the encoded blocks' texels (edge blocks with their repeated texels), RGBA for BC7, RGB for BC1
        double ch = kind == TEXBAKE_BC1 ? 3 : 4, tx = 0;
        for (uint32_t lv = 0; lv < ilv; lv++) {
            uint32_t lw = vw >> lv ? vw >> lv : 1, lh = vh >> lv ? vh >> lv : 1, ls = target == 2 ? (vd >> lv ? vd >> lv : 1) : 1;
            tx += (double)((lw + 3) / 4) * ((lh + 3) / 4) * 16 * ls * ily;
        }
        // RGBA8: 99 (exact), then what BC7 would give (offline, runtime encoder) as two more columns
        double pb = !err ? 99 : 10 * log10(255.0 * 255 * tx * ch / err), pg = !gerr ? 99 : 10 * log10(255.0 * 255 * tx * ch / gerr);
        if (kind == TEXBAKE_RGBA8) {
            fprintf(psnr_out, "%s\t%u\t%s\tRGBA8\t%ux%ux%u\t%u\t99\t99\t%.2f\t%.2f\n", src, ti, name, w, h,
                    (unsigned)e.depth, ilv, pb, pg);
            return;
        }
        fprintf(psnr_out, "%s\t%u\t%s\t%s\t%ux%ux%u\t%u\t%.2f\t%.2f\n", src, ti, name,
                kind == TEXBAKE_BC7 ? "BC7" : kind == TEXBAKE_BC1 ? "BC1" : "RGBA8", w, h, (unsigned)e.depth, ilv, pb, pg);
        if (kind != TEXBAKE_RGBA8) {
            if (pb < S.psnr_worst) S.psnr_worst = pb, S.psnr_worst_gpu = pg, snprintf(S.worst, sizeof S.worst, "%s %s", src, name);
            if (pb - pg < S.delta_worst) S.delta_worst = pb - pg;
            if (err > gerr) S.worse_than_gpu++;
        }
    }
}

// One BNTX file in memory (b[0, n)).
static void one_bntx(const char *src, const uint8_t *b, size_t n) {
    if (n < 0x40 || memcmp(b, "BNTX", 4)) return;
    uint32_t count = u32(b + 0x24);
    uint64_t arr = u64(b + 0x28);
    pthread_mutex_lock(&S_lock);
    S.bntx++;
    pthread_mutex_unlock(&S_lock);
    for (uint32_t t = 0; t < count && arr + 8ull * (t + 1) <= n; t++) {
        uint64_t o = u64(b + arr + 8 * t);
        if (o + 0x90 > n || memcmp(b + o, "BRTI", 4)) continue;
        one_texture(src, t, b, n, b + o);
    }
}

static void one_sarc(const char *src, const uint8_t *b, size_t n) {
    if (n < 0x20 || memcmp(b, "SARC", 4)) return;
    uint32_t hs = u16(b + 4), data = u32(b + 0x0c);
    const uint8_t *fat = b + hs;
    if (hs + 12 > n || memcmp(fat, "SFAT", 4)) return;
    uint32_t nodes = u16(fat + 6);
    const uint8_t *node = fat + u16(fat + 4), *fnt = node + 16 * nodes;
    for (uint32_t i = 0; i < nodes; i++, node += 16) {
        uint32_t attr = u32(node + 4), s = u32(node + 8), e = u32(node + 12);
        if ((uint64_t)data + e > n || s > e) continue;
        const char *nm = (attr & 0x01000000) && fnt + 8 + (attr & 0xffff) * 4 < b + n ? (const char *)fnt + 8 + (attr & 0xffff) * 4 : "?";
        char inner[1024];
        snprintf(inner, sizeof inner, "%s/%s", src, nm);
        const uint8_t *p = b + data + s;
        size_t len = e - s;
        if (len >= 4 && !memcmp(p, "BNTX", 4)) one_bntx(inner, p, len);
        else if (len >= 4 && u32(p) == 0xfd2fb528) {
            size_t dn;
            uint8_t *dd = unzstd(p, len, &dn);
            if (dd && dn >= 4 && !memcmp(dd, "BNTX", 4)) one_bntx(inner, dd, dn);
            free(dd);
        }
    }
}

// Any other file: the BNTX files inside it, found by their header (magic, then the file size at +0x1c).
static void embedded(const char *src, const uint8_t *b, size_t n) {
    for (size_t at = 0; at + 0x40 <= n; at += 8) {
        if (memcmp(b + at, "BNTX\0\0\0\0", 8)) continue;
        uint32_t fs = u32(b + at + 0x1c);
        if (!fs || at + fs > n) continue;
        char inner[1024];
        snprintf(inner, sizeof inner, "%s@%zx", src, at);
        one_bntx(inner, b + at, fs);
        at += fs - 8;
    }
}

static void one_source(const char *root, const char *rel) {
    char p[2048];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    size_t zn, n;
    uint8_t *z = read_file(p, &zn), *b = z;
    n = zn;
    if (z && ends(rel, ".zs")) b = unzstd(z, zn, &n);
    pthread_mutex_lock(&S_lock);
    S.files++;
    if (!b) S.unreadable++;
    pthread_mutex_unlock(&S_lock);
    if (b) {
        if (n >= 4 && !memcmp(b, "SARC", 4)) one_sarc(rel, b, n);
        else if (n >= 4 && !memcmp(b, "BNTX", 4)) one_bntx(rel, b, n);
        else embedded(rel, b, n);
    }
    if (b != z) free(b);
    free(z);
}

// ---- the source list
typedef struct { char **v; size_t n, cap; } List;
static void add(List *l, const char *s) {
    if (l->n == l->cap) l->v = realloc(l->v, (l->cap = l->cap ? 2 * l->cap : 4096) * sizeof *l->v);
    l->v[l->n++] = strdup(s);
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void walk(const char *root, const char *rel, List *l) {
    char p[2048];
    snprintf(p, sizeof p, "%s%s%s", root, *rel ? "/" : "", rel);
    DIR *d = opendir(p);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char r[2048], full[4096];
        snprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        snprintf(full, sizeof full, "%s/%s", root, r);
        struct stat sb;
        if (stat(full, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) walk(root, r, l);
        else if (ends(r, ".bntx") || ends(r, ".bntx.zs") || ends(r, ".sarc.zs") || ends(r, ".blarc.zs") || ends(r, ".sarc") ||
                 ((!strncmp(r, "Effect/", 7) || !strncmp(r, "Font/", 5)) && ends(r, ".zs")))
            add(l, r);
    }
    closedir(d);
}

// ---- the pack: index and footer at its end, rewritten at every checkpoint
static const char *pak_path;
static int cmp_entry(const void *a, const void *b) {
    const TexBakeEntry *x = a, *y = b;
    return x->hash < y->hash ? -1 : x->hash > y->hash ? 1 : x->off < y->off ? -1 : x->off > y->off;
}
static void checkpoint(List *done_now, const char *done_path) {
    TexBakeEntry *s = malloc((E.n ? E.n : 1) * sizeof *s);
    memcpy(s, E.v, E.n * sizeof *s);
    qsort(s, E.n, sizeof *s, cmp_entry);
    TexBakeFooter f = {TEXBAKE_MAGIC, TEXBAKE_VERSION, (uint32_t)E.n, pak_end, E.n * sizeof *s};
    if (fseeko(pak, (off_t)pak_end, SEEK_SET) || fwrite(s, sizeof *s, E.n, pak) != E.n || fwrite(&f, sizeof f, 1, pak) != 1 ||
        fflush(pak) || ftruncate(fileno(pak), (off_t)(pak_end + f.index_bytes + sizeof f)))
        die("cannot write the index of %s (disk full?)", pak_path);
    fsync(fileno(pak));
    fseeko(pak, (off_t)pak_end, SEEK_SET);
    free(s);
    FILE *d = fopen(done_path, "a");
    if (!d) die("cannot write %s", done_path);
    for (size_t i = 0; i < done_now->n; i++) fprintf(d, "%s\n", done_now->v[i]), free(done_now->v[i]);
    fclose(d);
    done_now->n = 0;
}

static void open_pak(void) {
    pak = fopen(pak_path, "r+b");
    if (!pak) {
        pak = fopen(pak_path, "w+b");
        if (!pak) die("cannot create %s", pak_path);
        return;
    }
    TexBakeFooter f;
    fseeko(pak, 0, SEEK_END);
    off_t sz = ftello(pak);
    if (sz < (off_t)sizeof f || fseeko(pak, sz - (off_t)sizeof f, SEEK_SET) || fread(&f, sizeof f, 1, pak) != 1 ||
        f.magic != TEXBAKE_MAGIC || f.version != TEXBAKE_VERSION || f.index_off + f.index_bytes + sizeof f != (uint64_t)sz)
        die("%s is no texture pack of this version: delete it (and its .done) to start again", pak_path);
    E.cap = E.n = f.count;
    E.v = malloc((E.n ? E.n : 1) * sizeof *E.v);
    fseeko(pak, (off_t)f.index_off, SEEK_SET);
    if (fread(E.v, sizeof *E.v, E.n, pak) != E.n) die("%s: index unreadable", pak_path);
    for (size_t i = 0; i < E.n; i++) hs_find(&E.v[i], 1, (uint32_t)i);
    pak_end = f.index_off;
    fseeko(pak, (off_t)pak_end, SEEK_SET);
    printf("bake-textures: %s holds %u textures (%.1f MiB); appending\n", pak_path, f.count, pak_end / 1048576.0);
}

// verify: the pack read back as the runtime reads it (vk_texbake.c try_open, find, map_frames, the frame decode).
static int verify(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open %s", path);
    TexBakeFooter ft;
    fseeko(f, 0, SEEK_END);
    off_t size = ftello(f);
    if (fseeko(f, size - (off_t)sizeof ft, SEEK_SET) || fread(&ft, sizeof ft, 1, f) != 1 || ft.magic != TEXBAKE_MAGIC ||
        ft.version != TEXBAKE_VERSION || ft.index_bytes != (uint64_t)ft.count * sizeof(TexBakeEntry) ||
        ft.index_off + ft.index_bytes + sizeof ft != (uint64_t)size)
        die("%s: footer wrong", path);
    TexBakeEntry *x = malloc(ft.index_bytes ? ft.index_bytes : 1);
    fseeko(f, (off_t)ft.index_off, SEEK_SET);
    if (fread(x, 1, ft.index_bytes, f) != ft.index_bytes) die("%s: index unreadable", path);
    uint64_t bad = 0, frames = 0, raw = 0, zb = 0;
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    for (uint32_t i = 0; i < ft.count; i++) {
        const TexBakeEntry *e = &x[i];
        if (i && x[i - 1].hash > e->hash) die("%s: index not sorted at %u", path, i);
        uint8_t *z = malloc(e->zbytes), *o = malloc(e->raw ? e->raw : 1);
        fseeko(f, (off_t)e->off, SEEK_SET);
        int ok = z && o && e->zbytes >= 8ull * e->nframes && fread(z, 1, e->zbytes, f) == e->zbytes;
        const uint32_t *tab = ok ? (const uint32_t *)(z + e->zbytes - 8ull * e->nframes) : NULL;
        uint32_t rt = texbake_row_texels(e->kind), k = 0;
        uint64_t zo = 0, ro = 0;
        int is3d = e->target == 2, one_d = e->target == 0 || e->target == 3;
        for (uint32_t lv = 0; ok && lv < e->levels; lv++)
            for (uint32_t ly = 0; ok && ly < e->layers; ly++) {
                uint32_t w = e->width >> lv ? e->width >> lv : 1, h = one_d ? 1 : (e->height >> lv ? e->height >> lv : 1);
                uint32_t sl = is3d ? (e->depth >> lv ? e->depth >> lv : 1) : 1;
                uint64_t rowb = texbake_row_bytes(e->kind, w), left = rowb * ((h + rt - 1) / rt) * sl;
                while (ok && left) {
                    if (k == e->nframes) { ok = 0; break; }
                    uint32_t zn = tab[2 * k], rn = tab[2 * k + 1];
                    ok = rn <= left && (sl > 1 ? rn == left : rn % rowb == 0) && zo + zn <= e->zbytes &&
                         ZSTD_decompressDCtx(dc, o + ro, rn, z + zo, zn) == rn;
                    zo += zn, ro += rn, left -= rn, k++;
                }
            }
        ok = ok && k == e->nframes && ro == e->raw && zo + 8ull * e->nframes == e->zbytes;
        if (!ok && bad++ < 8) fprintf(stderr, "bake-textures: entry %u (%016llx %ux%u fmt %#x) does not read back\n", i,
                                     (unsigned long long)e->hash, e->width, e->height, e->format);
        frames += e->nframes, raw += e->raw, zb += e->zbytes;
        free(z), free(o);
    }
    ZSTD_freeDCtx(dc);
    fclose(f);
    printf("bake-textures: verify %s: %u textures, %llu frames, %.1f MiB decoded from %.1f MiB, %llu bad\n", path, ft.count,
           (unsigned long long)frames, raw / 1048576.0, zb / 1048576.0, (unsigned long long)bad);
    return bad != 0;
}

typedef struct { const char *root; List *l; } ScanCtx;
static void scan_one(void *ctx, uint32_t i) {
    ScanCtx *c = ctx;
    one_source(c->root, c->l->v[i]);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "verify")) return verify(argv[2]);
    if (argc < 2 || (strcmp(argv[1], "scan") && strcmp(argv[1], "bake")))
        die("usage: bake-textures scan|bake --romfs DIR [--out PAK] [--filter S]... [--jobs N] [--uber N] [--zstd N] [--psnr TSV] [--step N]");
    do_bake = !strcmp(argv[1], "bake");
    const char *romfs = NULL, *psnr = NULL;
    List filters = {0};
    int jobs = (int)sysconf(_SC_NPROCESSORS_ONLN), uber = 4, step = 1;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--romfs") && i + 1 < argc) romfs = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) pak_path = argv[++i];
        else if (!strcmp(argv[i], "--filter") && i + 1 < argc) add(&filters, argv[++i]);
        else if (!strcmp(argv[i], "--jobs") && i + 1 < argc) jobs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--uber") && i + 1 < argc) uber = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--zstd") && i + 1 < argc) zlevel = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--psnr") && i + 1 < argc) psnr = argv[++i];
        else if (!strcmp(argv[i], "--step") && i + 1 < argc) step = atoi(argv[++i]);   // every step-th source (a sample)
        else die("unknown argument %s", argv[i]);
    }
    if (!romfs) die("--romfs DIR");
    if (do_bake && !pak_path) die("bake needs --out PAK");
    if (jobs < 1) jobs = 1;
    List all = {0}, src = {0};
    walk(romfs, "", &all);
    qsort(all.v, all.n, sizeof *all.v, cmp_str);
    for (size_t i = 0; i < all.n; i++) {
        int keep = !filters.n && (step <= 1 || i % (size_t)step == 0);
        for (size_t k = 0; k < filters.n && !keep; k++) keep = strstr(all.v[i], filters.v[k]) != NULL;
        if (keep) add(&src, all.v[i]);
    }
    printf("bake-textures: %zu source files of %zu under %s\n", src.n, all.n, romfs);
    fflush(stdout);
    pool_start(jobs);
    double t0 = now_s();
    if (!do_bake) {
        ScanCtx c = {romfs, &src};
        run((uint32_t)src.n, scan_one, &c);
    } else {
        // pre-pass: the sample of every ASTC texture of the whole RomFS, for the ambiguous ones (the flag)
        do_bake = 0;
        ScanCtx c = {romfs, &all};
        run((uint32_t)all.n, scan_one, &c);
        uint64_t coll = sample_collisions(1, 0);
        printf("bake-textures: pre-pass over %zu files: %zu distinct ASTC textures, %llu share shape and sample with another "
               "(flagged), %.1f s\n", all.n, nsmp, (unsigned long long)coll, now_s() - t0);
        fflush(stdout);
        free(E.v), free(hs), free(smp);
        E = (Entries){0}, hs = NULL, hs_cap = 0, smp = NULL, nsmp = csmp = 0;
        memset(&S, 0, sizeof S), S.psnr_worst = S.delta_worst = 1e9;
        do_bake = 1;
        t0 = now_s();
        bake_bc7_init(uber);
        open_pak();
        char done_path[2048];
        snprintf(done_path, sizeof done_path, "%s.done", pak_path);
        size_t dn = 0;
        uint8_t *db = read_file(done_path, &dn);
        List done = {0}, now = {0};
        for (char *s = (char *)db, *e; db && s < (char *)db + dn; s = e + 1) {
            e = memchr(s, '\n', (char *)db + dn - s);
            if (!e) break;
            *e = 0;
            add(&done, s);
        }
        free(db);
        qsort(done.v, done.n, sizeof *done.v, cmp_str);
        if (psnr && !(psnr_out = fopen(psnr, "a"))) die("cannot write %s", psnr);
        double last = now_s();
        size_t skipped = 0;
        for (size_t i = 0; i < src.n; i++) {
            if (done.n && bsearch(&src.v[i], done.v, done.n, sizeof *done.v, cmp_str)) { skipped++; continue; }
            one_source(romfs, src.v[i]);
            add(&now, src.v[i]);
            if (now_s() - last > 60 || i + 1 == src.n) {
                checkpoint(&now, done_path);
                last = now_s();
                printf("bake-textures: %zu of %zu files, %zu textures, %.1f MiB, %.0f s\n", i + 1, src.n, E.n,
                       pak_end / 1048576.0, now_s() - t0);
                fflush(stdout);
            }
        }
        if (now.n || !E.n) checkpoint(&now, done_path);
        if (skipped) printf("bake-textures: %zu files already baked (%s)\n", skipped, done_path);
        if (psnr_out) fclose(psnr_out);
        fclose(pak);
    }
    double dt = now_s() - t0;
    printf("bake-textures: %s of %llu files in %.1f s: %llu BNTX, %llu textures (ASTC %llu, BC %llu = %.0f MiB, other %llu = %.0f MiB); "
           "%llu ASTC duplicates, %llu layouts not the runtime's, %llu files unreadable\n",
           do_bake ? "bake" : "scan", (unsigned long long)S.files, dt, (unsigned long long)S.bntx,
           (unsigned long long)S.textures, (unsigned long long)S.astc, (unsigned long long)S.bc, S.bc_bytes / 1048576.0,
           (unsigned long long)S.other, S.other_bytes / 1048576.0, (unsigned long long)S.dup,
           (unsigned long long)S.odd_layout, (unsigned long long)S.unreadable);
    if (nsmp && !do_bake)   // shapes with two textures of one sample: MKW_TEX_BAKED_STATIC could miss a swap between them
        printf("  MKW_TEX_BAKED_STATIC sample collisions (same shape and sample, other content): %llu of %zu textures\n",
               (unsigned long long)sample_collisions(0, 1), nsmp);
    uint64_t tn = 0, tt = 0, ta = 0, to = 0;
    for (int k = 0; k < K_N; k++) {
        printf("  %-36s %7llu textures, %9.1f M texels, ASTC %8.1f MiB -> %8.1f MiB", k_name[k], (unsigned long long)S.n[k],
               S.texels[k] / 1e6, S.astc_bytes[k] / 1048576.0, S.out_bytes[k] / 1048576.0);
        if (S.z_in[k]) printf(", zstd %.1f MiB (%.2fx)", S.z_out[k] / 1048576.0, (double)S.z_in[k] / (double)S.z_out[k]);
        printf("\n");
        tn += S.n[k], tt += S.texels[k], ta += S.astc_bytes[k], to += S.out_bytes[k];
    }
    printf("  %-36s %7llu textures, %9.1f M texels, ASTC %8.1f MiB -> %8.1f MiB; the UI's RGBA8 as BC7 would be %.1f MiB\n",
           "all", (unsigned long long)tn, tt / 1e6, ta / 1048576.0, to / 1048576.0, S.ui_texels_bc7 / 1048576.0);
    if (psnr && S.psnr_worst > 999)
        printf("  PSNR: no BC7 or BC1 texture (RGBA8 is the ASTC decode itself)\n");
    else if (psnr)
        printf("  PSNR: worst baked %.2f dB (the runtime's encoder %.2f dB there: %s); smallest gain over the runtime's "
               "encoder %.2f dB; %llu textures worse than it\n",
               S.psnr_worst, S.psnr_worst_gpu, S.worst, S.delta_worst, (unsigned long long)S.worse_than_gpu);
    return 0;
}
