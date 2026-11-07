/* Advanced SIMD (NEON) element operations for lifted code, from the Arm pseudocode
 * (SatQ, ShiftSat, RShr, RecipEstimate, RecipSqrtEstimate, FPRecipEstimate, FPRSqrtEstimate,
 * FPRecipStepFused, FPRSqrtStepFused, FPMulX, PolynomialMult, CRC32). Lifted code calls these per
 * lane; the lifter emits the lane loops. FPSR.QC (cumulative saturation) is not tracked
 * (EMULATION_LEDGER). Include after fp.h. */
#ifndef MKW_RT_NEON_H
#define MKW_RT_NEON_H

#include <stdint.h>
#include <string.h>

/* Store `bytes` bytes of src into V[n] and zero the rest (a 64-bit vector result clears 127:64). */
static inline void vst(CpuState *c, int n, const void *src, unsigned bytes) {
    uint8_t t[16] = {0};
    memcpy(t, src, bytes);
    memcpy(c->vreg[n], t, 16);
}

/* ---- saturation: es = element size in bytes ---- */
static inline int64_t sat_s(__int128 v, unsigned es) {
    __int128 hi = ((__int128)1 << (8 * es - 1)) - 1, lo = -hi - 1;
    return (int64_t)(v > hi ? hi : v < lo ? lo : v);
}
static inline uint64_t sat_u(__int128 v, unsigned es) {
    __int128 hi = es == 8 ? (__int128)UINT64_MAX : (((__int128)1 << (8 * es)) - 1);
    return (uint64_t)(v > hi ? hi : v < 0 ? 0 : v);
}
static inline uint64_t sext_e(uint64_t v, unsigned es) { unsigned s = 64 - 8 * es; return (uint64_t)((int64_t)(v << s) >> s); }
static inline uint64_t zext_e(uint64_t v, unsigned es) { return es == 8 ? v : v & ((1ull << (8 * es)) - 1); }

/* ---- register-controlled shifts: SSHL, USHL, SRSHL, URSHL, SQSHL, UQSHL, SQRSHL, UQRSHL ----
 * The shift is the signed low byte of the second operand; negative shifts right. */
static inline uint64_t neon_shl(uint64_t a, uint64_t b, unsigned es, int sgn, int rnd, int sat) {
    int sh = (int8_t)(b & 0xff);
    __int128 x = sgn ? (__int128)(int64_t)sext_e(a, es) : (__int128)zext_e(a, es);
    __int128 r;
    if (sh >= 0) {
        /* At or past the element width every bit leaves the element: the plain result is 0 and a
         * non-zero value saturates. (Multiplying by 2^sh would overflow 128 bits for sh > 63.) */
        if (sh >= (int)(8 * es)) r = x == 0 ? 0 : (x < 0 ? -((__int128)1 << 100) : ((__int128)1 << 100));
        else r = x * ((__int128)1 << sh);
    } else {
        int s = -sh;  /* 1..128 */
        if (s >= 120) r = rnd ? 0 : (x < 0 ? -1 : 0);
        else r = rnd ? (x + ((__int128)1 << (s - 1))) >> s : x >> s;
    }
    if (sat) return zext_e(sgn ? (uint64_t)sat_s(r, es) : sat_u(r, es), es);
    return zext_e((uint64_t)r, es);
}

/* ---- SQDMULH / SQRDMULH ---- */
static inline uint64_t neon_sqdmulh(uint64_t a, uint64_t b, unsigned es, int rnd) {
    __int128 p = 2 * (__int128)(int64_t)sext_e(a, es) * (int64_t)sext_e(b, es);
    if (rnd) p += (__int128)1 << (8 * es - 1);
    return zext_e((uint64_t)sat_s(p >> (8 * es), es), es);
}

/* ---- polynomial multiply (PMUL bytes, PMULL 8->16 and 64->128) ---- */
static inline uint64_t pmul64_lo(uint64_t a, uint64_t b, uint64_t *hi) {
    uint64_t lo = 0, h = 0;
    for (int i = 0; i < 64; i++)
        if (b >> i & 1) { lo ^= a << i; if (i) h ^= a >> (64 - i); }
    if (hi) *hi = h;
    return lo;
}

/* ---- FPMulX: like FPMul but infinity times zero gives +-2.0 ---- */
static inline uint32_t fp_mulx_32(const CpuState *c, float a, float b) {
    if ((__builtin_isinf(a) && b == 0) || (a == 0 && __builtin_isinf(b)))
        if (a == a && b == b) return ((f2u(a) ^ f2u(b)) & 0x80000000u) | 0x40000000u;
    return fp_mul_32(c, a, b);
}
static inline uint64_t fp_mulx_64(const CpuState *c, double a, double b) {
    if ((__builtin_isinf(a) && b == 0) || (a == 0 && __builtin_isinf(b)))
        if (a == a && b == b) return ((d2u(a) ^ d2u(b)) & 0x8000000000000000ull) | 0x4000000000000000ull;
    return fp_mul_64(c, a, b);
}

