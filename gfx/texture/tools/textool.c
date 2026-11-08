/* textool: checks nvtex against the game's own data. Reports numbers only; images go to a
 * scratch directory outside the repository when asked for (--out), never into it.
 *
 *   textool scan [--romfs DIR] [--step N] [--threads N] [--out DIR] [--quiet] [--all-levels]
 *       Walks the RomFS (.bntx, .bntx.zs, and SARC archives: .sarc.zs, UI .blarc.zs), checks every texture's
 *       level offsets and size against the layout model, unswizzles every level and layer,
 *       decodes ASTC (level 0 by default) and reports per-format counts and failures.
 *   textool sdkcheck [--work DIR]
 *       Re-derives the format table from the SDK's own table (sdk.img) and the game's nn::gfx ->
 *       NVN table (main.img) and compares every row with nvtex_info.
 *   textool astc-gpu [--romfs DIR] [--step N] [--random N]   (macOS)
 *       Decodes ASTC textures and random blocks with nvtex and with the Apple GPU (Metal) and
 *       compares them texel by texel.
 * Paths default to MKW_DUMP_DIR / MKW_WORK_DIR from the environment or config/local.env;
 * without them the dump-based commands exit 77 (skipped). */
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "nvtex.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zstd.h>

#ifndef NVTEX_SOURCE_DIR
#define NVTEX_SOURCE_DIR "."
#endif

int metal_astc_decode(const uint8_t *blocks, uint32_t w, uint32_t h, uint32_t bw, uint32_t bh, int srgb,
                      float *rgba, char *err, size_t errsz);

/* ---- small helpers ---- */

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "textool: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(2);
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = n > 0 ? malloc((size_t)n) : 0;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = 0; }
    fclose(f);
    *size = b ? (size_t)n : 0;
    return b;
}

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }

static int ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

/* KEY from the environment, else from config/local.env in the source tree or any parent
 * (worktrees live inside the main checkout). */
static const char *config(const char *key) {
    const char *e = getenv(key);
    if (e && *e) return e;
    static char val[PATH_MAX];
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", NVTEX_SOURCE_DIR);
    for (int up = 0; up < 8; up++) {
        char p[PATH_MAX + 32];
        snprintf(p, sizeof p, "%s/config/local.env", dir);
        FILE *f = fopen(p, "r");
        if (f) {
            char line[1024];
            size_t kl = strlen(key);
            while (fgets(line, sizeof line, f)) {
                if (strncmp(line, key, kl) == 0 && line[kl] == '=') {
                    char *v = line + kl + 1;
                    v[strcspn(v, "\r\n")] = 0;
                    if (*v == '"') { v++; v[strcspn(v, "\"")] = 0; }
                    snprintf(val, sizeof val, "%s", v);
                    fclose(f);
                    return val;
                }
            }
            fclose(f);
        }
        char *s = strrchr(dir, '/');
        if (!s || s == dir) break;
        *s = 0;
    }
    return 0;
}

/* ---- the game's nn::gfx ImageFormat -> NVN format table (main+0x299e18c, 98 pairs). BNTX
 * stores nn::gfx formats. `sdkcheck` compares this copy with main.img. ---- */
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
enum { NGFX = sizeof gfx2nvn / sizeof gfx2nvn[0] };

static uint32_t nvn_of_gfx(uint32_t g) {
    for (int i = 0; i < NGFX; i++)
        if (gfx2nvn[i][0] == g) return gfx2nvn[i][1];
    return 0;
}

/* ---- sdkcheck ---- */

