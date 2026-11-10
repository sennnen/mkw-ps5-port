/* nvtex self-test: format table invariants, ASTC building blocks, block-linear layout
 * properties. Needs no game data. The library sources are included so that internal
 * functions can be tested. */
#include "../src/nvtex_astc.c"
#include "../src/nvtex_format.c"
#include "../src/nvtex_layout.c"

#include <stdio.h>
#include <stdlib.h>

static int fails;
#define EXPECT(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 16); }

static void test_formats(void) {
    int n = 0;
    for (uint32_t f = 0; f < NVTEX_FORMAT_COUNT + 2; f++) {
        const nvtex_format_info *i = nvtex_info(f);
        if (f == 0 || f >= NVTEX_FORMAT_COUNT) { EXPECT(!i, "format %u should be unknown", f); continue; }
        EXPECT(i, "format %u missing", f);
        if (!i) continue;
        n++;
        EXPECT(i->nvn == f, "format %u has nvn %u", f, i->nvn);
        EXPECT(i->bytes_per_block > 0 && i->block_w > 0 && i->block_h > 0, "format %u sizes", f);
        EXPECT(((i->flags & NVTEX_F_COMPRESSED) != 0) == (i->block_w > 1), "format %u compressed flag", f);
        if (i->flags & NVTEX_F_ASTC) EXPECT(i->bytes_per_block == 16, "astc %u", f);
        uint32_t vk;
        nvtex_conversion c = nvtex_upload_plan(f, NVTEX_HOST_PS5, &vk);
        EXPECT(!(vk >= 157 && vk <= 184), "PS5 plan for %u uses ASTC", f);
        if (i->flags & NVTEX_F_ASTC) EXPECT(c == NVTEX_CONV_ASTC_RGBA8 && (vk == 37 || vk == 43), "astc plan %u", f);
        if (i->vk_format == 0) EXPECT(c == NVTEX_CONV_UNSUPPORTED, "plan for %u without vk", f);
    }
    EXPECT(n == 162, "%d formats", n);
    EXPECT(nvtex_info(37)->vk_format == 37 && nvtex_info(63)->vk_format == 122, "runtime-seen formats");
    uint8_t rgb[6] = {1, 2, 3, 4, 5, 6}, rgba[8];
    nvtex_pad_rgba(rgb, rgba, 2, 1, 0xff);
    EXPECT(rgba[3] == 0xff && rgba[4] == 4 && rgba[7] == 0xff, "pad");
}

static void test_ise(void) {
    /* every trit 5-tuple and quint 3-tuple is reachable, all values in range */
    static uint8_t seen[243], seenq[125];
    for (uint32_t T = 0; T < 256; T++) {
        uint32_t t[5];
        trit_decode(T, t);
        int ok = 1, idx = 0;
        for (int k = 4; k >= 0; k--) { ok &= t[k] < 3; idx = idx * 3 + (int)t[k]; }
        EXPECT(ok, "trit %u out of range", T);
        if (ok) seen[idx] = 1;
    }
    for (uint32_t Q = 0; Q < 128; Q++) {
        uint32_t q[3];
        quint_decode(Q, q);
        int ok = q[0] < 5 && q[1] < 5 && q[2] < 5;
        EXPECT(ok, "quint %u out of range", Q);
        if (ok) seenq[q[2] * 25 + q[1] * 5 + q[0]] = 1;
    }
    int nt = 0, nq = 0;
    for (int i = 0; i < 243; i++) nt += seen[i];
    for (int i = 0; i < 125; i++) nq += seenq[i];
    EXPECT(nt == 243 && nq == 125, "trits %d/243 quints %d/125", nt, nq);

    /* Unquantised colour values: distinct, spanning 0..255, close to evenly spaced. */
    for (int ri = R_6; ri <= R_256; ri++) {
        Range r = ranges[ri];
        uint32_t size = (r.trits ? 3 : r.quints ? 5 : 1) << r.bits;
        uint8_t hit[256] = {0};
        uint32_t lo = 255, hi = 0, distinct = 0;
        for (uint32_t tq = 0; tq < (r.trits ? 3u : r.quints ? 5u : 1u); tq++)
            for (uint32_t m = 0; m < (1u << r.bits); m++) {
                IseVal v = {(uint16_t)m, (uint16_t)tq};
                uint32_t u = unq_color(r, v);
                if (u < lo) lo = u;
                if (u > hi) hi = u;
                if (!hit[u]) { hit[u] = 1; distinct++; }
            }
        EXPECT(lo == 0 && hi == 255 && distinct == size, "colour range %u: %u..%u, %u distinct", size, lo, hi, distinct);
        uint32_t k = 0;
        for (uint32_t u = 0; u < 256; u++)
            if (hit[u]) {
                int ideal = (int)((k * 255 + (size - 1) / 2) / (size - 1));
                EXPECT(abs((int)u - ideal) <= 3, "colour range %u: value %u at %u (ideal %d)", size, k, u, ideal);
                k++;
            }
    }
    for (int ri = 0; ri <= 11; ri++) { /* weight ranges 2..32 */
        Range r = ranges[ri];
        uint32_t size = (r.trits ? 3 : r.quints ? 5 : 1) << r.bits;
        uint8_t hit[65] = {0};
        uint32_t distinct = 0, hi = 0;
        for (uint32_t tq = 0; tq < (r.trits ? 3u : r.quints ? 5u : 1u); tq++)
            for (uint32_t m = 0; m < (1u << r.bits); m++) {
                IseVal v = {(uint16_t)m, (uint16_t)tq};
                uint32_t u = unq_weight(r, v);
                EXPECT(u <= 64, "weight %u", u);
                if (u <= 64 && !hit[u]) { hit[u] = 1; distinct++; }
                if (u > hi) hi = u;
            }
        EXPECT(hit[0] && hi == 64 && distinct == size, "weight range %u: max %u, %u distinct", size, hi, distinct);
    }
}

