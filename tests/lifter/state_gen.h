/* Deterministic random initial states for lifter tests. Shared by the Mac differential harness
 * and the PS5 re-run, so both start every vector from the same state. */
#ifndef MKW_STATE_GEN_H
#define MKW_STATE_GEN_H
#include <stdint.h>
#include <string.h>

#define MEM_SIZE 4096
enum { K_LIT, K_MEM, K_END, K_STUB, K_RANGE, K_HIRANGE };
typedef struct { int8_t reg; uint8_t kind; uint64_t a, b; } Override;  /* reg 31 = sp */

typedef struct TestState {
    uint64_t x[31];
    uint64_t sp;
    uint64_t nzcv;           /* bits 31:28 */
    uint8_t q[32][16];
} TestState;

static inline uint64_t tg_next(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return *s = x;
}
static const uint64_t kSpecial[] = {
    0, 1, 2, 31, 32, 63, 64, 0x7fffffffull, 0x80000000ull, 0xffffffffull, 0x100000000ull,
    0x7fffffffffffffffull, 0x8000000000000000ull, 0xfffffffffffffffeull, 0xffffffffffffffffull,
    0xffffffff80000000ull, 0x00000000ffff0000ull,
};
typedef struct CpuState CpuState;
typedef struct {
    const char *name;
    const uint8_t *blob;
    uint32_t blob_len, entry, snip, end, stub;
    void (*lifted)(CpuState *);
    const Override *ov;
    uint32_t nov, nvectors;
} Case;

/* Guest layout of a run: every case's blob at a 16 KiB-aligned offset, then the test buffer. */
#define CASE_SLOT(len) (((uint64_t)(len) + 0x3fff) & ~0x3fffull)
#define MEM_SLOT 0x4000

static inline uint64_t fnv1a(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}

/* Golden file: GoldenHeader, then one GoldenRecord per vector (native results on the Mac). */
typedef struct { uint64_t magic, region, total, nrecords; } GoldenHeader;
typedef struct {
    uint32_t ci, vi;
    uint64_t x[31], sp, nzcv;
    uint64_t q_hash, mem_hash;
} GoldenRecord;
#define GOLDEN_MAGIC 0x31544c4f47574b4dull /* "MKWGOLT1" */

/* Floating-point values that exercise Arm's special cases: signed zeros, infinities, quiet and
 * signalling NaNs with payloads and both signs, subnormals, extremes, integer-conversion limits,
 * halfway rounding cases. */
static const uint32_t kF32[] = {
    0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00001,
    0x7fa12345, 0xff812345, 0x00000001, 0x807fffff, 0x00800000, 0x7f7fffff, 0x3f000000, 0xbf000000,
    0x3fc00000, 0x40200000, 0xc0200000, 0x4f000000, 0xcf000000, 0x4f800000, 0x5f000000, 0xdf000000,
    0x5f800000, 0x4effffff, 0x477fe000, 0x477ff000, 0x33800000, 0x38800000, 0x4b000001, 0x40490fdb,
};
static const uint64_t kF64[] = {
    0x0000000000000000ull, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
    0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull, 0xfff8000000000123ull,
    0x7ff4000000abcdefull, 0xfff0000000000001ull, 0x0000000000000001ull, 0x800fffffffffffffull,
    0x0010000000000000ull, 0x7fefffffffffffffull, 0x3fe0000000000000ull, 0x3ff8000000000000ull,
    0x4004000000000000ull, 0xc004000000000000ull, 0x41e0000000000000ull, 0xc1e0000000000000ull,
    0x41f0000000000000ull, 0x43e0000000000000ull, 0xc3e0000000000000ull, 0x43f0000000000000ull,
    0x41dfffffffffffffull, 0x40effc0000000000ull, 0x40effe0000000000ull, 0x36a0000000000000ull,
    0x3e70000000000000ull, 0x3f1000000000000bull, 0x47efffffe0000000ull, 0x400921fb54442d18ull,
};
static inline uint32_t tg_f32(uint64_t *s) {
    uint64_t r = tg_next(s);
    switch (r % 4) {
    case 0: return kF32[tg_next(s) % (sizeof kF32 / sizeof kF32[0])];
    case 1: { float f = (float)((int32_t)(tg_next(s) % 2001) - 1000) / (float)(1u << (tg_next(s) % 12)); uint32_t u; memcpy(&u, &f, 4); return u; }
    default: return (uint32_t)tg_next(s);
    }
}
static inline uint64_t tg_f64(uint64_t *s) {
    uint64_t r = tg_next(s);
    switch (r % 4) {
    case 0: return kF64[tg_next(s) % (sizeof kF64 / sizeof kF64[0])];
    case 1: { double f = (double)((int64_t)(tg_next(s) % 200001) - 100000) / (double)(1u << (tg_next(s) % 20)); uint64_t u; memcpy(&u, &f, 8); return u; }
    default: return tg_next(s);
    }
}

/* addr_mem/end/stub: where the test buffer, snippet end and stub are in this run. */
static inline void tg_state(uint64_t seed, const Override *ov, unsigned nov, uint64_t addr_mem,
                            uint64_t addr_end, uint64_t addr_stub, TestState *t, uint8_t *mem) {
    uint64_t s = seed * 0x9e3779b97f4a7c15ull + 0x632be59bd9b4e019ull;
    for (int i = 0; i < 31; i++) {
        uint64_t r = tg_next(&s), pick = r % 6;
        if (pick < 2) t->x[i] = kSpecial[tg_next(&s) % (sizeof kSpecial / sizeof kSpecial[0])];
        else if (pick == 2) t->x[i] = (uint32_t)tg_next(&s);
        else if (pick == 3) t->x[i] = tg_next(&s) & 0xff;
        else t->x[i] = tg_next(&s);
    }
    t->sp = addr_mem + 2048;
    t->nzcv = (tg_next(&s) & 0xf) << 28;
    for (int i = 0; i < 32; i++) {
        uint64_t mode = tg_next(&s) % 3;
        for (int j = 0; j < 16; j += 8) {
            uint64_t v;
            if (mode == 0) v = tg_next(&s);
            else if (mode == 1) { uint64_t lo = tg_f32(&s); uint64_t hi = tg_f32(&s); v = lo | (hi << 32); }  /* sequenced: same on every compiler */
            else v = tg_f64(&s);
            memcpy(&t->q[i][j], &v, 8);
        }
    }
    for (unsigned i = 0; i < nov; i++) {
        uint64_t v = 0;
        switch (ov[i].kind) {
        case K_LIT: v = ov[i].a; break;
        case K_MEM: v = addr_mem + ov[i].a; break;
        case K_END: v = addr_end; break;
        case K_STUB: v = addr_stub; break;
        case K_RANGE: v = ov[i].a + tg_next(&s) % (ov[i].b - ov[i].a + 1); break;
        case K_HIRANGE: v = (tg_next(&s) << 32) | (uint32_t)(ov[i].a + tg_next(&s) % (ov[i].b - ov[i].a + 1)); break;
        }
        if (ov[i].reg == 31) t->sp = v; else t->x[ov[i].reg] = v;
    }
    for (int i = 0; i < MEM_SIZE; i += 8) { uint64_t v = tg_next(&s); memcpy(mem + i, &v, 8); }
}
#endif