static int cmd_sdkcheck(int argc, char **argv) {
    const char *work = config("MKW_WORK_DIR");
    for (int i = 0; i < argc; i++)
        if (!strcmp(argv[i], "--work") && i + 1 < argc) work = argv[++i];
    if (!work) { printf("sdkcheck: no MKW_WORK_DIR; skipped\n"); return 77; }
    char p[PATH_MAX];
    size_t ns, nm;
    snprintf(p, sizeof p, "%s/base/sdk.img", work);
    uint8_t *sdk = read_file(p, &ns);
    snprintf(p, sizeof p, "%s/base/main.img", work);
    uint8_t *mainimg = read_file(p, &nm);
    if (!sdk || !mainimg) { printf("sdkcheck: %s/base/{sdk,main}.img not found; skipped\n", work); return 77; }
    const size_t table = 0xd934b8, gfx = 0x299e18c;
    if (ns < table + 44 * NVTEX_FORMAT_COUNT || nm < gfx + 8 * NGFX) die("images too small");
    int bad = 0;
    for (uint32_t f = 1; f < NVTEX_FORMAT_COUNT; f++) {
        const uint8_t *e = sdk + table + 44 * f;
        uint32_t flags = u32(e), comp = u32(e + 8), comp2 = u32(e + 12), size = u32(e + 16), tic = u32(e + 36);
        const nvtex_format_info *i = nvtex_info(f);
        if (!i) { printf("format %u: missing\n", f); bad++; continue; }
        uint32_t bpb = size & 0xff, srgb = (size >> 16) & 1, integer = (size >> 8) & 1;
        uint32_t bw = (flags & 0x10) && (comp & 0xff) ? comp & 0xff : 1;
        uint32_t bh = (flags & 0x10) && ((comp >> 8) & 0xff) ? (comp >> 8) & 0xff : 1;
        uint32_t texture = (flags & 0x10) != 0, hw = texture || (tic & 0x7f) ? tic & 0x7f : 0;
        uint32_t bits[4] = {(comp >> 16) & 0xff, comp >> 24, comp2 & 0xff, (comp2 >> 8) & 0xff};
        int three = bits[0] && bits[0] % 8 == 0 && bits[1] == bits[0] && bits[2] == bits[0] && !bits[3] && bpb * 8 == 3 * bits[0];
        int depth = f >= 49 && f <= 54;
        char why[256] = "";
        if (bpb != i->bytes_per_block) strcat(why, " bytes");
        if (bw != i->block_w || bh != i->block_h) strcat(why, " block");
        if (srgb != !!(i->flags & NVTEX_F_SRGB)) strcat(why, " srgb");
        if (!depth && integer != !!(i->flags & NVTEX_F_INTEGER)) strcat(why, " integer");
        if (texture != !!(i->flags & NVTEX_F_TEXTURE)) strcat(why, " texture");
        if (hw != i->hw_format) strcat(why, " hw-format");
        if (three != !!(i->flags & NVTEX_F_RGB3)) strcat(why, " rgb3");
        if (*why) { printf("format %u (%s):%s\n", f, i->name, why); bad++; }
    }
    for (int k = 0; k < NGFX; k++) {
        uint32_t g = u32(mainimg + gfx + 8 * k), n = u32(mainimg + gfx + 8 * k + 4);
        if (g != gfx2nvn[k][0] || n != gfx2nvn[k][1]) { printf("gfx table entry %d: binary %04x -> %u\n", k, g, n); bad++; }
    }
    printf("sdkcheck: %u formats, %d gfx pairs, %d mismatches\n", NVTEX_FORMAT_COUNT - 1, NGFX, bad);
    free(sdk);
    free(mainimg);
    return bad != 0;
}

/* ---- containers ---- */

static uint8_t *zstd_decompress(const uint8_t *src, size_t n, size_t *out_size) {
    unsigned long long sz = ZSTD_getFrameContentSize(src, n);
    if (sz != ZSTD_CONTENTSIZE_ERROR && sz != ZSTD_CONTENTSIZE_UNKNOWN) {
        uint8_t *d = malloc(sz ? sz : 1);
        size_t r = ZSTD_decompress(d, sz, src, n);
        if (ZSTD_isError(r) || r != sz) { free(d); return 0; }
        *out_size = sz;
        return d;
    }
    /* streaming fallback */
    ZSTD_DStream *s = ZSTD_createDStream();
    size_t cap = n * 4 + 65536, len = 0;
    uint8_t *d = malloc(cap);
    ZSTD_inBuffer in = {src, n, 0};
    while (in.pos < in.size) {
        if (cap - len < 65536) d = realloc(d, cap *= 2);
        ZSTD_outBuffer out = {d + len, cap - len, 0};
        size_t r = ZSTD_decompressStream(s, &out, &in);
        len += out.pos;
        if (ZSTD_isError(r)) { free(d); ZSTD_freeDStream(s); return 0; }
        if (r == 0) break;
    }
    ZSTD_freeDStream(s);
    *out_size = len;
    return d;
}

/* ---- statistics ---- */

typedef struct {
    uint64_t textures, levels, layout_bad, size_bad, unswizzle_bad, astc_blocks, astc_errors, astc_zero, bytes;
} FmtStats;

typedef struct {
    pthread_mutex_t lock;
    FmtStats fmt[NVTEX_FORMAT_COUNT];
    uint64_t files, archives, bntx, textures, unknown_format, bad_files, bad_textures, packaged[16][16][16],
        types[16], sdk_choice_same, sdk_choice_diff;
    int quiet, all_levels;
    const char *out_dir;
    char first_errors[16][256];
    int nerr;
} Stats;

