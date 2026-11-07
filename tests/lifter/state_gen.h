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
    for (int i = 0; i < 32; i++)
        for (int j = 0; j < 16; j += 8) { uint64_t v = tg_next(&s); memcpy(&t->q[i][j], &v, 8); }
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
