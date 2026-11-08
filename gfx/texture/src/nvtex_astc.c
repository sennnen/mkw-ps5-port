/* ASTC LDR decoder, written from the Khronos Data Format Specification (ASTC chapter): block
 * mode, partitions, integer sequence encoding, colour and weight unquantisation, endpoint modes,
 * weight infill, the partition selection function, void-extent blocks. 2D blocks only (the NVN
 * formats are 2D, 4x4 to 12x12). LDR profile: HDR endpoint modes and HDR void extents give the
 * error colour. Output is the specification's 16-bit intermediate (UNORM16 per channel) or RGBA8
 * from it. Checked against the Apple M1 GPU's own ASTC decoding (textool astc-gpu). */
#include "nvtex.h"

#include <string.h>

/* `n` bits (n <= 32) starting at bit `pos` of a 128-bit little-endian block. */
static uint32_t bits_at(const uint8_t *b, uint32_t pos, uint32_t n) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t q = pos + i;
        if (q < 128) v |= (uint32_t)((b[q >> 3] >> (q & 7)) & 1) << i;
    }
    return v;
}

/* ---- integer sequence encoding ---- */

/* Value ranges are described by (trits, quints, bits): range = 3^t * 5^q * 2^bits. */
typedef struct { uint8_t trits, quints, bits; } Range;

/* Ranges in increasing order of size (the order quantisation levels are chosen in). */
static const Range ranges[] = {
    {0, 0, 1}, {1, 0, 0}, {0, 0, 2}, {0, 1, 0}, {1, 0, 1}, {0, 0, 3}, {0, 1, 1}, {1, 0, 2},
    {0, 0, 4}, {0, 1, 2}, {1, 0, 3}, {0, 0, 5}, {0, 1, 3}, {1, 0, 4}, {0, 0, 6}, {0, 1, 4},
    {1, 0, 5}, {0, 0, 7}, {0, 1, 5}, {1, 0, 6}, {0, 0, 8},
};
/* index:     2  3  4  5  6  8 10 12 16 20 24 32 40 48 64 80 96 128 160 192 256 */
enum { R_6 = 4, R_256 = 20 };

static uint32_t ise_bits(Range r, uint32_t n) {
    return n * r.bits + (r.trits ? (8 * n + 4) / 5 : 0) + (r.quints ? (7 * n + 2) / 3 : 0);
}

static void trit_decode(uint32_t T, uint32_t t[5]) {
    uint32_t C;
    if (((T >> 2) & 7) == 7) {
        C = ((T >> 5) & 7) << 2 | (T & 3);
        t[4] = t[3] = 2;
    } else {
        C = T & 31;
        if (((T >> 5) & 3) == 3) { t[4] = 2; t[3] = (T >> 7) & 1; }
        else { t[4] = (T >> 7) & 1; t[3] = (T >> 5) & 3; }
    }
    if ((C & 3) == 3) {
        t[2] = 2; t[1] = (C >> 4) & 1;
        t[0] = ((C >> 3) & 1) << 1 | (((C >> 2) & 1) & ~((C >> 3) & 1));
    } else if (((C >> 2) & 3) == 3) {
        t[2] = 2; t[1] = 2; t[0] = C & 3;
    } else {
        t[2] = (C >> 4) & 1; t[1] = (C >> 2) & 3;
        t[0] = ((C >> 1) & 1) << 1 | ((C & 1) & ~((C >> 1) & 1));
    }
}

static void quint_decode(uint32_t Q, uint32_t q[3]) {
    if (((Q >> 1) & 3) == 3 && ((Q >> 5) & 3) == 0) {
        uint32_t q0b = Q & 1;
        q[2] = q0b << 2 | ((((Q >> 4) & 1) & ~q0b) << 1) | (((Q >> 3) & 1) & ~q0b);
        q[1] = q[0] = 4;
        return;
    }
    uint32_t C;
    if (((Q >> 1) & 3) == 3) {
        q[2] = 4;
        C = ((Q >> 3) & 3) << 3 | ((~(Q >> 5)) & 3) << 1 | (Q & 1);
    } else {
        q[2] = (Q >> 5) & 3;
        C = Q & 31;
    }
    if ((C & 7) == 5) { q[1] = 4; q[0] = (C >> 3) & 3; }
    else { q[1] = (C >> 3) & 3; q[0] = C & 7; }
}