static void report(Stats *st, const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&st->lock);
    if (st->nerr < 16) snprintf(st->first_errors[st->nerr++], sizeof st->first_errors[0], "%s", buf);
    pthread_mutex_unlock(&st->lock);
}

static void write_pam(const char *dir, const char *name, uint32_t w, uint32_t h, const uint8_t *rgba) {
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s/%s.pam", dir, name);
    for (char *c = p + strlen(dir) + 1; *c; c++)
        if (*c == '/') *c = '_';
    FILE *f = fopen(p, "wb");
    if (!f) return;
    fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", w, h);
    fwrite(rgba, 4, (size_t)w * h, f);
    fclose(f);
}

/* One BNTX file in memory. */
static void scan_bntx(Stats *st, const char *name, const uint8_t *b, size_t n) {
    if (n < 0x40 || memcmp(b, "BNTX", 4)) { report(st, "%s: not BNTX", name); pthread_mutex_lock(&st->lock); st->bad_files++; pthread_mutex_unlock(&st->lock); return; }
    uint32_t count = u32(b + 0x24);
    uint64_t arr = u64(b + 0x28);
    FmtStats local[NVTEX_FORMAT_COUNT];
    memset(local, 0, sizeof local);
    uint64_t bad_tex = 0, unknown = 0, types[16] = {0}, same = 0, diff = 0;
    static uint64_t (*pk)[16][16];
    (void)pk;
    for (uint32_t t = 0; t < count; t++) {
        if (arr + 8 * (t + 1) > n) { bad_tex++; break; }
        uint64_t bo = u64(b + arr + 8 * t);
        if (bo + 0x90 > n || memcmp(b + bo, "BRTI", 4)) { bad_tex++; continue; }
        const uint8_t *r = b + bo;
        uint32_t levels = u16(r + 0x16), samples = u32(r + 0x18), gfmt = u32(r + 0x1c);
        uint32_t w = u32(r + 0x24), h = u32(r + 0x28), d = u32(r + 0x2c), layers = u32(r + 0x30);
        uint32_t layout = u32(r + 0x34), isz = u32(r + 0x50), ttype = u32(r + 0x5c);
        uint64_t ptrs = u64(r + 0x70);
        uint32_t f = nvn_of_gfx(gfmt);
        types[ttype & 15]++;
        if (!f || !nvtex_info(f)) { unknown++; report(st, "%s: texture %u: nn::gfx format %04x unknown", name, t, gfmt); continue; }
        const nvtex_format_info *fi = nvtex_info(f);
        FmtStats *fs = &local[f];
        fs->textures++;
        fs->levels += levels;
        fs->bytes += isz;
        if (ptrs + 8 * levels > n || !levels) { fs->layout_bad++; bad_tex++; continue; }
        uint64_t data = u64(b + ptrs);
        nvtex_desc desc = {.format = f, .width = w, .height = h, .depth = ttype == 2 ? d : 1,
                           .layers = layers ? layers : 1, .levels = levels, .samples = samples};
        nvtex_desc_set_packaged_layout(&desc, layout);
        pthread_mutex_lock(&st->lock);
        st->packaged[layout & 15][(layout >> 4) & 15][(layout >> 8) & 15]++;
        pthread_mutex_unlock(&st->lock);
        nvtex_desc pick = desc;
        nvtex_desc_pick_block_dims(&pick, ttype == 2 ? NVTEX_TARGET_3D : NVTEX_TARGET_2D);
        if (pick.block_h_log2 == desc.block_h_log2 && pick.block_d_log2 == desc.block_d_log2) same++; else diff++;
        int bad = 0;
        for (uint32_t L = 0; L < levels; L++) {
            nvtex_level lv;
            if (nvtex_level_info(&desc, L, &lv) || u64(b + ptrs + 8 * L) - data != lv.offset) { bad = 1; break; }
        }
        if (bad) { fs->layout_bad++; bad_tex++; report(st, "%s: texture %u (%s %ux%ux%u x%u, %u levels, layout %x): level offsets differ", name, t, fi->name, w, h, d, layers, levels, layout); continue; }
        if (nvtex_storage_size(&desc) != isz) {
            fs->size_bad++; bad_tex++;
            report(st, "%s: texture %u (%s %ux%u x%u): size 0x%x, model 0x%llx", name, t, fi->name, w, h, layers, isz, (unsigned long long)nvtex_storage_size(&desc));
            continue;
        }
        if (data + isz > n) { fs->size_bad++; bad_tex++; report(st, "%s: texture %u: data beyond the file", name, t); continue; }
        /* unswizzle every level and layer; decode ASTC */
        for (uint32_t layer = 0; layer < desc.layers; layer++)
            for (uint32_t L = 0; L < levels; L++) {
                uint64_t ls = nvtex_linear_size(&desc, L);
                uint8_t *lin = malloc(ls ? ls : 1);
                if (nvtex_unswizzle(&desc, L, layer, b + data, isz, lin, 0)) {
                    fs->unswizzle_bad++; bad = 1;
                } else if ((fi->flags & NVTEX_F_ASTC) && (L == 0 || st->all_levels)) {
                    nvtex_level lv;
                    nvtex_level_info(&desc, L, &lv);
                    uint8_t *rgba = malloc((size_t)lv.width * lv.height * 4);
                    for (uint32_t z = 0; z < lv.depth; z++) {
                        long e = nvtex_decode_astc(lin + (size_t)z * lv.row_bytes * lv.blocks_y, lv.width, lv.height,
                                                   fi->block_w, fi->block_h, !!(fi->flags & NVTEX_F_SRGB), rgba, 0);
                        fs->astc_blocks += (uint64_t)lv.blocks_x * lv.blocks_y;
                        if (e > 0) {
                            /* all-zero blocks (reserved block mode) are counted apart */
                            const uint8_t *q = lin + (size_t)z * lv.row_bytes * lv.blocks_y;
                            uint64_t zero = 0;
                            for (uint64_t k = 0; k < (uint64_t)lv.blocks_x * lv.blocks_y; k++) {
                                int nz = 0;
                                for (int j = 0; j < 16; j++) nz |= q[16 * k + j];
                                zero += !nz;
                            }
                            fs->astc_zero += zero;
                            fs->astc_errors += (uint64_t)e - zero;
                        }
                        if (st->out_dir && L == 0 && layer == 0 && z == 0) {
                            char nm[PATH_MAX];
                            snprintf(nm, sizeof nm, "%s.%u", name, t);
                            write_pam(st->out_dir, nm, lv.width, lv.height, rgba);
                        }
                    }
                    free(rgba);
                }
                free(lin);
            }
        if (bad) bad_tex++;
    }
    pthread_mutex_lock(&st->lock);
    st->bntx++;
    st->textures += count;
    st->bad_textures += bad_tex;
    st->unknown_format += unknown;
    st->sdk_choice_same += same;
    st->sdk_choice_diff += diff;
    for (int i = 0; i < 16; i++) st->types[i] += types[i];
    for (int f = 0; f < NVTEX_FORMAT_COUNT; f++) {
        FmtStats *a = &st->fmt[f], *l = &local[f];
        a->textures += l->textures; a->levels += l->levels; a->layout_bad += l->layout_bad; a->size_bad += l->size_bad;
        a->unswizzle_bad += l->unswizzle_bad; a->astc_blocks += l->astc_blocks; a->astc_errors += l->astc_errors;
        a->astc_zero += l->astc_zero;
        a->bytes += l->bytes;
    }
    pthread_mutex_unlock(&st->lock);
}

