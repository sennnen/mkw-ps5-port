/* Floating point for lifted code, matching the Arm pseudocode (FPAdd, FPMul, FPMulAdd, FPMax,
 * FPMaxNum, FPCompare, FPToFixed, FPConvert, FPRoundInt, FPProcessNaNs) on any IEEE-754 host.
 *
 * Fast path: the host's own operation (same IEEE result for non-NaN results in round-to-nearest).
 * Slow path, taken only when the result is a NaN: Arm's NaN rules (signalling NaNs first, then
 * quiet, first operand before second; FPCR.DN gives the default NaN; the default NaN is positive
 * 0x7fc00000, where x86 produces a negative one).
 *
 * Every helper returns the result as a bit pattern (uint32_t / uint64_t), never as a float: LLVM
 * treats the payload and sign of a NaN produced by an arithmetic operation as unspecified, and at
 * -O1 folded `isnan(r) ? arm_nan : r` into `r`. Decisions about NaNs are therefore made on
 * integers, where the compiler must keep the exact value (DECISIONS D-016).
 *
 * FPCR.RMode and FPCR.FZ are applied to the host's float unit by rt_fpcr_apply (the game sets FZ:
 * BINARY_MAP.md). Not modelled yet (DECISIONS D-015): directed rounding in the explicit half
 * conversions, FPCR.FZ16 and FPCR.AH, and the cumulative exception flags in FPSR. Lifted code must be
 * compiled with -ffp-contract=off so separate FMUL and FADD are never fused. */
#ifndef MKW_RT_FP_H
#define MKW_RT_FP_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#define FPCR_DN (1u << 25)
#define FPCR_FZ (1u << 24)

/* Make the host's float mode follow FPCR: rounding mode (RMode, bits 23:22) and flush-to-zero
 * (FZ, bit 24). Called on every MSR FPCR and when a guest thread starts. x86: MXCSR RC and
 * FTZ|DAZ (Arm FZ flushes both inputs and outputs). Arm hosts (the Mac tests): FPCR itself. */
static inline void rt_fpcr_apply(uint32_t fpcr) {
#if defined(__x86_64__)
    static const unsigned rc[4] = {0, 2, 1, 3};  /* Arm RN, RP, RM, RZ -> x86 RN, RU, RD, RZ */
    unsigned m = 0x1f80u | (rc[(fpcr >> 22) & 3] << 13) | ((fpcr & FPCR_FZ) ? 0x8040u : 0);
    __builtin_ia32_ldmxcsr(m);
#elif defined(__aarch64__)
    uint64_t v = fpcr & ((3u << 22) | FPCR_FZ | FPCR_DN | (1u << 19));
    __asm__ volatile("msr fpcr, %0" : : "r"(v));
#endif
}

