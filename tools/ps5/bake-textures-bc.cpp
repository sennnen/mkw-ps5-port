// Block encoders and decoders of the texture baker (tools/ps5/bake-textures.c, D-103). Ours, except bc7enc.cpp
// (Richard Geldreich, MIT or public domain; mkwr/runtime/third_party/bc7enc), included whole for its encoder and its
// partition and anchor tables. Every block is encoded by the offline encoder AND by a C port of the runtime's GPU
// encoder (mkwr/runtime/shaders/bc7_encode.comp, bc1_encode.comp), and the one with the smaller squared error against
// the decoded ASTC texels is kept: a baked block is never worse than the runtime's by this measure.
#include "bc7enc.cpp"

#include <math.h>
#include <stdint.h>
#include <string.h>

static bc7enc_compress_block_params g_params;

extern "C" void bake_bc7_init(int uber) {
    bc7enc_compress_block_init();
    bc7enc_compress_block_params_init(&g_params);
    bc7enc_compress_block_params_init_linear_weights(&g_params);   // RGBA errors weighted alike, as the PSNR
    g_params.m_uber_level = uber < 0 ? 0 : uber > (int)BC7ENC_MAX_UBER_LEVEL ? BC7ENC_MAX_UBER_LEVEL : (uint32_t)uber;
}

extern "C" void bake_bc7enc(uint8_t out[16], const uint8_t rgba[64]) { bc7enc_compress_block(out, rgba, &g_params); }

// ---- BC7 decoder (Khronos Data Format Specification 1.3, BC7), all eight modes.
static uint32_t bits(const uint8_t *b, uint32_t *pos, uint32_t n) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < n; i++, (*pos)++) v |= (uint32_t)(b[*pos >> 3] >> (*pos & 7) & 1) << i;
    return v;
}