/* SARC archive: scan every BNTX inside (raw or zstd). */
static void scan_sarc(Stats *st, const char *name, const uint8_t *b, size_t n) {
    if (n < 0x20 || memcmp(b, "SARC", 4)) { report(st, "%s: not SARC", name); return; }
    uint32_t hs = u16(b + 4), data = u32(b + 0x0c);
    const uint8_t *fat = b + hs;
    if (hs + 12 > n || memcmp(fat, "SFAT", 4)) { report(st, "%s: no SFAT", name); return; }
    uint32_t nodes = u16(fat + 6);
    const uint8_t *node = fat + u16(fat + 4);
    const uint8_t *fnt = node + 16 * nodes;
    for (uint32_t i = 0; i < nodes; i++, node += 16) {
        uint32_t attr = u32(node + 4), s = u32(node + 8), e = u32(node + 12);
        if (data + e > n || s > e) continue;
        char inner[PATH_MAX];
        const char *nm = (attr & 0x01000000) && fnt + 8 + (attr & 0xffff) * 4 < b + n ? (const char *)fnt + 8 + (attr & 0xffff) * 4 : "?";
        snprintf(inner, sizeof inner, "%s/%s", name, nm);
        const uint8_t *p = b + data + s;
        size_t len = e - s;
        if (len >= 4 && !memcmp(p, "BNTX", 4)) scan_bntx(st, inner, p, len);
        else if (len >= 4 && u32(p) == 0xfd2fb528 && (ends_with(nm, ".bntx.zs"))) {
            size_t dn;
            uint8_t *dd = zstd_decompress(p, len, &dn);
            if (dd) scan_bntx(st, inner, dd, dn);
            free(dd);
        }
    }
}

