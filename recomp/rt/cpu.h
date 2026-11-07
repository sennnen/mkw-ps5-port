/* Guest CPU state and helpers used by lifted code.
 *
 * Every lifted function has the signature `void f(CpuState *c)`. Guest memory is reached through
 * MEM(addr) = host pointer (addr + rt_mem_offset): on the console rt_mem_offset is the base of
 * the reserved guest address range; in the Mac differential tests it is 0 (guest == host).
 *
 * Semantics follow the Arm Architecture Reference Manual (A-profile) pseudocode. This header is
 * plain C11 with GCC/Clang builtins so the same lifted code builds for arm64 (tests) and
 * x86_64 (PS5).
 */
#ifndef MKW_RT_CPU_H
#define MKW_RT_CPU_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CpuState {
    uint64_t x[31];   /* x0..x30 */
    uint64_t sp;
    uint64_t pc;      /* set on indirect transfers and returns; otherwise unused */
    uint8_t n, z, c, v;
    uint32_t fpcr, fpsr;
    uint64_t tpidr_el0, tpidrro_el0;
    /* Local exclusive monitor (LDXR/STXR), see rt_store_exclusive. */
    uint64_t excl_addr;
    uint64_t excl_val[2];
    uint32_t excl_size;
    uint32_t excl_valid;
    _Alignas(16) uint8_t vreg[32][16];
} CpuState;

extern uintptr_t rt_mem_offset;
/* Base the lifted code's PC-relative values are computed from (image load address). Lifted code
 * writes PC values as RT_PC(offset); a build for a fixed load address may define RT_PC itself. */
extern uint64_t rt_image_base;
#ifndef RT_PC
#define RT_PC(off) (rt_image_base + (uint64_t)(off))
#endif

/* Provided by the runtime (or the test harness). Unknown transfers fail loudly there. */
void rt_call_indirect(CpuState *c, uint64_t target);      /* BLR, or BL to an unlifted target */
void rt_branch_indirect(CpuState *c, uint64_t target);    /* BR / tail jumps out of a function */
void rt_svc(CpuState *c, uint32_t imm);
void rt_brk(CpuState *c, uint32_t imm, uint64_t pc);
void rt_unimplemented(CpuState *c, uint64_t pc, uint32_t insn);
void rt_udf(CpuState *c, uint64_t pc, uint32_t imm);  /* permanently undefined: the game's traps */
uint64_t rt_read_sysreg(CpuState *c, uint32_t enc);
void rt_write_sysreg(CpuState *c, uint32_t enc, uint64_t v);

/* ---- memory ---- */
#define MEM(a) ((uint8_t *)(uintptr_t)((uint64_t)(a) + (uint64_t)rt_mem_offset))
static inline uint8_t  rd8(uint64_t a)  { return *MEM(a); }
static inline uint16_t rd16(uint64_t a) { uint16_t v; memcpy(&v, MEM(a), 2); return v; }
static inline uint32_t rd32(uint64_t a) { uint32_t v; memcpy(&v, MEM(a), 4); return v; }
static inline uint64_t rd64(uint64_t a) { uint64_t v; memcpy(&v, MEM(a), 8); return v; }
static inline void wr8(uint64_t a, uint8_t v)   { *MEM(a) = v; }
static inline void wr16(uint64_t a, uint16_t v) { memcpy(MEM(a), &v, 2); }
static inline void wr32(uint64_t a, uint32_t v) { memcpy(MEM(a), &v, 4); }
static inline void wr64(uint64_t a, uint64_t v) { memcpy(MEM(a), &v, 8); }