extern "C" void bake_bc7_decode(const uint8_t blk[16], uint8_t out[64]) {
    uint32_t mode = 0;
    while (mode < 8 && !(blk[0] >> mode & 1)) mode++;
    if (mode == 8) { memset(out, 0, 64); return; }
    uint32_t pos = mode + 1, ns = g_bc7_num_subsets[mode];
    uint32_t part = bits(blk, &pos, g_bc7_partition_bits[mode]);
    uint32_t rot = mode == 4 || mode == 5 ? bits(blk, &pos, 2) : 0, isel = mode == 4 ? bits(blk, &pos, 1) : 0;
    uint32_t cb = g_bc7_color_precision_table[mode], ab = (uint32_t)g_bc7_alpha_precision_table[mode];
    uint32_t ep[6][4] = {{0}};
    for (uint32_t c = 0; c < 3; c++)
        for (uint32_t e = 0; e < ns * 2; e++) ep[e][c] = bits(blk, &pos, cb);
    if (ab)
        for (uint32_t e = 0; e < ns * 2; e++) ep[e][3] = bits(blk, &pos, ab);
    uint32_t cbits = cb, abits = ab;
    if (g_bc7_mode_has_p_bits[mode]) {
        for (uint32_t e = 0; e < ns * 2; e++) {
            uint32_t p = bits(blk, &pos, 1);
            for (uint32_t c = 0; c < 4; c++) ep[e][c] = ep[e][c] << 1 | p;
        }
        cbits++, abits += ab ? 1 : 0;
    } else if (g_bc7_mode_has_shared_p_bits[mode]) {
        for (uint32_t s = 0; s < ns; s++) {
            uint32_t p = bits(blk, &pos, 1);
            for (uint32_t c = 0; c < 4; c++) ep[2 * s][c] = ep[2 * s][c] << 1 | p, ep[2 * s + 1][c] = ep[2 * s + 1][c] << 1 | p;
        }
        cbits++;
    }
    for (uint32_t e = 0; e < ns * 2; e++) {
        for (uint32_t c = 0; c < 3; c++) ep[e][c] = (ep[e][c] << (8 - cbits)) | (ep[e][c] >> (2 * cbits - 8));
        ep[e][3] = ab ? (ep[e][3] << (8 - abits)) | (ep[e][3] >> (2 * abits - 8)) : 255;
    }
    const uint8_t *pt = ns == 1 ? g_bc7_partition1 : ns == 2 ? &g_bc7_partition2[part * 16] : &g_bc7_partition3[part * 16];
    uint32_t anchor[3] = {0, 0, 0};
    if (ns == 2) anchor[1] = g_bc7_table_anchor_index_second_subset[part];
    if (ns == 3) anchor[1] = g_bc7_table_anchor_index_third_subset_1[part], anchor[2] = g_bc7_table_anchor_index_third_subset_2[part];
    uint32_t ib = g_bc7_color_index_bitcount[mode], ib2 = mode == 4 || mode == 5 ? g_bc7_alpha_index_bitcount[mode] : 0;
    uint32_t i1[16], i2[16];
    for (uint32_t i = 0; i < 16; i++) i1[i] = bits(blk, &pos, ib - (i == anchor[pt[i]] ? 1 : 0));
    for (uint32_t i = 0; ib2 && i < 16; i++) i2[i] = bits(blk, &pos, ib2 - (i == 0 ? 1 : 0));
    static const uint32_t *wt[5] = {0, 0, g_bc7_weights2, g_bc7_weights3, g_bc7_weights4};
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t s = pt[i], ci = i1[i], ai = i1[i], cw = ib, aw = ib;
        if (ib2) {
            if (isel) ci = i2[i], cw = ib2, ai = i1[i], aw = ib;
            else ai = i2[i], aw = ib2;
        }
        uint8_t *o = out + 4 * i;
        for (uint32_t c = 0; c < 3; c++)
            o[c] = (uint8_t)(((64 - wt[cw][ci]) * ep[2 * s][c] + wt[cw][ci] * ep[2 * s + 1][c] + 32) >> 6);
        o[3] = (uint8_t)(((64 - wt[aw][ai]) * ep[2 * s][3] + wt[aw][ai] * ep[2 * s + 1][3] + 32) >> 6);
        if (rot) { uint8_t t = o[3]; o[3] = o[rot - 1]; o[rot - 1] = t; }
    }
}

// ---- the runtime's BC7 encoder (bc7_encode.comp: mode 6, the bounding segment on the principal axis), in C.
static void put(uint32_t w[4], uint32_t *at, uint32_t v, uint32_t n) {
    uint32_t i = *at >> 5, s = *at & 31;
    w[i] |= v << s;
    if (s + n > 32) w[i + 1] |= v >> (32 - s);
    *at += n;
}
static uint32_t quant7(float e, uint32_t p) {
    float v = roundf((e - (float)p) * 0.5f);
    return (uint32_t)(v < 0 ? 0 : v > 127 ? 127 : v);
}