static void scan_file(Stats *st, const char *path, const char *rel) {
    size_t n;
    uint8_t *b = read_file(path, &n);
    if (!b) { report(st, "%s: unreadable", rel); return; }
    uint8_t *d = b;
    size_t dn = n;
    if (ends_with(path, ".zs")) {
        d = zstd_decompress(b, n, &dn);
        if (!d) { report(st, "%s: zstd failed", rel); pthread_mutex_lock(&st->lock); st->bad_files++; pthread_mutex_unlock(&st->lock); free(b); return; }
    }
    pthread_mutex_lock(&st->lock);
    st->files++;
    pthread_mutex_unlock(&st->lock);
    if (ends_with(path, ".sarc.zs") || ends_with(path, ".sarc") || ends_with(path, ".blarc.zs")) {
        pthread_mutex_lock(&st->lock);
        st->archives++;
        pthread_mutex_unlock(&st->lock);
        scan_sarc(st, rel, d, dn);
    } else {
        scan_bntx(st, rel, d, dn);
    }
    if (d != b) free(d);
    free(b);
}

/* File list. */
typedef struct { char **v; size_t n, cap; } List;
static void list_add(List *l, const char *s) {
    if (l->n == l->cap) l->v = realloc(l->v, (l->cap = l->cap ? l->cap * 2 : 1024) * sizeof *l->v);
    l->v[l->n++] = strdup(s);
}
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void walk_dir(const char *root, const char *rel, List *l) {
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s%s%s", root, *rel ? "/" : "", rel);
    DIR *d = opendir(p);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char r[PATH_MAX];
        snprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        char full[PATH_MAX];
        snprintf(full, sizeof full, "%s/%s", root, r);
        struct stat sb;
        if (stat(full, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) walk_dir(root, r, l);
        else if (ends_with(r, ".bntx") || ends_with(r, ".bntx.zs") || ends_with(r, ".sarc.zs") || ends_with(r, ".blarc.zs")) list_add(l, r);
    }
    closedir(d);
}

typedef struct { Stats *st; List *files; const char *root; size_t step; size_t next; pthread_mutex_t lock; } Work;
static void *worker(void *arg) {
    Work *w = arg;
    for (;;) {
        pthread_mutex_lock(&w->lock);
        size_t i = w->next;
        w->next += w->step;
        pthread_mutex_unlock(&w->lock);
        if (i >= w->files->n) return 0;
        char p[PATH_MAX];
        snprintf(p, sizeof p, "%s/%s", w->root, w->files->v[i]);
        scan_file(w->st, p, w->files->v[i]);
    }
}

static const char *romfs_dir(int argc, char **argv, size_t *step) {
    static char buf[PATH_MAX];
    const char *romfs = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--romfs") && i + 1 < argc) romfs = argv[++i];
        else if (!strcmp(argv[i], "--step") && i + 1 < argc) *step = strtoul(argv[++i], 0, 0);
    }
    if (!*step) *step = 1;
    if (romfs) return romfs;
    const char *dump = config("MKW_DUMP_DIR");
    if (!dump) return 0;
    snprintf(buf, sizeof buf, "%s/base/romfs", dump);
    struct stat sb;
    return stat(buf, &sb) == 0 ? buf : 0;
}

/* Refuse output directories inside the repository (game-derived images must stay out of it). */
static void check_out_dir(const char *out) {
    char ro[PATH_MAX], rs[PATH_MAX];
    if (!realpath(out, ro)) die("--out %s: %s", out, strerror(errno));
    char src[PATH_MAX];
    snprintf(src, sizeof src, "%s", NVTEX_SOURCE_DIR);
    for (;;) { /* the enclosing checkout (a worktree sits inside the main one) */
        char git[PATH_MAX + 8];
        snprintf(git, sizeof git, "%s/.git", src);
        struct stat sb;
        char *s = strrchr(src, '/');
        if (stat(git, &sb) == 0 && S_ISDIR(sb.st_mode)) break;
        if (!s || s == src) break;
        *s = 0;
    }
    if (!realpath(src, rs)) return;
    size_t k = strlen(rs);
    if (strncmp(ro, rs, k) == 0 && (ro[k] == '/' || ro[k] == 0)) die("--out %s is inside the repository (%s): refused", ro, rs);
}