/* ---- FRECPS: 2 - a*b, FRSQRTS: (3 - a*b) / 2, fused; infinity times zero gives 2.0 / 1.5 ---- */
static inline uint32_t fp_recps_32(const CpuState *c, float a, float b) {
    float na = u2f(f2u(a) ^ 0x80000000u);
    uint32_t r = f2u(fmaf(na, b, 2.0f));
    if (!isnan_32(r)) return r;
    if (a != a || b != b) return fp_nan2_32(c, f2u(na), f2u(b));
    return 0x40000000u;  /* infinity times zero: 2.0 */
}
static inline uint64_t fp_recps_64(const CpuState *c, double a, double b) {
    double na = u2d(d2u(a) ^ 0x8000000000000000ull);
    uint64_t r = d2u(fma(na, b, 2.0));
    if (!isnan_64(r)) return r;
    if (a != a || b != b) return fp_nan2_64(c, d2u(na), d2u(b));
    return 0x4000000000000000ull;
}
/* (3 - a*b) / 2 with one rounding: for finite inputs, halve the larger-magnitude operand (exact for
 * any normal number) and fuse against 1.5; computing 3 - a*b first could overflow or round twice. */
#define RSQRTS_TEMPLATE(BITS, T, U, TOU, FROMU, SIGN, ONE5, FMA, FABS)                                  \
static inline U fp_rsqrts_##BITS(const CpuState *c, T a, T b) {                                          \
    T na = FROMU(TOU(a) ^ SIGN);                                                                         \
    if (a == a && b == b && !__builtin_isinf(a) && !__builtin_isinf(b)) {                                \
        T x = na, y = b;                                                                                 \
        if (FABS(x) < FABS(y)) { T t = x; x = y; y = t; }                                                \
        return TOU(FMA(x * (T)0.5, y, (T)1.5));                                                          \
    }                                                                                                    \
    U r = TOU(FMA(na, b, (T)3.0) * (T)0.5);                                                              \
    if (!isnan_##BITS(r)) return r;                                                                      \
    if (a != a || b != b) return fp_nan2_##BITS(c, TOU(na), TOU(b));                                     \
    return ONE5;  /* infinity times zero: 1.5 */                                                         \
}
RSQRTS_TEMPLATE(32, float, uint32_t, f2u, u2f, 0x80000000u, 0x3fc00000u, fmaf, fabsf)
RSQRTS_TEMPLATE(64, double, uint64_t, d2u, u2d, 0x8000000000000000ull, 0x3ff8000000000000ull, fma, fabs)
#undef RSQRTS_TEMPLATE