/* ---- flags ---- */
static inline uint64_t add64_flags(CpuState *c, uint64_t a, uint64_t b, unsigned cin) {
    unsigned __int128 u = (unsigned __int128)a + b + cin;
    uint64_t r = (uint64_t)u;
    c->n = r >> 63; c->z = r == 0; c->c = (uint8_t)(u >> 64);
    c->v = (uint8_t)((~(a ^ b) & (a ^ r)) >> 63);
    return r;
}
static inline uint32_t add32_flags(CpuState *c, uint32_t a, uint32_t b, unsigned cin) {
    uint64_t u = (uint64_t)a + b + cin;
    uint32_t r = (uint32_t)u;
    c->n = r >> 31; c->z = r == 0; c->c = (uint8_t)(u >> 32);
    c->v = (uint8_t)((~(a ^ b) & (a ^ r)) >> 31);
    return r;
}
static inline void logic64_flags(CpuState *c, uint64_t r) { c->n = r >> 63; c->z = r == 0; c->c = 0; c->v = 0; }
static inline void logic32_flags(CpuState *c, uint32_t r) { c->n = r >> 31; c->z = r == 0; c->c = 0; c->v = 0; }
static inline void set_nzcv(CpuState *c, unsigned nzcv) {
    c->n = (nzcv >> 3) & 1; c->z = (nzcv >> 2) & 1; c->c = (nzcv >> 1) & 1; c->v = nzcv & 1;
}
static inline uint64_t get_nzcv(const CpuState *c) {
    return ((uint64_t)c->n << 31) | ((uint64_t)c->z << 30) | ((uint64_t)c->c << 29) | ((uint64_t)c->v << 28);
}
static inline int cond_holds(const CpuState *c, unsigned cond) {
    int r;
    switch (cond >> 1) {
    case 0: r = c->z; break;                          /* EQ/NE */
    case 1: r = c->c; break;                          /* CS/CC */
    case 2: r = c->n; break;                          /* MI/PL */
    case 3: r = c->v; break;                          /* VS/VC */
    case 4: r = c->c && !c->z; break;                 /* HI/LS */
    case 5: r = c->n == c->v; break;                  /* GE/LT */
    case 6: r = c->n == c->v && !c->z; break;         /* GT/LE */
    default: r = 1; break;                            /* AL/NV */
    }
    if ((cond & 1) && cond != 15) r = !r;
    return r;
}

/* ---- integer helpers ---- */
static inline uint64_t ror64(uint64_t v, unsigned s) { s &= 63; return s ? (v >> s) | (v << (64 - s)) : v; }
static inline uint32_t ror32(uint32_t v, unsigned s) { s &= 31; return s ? (v >> s) | (v << (32 - s)) : v; }
static inline uint64_t asr64(uint64_t v, unsigned s) { return (uint64_t)((int64_t)v >> (s & 63)); }
static inline uint32_t asr32(uint32_t v, unsigned s) { return (uint32_t)((int32_t)v >> (s & 31)); }
static inline uint64_t clz64(uint64_t v) { return v ? (uint64_t)__builtin_clzll(v) : 64; }
static inline uint32_t clz32(uint32_t v) { return v ? (uint32_t)__builtin_clz(v) : 32; }
/* CountLeadingSignBits(x) = CountLeadingZeroBits(x<N-1:1> EOR x<N-2:0>) */
static inline uint64_t cls64(uint64_t v) { return clz64((v ^ (v << 1)) | 1); }
static inline uint32_t cls32(uint32_t v) { return clz32((v ^ (v << 1)) | 1); }
static inline uint64_t rbit64(uint64_t v) {
    v = ((v >> 1) & 0x5555555555555555ull) | ((v & 0x5555555555555555ull) << 1);
    v = ((v >> 2) & 0x3333333333333333ull) | ((v & 0x3333333333333333ull) << 2);
    v = ((v >> 4) & 0x0f0f0f0f0f0f0f0full) | ((v & 0x0f0f0f0f0f0f0f0full) << 4);
    return __builtin_bswap64(v);
}
static inline uint32_t rbit32(uint32_t v) { return (uint32_t)(rbit64(v) >> 32); }
static inline uint64_t rev16_64(uint64_t v) { return ((v >> 8) & 0x00ff00ff00ff00ffull) | ((v & 0x00ff00ff00ff00ffull) << 8); }
static inline uint64_t rev32_64(uint64_t v) { uint64_t b = __builtin_bswap64(v); return (b >> 32) | (b << 32); }
static inline uint64_t udiv64(uint64_t a, uint64_t b) { return b ? a / b : 0; }
static inline uint32_t udiv32(uint32_t a, uint32_t b) { return b ? a / b : 0; }
static inline uint64_t sdiv64(uint64_t a, uint64_t b) {
    if (b == 0) return 0;
    if ((int64_t)a == INT64_MIN && (int64_t)b == -1) return a;
    return (uint64_t)((int64_t)a / (int64_t)b);
}
static inline uint32_t sdiv32(uint32_t a, uint32_t b) {
    if (b == 0) return 0;
    if ((int32_t)a == INT32_MIN && (int32_t)b == -1) return a;
    return (uint32_t)((int32_t)a / (int32_t)b);
}
static inline uint64_t umulh64(uint64_t a, uint64_t b) { return (uint64_t)(((unsigned __int128)a * b) >> 64); }
static inline uint64_t smulh64(uint64_t a, uint64_t b) { return (uint64_t)(((__int128)(int64_t)a * (int64_t)b) >> 64); }