static int cmd_scan(int argc, char **argv) {
    size_t step = 0;
    int threads = 8;
    Stats *st = calloc(1, sizeof *st);
    pthread_mutex_init(&st->lock, 0);
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--threads") && i + 1 < argc) threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) st->out_dir = argv[++i];
        else if (!strcmp(argv[i], "--quiet")) st->quiet = 1;
        else if (!strcmp(argv[i], "--all-levels")) st->all_levels = 1;
    }
    const char *root = romfs_dir(argc, argv, &step);
    if (!root) { printf("scan: no RomFS (MKW_DUMP_DIR); skipped\n"); return 77; }
    if (st->out_dir) check_out_dir(st->out_dir);
    List files = {0};
    walk_dir(root, "", &files);
    qsort(files.v, files.n, sizeof *files.v, cmp_str);
    Work w = {st, &files, root, step, 0, PTHREAD_MUTEX_INITIALIZER};
    if (threads < 1) threads = 1;
    pthread_t th[64];
    if (threads > 64) threads = 64;
    for (int i = 0; i < threads; i++) pthread_create(&th[i], 0, worker, &w);
    for (int i = 0; i < threads; i++) pthread_join(th[i], 0);

    printf("scan: %zu candidate files, every %zu-th: %llu files read (%llu archives), %llu BNTX, %llu textures\n",
           files.n, step, (unsigned long long)st->files, (unsigned long long)st->archives, (unsigned long long)st->bntx,
           (unsigned long long)st->textures);
    printf("%-26s %4s %8s %8s %7s %5s %9s %12s %10s %10s\n", "format", "nvn", "textures", "levels", "layout", "size", "unswizzle", "astc blocks", "zero blks", "other err");
    uint64_t fails = st->bad_files + st->unknown_format;
    for (int f = 0; f < NVTEX_FORMAT_COUNT; f++) {
        FmtStats *a = &st->fmt[f];
        if (!a->textures) continue;
        printf("%-26s %4d %8llu %8llu %7llu %5llu %9llu %12llu %10llu %10llu\n", nvtex_info(f)->name, f, (unsigned long long)a->textures,
               (unsigned long long)a->levels, (unsigned long long)a->layout_bad, (unsigned long long)a->size_bad,
               (unsigned long long)a->unswizzle_bad, (unsigned long long)a->astc_blocks, (unsigned long long)a->astc_zero,
               (unsigned long long)a->astc_errors);
        fails += a->layout_bad + a->size_bad + a->unswizzle_bad;
    }
    printf("texture types (nn::gfx ImageDimension):");
    for (int i = 0; i < 16; i++) if (st->types[i]) printf(" %d:%llu", i, (unsigned long long)st->types[i]);
    printf("\npackaged layouts (block h, d, w log2):");
    for (int a = 0; a < 16; a++) for (int b2 = 0; b2 < 16; b2++) for (int c = 0; c < 16; c++)
        if (st->packaged[a][b2][c]) printf(" %d,%d,%d:%llu", a, b2, c, (unsigned long long)st->packaged[a][b2][c]);
    printf("\nSDK default block choice equals the file's: %llu, differs: %llu\n", (unsigned long long)st->sdk_choice_same,
           (unsigned long long)st->sdk_choice_diff);
    printf("unknown formats %llu, unreadable files %llu, failing textures %llu\n", (unsigned long long)st->unknown_format,
           (unsigned long long)st->bad_files, (unsigned long long)st->bad_textures);
    if (!st->quiet || fails)
        for (int i = 0; i < st->nerr; i++) printf("  %s\n", st->first_errors[i]);
    printf("scan: %s\n", fails ? "FAILURES" : "ok");
    return fails != 0;
}

/* ---- astc-gpu ---- */

#ifdef NVTEX_HAVE_METAL
typedef struct { uint64_t textures, texels, mismatch16, mismatch8, blocks, err_blocks, hdr_blocks, hdr_differ; double max_diff; } GpuStats;

static float srgb_to_linear(uint32_t c) {
    double v = c / 255.0;
    return (float)(v <= 0.04045 ? v / 12.92 : __builtin_pow((v + 0.055) / 1.055, 2.4));
}

/* Compare one level of ASTC blocks. srgb textures are decoded with the sRGB pixel format on the
 * GPU (linear floats out) and matched to the nearest 8-bit sRGB code. */