static inline uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static inline uint64_t d2u(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static inline double u2d(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }

/* ---- scalar register access: writes zero the rest of the 128-bit register ---- */
static inline float rs(const CpuState *c, int n) { float f; memcpy(&f, c->vreg[n], 4); return f; }
static inline double rd(const CpuState *c, int n) { double d; memcpy(&d, c->vreg[n], 8); return d; }
static inline uint16_t rh(const CpuState *c, int n) { uint16_t h; memcpy(&h, c->vreg[n], 2); return h; }
static inline void ws(CpuState *c, int n, uint32_t u) { memset(c->vreg[n], 0, 16); memcpy(c->vreg[n], &u, 4); }
static inline void wd(CpuState *c, int n, uint64_t u) { memset(c->vreg[n], 0, 16); memcpy(c->vreg[n], &u, 8); }
static inline void wh(CpuState *c, int n, uint16_t h) { memset(c->vreg[n], 0, 16); memcpy(c->vreg[n], &h, 2); }
static inline uint64_t rvd(const CpuState *c, int n, int lane) { uint64_t v; memcpy(&v, c->vreg[n] + 8 * lane, 8); return v; }
static inline void wvd(CpuState *c, int n, int lane, uint64_t v) { memcpy(c->vreg[n] + 8 * lane, &v, 8); }

/* ---- NaN handling (FPProcessNaN, FPProcessNaNs, FPProcessNaNs3), all on bit patterns ---- */
#define FP_TEMPLATE(T, U, BITS, QBIT, DNAN, TOU, FROMU)                                                 \
static inline int isnan_##BITS(U u) { return (u & ~((U)1 << (BITS - 1))) > ((U)DNAN & ~(U)QBIT & ~((U)1 << (BITS-1))); } \
static inline int issnan_##BITS(U u) { return isnan_##BITS(u) && !(u & (U)QBIT); }                       \
__attribute__((noinline, cold)) static U fp_nan1_##BITS(const CpuState *c, U ua) {                                                \
    if (c->fpcr & FPCR_DN) return (U)DNAN;                                                               \
    return isnan_##BITS(ua) ? (ua | (U)QBIT) : (U)DNAN;                                                  \
}                                                                                                        \
__attribute__((noinline, cold)) static U fp_nan2_##BITS(const CpuState *c, U ua, U ub) {                                          \
    if (!isnan_##BITS(ua) && !isnan_##BITS(ub)) return (U)DNAN;  /* invalid operation */                 \
    if (c->fpcr & FPCR_DN) return (U)DNAN;                                                               \
    if (issnan_##BITS(ua)) return ua | (U)QBIT;                                                          \
    if (issnan_##BITS(ub)) return ub | (U)QBIT;                                                          \
    return isnan_##BITS(ua) ? ua : ub;                                                                   \
}                                                                                                        \
/* Result of a host operation r on inputs a, b: r's bits unless r is a NaN, else Arm's NaN. */          \
static inline U fp_res2_##BITS(const CpuState *c, T r, T a, T b) {                                       \
    U ur = TOU(r);                                                                                       \
    return __builtin_expect(!isnan_##BITS(ur), 1) ? ur : fp_nan2_##BITS(c, TOU(a), TOU(b));              \
}                                                                                                        \
static inline U fp_add_##BITS(const CpuState *c, T a, T b) { return fp_res2_##BITS(c, a + b, a, b); }    \
static inline U fp_sub_##BITS(const CpuState *c, T a, T b) { return fp_res2_##BITS(c, a - b, a, b); }    \
static inline U fp_mul_##BITS(const CpuState *c, T a, T b) { return fp_res2_##BITS(c, a * b, a, b); }    \
static inline U fp_div_##BITS(const CpuState *c, T a, T b) { return fp_res2_##BITS(c, a / b, a, b); }    \
static inline U fp_nmul_##BITS(const CpuState *c, T a, T b) { return fp_mul_##BITS(c, a, b) ^ ((U)1 << (BITS - 1)); } \
/* Operand negation for FMSUB/FNMADD/FNMSUB (FPNeg: flips the sign of NaNs too). */                     \
static inline T fp_neg_##BITS(T a) { return FROMU(TOU(a) ^ ((U)1 << (BITS - 1))); }                    \
static inline U fp_negb_##BITS(T a) { return TOU(a) ^ ((U)1 << (BITS - 1)); }                           \
static inline U fp_absb_##BITS(T a) { return TOU(a) & ~((U)1 << (BITS - 1)); }                          \
/* FPMulAdd(addend, op1, op2) as used by FMADD and friends (operands already negated as required). */   \
static inline U fp_fma_##BITS(const CpuState *c, T addend, T op1, T op2) {                               \
    U ur = TOU(fma##SUFFIX_##BITS(op1, op2, addend));                                                    \
    if (__builtin_expect(!isnan_##BITS(ur), 1)) return ur;                                               \
    U ua = TOU(addend), u1 = TOU(op1), u2 = TOU(op2);                                                    \
    U res;                                                                                               \
    if (!isnan_##BITS(ua) && !isnan_##BITS(u1) && !isnan_##BITS(u2)) res = (U)DNAN;                      \
    else if (c->fpcr & FPCR_DN) res = (U)DNAN;                                                           \
    else if (issnan_##BITS(ua)) res = ua | (U)QBIT;                                                      \
    else if (issnan_##BITS(u1)) res = u1 | (U)QBIT;                                                      \
    else if (issnan_##BITS(u2)) res = u2 | (U)QBIT;                                                      \
    else if (isnan_##BITS(ua)) res = ua;                                                                 \
    else if (isnan_##BITS(u1)) res = u1;                                                                 \
    else res = u2;                                                                                       \
    /* A quiet-NaN addend with infinity times zero gives the default NaN. */                            \
    if (isnan_##BITS(ua) && !issnan_##BITS(ua) &&                                                        \
        ((__builtin_isinf(op1) && op2 == 0) || (op1 == 0 && __builtin_isinf(op2)))) res = (U)DNAN;                           \
    return res;                                                                                          \
}                                                                                                        \
/* FZ: subnormal inputs count as zero of the same sign (FPUnpack). Only needed where an operand's  \
 * bits are returned as the result; arithmetic gets it from the host mode. */                          \
static inline T fp_flush_##BITS(const CpuState *c, T a) {                                                \
    U u = TOU(a);                                                                                        \
    if ((c->fpcr & FPCR_FZ) && !(u & ((U)DNAN & ~(U)QBIT)) && (u & ~((U)1 << (BITS - 1))))               \
        return FROMU(u & ((U)1 << (BITS - 1)));                                                          \
    return a;                                                                                            \
}                                                                                                        \
static inline U fp_max_##BITS(const CpuState *c, T a, T b) {                                             \
    if (a != a || b != b) return fp_nan2_##BITS(c, TOU(a), TOU(b));                                      \
    a = fp_flush_##BITS(c, a); b = fp_flush_##BITS(c, b);                                                \
    if (a == b) return TOU(a) & TOU(b);  /* max(+0, -0) = +0 */                                          \
    return a > b ? TOU(a) : TOU(b);                                                                      \
}                                                                                                        \
static inline U fp_min_##BITS(const CpuState *c, T a, T b) {                                             \
    if (a != a || b != b) return fp_nan2_##BITS(c, TOU(a), TOU(b));                                      \
    a = fp_flush_##BITS(c, a); b = fp_flush_##BITS(c, b);                                                \
    if (a == b) return TOU(a) | TOU(b);  /* min(+0, -0) = -0 */                                          \
    return a < b ? TOU(a) : TOU(b);                                                                      \
}                                                                                                        \
/* FPMaxNum / FPMinNum: a quiet NaN against a number loses. */                                          \
static inline U fp_maxnm_##BITS(const CpuState *c, T a, T b) {                                           \
    U ua = TOU(a), ub = TOU(b);                                                                          \
    int qa = isnan_##BITS(ua) && !issnan_##BITS(ua), qb = isnan_##BITS(ub) && !issnan_##BITS(ub);        \
    if (qa && !qb) a = -INFINITY; else if (qb && !qa) b = -INFINITY;                                     \
    return fp_max_##BITS(c, a, b);                                                                       \
}                                                                                                        \
static inline U fp_minnm_##BITS(const CpuState *c, T a, T b) {                                           \
    U ua = TOU(a), ub = TOU(b);                                                                          \
    int qa = isnan_##BITS(ua) && !issnan_##BITS(ua), qb = isnan_##BITS(ub) && !issnan_##BITS(ub);        \
    if (qa && !qb) a = INFINITY; else if (qb && !qa) b = INFINITY;                                       \
    return fp_min_##BITS(c, a, b);                                                                       \
}                                                                                                        \
static inline U fp_sqrt_##BITS(const CpuState *c, T a) {                                                 \
    U ur = TOU(sqrt##SUFFIX_##BITS(a));                                                                  \
    return __builtin_expect(!isnan_##BITS(ur), 1) ? ur : fp_nan1_##BITS(c, TOU(a));                      \
}                                                                                                        \
/* FRINTx: rm 0 N (ties even), 1 P, 2 M, 3 Z, 4 A (ties away), 5 X/I (FPCR rounding mode). */       \
static inline U fp_rint_##BITS(const CpuState *c, T a, int rm) {                                         \
    if (a != a) return fp_nan1_##BITS(c, TOU(a));                                                        \
    switch (rm) {                                                                                        \
    case 1: return TOU(ceil##SUFFIX_##BITS(a));                                                          \
    case 2: return TOU(floor##SUFFIX_##BITS(a));                                                         \
    case 3: return TOU(trunc##SUFFIX_##BITS(a));                                                         \
    case 4: return TOU(round##SUFFIX_##BITS(a));                                                         \
    case 5: return TOU(nearbyint##SUFFIX_##BITS(a));  /* FRINTX, FRINTI: FPCR rounding mode */          \
    default: return TOU(__builtin_roundeven##SUFFIX_##BITS(a));                                          \
    }                                                                                                    \
}                                                                                                        \
/* FPCompare -> NZCV: unordered 0011, equal 0110, less 1000, greater 0010. */                           \
static inline void fp_cmp_##BITS(Flags *c, T a, T b) {                                                \
    if (a != a || b != b) set_nzcv(c, 3);                                                                \
    else if (a == b) set_nzcv(c, 6);                                                                     \
    else if (a < b) set_nzcv(c, 8);                                                                      \
    else set_nzcv(c, 2);                                                                                 \
}

#define SUFFIX_32 f
#define SUFFIX_64
#define fmaSUFFIX_32 fmaf
#define fmaSUFFIX_64 fma
#define sqrtSUFFIX_32 sqrtf
#define sqrtSUFFIX_64 sqrt
#define ceilSUFFIX_32 ceilf
#define ceilSUFFIX_64 ceil
#define floorSUFFIX_32 floorf
#define floorSUFFIX_64 floor
#define truncSUFFIX_32 truncf
#define truncSUFFIX_64 trunc
#define roundSUFFIX_32 roundf
#define roundSUFFIX_64 round
#define __builtin_roundevenSUFFIX_32 __builtin_roundevenf
#define nearbyintSUFFIX_32 nearbyintf
#define nearbyintSUFFIX_64 nearbyint
#define __builtin_roundevenSUFFIX_64 __builtin_roundeven
FP_TEMPLATE(float, uint32_t, 32, 0x00400000u, 0x7fc00000u, f2u, u2f)
FP_TEMPLATE(double, uint64_t, 64, 0x0008000000000000ull, 0x7ff8000000000000ull, d2u, u2d)
#undef FP_TEMPLATE

/* ---- conversions between precisions (FPConvert; NaNs keep sign and top payload bits) ---- */
static inline uint64_t fp_cvt_s2d(const CpuState *c, float a) {
    uint32_t u = f2u(a);
    if (!isnan_32(u)) return d2u((double)a);
    if (c->fpcr & FPCR_DN) return 0x7ff8000000000000ull;
    return ((uint64_t)(u >> 31) << 63) | 0x7ff8000000000000ull | ((uint64_t)(u & 0x3fffff) << 29);
}
static inline uint32_t fp_cvt_d2s(const CpuState *c, double a) {
    uint64_t u = d2u(a);
    if (!isnan_64(u)) return f2u((float)a);
    if (c->fpcr & FPCR_DN) return 0x7fc00000u;
    return (uint32_t)((u >> 63) << 31) | 0x7fc00000u | (uint32_t)((u >> 29) & 0x3fffff);
}
/* IEEE half: written from the format definition (1 sign, 5 exponent, 10 fraction bits). */
static inline uint32_t fp_h2s(const CpuState *c, uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 0x3ff;
    if (e == 31) {
        if (!m) return s | 0x7f800000u;
        if (c->fpcr & FPCR_DN) return 0x7fc00000u;
        return s | 0x7fc00000u | (m << 13);
    }
    if (e == 0) return f2u((float)m * 0x1p-24f) | s;  /* zero or subnormal: exact in single */
    return s | ((e + 112) << 23) | (m << 13);
}
static inline uint16_t fp_s2h(const CpuState *c, float a) {  /* round to nearest even */
    a = fp_flush_32(c, a);
    uint32_t u = f2u(a), s = (u >> 16) & 0x8000;
    if (isnan_32(u)) return (c->fpcr & FPCR_DN) ? 0x7e00 : (uint16_t)(s | 0x7e00 | ((u >> 13) & 0x1ff));
    float x = fabsf(a);
    if (x >= 65520.0f) return (uint16_t)(s | 0x7c00);            /* overflow (and infinity) */
    if (x < 0x1p-14f) {                                           /* subnormal half or zero */
        uint32_t m = (uint32_t)__builtin_roundevenf(x * 0x1p24f); /* exact scaling, then RNE */
        return (uint16_t)(s | m);                                 /* m == 0x400 rolls into the smallest normal */
    }
    uint32_t ax = u & 0x7fffffff;
    uint32_t r = ax + 0x0fff + ((ax >> 13) & 1);                  /* RNE at bit 13 */
    return (uint16_t)(s | (((r >> 13) - (112 << 10)) & 0x7fff));
}
static inline uint64_t fp_h2d(const CpuState *c, uint16_t h) {
    uint32_t e = (h >> 10) & 31, m = h & 0x3ff;
    if (e == 31 && m) {
        if (c->fpcr & FPCR_DN) return 0x7ff8000000000000ull;
        return ((uint64_t)(h >> 15) << 63) | 0x7ff8000000000000ull | ((uint64_t)m << 42);
    }
    return d2u((double)u2f(fp_h2s(c, h)));  /* not a NaN: the widening is exact */
}
static inline uint16_t fp_d2h(const CpuState *c, double a) {
    a = fp_flush_64(c, a);
    uint64_t u = d2u(a);
    if (isnan_64(u)) return (c->fpcr & FPCR_DN) ? 0x7e00 : (uint16_t)(((u >> 48) & 0x8000) | 0x7e00 | ((u >> 42) & 0x1ff));
    /* Direct rounding from double (going through single would round twice). */
    uint16_t s = (uint16_t)((u >> 48) & 0x8000);
    double x = fabs(a);
    if (x >= 65520.0) return s | 0x7c00;
    if (x < 0x1p-14) return s | (uint16_t)__builtin_roundeven(x * 0x1p24);
    int e;
    double m = frexp(x, &e);                       /* x = m * 2^e, m in [0.5, 1) */
    double q = __builtin_roundeven(ldexp(m, 11));  /* 11 significant bits, RNE */
    if (q >= 2048.0) { q /= 2; e++; }
    if (e + 14 >= 31) return s | 0x7c00;
    return s | (uint16_t)(((e + 14) << 10) | ((uint32_t)q & 0x3ff));
}

/* ---- float -> integer (FPToFixed): saturating, NaN -> 0. rm as for fp_rint. ---- */
static inline double fp_round_rm(double x, int rm) {
    switch (rm) {
    case 1: return ceil(x);
    case 2: return floor(x);
    case 3: return trunc(x);
    case 4: return round(x);
    default: return __builtin_roundeven(x);
    }
}
static inline int64_t fp_to_s64(double x, int rm, int fbits) {
    if (x != x) return 0;
    x = fp_round_rm(ldexp(x, fbits), rm);
    if (x >= 0x1p63) return INT64_MAX;
    if (x < -0x1p63) return INT64_MIN;
    return (int64_t)x;
}
static inline int32_t fp_to_s32(double x, int rm, int fbits) {
    if (x != x) return 0;
    x = fp_round_rm(ldexp(x, fbits), rm);
    if (x >= 0x1p31) return INT32_MAX;
    if (x < -0x1p31) return INT32_MIN;
    return (int32_t)x;
}
static inline uint64_t fp_to_u64(double x, int rm, int fbits) {
    if (x != x) return 0;
    x = fp_round_rm(ldexp(x, fbits), rm);
    if (x >= 0x1p64) return UINT64_MAX;
    if (x <= 0) return 0;
    return (uint64_t)x;
}
static inline uint32_t fp_to_u32(double x, int rm, int fbits) {
    if (x != x) return 0;
    x = fp_round_rm(ldexp(x, fbits), rm);
    if (x >= 0x1p32) return UINT32_MAX;
    if (x <= 0) return 0;
    return (uint32_t)x;
}
/* Single-precision inputs convert to double exactly, so the same routines serve both. Rounding a
 * 64-bit integer from a double input is exact: |x| < 2^64 needs at most 53 significant bits. */

#endif