/* Decode n values of range r starting at bit `pos` (reading upwards): out[i].m = the plain bits,
 * out[i].tq = the trit or quint. */
typedef struct { uint16_t m, tq; } IseVal;
static uint32_t bits_lim(const uint8_t *b, uint32_t pos, uint32_t n, uint32_t end) {
    if (pos >= end) return 0;
    if (pos + n > end) n = end - pos;
    return bits_at(b, pos, n);
}
static void ise_decode(const uint8_t *blk, uint32_t pos, Range r, uint32_t n, IseVal *out) {
    uint32_t end = pos + ise_bits(r, n); /* bits past the sequence's length read as 0 */
    if (r.trits) {
        for (uint32_t i = 0; i < n; i += 5) {
            uint32_t m[5] = {0}, T = 0, t[5];
            static const uint8_t tb[5] = {2, 2, 1, 2, 1}; /* trit bits after each m */
            uint32_t tp = 0;
            for (uint32_t k = 0; k < 5; k++) {
                m[k] = bits_lim(blk, pos, r.bits, end); pos += r.bits;
                T |= bits_lim(blk, pos, tb[k], end) << tp; pos += tb[k]; tp += tb[k];
            }
            trit_decode(T, t);
            for (uint32_t k = 0; k < 5 && i + k < n; k++) { out[i + k].m = (uint16_t)m[k]; out[i + k].tq = (uint16_t)t[k]; }
        }
    } else if (r.quints) {
        for (uint32_t i = 0; i < n; i += 3) {
            uint32_t m[3] = {0}, Q = 0, q[3];
            static const uint8_t qb[3] = {3, 2, 2};
            uint32_t qp = 0;
            for (uint32_t k = 0; k < 3; k++) {
                m[k] = bits_lim(blk, pos, r.bits, end); pos += r.bits;
                Q |= bits_lim(blk, pos, qb[k], end) << qp; pos += qb[k]; qp += qb[k];
            }
            quint_decode(Q, q);
            for (uint32_t k = 0; k < 3 && i + k < n; k++) { out[i + k].m = (uint16_t)m[k]; out[i + k].tq = (uint16_t)q[k]; }
        }
    } else {
        for (uint32_t i = 0; i < n; i++) { out[i].m = (uint16_t)bits_at(blk, pos, r.bits); out[i].tq = 0; pos += r.bits; }
    }
}

/* ---- unquantisation ---- */

static uint32_t replicate(uint32_t v, uint32_t from, uint32_t to) {
    uint32_t r = 0;
    int sh = (int)to - (int)from;
    while (sh > -(int)from) {
        r |= sh >= 0 ? v << sh : v >> -sh;
        sh -= (int)from;
    }
    return r & ((1u << to) - 1);
}

/* Colour values to 0..255. */
static uint32_t unq_color(Range r, IseVal v) {
    if (!r.trits && !r.quints) return replicate(v.m, r.bits, 8);
    uint32_t a = v.m & 1, b = (v.m >> 1) & 1, c = (v.m >> 2) & 1, d = (v.m >> 3) & 1, e = (v.m >> 4) & 1,
             f = (v.m >> 5) & 1;
    uint32_t A = a ? 0x1ff : 0, B = 0, C = 0;
    if (r.trits) {
        switch (r.bits) {
        case 1: C = 204; break;
        case 2: C = 93; B = b << 8 | b << 4 | b << 2 | b << 1; break;                        /* b000b0bb0 */
        case 3: C = 44; B = c << 8 | b << 7 | c << 3 | b << 2 | c << 1 | b; break;            /* cb000cbcb */
        case 4: C = 22; B = d << 8 | c << 7 | b << 6 | d << 2 | c << 1 | b; break;            /* dcb000dcb */
        case 5: C = 11; B = e << 8 | d << 7 | c << 6 | b << 5 | e << 1 | d; break;            /* edcb000ed */
        case 6: C = 5; B = f << 8 | e << 7 | d << 6 | c << 5 | b << 4 | f; break;             /* fedcb000f */
        }
    } else {
        switch (r.bits) {
        case 1: C = 113; break;
        case 2: C = 54; B = b << 8 | b << 3 | b << 2; break;                                  /* b0000bb00 */
        case 3: C = 26; B = c << 8 | b << 7 | c << 2 | b << 1 | c; break;                     /* cb0000cbc */
        case 4: C = 13; B = d << 8 | c << 7 | b << 6 | d << 1 | c; break;                     /* dcb0000dc */
        case 5: C = 6; B = e << 8 | d << 7 | c << 6 | b << 5 | e; break;                      /* edcb0000e */
        }
    }
    uint32_t T = v.tq * C + B;
    T ^= A;
    return (A & 0x80) | (T >> 2);
}