/* ---- estimates: RecipEstimate, RecipSqrtEstimate (8-bit, FEAT_RPRES off) ---- */
static inline unsigned recip_estimate(unsigned a) {  /* a in 256..511 */
    a = a * 2 + 1;
    unsigned b = (1u << 19) / a;
    return (b + 1) / 2;
}
static inline unsigned rsqrt_estimate(unsigned a) {  /* a in 128..511 */
    if (a < 256) a = a * 2 + 1;
    else { a = (a >> 1) << 1; a = (a + 1) * 2; }
    unsigned b = 512;
    while ((uint64_t)a * (b + 1) * (b + 1) < (1ull << 28)) b++;
    return (b + 1) / 2;
}
/* FPRecipEstimate / FPRSqrtEstimate for N = 32, 64. Unpack with FZ; fraction kept as 52 bits. */
#define EST_TEMPLATE(BITS, U, T, TOU, FBITS, EBITS, BIAS2, RSQ_BASE, MAXNORM, INF, DNAN)               \
static inline U fp_recpe_##BITS(const CpuState *c, T x) {                                                \
    U u = TOU(x), sign = u >> (BITS - 1);                                                                \
    U exp = (u >> FBITS) & ((1u << EBITS) - 1), frac = u & (((U)1 << FBITS) - 1);                        \
    if (isnan_##BITS(u)) return fp_nan1_##BITS(c, u);                                                    \
    if ((c->fpcr & FPCR_FZ) && exp == 0) frac = 0;                                                       \
    if (exp == ((1u << EBITS) - 1)) return sign << (BITS - 1);                 /* infinity -> zero */    \
    if (exp == 0 && frac == 0) return (sign << (BITS - 1)) | (U)INF;          /* zero -> infinity */    \
    /* Tiny (|x| < 2^-(bias+1)): exponent 0 with the top fraction bit clear... handled by value: */    \
    double ax = fabs((double)x);                                                                         \
    if ((BITS == 32 && ax < 0x1p-128) || (BITS == 64 && ax < 0x1p-1024)) {                               \
        unsigned rm = (c->fpcr >> 22) & 3;                                                               \
        int to_inf = rm == 0 || (rm == 1 && !sign) || (rm == 2 && sign);                                 \
        return (sign << (BITS - 1)) | (to_inf ? (U)INF : (U)MAXNORM);                                    \
    }                                                                                                    \
    if ((c->fpcr & FPCR_FZ) && ((BITS == 32 && ax >= 0x1p126) || (BITS == 64 && ax >= 0x1p1022)))         \
        return sign << (BITS - 1);                                                                       \
    uint64_t f52 = (uint64_t)frac << (52 - FBITS);                                                       \
    int64_t e = (int64_t)exp;                                                                            \
    if (e == 0) {                                                                                        \
        if (!(f52 >> 51 & 1)) { e = -1; f52 = (f52 << 2) & ((1ull << 52) - 1); }                          \
        else f52 = (f52 << 1) & ((1ull << 52) - 1);                                                      \
    }                                                                                                    \
    unsigned scaled = 256 | (unsigned)(f52 >> 44);                                                       \
    int64_t re = BIAS2 - e;                                                                              \
    uint64_t rf = (uint64_t)(recip_estimate(scaled) & 0xff) << 44;                                       \
    if (re == 0) rf = (1ull << 51) | (rf >> 1);                                                          \
    else if (re == -1) { rf = (1ull << 50) | (rf >> 2); re = 0; }                                        \
    return (sign << (BITS - 1)) | ((U)re << FBITS) | (U)(rf >> (52 - FBITS));                            \
}                                                                                                        \
static inline U fp_rsqrte_##BITS(const CpuState *c, T x) {                                               \
    U u = TOU(x), sign = u >> (BITS - 1);                                                                \
    U exp = (u >> FBITS) & ((1u << EBITS) - 1), frac = u & (((U)1 << FBITS) - 1);                        \
    if (isnan_##BITS(u)) return fp_nan1_##BITS(c, u);                                                    \
    if ((c->fpcr & FPCR_FZ) && exp == 0) frac = 0;                                                       \
    if (exp == 0 && frac == 0) return (sign << (BITS - 1)) | (U)INF;          /* zero -> infinity */    \
    if (sign) return (U)DNAN;                                                  /* negative -> NaN */     \
    if (exp == ((1u << EBITS) - 1)) return 0;                                  /* +infinity -> +0 */     \
    uint64_t f52 = (uint64_t)frac << (52 - FBITS);                                                       \
    int64_t e = (int64_t)exp;                                                                            \
    if (e == 0) {                                                                                        \
        while (!(f52 >> 51 & 1)) { f52 = (f52 << 1) & ((1ull << 52) - 1); e--; }                         \
        f52 = (f52 << 1) & ((1ull << 52) - 1);                                                           \
    }                                                                                                    \
    unsigned scaled = (e & 1) ? (128 | (unsigned)(f52 >> 45)) : (256 | (unsigned)(f52 >> 44));           \
    int64_t re = (RSQ_BASE - e) / 2;                                                                     \
    uint64_t est = rsqrt_estimate(scaled) & 0xff;                                                        \
    return ((U)re << FBITS) | (U)((est << 44) >> (52 - FBITS));                                          \
}
EST_TEMPLATE(32, uint32_t, float, f2u, 23, 8, 253, 380, 0x7f7fffffu, 0x7f800000u, 0x7fc00000u)
EST_TEMPLATE(64, uint64_t, double, d2u, 52, 11, 2045, 3068, 0x7fefffffffffffffull, 0x7ff0000000000000ull, 0x7ff8000000000000ull)
#undef EST_TEMPLATE

/* ---- CRC32 (reflected), polynomials 0xEDB88320 (CRC32) and 0x82F63B78 (CRC32C) ---- */
static inline uint32_t crc32_bytes(uint32_t acc, uint64_t data, unsigned bytes, uint32_t poly) {
    for (unsigned i = 0; i < bytes; i++) {
        acc ^= (uint32_t)(data >> (8 * i)) & 0xff;
        for (int k = 0; k < 8; k++) acc = (acc >> 1) ^ (poly & (0u - (acc & 1)));
    }
    return acc;
}

/* ---- across-lanes float reductions: Reduce() halves the vector recursively ---- */
#define REDUCE_TEMPLATE(NAME, BITS, T, U, OP)                                                            \
static inline U NAME(const CpuState *c, const T *v, unsigned n) {                                        \
    if (n == 1) { U u; memcpy(&u, v, sizeof u); return u; }                                              \
    U lo = NAME(c, v, n / 2), hi = NAME(c, v + n / 2, n / 2);                                            \
    T a, b; memcpy(&a, &lo, sizeof a); memcpy(&b, &hi, sizeof b);                                        \
    return OP(c, a, b);                                                                                  \
}
REDUCE_TEMPLATE(fp_maxv_32, 32, float, uint32_t, fp_max_32)
REDUCE_TEMPLATE(fp_minv_32, 32, float, uint32_t, fp_min_32)
REDUCE_TEMPLATE(fp_maxnmv_32, 32, float, uint32_t, fp_maxnm_32)
REDUCE_TEMPLATE(fp_minnmv_32, 32, float, uint32_t, fp_minnm_32)
#undef REDUCE_TEMPLATE

#endif