extern "C" void bake_bc7_gpu(uint8_t out[16], const uint8_t px[64]) {
    static const uint32_t W4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    float c[16][4], mean[4] = {0, 0, 0, 0}, cov[4][4] = {{0}};
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < 4; k++) c[i][k] = px[4 * i + k], mean[k] += c[i][k] / 16.0f;
    for (int i = 0; i < 16; i++)
        for (int a = 0; a < 4; a++)
            for (int b = 0; b < 4; b++) cov[a][b] += (c[i][a] - mean[a]) * (c[i][b] - mean[b]);
    float ax[4] = {1, 1, 1, 0.25f};
    for (int k = 0; k < 6; k++) {
        float n[4] = {0, 0, 0, 0};
        for (int a = 0; a < 4; a++)
            for (int b = 0; b < 4; b++) n[a] += cov[a][b] * ax[b];
        float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2] + n[3] * n[3]);
        for (int a = 0; a < 4; a++) ax[a] = l > 1e-6f ? n[a] / l : (a < 3 ? 0.577f : 0.0f);
    }
    float tmin = 1e9f, tmax = -1e9f;
    for (int i = 0; i < 16; i++) {
        float t = 0;
        for (int k = 0; k < 4; k++) t += (c[i][k] - mean[k]) * ax[k];
        tmin = fminf(tmin, t), tmax = fmaxf(tmax, t);
    }
    float e[2][4];
    for (int k = 0; k < 4; k++) {
        e[0][k] = fminf(fmaxf(mean[k] + ax[k] * tmin, 0.0f), 255.0f);
        e[1][k] = fminf(fmaxf(mean[k] + ax[k] * tmax, 0.0f), 255.0f);
    }
    uint32_t q[2][4], p[2];
    for (int j = 0; j < 2; j++) {
        float best = 1e9f;
        for (uint32_t pb = 0; pb < 2; pb++) {
            uint32_t qq[4];
            float err = 0;
            for (int k = 0; k < 4; k++) {
                qq[k] = quant7(e[j][k], pb);
                float v = (float)(qq[k] * 2 + pb) - e[j][k];
                err += v * v;
            }
            if (err < best) { best = err; memcpy(q[j], qq, sizeof qq); p[j] = pb; }
        }
    }
    float v0[4], v1[4];
    for (int k = 0; k < 4; k++) v0[k] = (float)(q[0][k] * 2 + p[0]), v1[k] = (float)(q[1][k] * 2 + p[1]);
    uint32_t idx[16];
    for (int i = 0; i < 16; i++) {
        float best = 1e9f;
        uint32_t bi = 0;
        for (uint32_t k = 0; k < 16; k++) {
            float err = 0;
            for (int ch = 0; ch < 4; ch++) {
                float v = floorf((v0[ch] * (float)(64 - W4[k]) + v1[ch] * (float)W4[k] + 32.0f) / 64.0f) - c[i][ch];
                err += v * v;
            }
            if (err < best) best = err, bi = k;
        }
        idx[i] = bi;
    }
    if (idx[0] >= 8) {
        for (int k = 0; k < 4; k++) { uint32_t t = q[0][k]; q[0][k] = q[1][k]; q[1][k] = t; }
        uint32_t t = p[0]; p[0] = p[1]; p[1] = t;
        for (int i = 0; i < 16; i++) idx[i] = 15 - idx[i];
    }
    uint32_t w[4] = {0, 0, 0, 0}, at = 0;
    put(w, &at, 64, 7);
    for (int ch = 0; ch < 4; ch++) put(w, &at, q[0][ch], 7), put(w, &at, q[1][ch], 7);
    put(w, &at, p[0], 1), put(w, &at, p[1], 1);
    put(w, &at, idx[0], 3);
    for (int i = 1; i < 16; i++) put(w, &at, idx[i], 4);
    memcpy(out, w, 16);
}

// ---- BC1 (opaque: VK_FORMAT_BC1_RGB_*; alpha is not stored)
static void unpack565(uint32_t v, int c[3]) {
    uint32_t r = v >> 11, g = v >> 5 & 63, b = v & 31;
    c[0] = (int)(r << 3 | r >> 2), c[1] = (int)(g << 2 | g >> 4), c[2] = (int)(b << 3 | b >> 2);
}

extern "C" void bake_bc1_decode(const uint8_t blk[8], uint8_t out[64]) {
    uint32_t e0 = blk[0] | blk[1] << 8, e1 = blk[2] | blk[3] << 8, sel = blk[4] | blk[5] << 8 | blk[6] << 16 | (uint32_t)blk[7] << 24;
    int a[3], b[3], pal[4][3];
    unpack565(e0, a), unpack565(e1, b);
    for (int k = 0; k < 3; k++) {
        pal[0][k] = a[k], pal[1][k] = b[k];
        if (e0 > e1) pal[2][k] = (2 * a[k] + b[k] + 1) / 3, pal[3][k] = (a[k] + 2 * b[k] + 1) / 3;
        else pal[2][k] = (a[k] + b[k] + 1) / 2, pal[3][k] = 0;
    }
    for (int i = 0; i < 16; i++) {
        int s = sel >> (2 * i) & 3;
        out[4 * i] = (uint8_t)pal[s][0], out[4 * i + 1] = (uint8_t)pal[s][1], out[4 * i + 2] = (uint8_t)pal[s][2];
        out[4 * i + 3] = 255;
    }
}