/* Weight values to 0..64. */
static uint32_t unq_weight(Range r, IseVal v) {
    uint32_t w;
    if (!r.trits && !r.quints) {
        w = replicate(v.m, r.bits, 6);
    } else if (r.bits == 0) {
        static const uint8_t t3[3] = {0, 32, 63}, q5[5] = {0, 16, 32, 47, 63};
        w = r.trits ? t3[v.tq] : q5[v.tq];
    } else {
        uint32_t a = v.m & 1, b = (v.m >> 1) & 1, c = (v.m >> 2) & 1;
        uint32_t A = a ? 0x7f : 0, B = 0, C = 0;
        if (r.trits) {
            switch (r.bits) {
            case 1: C = 50; break;
            case 2: C = 23; B = b << 6 | b << 2 | b; break;              /* b000b0b */
            case 3: C = 11; B = c << 6 | b << 5 | c << 1 | b; break;     /* cb000cb */
            }
        } else {
            switch (r.bits) {
            case 1: C = 28; break;
            case 2: C = 13; B = b << 6 | b << 1; break;                  /* b0000b0 */
            case 3: C = 6; B = c << 6 | b << 5 | c; break;               /* cb0000c */
            }
        }
        uint32_t T = v.tq * C + B;
        T ^= A;
        w = (A & 0x20) | (T >> 2);
    }
    return w > 32 ? w + 1 : w;
}

/* ---- endpoints ---- */

static int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static void bit_transfer_signed(int *a, int *b) {
    *b >>= 1;
    *b |= *a & 0x80;
    *a >>= 1;
    *a &= 0x3f;
    if (*a & 0x20) *a -= 0x40;
}
static void set4(int e[4], int r, int g, int b, int a) { e[0] = r; e[1] = g; e[2] = b; e[3] = a; }
static void blue_contract(int e[4], int r, int g, int b, int a) { set4(e, (r + b) >> 1, (g + b) >> 1, b, a); }