static void test_astc_blocks(void) {
    uint16_t px[144 * 4];
    /* void extent, LDR, all-ones extent, colour (0x1234, 0x5678, 0x9abc, 0xdef0) */
    uint8_t ve[16] = {0xfc, 0xfd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x34, 0x12, 0x78, 0x56, 0xbc, 0x9a, 0xf0, 0xde};
    EXPECT(nvtex_decode_astc_block16(ve, 8, 8, 0, px) == 0, "void extent ok");
    EXPECT(px[0] == 0x1234 && px[1] == 0x5678 && px[2] == 0x9abc && px[3] == 0xdef0 && px[63 * 4 + 3] == 0xdef0, "void extent colour");
    uint8_t ve_hdr[16];
    memcpy(ve_hdr, ve, 16);
    ve_hdr[1] |= 0x02; /* bit 9: HDR */
    EXPECT(nvtex_decode_astc_block16(ve_hdr, 4, 4, 0, px) == 2 && px[0] == 0xffff && px[1] == 0, "hdr void extent = error");
    uint8_t zero[16] = {0};
    EXPECT(nvtex_decode_astc_block16(zero, 4, 4, 0, px) == 1, "reserved block mode = error");
    /* random blocks never crash and give the error colour or a result */
    for (int i = 0; i < 200000; i++) {
        uint8_t b[16];
        for (int k = 0; k < 16; k++) b[k] = (uint8_t)rnd();
        static const uint8_t dims[14][2] = {{4,4},{5,4},{5,5},{6,5},{6,6},{8,5},{8,6},{8,8},{10,5},{10,6},{10,8},{10,10},{12,10},{12,12}};
        nvtex_decode_astc_block16(b, dims[i % 14][0], dims[i % 14][1], i & 1, px);
    }
}