static int gpu_compare(const uint8_t *blocks, uint32_t w, uint32_t h, uint32_t bw, uint32_t bh, int srgb,
                       GpuStats *gs, const char *what, int *printed) {
    float *gpu = malloc((size_t)w * h * 16);
    char err[256];
    if (metal_astc_decode(blocks, w, h, bw, bh, srgb, gpu, err, sizeof err)) die("metal: %s", err);
    uint32_t nx = (w + bw - 1) / bw, ny = (h + bh - 1) / bh;
    uint16_t px[144 * 4];
    int bad = 0;
    static float lut[256];
    if (!lut[255]) for (int i = 0; i < 256; i++) lut[i] = srgb_to_linear((uint32_t)i);
    for (uint32_t by = 0; by < ny; by++)
        for (uint32_t bx = 0; bx < nx; bx++) {
            int rc = nvtex_decode_astc_block16(blocks + 16 * ((size_t)by * nx + bx), bw, bh, srgb, px);
            gs->blocks++;
            gs->err_blocks += rc == 1;
            if (rc == 2) { /* HDR in an LDR format: the M1 decodes it, the LDR profile gives the error colour */
                gs->hdr_blocks++;
                continue;
            }
            for (uint32_t y = 0; y < bh && by * bh + y < h; y++)
                for (uint32_t x = 0; x < bw && bx * bw + x < w; x++) {
                    const float *g = gpu + 4 * ((size_t)(by * bh + y) * w + bx * bw + x);
                    const uint16_t *m = px + 4 * (y * bw + x);
                    gs->texels++;
                    int m16 = 0, m8 = 0;
                    for (int c = 0; c < 4; c++) {
                        if (srgb && c < 3) {
                            uint32_t mine8 = m[c] >> 8;
                            double d = __builtin_fabs(g[c] - lut[mine8]);
                            if (d > gs->max_diff) gs->max_diff = d;
                            /* mine must be the code nearest to the GPU's value: no neighbour closer */
                            if ((mine8 > 0 && __builtin_fabs(g[c] - lut[mine8 - 1]) < d) ||
                                (mine8 < 255 && __builtin_fabs(g[c] - lut[mine8 + 1]) < d)) m8 = m16 = 1;
                        } else {
                            /* The M1 returns the top 12 bits of the specification's 16-bit
                             * result as UNORM12 (measured: v -> (v >> 4) / 4095). Bit-exact at
                             * that precision; the 8-bit count compares RGBA8 conversions. */
                            if (srgb) { /* sRGB alpha: the top 8 bits as UNORM8 */
                                if ((uint32_t)(g[c] * 255.0f + 0.5f) != (uint32_t)(m[c] >> 8)) m8 = m16 = 1;
                                continue;
                            }
                            uint32_t mine = m[c];
                            double gv = g[c] * 4095.0;
                            double d = __builtin_fabs(gv - (mine >> 4));
                            if (d / 4095.0 > gs->max_diff) gs->max_diff = d / 4095.0;
                            if ((uint32_t)(gv + 0.5) != mine >> 4) m16 = 1;
                            uint32_t g8 = (uint32_t)(g[c] * 255.0f + 0.5f), mine8 = (mine * 255u + 32767u) / 65535u;
                            if (g8 != mine8) m8 = 1;
                        }
                    }
                    gs->mismatch16 += (uint64_t)m16;
                    gs->mismatch8 += (uint64_t)m8;
                    if (m16 && (*printed)++ < 8) {
                        printf("  mismatch %s block (%u,%u) texel (%u,%u): mine %04x %04x %04x %04x gpu %.6f %.6f %.6f %.6f\n", what, bx, by, x, y,
                               m[0], m[1], m[2], m[3], g[0], g[1], g[2], g[3]);
                        const uint8_t *bb = blocks + 16 * ((size_t)by * nx + bx);
                        printf("    block");
                        for (int k = 0; k < 16; k++) printf(" %02x", bb[k]);
                        printf("\n");
                    }
                    bad |= m16;
                }
        }
    free(gpu);
    return bad;
}