/* ---- exclusives ----
 * The local monitor is modelled per guest thread: LDXR records address and value, STXR succeeds
 * only if the monitor is armed for that address and an atomic compare-exchange against the
 * recorded value succeeds. This is stronger than "any store clears the monitor" in one respect
 * (an intervening store of the same value is not detected: ABA), which real hardware would
 * detect. Recorded in docs/DECISIONS.md. */
static inline uint64_t ld_excl(CpuState *c, uint64_t a, unsigned size, int acquire) {
    uint64_t v = 0;
    int mo = acquire ? __ATOMIC_ACQUIRE : __ATOMIC_RELAXED;
    switch (size) {
    case 1: v = __atomic_load_n((uint8_t *)MEM(a), mo); break;
    case 2: v = __atomic_load_n((uint16_t *)MEM(a), mo); break;
    case 4: v = __atomic_load_n((uint32_t *)MEM(a), mo); break;
    default: v = __atomic_load_n((uint64_t *)MEM(a), mo); break;
    }
    c->excl_addr = a; c->excl_size = size; c->excl_val[0] = v; c->excl_valid = 1;
    return v;
}
static inline uint32_t st_excl(CpuState *c, uint64_t a, unsigned size, uint64_t v, int release) {
    if (!c->excl_valid || c->excl_addr != a || c->excl_size != size) { c->excl_valid = 0; return 1; }
    c->excl_valid = 0;
    int mo = release ? __ATOMIC_SEQ_CST : __ATOMIC_RELAXED;
    int ok;
    switch (size) {
    case 1: { uint8_t e = (uint8_t)c->excl_val[0]; ok = __atomic_compare_exchange_n((uint8_t *)MEM(a), &e, (uint8_t)v, 0, mo, __ATOMIC_RELAXED); break; }
    case 2: { uint16_t e = (uint16_t)c->excl_val[0]; ok = __atomic_compare_exchange_n((uint16_t *)MEM(a), &e, (uint16_t)v, 0, mo, __ATOMIC_RELAXED); break; }
    case 4: { uint32_t e = (uint32_t)c->excl_val[0]; ok = __atomic_compare_exchange_n((uint32_t *)MEM(a), &e, (uint32_t)v, 0, mo, __ATOMIC_RELAXED); break; }
    default: { uint64_t e = c->excl_val[0]; ok = __atomic_compare_exchange_n((uint64_t *)MEM(a), &e, v, 0, mo, __ATOMIC_RELAXED); break; }
    }
    return ok ? 0 : 1;
}

/* ---- LSE atomics: return the old value ---- */
/* A failed CASA/CASAL still reads with acquire semantics; a release-only success order has no
 * acquire part, so its failure order is relaxed. */
