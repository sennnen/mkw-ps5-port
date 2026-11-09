/* BC3 (DXT5) encoder for textures decoded on the CPU (ASTC on hosts without ASTC, the PS5): 8 bits
 * per texel instead of RGBA8's 32. A fast fixed-quality encoder: per 4x4 block, colour endpoints at
 * the corners of the block's RGB bounding box (inset by 1/16 of the range), each texel given the
 * nearest of the four colours on that line; alpha endpoints at the block's minimum and maximum with
 * the eight-level interpolation. Written from the BC1/BC3 block format (Khronos Data Format spec). */
#include <string.h>

#include "nvtex.h"

static uint16_t to565(int r, int g, int b) { return (uint16_t)(((r * 31 + 127) / 255) << 11 | ((g * 63 + 127) / 255) << 5 | ((b * 31 + 127) / 255)); }
static void from565(uint16_t c, int *r, int *g, int *b) {
    *r = ((c >> 11) & 31) * 255 / 31;
    *g = ((c >> 5) & 63) * 255 / 63;
    *b = (c & 31) * 255 / 31;
}

static void encode_block(const uint8_t px[16][4], uint8_t out[16]) {
    /* Alpha: a0 = max, a1 = min; a0 > a1 selects the eight-value palette. */
    int amin = 255, amax = 0;
    for (int i = 0; i < 16; i++) { if (px[i][3] < amin) amin = px[i][3]; if (px[i][3] > amax) amax = px[i][3]; }
    uint64_t abits = 0;
    if (amax == amin) {
        out[0] = (uint8_t)amax;
        out[1] = (uint8_t)amin;
    } else {
        out[0] = (uint8_t)amax;
        out[1] = (uint8_t)amin;
        int pal[8] = {amax, amin};
        for (int k = 2; k < 8; k++) pal[k] = ((8 - k) * amax + (k - 1) * amin) / 7;
        for (int i = 0; i < 16; i++) {
            int best = 0, bd = 1 << 30;
            for (int k = 0; k < 8; k++) { int d = px[i][3] - pal[k]; d = d < 0 ? -d : d; if (d < bd) { bd = d; best = k; } }
            abits |= (uint64_t)best << (3 * i);
        }
    }
    for (int k = 0; k < 6; k++) out[2 + k] = (uint8_t)(abits >> (8 * k));
    /* Colour: bounding-box corners, inset. */
    int mn[3] = {255, 255, 255}, mx[3] = {0, 0, 0};
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 3; c++) { if (px[i][c] < mn[c]) mn[c] = px[i][c]; if (px[i][c] > mx[c]) mx[c] = px[i][c]; }
    for (int c = 0; c < 3; c++) {
        int inset = (mx[c] - mn[c]) / 16;
        mn[c] += inset;
        mx[c] -= inset;
    }
    uint16_t c0 = to565(mx[0], mx[1], mx[2]), c1 = to565(mn[0], mn[1], mn[2]);
    if (c0 < c1) { uint16_t t = c0; c0 = c1; c1 = t; }
    int pal[4][3];
    from565(c0, &pal[0][0], &pal[0][1], &pal[0][2]);
    from565(c1, &pal[1][0], &pal[1][1], &pal[1][2]);
    for (int c = 0; c < 3; c++) { pal[2][c] = (2 * pal[0][c] + pal[1][c]) / 3; pal[3][c] = (pal[0][c] + 2 * pal[1][c]) / 3; }
    uint32_t cbits = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0, bd = 1 << 30;
        for (int k = 0; k < 4; k++) {
            int d = 0;
            for (int c = 0; c < 3; c++) { int e = px[i][c] - pal[k][c]; d += e * e; }
            if (d < bd) { bd = d; best = k; }
        }
        cbits |= (uint32_t)best << (2 * i);
    }
    out[8] = (uint8_t)c0; out[9] = (uint8_t)(c0 >> 8);
    out[10] = (uint8_t)c1; out[11] = (uint8_t)(c1 >> 8);
    for (int k = 0; k < 4; k++) out[12 + k] = (uint8_t)(cbits >> (8 * k));
}

size_t nvtex_bc3_size(uint32_t width, uint32_t height) { return (size_t)((width + 3) / 4) * ((height + 3) / 4) * 16; }

void nvtex_encode_bc3(const uint8_t *rgba, uint32_t width, uint32_t height, size_t pitch, uint8_t *dst) {
    if (!pitch) pitch = (size_t)width * 4;
    uint32_t bx = (width + 3) / 4, by = (height + 3) / 4;
    for (uint32_t y = 0; y < by; y++)
        for (uint32_t x = 0; x < bx; x++) {
            uint8_t px[16][4];
            for (int j = 0; j < 4; j++)
                for (int i = 0; i < 4; i++) {
                    uint32_t sx = x * 4 + (uint32_t)i, sy = y * 4 + (uint32_t)j;
                    if (sx >= width) sx = width - 1;  /* edge texels repeat into partial blocks */
                    if (sy >= height) sy = height - 1;
                    memcpy(px[j * 4 + i], rgba + sy * pitch + (size_t)sx * 4, 4);
                }
            encode_block(px, dst + ((size_t)y * bx + x) * 16);
        }
}