/* Returns 0, or 1 for an HDR mode (error colour in the LDR profile). */
static int decode_endpoints(uint32_t cem, const int *vin, int e0[4], int e1[4]) {
    int v[8];
    for (int i = 0; i < 8; i++) v[i] = vin[i];
    switch (cem) {
    case 0: set4(e0, v[0], v[0], v[0], 255); set4(e1, v[1], v[1], v[1], 255); break;
    case 1: {
        int l0 = (v[0] >> 2) | (v[1] & 0xc0), l1 = l0 + (v[1] & 0x3f);
        if (l1 > 255) l1 = 255;
        set4(e0, l0, l0, l0, 255); set4(e1, l1, l1, l1, 255);
        break;
    }
    case 4: set4(e0, v[0], v[0], v[0], v[2]); set4(e1, v[1], v[1], v[1], v[3]); break;
    case 5:
        bit_transfer_signed(&v[1], &v[0]);
        bit_transfer_signed(&v[3], &v[2]);
        set4(e0, v[0], v[0], v[0], v[2]);
        set4(e1, v[0] + v[1], v[0] + v[1], v[0] + v[1], v[2] + v[3]);
        break;
    case 6:
        set4(e0, (v[0] * v[3]) >> 8, (v[1] * v[3]) >> 8, (v[2] * v[3]) >> 8, 255);
        set4(e1, v[0], v[1], v[2], 255);
        break;
    case 8:
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) {
            set4(e0, v[0], v[2], v[4], 255); set4(e1, v[1], v[3], v[5], 255);
        } else {
            blue_contract(e0, v[1], v[3], v[5], 255); blue_contract(e1, v[0], v[2], v[4], 255);
        }
        break;
    case 9:
        bit_transfer_signed(&v[1], &v[0]);
        bit_transfer_signed(&v[3], &v[2]);
        bit_transfer_signed(&v[5], &v[4]);
        if (v[1] + v[3] + v[5] >= 0) {
            set4(e0, v[0], v[2], v[4], 255); set4(e1, v[0] + v[1], v[2] + v[3], v[4] + v[5], 255);
        } else {
            blue_contract(e0, v[0] + v[1], v[2] + v[3], v[4] + v[5], 255); blue_contract(e1, v[0], v[2], v[4], 255);
        }
        break;
    case 10:
        set4(e0, (v[0] * v[3]) >> 8, (v[1] * v[3]) >> 8, (v[2] * v[3]) >> 8, v[4]);
        set4(e1, v[0], v[1], v[2], v[5]);
        break;
    case 12:
        if (v[1] + v[3] + v[5] >= v[0] + v[2] + v[4]) {
            set4(e0, v[0], v[2], v[4], v[6]); set4(e1, v[1], v[3], v[5], v[7]);
        } else {
            blue_contract(e0, v[1], v[3], v[5], v[7]); blue_contract(e1, v[0], v[2], v[4], v[6]);
        }
        break;
    case 13:
        bit_transfer_signed(&v[1], &v[0]);
        bit_transfer_signed(&v[3], &v[2]);
        bit_transfer_signed(&v[5], &v[4]);
        bit_transfer_signed(&v[7], &v[6]);
        if (v[1] + v[3] + v[5] >= 0) {
            set4(e0, v[0], v[2], v[4], v[6]); set4(e1, v[0] + v[1], v[2] + v[3], v[4] + v[5], v[6] + v[7]);
        } else {
            blue_contract(e0, v[0] + v[1], v[2] + v[3], v[4] + v[5], v[6] + v[7]);
            blue_contract(e1, v[0], v[2], v[4], v[6]);
        }
        break;
    default: return 1; /* 2, 3, 7, 11, 14, 15: HDR */
    }
    for (int i = 0; i < 4; i++) { e0[i] = clamp255(e0[i]); e1[i] = clamp255(e1[i]); }
    return 0;
}

/* ---- partitions ---- */

static uint32_t hash52(uint32_t p) {
    p ^= p >> 15; p -= p << 17; p += p << 7; p += p << 4;
    p ^= p >> 5; p += p << 16; p ^= p >> 7; p ^= p >> 3;
    p ^= p << 6; p ^= p >> 17;
    return p;
}

static uint32_t select_partition(uint32_t seed, uint32_t x, uint32_t y, uint32_t z, uint32_t count, int small) {
    if (small) { x <<= 1; y <<= 1; z <<= 1; }
    seed += (count - 1) * 1024;
    uint32_t rnum = hash52(seed);
    uint32_t s[12];
    s[0] = rnum & 15; s[1] = (rnum >> 4) & 15; s[2] = (rnum >> 8) & 15; s[3] = (rnum >> 12) & 15;
    s[4] = (rnum >> 16) & 15; s[5] = (rnum >> 20) & 15; s[6] = (rnum >> 24) & 15; s[7] = (rnum >> 28) & 15;
    s[8] = (rnum >> 18) & 15; s[9] = (rnum >> 22) & 15; s[10] = (rnum >> 26) & 15;
    s[11] = ((rnum >> 30) | (rnum << 2)) & 15;
    for (int i = 0; i < 12; i++) s[i] *= s[i];
    uint32_t sh1, sh2, sh3;
    if (seed & 1) { sh1 = (seed & 2) ? 4 : 5; sh2 = count == 3 ? 6 : 5; }
    else { sh1 = count == 3 ? 6 : 5; sh2 = (seed & 2) ? 4 : 5; }
    sh3 = (seed & 0x10) ? sh1 : sh2;
    s[0] >>= sh1; s[1] >>= sh2; s[2] >>= sh1; s[3] >>= sh2;
    s[4] >>= sh1; s[5] >>= sh2; s[6] >>= sh1; s[7] >>= sh2;
    s[8] >>= sh3; s[9] >>= sh3; s[10] >>= sh3; s[11] >>= sh3;
    uint32_t a = (s[0] * x + s[1] * y + s[10] * z + (rnum >> 14)) & 0x3f;
    uint32_t b = (s[2] * x + s[3] * y + s[11] * z + (rnum >> 10)) & 0x3f;
    uint32_t c = (s[4] * x + s[5] * y + s[8] * z + (rnum >> 6)) & 0x3f;
    uint32_t d = (s[6] * x + s[7] * y + s[9] * z + (rnum >> 2)) & 0x3f;
    if (count < 4) d = 0;
    if (count < 3) c = 0;
    if (a >= b && a >= c && a >= d) return 0;
    if (b >= c && b >= d) return 1;
    if (c >= d) return 2;
    return 3;
}