static inline int rt_fail_order(int mo) {
    return (mo == __ATOMIC_RELEASE || mo == __ATOMIC_RELAXED) ? __ATOMIC_RELAXED : __ATOMIC_ACQUIRE;
}
#define RT_ATOMIC_OPS(bits)                                                                              \
static inline uint##bits##_t at_add##bits(uint64_t a, uint##bits##_t v, int mo) { return __atomic_fetch_add((uint##bits##_t *)MEM(a), v, mo); } \
static inline uint##bits##_t at_clr##bits(uint64_t a, uint##bits##_t v, int mo) { return __atomic_fetch_and((uint##bits##_t *)MEM(a), (uint##bits##_t)~v, mo); } \
static inline uint##bits##_t at_eor##bits(uint64_t a, uint##bits##_t v, int mo) { return __atomic_fetch_xor((uint##bits##_t *)MEM(a), v, mo); } \
static inline uint##bits##_t at_set##bits(uint64_t a, uint##bits##_t v, int mo) { return __atomic_fetch_or((uint##bits##_t *)MEM(a), v, mo); } \
static inline uint##bits##_t at_swp##bits(uint64_t a, uint##bits##_t v, int mo) { return __atomic_exchange_n((uint##bits##_t *)MEM(a), v, mo); } \
static inline uint##bits##_t at_cas##bits(uint64_t a, uint##bits##_t expect, uint##bits##_t v, int mo) { \
    uint##bits##_t e = expect; __atomic_compare_exchange_n((uint##bits##_t *)MEM(a), &e, v, 0, mo, rt_fail_order(mo)); return e; } \
static inline uint##bits##_t at_smax##bits(uint64_t a, uint##bits##_t v, int mo) {                         \
    uint##bits##_t o = __atomic_load_n((uint##bits##_t *)MEM(a), __ATOMIC_RELAXED);                           \
    while (!__atomic_compare_exchange_n((uint##bits##_t *)MEM(a), &o, (int##bits##_t)o > (int##bits##_t)v ? o : v, 1, mo, __ATOMIC_RELAXED)) {} \
    return o; }                                                                                          \
static inline uint##bits##_t at_smin##bits(uint64_t a, uint##bits##_t v, int mo) {                         \
    uint##bits##_t o = __atomic_load_n((uint##bits##_t *)MEM(a), __ATOMIC_RELAXED);                           \
    while (!__atomic_compare_exchange_n((uint##bits##_t *)MEM(a), &o, (int##bits##_t)o < (int##bits##_t)v ? o : v, 1, mo, __ATOMIC_RELAXED)) {} \
    return o; }                                                                                          \
static inline uint##bits##_t at_umax##bits(uint64_t a, uint##bits##_t v, int mo) {                         \
    uint##bits##_t o = __atomic_load_n((uint##bits##_t *)MEM(a), __ATOMIC_RELAXED);                           \
    while (!__atomic_compare_exchange_n((uint##bits##_t *)MEM(a), &o, o > v ? o : v, 1, mo, __ATOMIC_RELAXED)) {} \
    return o; }                                                                                          \
static inline uint##bits##_t at_umin##bits(uint64_t a, uint##bits##_t v, int mo) {                         \
    uint##bits##_t o = __atomic_load_n((uint##bits##_t *)MEM(a), __ATOMIC_RELAXED);                           \
    while (!__atomic_compare_exchange_n((uint##bits##_t *)MEM(a), &o, o < v ? o : v, 1, mo, __ATOMIC_RELAXED)) {} \
    return o; }
RT_ATOMIC_OPS(8)
RT_ATOMIC_OPS(16)
RT_ATOMIC_OPS(32)
RT_ATOMIC_OPS(64)
#undef RT_ATOMIC_OPS

/* CASP: compare-and-swap of a register pair (16 bytes; 8 for the 32-bit form). The x86 build
 * needs CMPXCHG16B (-mcx16; present on the console, HARDWARE.md). Returns the old value. */
static inline unsigned __int128 at_cas128(uint64_t a, unsigned __int128 expect, unsigned __int128 v, int mo) {
    unsigned __int128 e = expect;
    __atomic_compare_exchange_n((unsigned __int128 *)MEM(a), &e, v, 0, mo, rt_fail_order(mo));
    return e;
}

#define RT_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)

#include "fp.h"
#include "neon.h"

#ifdef __cplusplus
}
#endif
#endif