static uint32_t pack565f(const float c[3]) {
    float m[3] = {31, 63, 31};
    uint32_t q[3];
    for (int k = 0; k < 3; k++) {
        float v = roundf(fminf(fmaxf(c[k], 0.0f), 255.0f) * m[k] / 255.0f);
        q[k] = (uint32_t)(v < 0 ? 0 : v > m[k] ? m[k] : v);
    }
    return q[0] << 11 | q[1] << 5 | q[2];
}

// The shader's own palette (unpack565 there: q * 255 / 31, not bit replication) and nearest-colour fit.
static float gpu_fit(const float c[16][3], uint32_t e0, uint32_t e1, uint32_t idx[16]) {
    float a[3] = {(float)((e0 >> 11) * 255 / 31), (float)((e0 >> 5 & 63) * 255 / 63), (float)((e0 & 31) * 255 / 31)};
    float b[3] = {(float)((e1 >> 11) * 255 / 31), (float)((e1 >> 5 & 63) * 255 / 63), (float)((e1 & 31) * 255 / 31)};
    float pal[4][3];
    for (int k = 0; k < 3; k++)
        pal[0][k] = a[k], pal[1][k] = b[k], pal[2][k] = (2 * a[k] + b[k]) / 3, pal[3][k] = (a[k] + 2 * b[k]) / 3;
    float total = 0;
    for (int i = 0; i < 16; i++) {
        float best = 1e9f;
        uint32_t bi = 0;
        for (uint32_t k = 0; k < 4; k++) {
            float d0 = pal[k][0] - c[i][0], d1 = pal[k][1] - c[i][1], d2 = pal[k][2] - c[i][2];
            float err = d0 * d0 + d1 * d1 + d2 * d2;
            if (err < best) best = err, bi = k;
        }
        idx[i] = bi, total += best;
    }
    return total;
}

static void order(uint32_t *e0, uint32_t *e1) { if (*e0 < *e1) { uint32_t t = *e0; *e0 = *e1; *e1 = t; } }

static void bc1_write(uint8_t out[8], uint32_t e0, uint32_t e1, const uint32_t idx[16]) {
    uint32_t sel = 0;
    if (e0 != e1)
        for (int i = 0; i < 16; i++) sel |= idx[i] << (2 * i);
    out[0] = (uint8_t)e0, out[1] = (uint8_t)(e0 >> 8), out[2] = (uint8_t)e1, out[3] = (uint8_t)(e1 >> 8);
    memcpy(out + 4, &sel, 4);
}

// Least squares endpoints for fixed indices of the four-colour mode (weights of e0: 1, 0, 2/3, 1/3), as the shader.
static int ls_endpoints(const float c[16][3], const uint32_t idx[16], uint32_t *f0, uint32_t *f1) {
    static const float W[4] = {1.0f, 0.0f, 2.0f / 3.0f, 1.0f / 3.0f};
    float aa = 0, bb = 0, ab = 0, ax[3] = {0, 0, 0}, bx[3] = {0, 0, 0};
    for (int i = 0; i < 16; i++) {
        float w = W[idx[i]];
        aa += w * w, bb += (1 - w) * (1 - w), ab += w * (1 - w);
        for (int k = 0; k < 3; k++) ax[k] += w * c[i][k], bx[k] += (1 - w) * c[i][k];
    }
    float det = aa * bb - ab * ab;
    if (fabsf(det) <= 1e-4f) return 0;
    float r0[3], r1[3];
    for (int k = 0; k < 3; k++) r0[k] = (ax[k] * bb - bx[k] * ab) / det, r1[k] = (bx[k] * aa - ax[k] * ab) / det;
    *f0 = pack565f(r0), *f1 = pack565f(r1);
    order(f0, f1);
    return *f0 != *f1;
}