static int cmd_astc_gpu(int argc, char **argv) {
    size_t step = 0;
    long nrandom = 20000;
    for (int i = 0; i < argc; i++)
        if (!strcmp(argv[i], "--random") && i + 1 < argc) nrandom = atol(argv[++i]);
    GpuStats rs = {0}, ts = {0};
    int printed = 0;
    /* random blocks: every block mode, partition, endpoint mode and error case the bits reach */
    static const uint8_t dims[14][2] = {{4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},{10,8},{10,10},{12,10},{12,12}};
    uint64_t x = 0x243f6a8885a308d3ull;
    for (int di = 0; di < 14; di++)
        for (int srgb = 0; srgb < 2; srgb++) {
            uint32_t bw = dims[di][0], bh = dims[di][1], nb = (uint32_t)(nrandom / 28) + 1, cols = 64;
            uint32_t rows = (nb + cols - 1) / cols;
            uint8_t *blk = malloc((size_t)cols * rows * 16);
            for (size_t k = 0; k < (size_t)cols * rows * 16; k++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; blk[k] = (uint8_t)(x >> 24); }
            char what[64];
            snprintf(what, sizeof what, "random %ux%u%s", bw, bh, srgb ? " srgb" : "");
            gpu_compare(blk, cols * bw, rows * bh, bw, bh, srgb, &rs, what, &printed);
            free(blk);
        }
    printf("astc-gpu random blocks: %llu blocks (%llu invalid, %llu HDR not compared), %llu texels, 12-bit mismatches %llu, RGBA8 differences %llu\n",
           (unsigned long long)rs.blocks, (unsigned long long)rs.err_blocks, (unsigned long long)rs.hdr_blocks, (unsigned long long)rs.texels,
           (unsigned long long)rs.mismatch16, (unsigned long long)rs.mismatch8);

    const char *root = romfs_dir(argc, argv, &step);
    if (root) {
        List files = {0};
        walk_dir(root, "Tex", &files);
        qsort(files.v, files.n, sizeof *files.v, cmp_str);
        for (size_t i = 0; i < files.n; i += step) {
            char p[PATH_MAX];
            snprintf(p, sizeof p, "%s/%s", root, files.v[i]);
            size_t n, dn;
            uint8_t *z = read_file(p, &n), *b = z ? zstd_decompress(z, n, &dn) : 0;
            free(z);
            if (!b || dn < 0x40 || memcmp(b, "BNTX", 4)) { free(b); continue; }
            for (uint32_t t = 0; t < u32(b + 0x24); t++) {
                const uint8_t *r = b + u64(b + u64(b + 0x28) + 8 * t);
                uint32_t f = nvn_of_gfx(u32(r + 0x1c));
                const nvtex_format_info *fi = nvtex_info(f);
                if (!fi || !(fi->flags & NVTEX_F_ASTC)) continue;
                nvtex_desc d = {.format = f, .width = u32(r + 0x24), .height = u32(r + 0x28), .depth = 1,
                                .layers = u32(r + 0x30), .levels = u16(r + 0x16)};
                nvtex_desc_set_packaged_layout(&d, u32(r + 0x34));
                uint64_t data = u64(b + u64(r + 0x70));
                uint32_t isz = u32(r + 0x50);
                if (data + isz > dn) continue;
                for (uint32_t L = 0; L < d.levels && L < 2; L++) {
                    nvtex_level lv;
                    nvtex_level_info(&d, L, &lv);
                    uint8_t *lin = malloc(nvtex_linear_size(&d, L));
                    if (!nvtex_unswizzle(&d, L, 0, b + data, isz, lin, 0))
                        gpu_compare(lin, lv.width, lv.height, fi->block_w, fi->block_h, !!(fi->flags & NVTEX_F_SRGB), &ts, fi->name, &printed);
                    free(lin);
                }
                ts.textures++;
            }
            free(b);
        }
        printf("astc-gpu game textures: %llu textures (levels 0-1), %llu blocks (%llu invalid, %llu HDR), %llu texels, 12-bit mismatches %llu, RGBA8 differences %llu\n",
               (unsigned long long)ts.textures, (unsigned long long)ts.blocks, (unsigned long long)ts.err_blocks, (unsigned long long)ts.hdr_blocks,
               (unsigned long long)ts.texels, (unsigned long long)ts.mismatch16, (unsigned long long)ts.mismatch8);
    } else {
        printf("astc-gpu: no RomFS; game textures skipped\n");
    }
    int bad = rs.mismatch16 || ts.mismatch16 || ts.hdr_blocks;
    printf("astc-gpu: %s\n", bad ? "MISMATCHES" : "ok");
    return bad;
}
#endif

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: textool scan|sdkcheck|astc-gpu [options] (see the source header)\n");
        return 2;
    }
    if (!strcmp(argv[1], "scan")) return cmd_scan(argc - 2, argv + 2);
    if (!strcmp(argv[1], "sdkcheck")) return cmd_sdkcheck(argc - 2, argv + 2);
#ifdef NVTEX_HAVE_METAL
    if (!strcmp(argv[1], "astc-gpu")) return cmd_astc_gpu(argc - 2, argv + 2);
#endif
    die("unknown command %s", argv[1]);
}