/* ---- block mode ---- */

typedef struct { uint32_t gw, gh; int dual; Range wr; } Mode;

/* 0 on success, -1 for reserved modes. */
static int block_mode(uint32_t m, Mode *o) {
    uint32_t r, h = (m >> 9) & 1, a = (m >> 5) & 3, b;
    o->dual = (m >> 10) & 1;
    if (m & 3) {
        r = ((m >> 4) & 1) | (m & 3) << 1;
        b = (m >> 7) & 3;
        switch ((m >> 2) & 3) {
        case 0: o->gw = b + 4; o->gh = a + 2; break;
        case 1: o->gw = b + 8; o->gh = a + 2; break;
        case 2: o->gw = a + 2; o->gh = b + 8; break;
        default:
            b &= 1;
            if (m & 0x100) { o->gw = b + 2; o->gh = a + 2; }
            else { o->gw = a + 2; o->gh = b + 6; }
            break;
        }
    } else {
        r = ((m >> 4) & 1) | ((m >> 2) & 3) << 1;
        if (((m >> 2) & 3) == 0) return -1; /* r < 2 (also covers bits[3:0] == 0) */
        b = (m >> 9) & 3;
        switch ((m >> 7) & 3) {
        case 0: o->gw = 12; o->gh = a + 2; break;
        case 1: o->gw = a + 2; o->gh = 12; break;
        case 2: o->gw = a + 6; o->gh = b + 6; o->dual = 0; h = 0; break;
        default:
            if (((m >> 5) & 3) == 0) { o->gw = 6; o->gh = 10; }
            else if (((m >> 5) & 3) == 1) { o->gw = 10; o->gh = 6; }
            else return -1;
            break;
        }
    }
    if (r < 2) return -1;
    /* weight ranges by (h, r): r = 2..7 gives the maximum weight 1 2 3 4 5 7 (h = 0) or
     * 9 11 15 19 23 31 (h = 1), i.e. 2 3 4 5 6 8 / 10 12 16 20 24 32 values */
    static const uint8_t lo[6] = {0, 1, 2, 3, 4, 5}, hi[6] = {6, 7, 8, 9, 10, 11};
    o->wr = ranges[h ? hi[r - 2] : lo[r - 2]];
    return 0;
}

/* ---- block decode ---- */

static void error_block(uint32_t bw, uint32_t bh, uint16_t *out) {
    for (uint32_t i = 0; i < bw * bh; i++) {
        out[4 * i + 0] = 0xffff; out[4 * i + 1] = 0; out[4 * i + 2] = 0xffff; out[4 * i + 3] = 0xffff;
    }
}