// The runtime's BC1 encoder (bc1_encode.comp) in C: the principal axis's bounding segment, one least-squares step.
extern "C" void bake_bc1_gpu(uint8_t out[8], const uint8_t px[64]) {
    float c[16][3], mean[3] = {0, 0, 0}, cov[3][3] = {{0}};
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < 3; k++) c[i][k] = px[4 * i + k], mean[k] += c[i][k] / 16.0f;
    for (int i = 0; i < 16; i++)
        for (int a = 0; a < 3; a++)
            for (int b = 0; b < 3; b++) cov[a][b] += (c[i][a] - mean[a]) * (c[i][b] - mean[b]);
    float ax[3] = {1, 1, 1};
    for (int k = 0; k < 6; k++) {
        float n[3] = {0, 0, 0};
        for (int a = 0; a < 3; a++)
            for (int b = 0; b < 3; b++) n[a] += cov[a][b] * ax[b];
        float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        for (int a = 0; a < 3; a++) ax[a] = l > 1e-6f ? n[a] / l : 0.577f;
    }
    float tmin = 1e9f, tmax = -1e9f;
    for (int i = 0; i < 16; i++) {
        float t = (c[i][0] - mean[0]) * ax[0] + (c[i][1] - mean[1]) * ax[1] + (c[i][2] - mean[2]) * ax[2];
        tmin = fminf(tmin, t), tmax = fmaxf(tmax, t);
    }
    float hi[3], lo[3];
    for (int k = 0; k < 3; k++) hi[k] = mean[k] + ax[k] * tmax, lo[k] = mean[k] + ax[k] * tmin;
    uint32_t e0 = pack565f(hi), e1 = pack565f(lo), idx[16], idx2[16], f0, f1;
    order(&e0, &e1);
    float err = gpu_fit(c, e0, e1, idx);
    if (e0 != e1 && ls_endpoints(c, idx, &f0, &f1)) {
        float err2 = gpu_fit(c, f0, f1, idx2);
        if (err2 < err) { e0 = f0, e1 = f1; memcpy(idx, idx2, sizeof idx2); }
    }
    bc1_write(out, e0, e1, idx);
}

// Squared RGB(A) error of a decoded block against the source texels.
static uint64_t sse(const uint8_t *a, const uint8_t *b, int ch) {
    uint64_t s = 0;
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < ch; k++) { int d = a[4 * i + k] - b[4 * i + k]; s += (uint64_t)(d * d); }
    return s;
}

// Nearest palette entries by the reference decoder's palette, four-colour (e0 > e1) or three-colour with black.
static uint64_t ref_fit(const uint8_t px[64], uint32_t e0, uint32_t e1, uint32_t idx[16]) {
    int a[3], b[3], pal[4][3];
    unpack565(e0, a), unpack565(e1, b);
    for (int k = 0; k < 3; k++) {
        pal[0][k] = a[k], pal[1][k] = b[k];
        if (e0 > e1) pal[2][k] = (2 * a[k] + b[k] + 1) / 3, pal[3][k] = (a[k] + 2 * b[k] + 1) / 3;
        else pal[2][k] = (a[k] + b[k] + 1) / 2, pal[3][k] = 0;
    }
    uint64_t total = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t best = UINT32_MAX, bi = 0;
        for (uint32_t k = 0; k < 4; k++) {
            int d0 = pal[k][0] - px[4 * i], d1 = pal[k][1] - px[4 * i + 1], d2 = pal[k][2] - px[4 * i + 2];
            uint32_t e = (uint32_t)(d0 * d0 + d1 * d1 + d2 * d2);
            if (e < best) best = e, bi = k;
        }
        idx[i] = bi, total += best;
    }
    return total;
}

