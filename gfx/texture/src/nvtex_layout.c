/* NVIDIA block-linear layout as the NVN 2 SDK uses it. Rules (docs/TEXTURES.md):
 *  - a GOB is 64 bytes x 8 rows = 512 bytes, with a fixed swizzle inside (gob_offset);
 *  - GOBs form blocks of 2^bw x 2^bh x 2^bd GOBs; inside a block GOBs go down first, then across,
 *    then back in depth; blocks go across the row, then down, then back;
 *  - per level the block dimensions shrink while the level fits in half the block (height
 *    reduction verified on every BNTX in the RomFS; width and depth reduction by analogy);
 *  - levels follow each other within a layer; layers are a level-0 block apart (aligned).
 * The width and depth parts (bw, bd > 0) are not verified against data that distinguishes them. */
#include "nvtex.h"

#include <string.h>

static uint32_t max1(uint32_t v) { return v ? v : 1; }
static uint32_t cdiv(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

/* Sample grids: the SDK multiplies width and height by these (sdk+0x59c1b0, 0x59c1e4). */
static uint32_t ms_w(uint32_t s) { return s == 2 || s == 4 ? 2 : s == 8 || s == 16 ? 4 : 1; }
static uint32_t ms_h(uint32_t s) { return s == 4 || s == 8 ? 2 : s == 16 ? 4 : 1; }

void nvtex_desc_set_packaged_layout(nvtex_desc *d, uint32_t layout) {
    d->block_h_log2 = layout & 15;
    d->block_d_log2 = (layout >> 4) & 15;
    d->block_w_log2 = (layout >> 8) & 15;
}

void nvtex_desc_pick_block_dims(nvtex_desc *d, uint32_t target) {
    const nvtex_format_info *f = nvtex_info(d->format);
    uint32_t bh = f ? f->block_h : 1;
    uint32_t rows = cdiv(max1(d->height) * ms_h(d->samples), bh);
    uint32_t dep = target == NVTEX_TARGET_3D ? max1(d->depth) : 1;
    d->block_w_log2 = 0;
    d->block_h_log2 = 0;
    d->block_d_log2 = 0;
    if (target == NVTEX_TARGET_3D) {
        uint32_t t = dep + dep / 2;
        d->block_d_log2 = t > 15 ? 4 : t > 7 ? 3 : t > 3 ? 2 : t > 1 ? 1 : 0;
    } else {
        uint32_t t = rows + rows / 2;
        d->block_h_log2 = t >= 128 ? 4 : t > 63 ? 3 : t > 31 ? 2 : t > 15 ? 1 : 0;
    }
}

uint32_t nvtex_desc_pick_sparse(nvtex_desc *d, uint32_t target, nvtex_sparse_layout *out) {
    const nvtex_format_info *f = nvtex_info(d->format);
    nvtex_sparse_layout z = {0, 0, 0, 0};
    if (out) *out = z;
    if (!f || f->bytes_per_block == 12 || target == NVTEX_TARGET_1D || target == NVTEX_TARGET_1D_ARRAY || target >= NVTEX_TARGET_BUFFER) return 0;
    uint32_t bpp = f->bytes_per_block, bw, bh, bd = 0;
    if (target == NVTEX_TARGET_3D) {
        if (bpp == 16 || bpp == 8) { bw = 2; bh = 1; bd = 4; }
        else if (bpp == 4) { bw = 1; bh = 2; bd = 4; }
        else { bw = 0; bh = 2; bd = 5; }
    } else if (bpp >= 2 && bpp <= 16 && !(bpp & 1)) {
        /* One byte per even element size 2..16 (the constants at sdk+0x59c364 and 0x59c368). */
        static const uint8_t w_log2[8] = {3, 3, 2, 4, 2, 2, 2, 4}, h_log2[8] = {4, 4, 5, 3, 5, 5, 5, 3};
        bw = w_log2[(bpp - 2) / 2];
        bh = h_log2[(bpp - 2) / 2];
    } else { bw = 2; bh = 5; }
    z.tile_w = (64 / bpp) << bw;
    z.tile_h = 8u << bh;
    z.tile_d = 1u << bd;
    if (d->samples >= 2) { z.tile_w /= ms_w(d->samples); z.tile_h /= ms_h(d->samples); }  /* the SDK's width divisor is a table not read here */
    if (f->block_w >= 2) { z.tile_w *= f->block_w; z.tile_h *= f->block_h; }
    uint32_t w = d->width, h = d->height, dep = target == NVTEX_TARGET_3D ? max1(d->depth) : z.tile_d;
    while (z.tiled_levels < d->levels && w >= z.tile_w && h >= z.tile_h && dep >= z.tile_d) {
        z.tiled_levels++;
        w >>= 1;
        h >>= 1;
        if (target == NVTEX_TARGET_3D) dep >>= 1;
    }
    if (!z.tiled_levels) return 0;
    d->block_w_log2 = (uint8_t)bw;
    d->block_h_log2 = (uint8_t)bh;
    d->block_d_log2 = (uint8_t)bd;
    if (out) *out = z;
    return z.tiled_levels;
}

/* Level geometry without its offset. */
static int level_shape(const nvtex_desc *d, const nvtex_format_info *f, uint32_t L, nvtex_level *o) {
    memset(o, 0, sizeof *o);
    uint32_t w = max1(d->width) * ms_w(d->samples), h = max1(d->height) * ms_h(d->samples);
    o->width = max1(w >> L);
    o->height = max1(h >> L);
    o->depth = max1(max1(d->depth) >> L);
    o->blocks_x = cdiv(o->width, f->block_w);
    o->blocks_y = cdiv(o->height, f->block_h);
    o->row_bytes = o->blocks_x * f->bytes_per_block;
    if (d->pitch) {
        if (d->pitch < o->row_bytes && L == 0) return -1;
        o->size = (uint64_t)d->pitch * o->blocks_y * o->depth;
        return 0;
    }
    uint32_t gx = cdiv(o->row_bytes, 64), gy = cdiv(o->blocks_y, 8);
    uint32_t bw = d->block_w_log2, bh = d->block_h_log2, bd = d->block_d_log2;
    while (bw > 0 && gx <= (1u << (bw - 1))) bw--;
    while (bh > 0 && gy <= (1u << (bh - 1))) bh--;
    while (bd > 0 && o->depth <= (1u << (bd - 1))) bd--;
    o->block_w_log2 = (uint8_t)bw;
    o->block_h_log2 = (uint8_t)bh;
    o->block_d_log2 = (uint8_t)bd;
    o->gobs_x = ((gx + (1u << bw) - 1) >> bw) << bw;
    uint64_t rows = (uint64_t)(((gy + (1u << bh) - 1) >> bh) << bh) * 8;
    uint64_t slices = ((o->depth + (1u << bd) - 1) >> bd) << bd;
    o->size = (uint64_t)o->gobs_x * 64 * rows * slices;
    return 0;
}

static const nvtex_format_info *check(const nvtex_desc *d) {
    const nvtex_format_info *f = nvtex_info(d->format);
    if (!f || !d->width || !d->height || !d->levels || d->levels > 32) return 0;
    if (d->block_w_log2 > 5 || d->block_h_log2 > 5 || d->block_d_log2 > 5) return 0;
    return f;
}

int nvtex_level_info(const nvtex_desc *d, uint32_t level, nvtex_level *out) {
    const nvtex_format_info *f = check(d);
    if (!f || level >= d->levels) return -1;
    uint64_t off = 0;
    nvtex_level lv;
    for (uint32_t L = 0; L <= level; L++) {
        if (level_shape(d, f, L, &lv)) return -1;
        lv.offset = off;
        off += lv.size;
    }
    *out = lv;
    return 0;
}

uint64_t nvtex_layer_size(const nvtex_desc *d) {
    nvtex_level lv;
    if (nvtex_level_info(d, d->levels - 1, &lv)) return 0;
    return lv.offset + lv.size;
}

uint64_t nvtex_layer_stride(const nvtex_desc *d) {
    uint64_t s = nvtex_layer_size(d);
    nvtex_level l0;
    if (!s || d->pitch || nvtex_level_info(d, 0, &l0)) return s;
    uint64_t a = 512ull << (l0.block_w_log2 + l0.block_h_log2 + l0.block_d_log2);
    return (s + a - 1) / a * a;
}

uint64_t nvtex_storage_size(const nvtex_desc *d) {
    uint32_t layers = max1(d->layers);
    if (layers == 1) return nvtex_layer_size(d);
    return nvtex_layer_stride(d) * layers;
}

uint64_t nvtex_linear_size(const nvtex_desc *d, uint32_t level) {
    nvtex_level lv;
    if (nvtex_level_info(d, level, &lv)) return 0;
    return (uint64_t)lv.row_bytes * lv.blocks_y * lv.depth;
}

/* Offset of byte (x, y) inside a GOB (x < 64, y < 8): 16-byte runs, two rows of them per 64 bytes,
 * four such pairs per 32-byte half, two halves. */
/* Inside a GOB, 16-byte units are placed by the bits (from the lowest): y bit 0, y bit 1, x/16 bit 0,
 * y bit 2, x/32. This differs from the Tegra X1 (Maxwell) GOB, where x/16 and y bit 1 are the other
 * way round. Established from the game's textures (2026-11-08): of the 120 orders of these five
 * bits, this one gives by far the smoothest images on uncompressed BNTX textures (R16 shadow maps:
 * mean neighbour difference 462 and 160, against 1,180 and 349 for the Maxwell order), and ASTC
 * icons decode cleanly with it and are visibly scrambled with the Maxwell order (TEXTURES.md). */
static uint32_t gob_offset(uint32_t x, uint32_t y) {
    return ((x >> 5) << 8) | (((y >> 2) & 1) << 7) | (((x >> 4) & 1) << 6) | (((y >> 1) & 1) << 5) | ((y & 1) << 4) | (x & 15);
}

/* Offset of byte column xb (bytes from the row start), row y, slice z. */
static uint64_t bl_offset(const nvtex_level *lv, uint32_t xb, uint32_t y, uint32_t z) {
    uint32_t bw = lv->block_w_log2, bh = lv->block_h_log2, bd = lv->block_d_log2;
    uint32_t gx = xb >> 6, gy = y >> 3;
    uint64_t blocks_per_row = lv->gobs_x >> bw;
    uint64_t block_rows = (cdiv(lv->blocks_y, 8) + (1u << bh) - 1) >> bh;
    uint64_t blk = ((uint64_t)(z >> bd) * block_rows + (gy >> bh)) * blocks_per_row + (gx >> bw);
    uint64_t in = (((uint64_t)(z & ((1u << bd) - 1)) << bw | (gx & ((1u << bw) - 1))) << bh) | (gy & ((1u << bh) - 1));
    return ((blk << (bw + bh + bd)) + in) * 512 + gob_offset(xb & 63, y & 7);
}

uint64_t nvtex_blocklinear_offset(const nvtex_level *lv, uint32_t bpb, uint32_t x, uint32_t y, uint32_t z) {
    return bl_offset(lv, x * bpb, y, z);
}

/* Shared walk: copies one level of one layer between the texture storage and linear rows, in
 * runs of up to 16 bytes (a GOB keeps each aligned 16-byte run contiguous). */
static int walk(const nvtex_desc *d, uint32_t level, uint32_t layer, uint8_t *tex, size_t tex_size,
                uint8_t *lin, size_t lin_pitch, int to_linear) {
    nvtex_level lv;
    if (nvtex_level_info(d, level, &lv) || layer >= max1(d->layers)) return -1;
    uint64_t base = (uint64_t)layer * nvtex_layer_stride(d) + lv.offset;
    if (base + lv.size > tex_size) return -1;
    if (!lin_pitch) lin_pitch = lv.row_bytes;
    if (lin_pitch < lv.row_bytes) return -1;
    for (uint32_t z = 0; z < lv.depth; z++)
        for (uint32_t y = 0; y < lv.blocks_y; y++) {
            uint8_t *row = lin + ((uint64_t)z * lv.blocks_y + y) * lin_pitch;
            if (d->pitch) {
                uint8_t *t = tex + base + ((uint64_t)z * lv.blocks_y + y) * d->pitch;
                if (to_linear) memcpy(row, t, lv.row_bytes);
                else memcpy(t, row, lv.row_bytes);
                continue;
            }
            for (uint32_t x = 0; x < lv.row_bytes;) {
                uint32_t n = 16 - (x & 15);
                if (n > lv.row_bytes - x) n = lv.row_bytes - x;
                uint8_t *t = tex + base + bl_offset(&lv, x, y, z);
                if (to_linear) memcpy(row + x, t, n);
                else memcpy(t, row + x, n);
                x += n;
            }
        }
    return 0;
}

int nvtex_unswizzle(const nvtex_desc *d, uint32_t level, uint32_t layer, const void *src, size_t src_size,
                    void *dst, size_t dst_pitch) {
    return walk(d, level, layer, (uint8_t *)(uintptr_t)src, src_size, dst, dst_pitch, 1);
}

int nvtex_swizzle(const nvtex_desc *d, uint32_t level, uint32_t layer, const void *src, size_t src_pitch,
                  void *dst, size_t dst_size) {
    return walk(d, level, layer, dst, dst_size, (uint8_t *)(uintptr_t)src, src_pitch, 0);
}