int nvtex_decode_astc_block16(const uint8_t blk[16], uint32_t bw, uint32_t bh, int srgb, uint16_t *out) {
    uint32_t mode = bits_at(blk, 0, 11);
    uint32_t texels = bw * bh;

    if ((mode & 0x1ff) == 0x1fc) { /* void extent */
        if (mode & 0x200) { error_block(bw, bh, out); return 2; } /* HDR void extent */
        if (bits_at(blk, 10, 2) != 3) { error_block(bw, bh, out); return 1; } /* reserved bits must be 11 */
        /* Extent coordinates (bits 12..63) only describe neighbouring blocks: not needed to decode.
         * The specification makes a malformed extent an error unless all of it is ones. */
        uint32_t s0 = bits_at(blk, 12, 13), s1 = bits_at(blk, 25, 13), t0 = bits_at(blk, 38, 13), t1 = bits_at(blk, 51, 13);
        int all_ones = s0 == 0x1fff && s1 == 0x1fff && t0 == 0x1fff && t1 == 0x1fff;
        if (!all_ones && (s0 >= s1 || t0 >= t1)) { error_block(bw, bh, out); return 1; }
        uint16_t c[4];
        for (int i = 0; i < 4; i++) c[i] = (uint16_t)bits_at(blk, 64 + 16 * i, 16);
        if (srgb) for (int i = 0; i < 4; i++) c[i] = (uint16_t)((c[i] & 0xff00) | 0x80); /* top 8 bits used */
        for (uint32_t i = 0; i < texels; i++) memcpy(out + 4 * i, c, sizeof c);
        return 0;
    }

    Mode m;
    if (block_mode(mode, &m) || m.gw > bw || m.gh > bh) { error_block(bw, bh, out); return 1; }
    uint32_t parts = bits_at(blk, 11, 2) + 1;
    uint32_t nweights = m.gw * m.gh * (m.dual ? 2 : 1);
    uint32_t wbits = ise_bits(m.wr, nweights);
    if (nweights > 64 || wbits < 24 || wbits > 96 || (parts == 4 && m.dual)) { error_block(bw, bh, out); return 1; }

    /* Colour endpoint modes. */
    uint32_t cem[4], color_start, below = 128 - wbits, seed = 0;
    if (parts == 1) {
        cem[0] = bits_at(blk, 13, 4);
        color_start = 17;
    } else {
        seed = bits_at(blk, 13, 10);
        color_start = 29;
        uint32_t enc = bits_at(blk, 23, 6);
        if ((enc & 3) == 0) {
            for (uint32_t p = 0; p < parts; p++) cem[p] = (enc >> 2) & 15;
        } else {
            uint32_t extra = 3 * parts - 4;
            below -= extra;
            enc |= bits_at(blk, below, extra) << 6;
            uint32_t base = (enc & 3) - 1;
            for (uint32_t p = 0; p < parts; p++) {
                uint32_t c = (enc >> (2 + p)) & 1, mm = (enc >> (2 + parts + 2 * p)) & 3;
                cem[p] = ((base + c) << 2) | mm;
            }
        }
    }
    uint32_t ccs = 0;
    if (m.dual) { below -= 2; ccs = bits_at(blk, below, 2); }

    uint32_t ncolor = 0;
    for (uint32_t p = 0; p < parts; p++) ncolor += 2 * ((cem[p] >> 2) + 1);
    if (ncolor > 18 || below < color_start) { error_block(bw, bh, out); return 1; }
    uint32_t avail = below - color_start;
    int ri = -1;
    for (int i = R_256; i >= R_6; i--)
        if (ise_bits(ranges[i], ncolor) <= avail) { ri = i; break; }
    if (ri < 0) { error_block(bw, bh, out); return 1; }

    IseVal cv[18];
    ise_decode(blk, color_start, ranges[ri], ncolor, cv);
    int ep[4][2][4], hdr = 0;
    for (uint32_t p = 0, k = 0; p < parts; p++) {
        int v[8] = {0};
        uint32_t n = 2 * ((cem[p] >> 2) + 1);
        for (uint32_t i = 0; i < n; i++) v[i] = (int)unq_color(ranges[ri], cv[k++]);
        hdr |= decode_endpoints(cem[p], v, ep[p][0], ep[p][1]);
    }
    if (hdr) { error_block(bw, bh, out); return 2; }

    /* Weights: read from the top of the block downwards (bit-reversed block). */
    uint8_t rev[16];
    for (int i = 0; i < 16; i++) {
        uint8_t x = blk[15 - i], y = 0;
        for (int b = 0; b < 8; b++) y |= (uint8_t)(((x >> b) & 1) << (7 - b));
        rev[i] = y;
    }
    IseVal wv[64];
    ise_decode(rev, 0, m.wr, nweights, wv);
    uint32_t wq[64];
    for (uint32_t i = 0; i < nweights; i++) wq[i] = unq_weight(m.wr, wv[i]);

    /* Infill: grid weights -> texel weights, per plane. */
    uint32_t ds = (1024 + bw / 2) / (bw - 1), dt = (1024 + bh / 2) / (bh - 1);
    uint32_t planes = m.dual ? 2 : 1;
    int small = texels < 31;
    for (uint32_t t = 0; t < bh; t++)
        for (uint32_t s = 0; s < bw; s++) {
            uint32_t w[2];
            uint32_t gs = (ds * s * (m.gw - 1) + 32) >> 6, gt = (dt * t * (m.gh - 1) + 32) >> 6;
            uint32_t js = gs >> 4, fs = gs & 15, jt = gt >> 4, ft = gt & 15;
            uint32_t w11 = (fs * ft + 8) >> 4, w10 = ft - w11, w01 = fs - w11, w00 = 16 - fs - ft + w11;
            for (uint32_t pl = 0; pl < planes; pl++) {
                uint32_t v0 = js + jt * m.gw;
#define WQ(i) ((i) < m.gw * m.gh ? wq[(i) * planes + pl] : 0)
                uint32_t p00 = WQ(v0), p01 = WQ(v0 + 1), p10 = WQ(v0 + m.gw), p11 = WQ(v0 + m.gw + 1);
#undef WQ
                w[pl] = (p00 * w00 + p01 * w01 + p10 * w10 + p11 * w11 + 8) >> 4;
            }
            uint32_t part = parts > 1 ? select_partition(seed, s, t, 0, parts, small) : 0;
            uint16_t *o = out + 4 * (t * bw + s);
            for (int c = 0; c < 4; c++) {
                uint32_t wt = (m.dual && (uint32_t)c == ccs) ? w[1] : w[0];
                uint32_t c0 = (uint32_t)ep[part][0][c], c1 = (uint32_t)ep[part][1][c];
                if (srgb) { c0 = c0 << 8 | 0x80; c1 = c1 << 8 | 0x80; }
                else { c0 = c0 << 8 | c0; c1 = c1 << 8 | c1; }
                o[c] = (uint16_t)((c0 * (64 - wt) + c1 * wt + 32) >> 6);
            }
        }
    return 0;
}