// The offline BC1 encoder: candidates (the runtime's block; least-squares iterations from the principal axis and from
// the bounding box; the three-colour mode with black from the same endpoints), the smallest error kept.
extern "C" uint64_t bake_bc1(uint8_t out[8], const uint8_t px[64], uint64_t *gpu_err) {
    uint8_t g[8], dec[64];
    bake_bc1_gpu(g, px);
    bake_bc1_decode(g, dec);
    uint64_t best = sse(dec, px, 3);
    memcpy(out, g, 8);
    if (gpu_err) *gpu_err = best;
    if (!best) return 0;
    float c[16][3], mn[3] = {255, 255, 255}, mx[3] = {0, 0, 0};
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < 3; k++) c[i][k] = px[4 * i + k], mn[k] = fminf(mn[k], c[i][k]), mx[k] = fmaxf(mx[k], c[i][k]);
    uint32_t starts[2][2] = {{(uint32_t)(g[0] | g[1] << 8), (uint32_t)(g[2] | g[3] << 8)}, {pack565f(mx), pack565f(mn)}};
    for (int s = 0; s < 2; s++) {
        uint32_t e0 = starts[s][0], e1 = starts[s][1], idx[16];
        order(&e0, &e1);
        for (int it = 0; it < 8; it++) {
            if (e0 == e1) break;
            uint64_t err = ref_fit(px, e0, e1, idx);
            if (err < best) { best = err; bc1_write(out, e0, e1, idx); }
            uint32_t f0, f1;
            if (!ls_endpoints(c, idx, &f0, &f1) || (f0 == e0 && f1 == e1)) break;
            e0 = f0, e1 = f1;
        }
        // three-colour mode (e0 <= e1): the same pair swapped, the middle at the halfway point, index 3 black
        uint32_t a = starts[s][0], b = starts[s][1];
        if (a > b) { uint32_t t = a; a = b; b = t; }
        if (a != b) {
            uint64_t err = ref_fit(px, a, b, idx);
            if (err < best) {
                best = err;
                uint32_t sel = 0;
                for (int i = 0; i < 16; i++) sel |= idx[i] << (2 * i);
                out[0] = (uint8_t)a, out[1] = (uint8_t)(a >> 8), out[2] = (uint8_t)b, out[3] = (uint8_t)(b >> 8);
                memcpy(out + 4, &sel, 4);
            }
        }
    }
    // a solid block: the nearest 565 colour of the mean, both endpoints the same (index 0 everywhere)
    float mean[3] = {0, 0, 0};
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < 3; k++) mean[k] += c[i][k] / 16.0f;
    uint32_t m = pack565f(mean), idx[16] = {0};
    uint8_t blk[8];
    bc1_write(blk, m, m, idx);
    bake_bc1_decode(blk, dec);
    uint64_t err = sse(dec, px, 3);
    if (err < best) best = err, memcpy(out, blk, 8);
    return best;
}

// BC7: bc7enc's block and the runtime's mode-6 block, the smaller RGBA error kept.
extern "C" uint64_t bake_bc7(uint8_t out[16], const uint8_t px[64], uint64_t *gpu_err) {
    uint8_t g[16], k[16], dg[64], dk[64];
    bake_bc7_gpu(g, px);
    bake_bc7_decode(g, dg);
    uint64_t eg = sse(dg, px, 4);
    if (gpu_err) *gpu_err = eg;
    bake_bc7enc(k, px);
    bake_bc7_decode(k, dk);
    uint64_t ek = sse(dk, px, 4);
    if (ek <= eg) { memcpy(out, k, 16); return ek; }
    memcpy(out, g, 16);
    return eg;
}