static void test_layout(void) {
    /* GOB swizzle is a permutation of 0..511 */
    uint8_t hit[512] = {0};
    for (uint32_t y = 0; y < 8; y++)
        for (uint32_t x = 0; x < 64; x++) hit[gob_offset(x, y)]++;
    int perm = 1;
    for (int i = 0; i < 512; i++) perm &= hit[i] == 1;
    EXPECT(perm, "gob swizzle is not a permutation");
    EXPECT(gob_offset(16, 0) == 64 && gob_offset(0, 1) == 16 && gob_offset(32, 0) == 256 && gob_offset(0, 2) == 32 && gob_offset(0, 4) == 128, "gob");

    /* A 2D level-0 regression: 812x517 ASTC 8x8, 10 levels, block height 1 GOB (offsets as in
     * the game's texture files for that shape). */
    nvtex_desc d = {.format = 128, .width = 812, .height = 517, .depth = 1, .layers = 1, .levels = 10};
    static const uint64_t want[10] = {0, 0x1d400, 0x25600, 0x28000, 0x28800, 0x28c00, 0x28e00, 0x29000, 0x29200, 0x29400};
    for (uint32_t L = 0; L < 10; L++) {
        nvtex_level lv;
        EXPECT(nvtex_level_info(&d, L, &lv) == 0 && lv.offset == want[L], "level %u offset 0x%llx", L, (unsigned long long)lv.offset);
    }
    EXPECT(nvtex_storage_size(&d) == 0x29600, "storage 0x%llx", (unsigned long long)nvtex_storage_size(&d));
    /* array layers are aligned to a level-0 block: 64x64 ASTC 6x6, 7 levels, 3 layers, bh 2 GOBs */
    nvtex_desc a = {.format = 125, .width = 64, .height = 64, .depth = 1, .layers = 3, .levels = 7, .block_h_log2 = 1};
    EXPECT(nvtex_layer_size(&a) == 0x1a00 && nvtex_storage_size(&a) == 0x5400, "array 0x%llx 0x%llx",
           (unsigned long long)nvtex_layer_size(&a), (unsigned long long)nvtex_storage_size(&a));

    /* SDK block choice */
    nvtex_desc p = {.format = 37, .width = 1920, .height = 1080, .levels = 1};
    nvtex_desc_pick_block_dims(&p, NVTEX_TARGET_2D);
    EXPECT(p.block_h_log2 == 4 && p.block_w_log2 == 0 && p.block_d_log2 == 0, "pick 1080p");
    p.height = 20; nvtex_desc_pick_block_dims(&p, NVTEX_TARGET_2D);
    EXPECT(p.block_h_log2 == 1, "pick h=20: %u", p.block_h_log2); /* 1.5 x 20 = 30: 2 GOBs */
    p.height = 64; p.depth = 16; nvtex_desc_pick_block_dims(&p, NVTEX_TARGET_3D);
    EXPECT(p.block_h_log2 == 0 && p.block_d_log2 == 4, "pick 3D");

    /* Sparse tile choice: the SDK's answers for the game's own sparse textures (logged from
     * nvnTextureBuilderGetSparseTileLayout and nvnTextureBuilderGetStorageSize, D-051):
     * format, width, height, layers, levels -> tiled levels, tile width, tile height, block
     * (w, h) log2, layer stride, storage size. */
    static const struct { uint32_t fmt, w, h, layers, levels, tiled, tw, th, bw, bh; uint64_t stride, size; } sp[] = {
        {142, 8192, 8192, 68, 12, 5, 512, 512, 4, 3, 22413312, 1524105216},   /* RGBA_ASTC_8x8_SRGB array */
        {80, 8192, 8192, 68, 12, 6, 256, 256, 4, 3, 89522176, 6087507968ull}, /* BPTC_UFLOAT array */
        {38, 6144, 6144, 2, 4, 4, 128, 128, 3, 4, 200540160, 401080320},      /* RGBA8SN array */
        {50, 512, 512, 101, 4, 2, 256, 128, 3, 4, 720896, 72810496},          /* DEPTH16 array */
        {50, 256, 256, 401, 3, 1, 256, 128, 3, 4, 196608, 78839808},
        {18, 8192, 8192, 1, 5, 5, 128, 128, 3, 4, 357564416, 357564416},      /* RG16 */
        {73, 512, 512, 1, 10, 1, 512, 256, 4, 3, 196608, 177152},             /* RGTC1 (storage: the layout's bytes, not rounded) */
        {6, 512, 512, 1, 10, 2, 256, 128, 3, 4, 720896, 701440},              /* R16 */
        {18, 512, 512, 1, 10, 3, 128, 128, 3, 4, 1441792, 1399808},
    };
    for (size_t i = 0; i < sizeof sp / sizeof sp[0]; i++) {
        nvtex_desc q = {.format = sp[i].fmt, .width = sp[i].w, .height = sp[i].h, .depth = 1, .layers = sp[i].layers, .levels = sp[i].levels};
        nvtex_sparse_layout tl;
        uint32_t n = nvtex_desc_pick_sparse(&q, sp[i].layers > 1 ? NVTEX_TARGET_2D_ARRAY : NVTEX_TARGET_2D, &tl);
        EXPECT(n == sp[i].tiled && tl.tiled_levels == n && tl.tile_w == sp[i].tw && tl.tile_h == sp[i].th && tl.tile_d == 1, "sparse %zu: %u tiled, %ux%u",
               i, n, tl.tile_w, tl.tile_h);
        EXPECT(q.block_w_log2 == sp[i].bw && q.block_h_log2 == sp[i].bh && q.block_d_log2 == 0, "sparse %zu: block %u %u", i, q.block_w_log2, q.block_h_log2);
        EXPECT(nvtex_layer_stride(&q) == sp[i].stride, "sparse %zu: stride %llu", i, (unsigned long long)nvtex_layer_stride(&q));
        uint64_t size = sp[i].layers > 1 ? nvtex_layer_stride(&q) * sp[i].layers : nvtex_layer_size(&q);
        EXPECT(size == sp[i].size, "sparse %zu: size %llu", i, (unsigned long long)size);
        nvtex_level lv;  /* every tiled level is whole 64 KiB tiles, and the tail starts on a tile boundary */
        for (uint32_t L = 0; L < n; L++) EXPECT(nvtex_level_info(&q, L, &lv) == 0 && lv.offset % 65536 == 0 && lv.size % 65536 == 0, "sparse %zu: level %u", i, L);
    }
    nvtex_desc nq = {.format = 142, .width = 256, .height = 256, .depth = 1, .layers = 1, .levels = 9, .block_h_log2 = 2};
    EXPECT(nvtex_desc_pick_sparse(&nq, NVTEX_TARGET_2D, 0) == 0 && nq.block_h_log2 == 2, "sparse: no tiled level leaves the description alone");
    /* A tile is a 64 KiB page: page k of a tiled level, unswizzled as a one-block texture of the
     * tile's size, is the rectangle at tile (k % tiles per row, k / tiles per row) of the level
     * (how runtime/nvn_sparse.c reads tiles). Two layers, a width that is not a whole number of
     * tiles; formats of 4, 2 and 16 (ASTC 8x8) bytes per element. */
    static const struct { uint32_t fmt, w, h, levels; } tt[] = {{18, 640, 512, 4}, {6, 512, 384, 3}, {142, 2048, 1536, 4}};
    for (size_t i = 0; i < sizeof tt / sizeof tt[0]; i++) {
        nvtex_desc q = {.format = tt[i].fmt, .width = tt[i].w, .height = tt[i].h, .depth = 1, .layers = 2, .levels = tt[i].levels};
        nvtex_sparse_layout tl;
        uint32_t n = nvtex_desc_pick_sparse(&q, NVTEX_TARGET_2D_ARRAY, &tl);
        const nvtex_format_info *f = nvtex_info(q.format);
        size_t total = (size_t)nvtex_storage_size(&q);
        uint8_t *store = malloc(total), *lin = malloc(total), *tile = malloc(1u << 20);
        EXPECT(n >= 2 && store && lin && tile, "sparse tiles %zu: %u tiled levels", i, n);
        nvtex_desc td = q;
        td.width = tl.tile_w; td.height = tl.tile_h; td.layers = 1; td.levels = 1;
        EXPECT(nvtex_storage_size(&td) == 65536, "sparse tiles %zu: a tile is %llu bytes", i, (unsigned long long)nvtex_storage_size(&td));
        for (uint32_t layer = 0; layer < 2 && n >= 2; layer++)
            for (uint32_t L = 0; L < n; L++) {
                nvtex_level lv;
                nvtex_level_info(&q, L, &lv);
                for (size_t k = 0; k < (size_t)lv.row_bytes * lv.blocks_y; k++) lin[k] = (uint8_t)rnd();
                EXPECT(nvtex_swizzle(&q, L, layer, lin, 0, store, total) == 0, "sparse tiles %zu: swizzle", i);
                uint32_t per_row = lv.gobs_x >> q.block_w_log2, bad = 0, tiles = (uint32_t)(lv.size / 65536);
                uint32_t tw = tl.tile_w / f->block_w, th = tl.tile_h / f->block_h;  /* a tile in elements */
                for (uint32_t k = 0; k < tiles; k++) {
                    const uint8_t *page = store + layer * nvtex_layer_stride(&q) + lv.offset + (size_t)k * 65536;
                    if (nvtex_unswizzle(&td, 0, 0, page, 65536, tile, 0)) { bad++; continue; }
                    uint32_t x0 = (k % per_row) * tw, y0 = (k / per_row) * th;
                    for (uint32_t y = 0; y < th && y0 + y < lv.blocks_y; y++)
                        for (uint32_t x = 0; x < tw && x0 + x < lv.blocks_x; x++)
                            if (memcmp(tile + ((size_t)y * tw + x) * f->bytes_per_block, lin + ((size_t)(y0 + y) * lv.blocks_x + x0 + x) * f->bytes_per_block,
                                       f->bytes_per_block))
                                bad++;
                }
                EXPECT(!bad && tiles >= 1, "sparse tiles %zu: layer %u level %u: %u elements differ", i, layer, L, bad);
            }
        free(store); free(lin); free(tile);
    }

    /* Random descriptions: offsets inside a level are distinct and in range; swizzle and
     * unswizzle invert each other; levels and layers do not overlap. */
    static const uint32_t fmts[] = {1, 13, 37, 41, 46, 25, 34, 65, 77, 121, 125, 128, 134, 63, 54};
    for (int it = 0; it < 300; it++) {
        nvtex_desc r = {0};
        r.format = fmts[rnd() % (sizeof fmts / sizeof fmts[0])];
        r.width = 1 + rnd() % (it < 150 ? 70 : 300);
        r.height = 1 + rnd() % (it < 150 ? 70 : 300);
        r.depth = (it % 5 == 0) ? 1 + rnd() % 9 : 1;
        r.layers = (it % 3 == 0) ? 1 + rnd() % 3 : 1;
        r.levels = 1 + rnd() % 6;
        r.block_h_log2 = rnd() % 6;
        r.block_d_log2 = r.depth > 1 ? rnd() % 4 : 0;
        r.block_w_log2 = (it % 7 == 0) ? rnd() % 3 : 0;
        if (it % 11 == 0) { r.block_w_log2 = r.block_h_log2 = r.block_d_log2 = 0; r.pitch = 0; }
        uint64_t total = nvtex_storage_size(&r);
        EXPECT(total > 0, "size");
        if (!total || total > (64u << 20)) continue;
        uint8_t *tex = calloc(1, total), *owner = calloc(1, total);
        const nvtex_format_info *fi = nvtex_info(r.format);
        for (uint32_t layer = 0; layer < r.layers; layer++)
            for (uint32_t L = 0; L < r.levels; L++) {
                nvtex_level lv;
                nvtex_level_info(&r, L, &lv);
                uint64_t base = layer * nvtex_layer_stride(&r) + lv.offset;
                EXPECT(base + lv.size <= total, "level beyond storage");
                for (uint32_t z = 0; z < lv.depth; z++)
                    for (uint32_t y = 0; y < lv.blocks_y; y++)
                        for (uint32_t x = 0; x < lv.row_bytes; x++) {
                            uint64_t o = base + bl_offset(&lv, x, y, z);
                            if (o >= base + lv.size) { EXPECT(0, "offset outside level (fmt %u %ux%u L%u)", r.format, r.width, r.height, L); goto next; }
                            if (owner[o]) { EXPECT(0, "offset used twice (fmt %u %ux%ux%u bh%u bw%u bd%u L%u)", r.format, r.width, r.height, r.depth, r.block_h_log2, r.block_w_log2, r.block_d_log2, L); goto next; }
                            owner[o] = 1;
                        }
                uint64_t ls = nvtex_linear_size(&r, L);
                uint8_t *lin = malloc(ls), *back = malloc(ls);
                for (uint64_t i = 0; i < ls; i++) lin[i] = (uint8_t)rnd();
                EXPECT(nvtex_swizzle(&r, L, layer, lin, 0, tex, total) == 0, "swizzle");
                EXPECT(nvtex_unswizzle(&r, L, layer, tex, total, back, 0) == 0, "unswizzle");
                EXPECT(memcmp(lin, back, ls) == 0, "round trip fmt %u %ux%u L%u", r.format, r.width, r.height, L);
                EXPECT(nvtex_unswizzle(&r, L, layer, tex, total - 1 < base + lv.size ? total - 1 : total, back, 0) ==
                       (total - 1 < base + lv.size ? -1 : 0), "bounds");
                free(lin);
                free(back);
                (void)fi;
            }
    next:
        free(tex);
        free(owner);
    }
    /* pitch-linear */
    nvtex_desc pl = {.format = 37, .width = 10, .height = 3, .levels = 1, .pitch = 64};
    uint8_t src[192], out[120];
    for (int i = 0; i < 192; i++) src[i] = (uint8_t)i;
    EXPECT(nvtex_unswizzle(&pl, 0, 0, src, sizeof src, out, 0) == 0 && out[40] == 64 && out[119] == 167, "pitch");
}

int main(void) {
    test_formats();
    test_ise();
    test_astc_blocks();
    test_layout();
    printf("nvtex selftest: %d failures\n", fails);
    return fails != 0;
}