long nvtex_decode_astc(const void *blocks, uint32_t width, uint32_t height, uint32_t bw, uint32_t bh, int srgb,
                       uint8_t *dst, size_t dst_pitch) {
    if (!blocks || !dst || bw < 4 || bh < 4 || bw > 12 || bh > 12) return -1;
    if (!dst_pitch) dst_pitch = (size_t)width * 4;
    const uint8_t *b = blocks;
    uint32_t nx = (width + bw - 1) / bw, ny = (height + bh - 1) / bh;
    uint16_t px[12 * 12 * 4];
    long errors = 0;
    for (uint32_t by = 0; by < ny; by++)
        for (uint32_t bx = 0; bx < nx; bx++, b += 16) {
            errors += nvtex_decode_astc_block16(b, bw, bh, srgb, px) != 0;
            for (uint32_t y = 0; y < bh && by * bh + y < height; y++) {
                uint8_t *row = dst + (size_t)(by * bh + y) * dst_pitch + (size_t)bx * bw * 4;
                for (uint32_t x = 0; x < bw && bx * bw + x < width; x++)
                    for (int c = 0; c < 4; c++) {
                        uint32_t v = px[4 * (y * bw + x) + c];
                        /* sRGB: the top 8 bits are the sRGB value. Linear: UNORM16 -> UNORM8 with
                         * rounding, as converting the decoded value to an 8-bit format would. */
                        row[4 * x + c] = (uint8_t)(srgb ? v >> 8 : (v * 255u + 32767u) / 65535u);
                    }
            }
        }
    return errors;
}
