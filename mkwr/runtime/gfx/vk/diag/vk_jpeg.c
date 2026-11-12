// Baseline JPEG encoder (vk_jpeg.h). Ours (D-078), written for MKW_VIDEO: one 16x16 MCU at a time (four luma blocks,
// one Cb and one Cr from 2x2 averages), the float AAN forward DCT with the quantiser folded into its output scale, and
// the standard Huffman tables. ~10 ms for a 1280x720 frame on one desktop core at -O2 (tests/vk_jpeg/).
#include "vk_jpeg.h"

#include <string.h>

static const uint8_t ZZ[64] = {   // zigzag position -> natural (row-major) index
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

static const uint8_t QBASE[2][64] = {   // Annex K, natural order
    {16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,  14, 13, 16, 24,  40,  57,
     69, 56, 14, 17, 22,  29,  51,  87,  80, 62, 18, 22, 37,  56,  68,  109, 103, 77, 24, 35,  55,  64,
     81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99},
    {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
     99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
     99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99}};

// Huffman specifications: code counts per length 1..16, then the symbols. DC luma, AC luma, DC chroma, AC chroma.
static const uint8_t DC_L_BITS[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t DC_C_BITS[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const uint8_t DC_VALS[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t AC_L_BITS[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const uint8_t AC_L_VALS[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14,
    0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09,
    0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65,
    0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88,
    0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9,
    0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
    0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
    0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};
static const uint8_t AC_C_BITS[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const uint8_t AC_C_VALS[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32,
    0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16,
    0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39,
    0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
    0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86,
    0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8,
    0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9,
    0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

typedef struct { uint16_t code[256]; uint8_t len[256]; } Huff;
static Huff H[4];   // DC luma, AC luma, DC chroma, AC chroma
static int h_built;

static void huff_build(Huff *h, const uint8_t *bits, const uint8_t *vals) {
    unsigned code = 0, k = 0;
    for (int l = 1; l <= 16; l++, code <<= 1)
        for (int i = 0; i < bits[l - 1]; i++, k++, code++) h->code[vals[k]] = (uint16_t)code, h->len[vals[k]] = (uint8_t)l;
}

void jpeg_init(JpegEnc *e, int quality) {
    if (!h_built) {   // the same tables every time: a race between two first calls writes the same bytes
        huff_build(&H[0], DC_L_BITS, DC_VALS);
        huff_build(&H[1], AC_L_BITS, AC_L_VALS);
        huff_build(&H[2], DC_C_BITS, DC_VALS);
        huff_build(&H[3], AC_C_BITS, AC_C_VALS);
        h_built = 1;
    }
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    static const float aan[8] = {1.0f, 1.387039845f, 1.306562965f, 1.175875602f, 1.0f, 0.785694958f, 0.541196100f, 0.275899379f};
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < 64; i++) {
            int q = (QBASE[t][i] * scale + 50) / 100;
            q = q < 1 ? 1 : q > 255 ? 255 : q;
            e->fdtbl[t][i] = 1.0f / ((float)q * aan[i >> 3] * aan[i & 7] * 8.0f);
        }
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < 64; i++) {
            int q = (QBASE[t][ZZ[i]] * scale + 50) / 100;
            e->qzz[t][i] = (uint8_t)(q < 1 ? 1 : q > 255 ? 255 : q);
        }
}

typedef struct { uint8_t *p, *end; uint64_t acc; int n; } Bits;

static inline void put(Bits *b, uint32_t code, int len) {
    b->acc = (b->acc << len) | code;
    b->n += len;
    while (b->n >= 8) {
        b->n -= 8;
        uint8_t c = (uint8_t)(b->acc >> b->n);
        *b->p++ = c;
        if (c == 0xff) *b->p++ = 0;   // byte stuffing
    }
}

// The float AAN forward DCT (Arai, Agui, Nakajima) of 8 values s apart, in place; outputs scaled by aan[u] * 8 / ...
// as folded into fdtbl.
static inline void fdct8(float *d, int s) {
    float t0 = d[0] + d[7 * s], t7 = d[0] - d[7 * s], t1 = d[s] + d[6 * s], t6 = d[s] - d[6 * s];
    float t2 = d[2 * s] + d[5 * s], t5 = d[2 * s] - d[5 * s], t3 = d[3 * s] + d[4 * s], t4 = d[3 * s] - d[4 * s];
    float t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
    d[0] = t10 + t11;
    d[4 * s] = t10 - t11;
    float z1 = (t12 + t13) * 0.707106781f;
    d[2 * s] = t13 + z1;
    d[6 * s] = t13 - z1;
    t10 = t4 + t5, t11 = t5 + t6, t12 = t6 + t7;
    float z5 = (t10 - t12) * 0.382683433f, z2 = 0.541196100f * t10 + z5, z4 = 1.306562965f * t12 + z5;
    float z3 = t11 * 0.707106781f, z11 = t7 + z3, z13 = t7 - z3;
    d[5 * s] = z13 + z2;
    d[3 * s] = z13 - z2;
    d[s] = z11 + z4;
    d[7 * s] = z11 - z4;
}

static void block(Bits *b, float *blk, const float *fdtbl, int *dc, const Huff *hd, const Huff *ha) {
    for (int r = 0; r < 8; r++) fdct8(blk + 8 * r, 1);
    for (int c = 0; c < 8; c++) fdct8(blk + c, 8);
    int q[64];
    for (int i = 0; i < 64; i++) {
        float v = blk[ZZ[i]] * fdtbl[ZZ[i]];
        q[i] = (int)(v < 0 ? v - 0.5f : v + 0.5f);
    }
    int diff = q[0] - *dc;
    *dc = q[0];
    unsigned a = (unsigned)(diff < 0 ? -diff : diff);
    int n = a ? 32 - __builtin_clz(a) : 0;
    put(b, hd->code[n], hd->len[n]);
    if (n) put(b, (uint32_t)(diff < 0 ? diff - 1 : diff) & ((1u << n) - 1), n);
    int last = 63;
    while (last > 0 && !q[last]) last--;
    for (int i = 1, run = 0; i <= last; i++) {
        if (!q[i]) { run++; continue; }
        for (; run > 15; run -= 16) put(b, ha->code[0xf0], ha->len[0xf0]);
        int v = q[i];
        a = (unsigned)(v < 0 ? -v : v);
        n = 32 - __builtin_clz(a);
        int sym = run << 4 | n;
        put(b, ha->code[sym], ha->len[sym]);
        put(b, (uint32_t)(v < 0 ? v - 1 : v) & ((1u << n) - 1), n);
        run = 0;
    }
    if (last < 63) put(b, ha->code[0], ha->len[0]);   // end of block
}

static uint8_t *seg(uint8_t *p, int marker, int len) {   // a marker and its length (len counts the length field)
    *p++ = 0xff, *p++ = (uint8_t)marker, *p++ = (uint8_t)(len >> 8), *p++ = (uint8_t)len;
    return p;
}

static uint8_t *dht(uint8_t *p, int cls_id, const uint8_t *bits, const uint8_t *vals, int nvals) {
    *p++ = (uint8_t)cls_id;
    memcpy(p, bits, 16), p += 16;
    memcpy(p, vals, (size_t)nvals);
    return p + nvals;
}

size_t jpeg_encode(const JpegEnc *e, const uint8_t *px, int w, int h, size_t stride, int bgra, uint8_t *out, size_t cap) {
    if (w <= 0 || h <= 0 || w > 65535 || h > 65535 || cap < 1024) return 0;
    uint8_t *p = out;
    *p++ = 0xff, *p++ = 0xd8;                                           // SOI
    p = seg(p, 0xe0, 16);                                               // APP0 JFIF 1.1, no density
    memcpy(p, "JFIF\0\1\1\0\0\1\0\1\0\0", 14), p += 14;
    p = seg(p, 0xdb, 2 + 2 * 65);                                       // DQT: luma 0, chroma 1
    for (int t = 0; t < 2; t++) *p++ = (uint8_t)t, memcpy(p, e->qzz[t], 64), p += 64;
    p = seg(p, 0xc0, 17);                                               // SOF0: 3 components, Y 2x2
    *p++ = 8, *p++ = (uint8_t)(h >> 8), *p++ = (uint8_t)h, *p++ = (uint8_t)(w >> 8), *p++ = (uint8_t)w, *p++ = 3;
    static const uint8_t comps[9] = {1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1};
    memcpy(p, comps, 9), p += 9;
    p = seg(p, 0xc4, 2 + 4 * 17 + 12 + 162 + 12 + 162);                 // DHT: the four tables
    p = dht(p, 0x00, DC_L_BITS, DC_VALS, 12);
    p = dht(p, 0x10, AC_L_BITS, AC_L_VALS, 162);
    p = dht(p, 0x01, DC_C_BITS, DC_VALS, 12);
    p = dht(p, 0x11, AC_C_BITS, AC_C_VALS, 162);
    p = seg(p, 0xda, 12);                                               // SOS
    static const uint8_t sos[10] = {3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0};
    memcpy(p, sos, 10), p += 10;

    Bits b = {p, out + cap, 0, 0};
    int dcy = 0, dcb = 0, dcr = 0;
    const int ri = bgra ? 2 : 0, bi = bgra ? 0 : 2;
    float Y[4][64], CB[64], CR[64];
    for (int my = 0; my < h; my += 16)
        for (int mx = 0; mx < w; mx += 16) {
            if ((size_t)(b.end - b.p) < 6 * 64 * 8) return 0;   // the worst an MCU can take, stuffing included
            for (int y = 0; y < 16; y += 2)
                for (int x = 0; x < 16; x += 2) {
                    float sr = 0, sg = 0, sb = 0;
                    for (int dy = 0; dy < 2; dy++) {
                        int yy = my + y + dy < h ? my + y + dy : h - 1;
                        const uint8_t *row = px + (size_t)yy * stride;
                        for (int dx = 0; dx < 2; dx++) {
                            int xx = mx + x + dx < w ? mx + x + dx : w - 1;
                            const uint8_t *q = row + 4 * (size_t)xx;
                            float r = q[ri], g = q[1], bl = q[bi];
                            int yi = y + dy, xi = x + dx;
                            Y[(yi >> 3) * 2 + (xi >> 3)][(yi & 7) * 8 + (xi & 7)] = 0.299f * r + 0.587f * g + 0.114f * bl - 128.0f;
                            sr += r, sg += g, sb += bl;
                        }
                    }
                    int ci = (y >> 1) * 8 + (x >> 1);
                    CB[ci] = (-0.168736f * sr - 0.331264f * sg + 0.5f * sb) * 0.25f;
                    CR[ci] = (0.5f * sr - 0.418688f * sg - 0.081312f * sb) * 0.25f;
                }
            for (int k = 0; k < 4; k++) block(&b, Y[k], e->fdtbl[0], &dcy, &H[0], &H[1]);
            block(&b, CB, e->fdtbl[1], &dcb, &H[2], &H[3]);
            block(&b, CR, e->fdtbl[1], &dcr, &H[2], &H[3]);
        }
    if (b.n) put(&b, (1u << (8 - b.n)) - 1, 8 - b.n);   // pad the last byte with ones
    if (b.end - b.p < 2) return 0;
    *b.p++ = 0xff, *b.p++ = 0xd9;                         // EOI
    return (size_t)(b.p - out);
}
