// The prepared shaders as one file (ours, D-106): spirv.pak, written by tools/ps5/pack-spirv.py from the translator's
// <key>.spv / <key>.res.json / <key>.cs.spv files. A packaged PS5 title ships it in place of ~23 000 loose files.
//   header (32 bytes): "MKWSPAK1", u32 version 1, u32 entry count, u64 index offset, u32 entry size 56, u32 0
//   index (sorted by key, then kind): key[32], u8 kind, u8 codec (0 stored, 1 zstd frame), u16 0, u32 size,
//   u32 stored size, u32 0, u64 offset
// The index is read once; entries are read with pread (any thread) and unpacked into a buffer of their own.
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#include "gfx_spirv_pack.h"
#include "host.h"
#include "platform/platform.h"

#define ENTRY_SIZE 56

static PlatFile *g_file;
static uint8_t *g_index;   // count * ENTRY_SIZE bytes
static uint32_t g_count;
static uint64_t g_index_off;

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

int gfx_spirv_pack_open(const char *path) {
    if (g_file) return 1;
    PlatFile *f = plat_file_open(path);
    if (!f) return 0;
    uint8_t h[32];
    const char *why = NULL;
    uint64_t index_bytes = 0;
    if (plat_file_pread(f, h, sizeof h, 0) != (int64_t)sizeof h || memcmp(h, "MKWSPAK1", 8)) why = "not a shader pack";
    else if (rd32(h + 8) != 1 || rd32(h + 24) != ENTRY_SIZE) why = "another version of the format";
    else {
        g_count = rd32(h + 12);
        g_index_off = rd64(h + 16);
        index_bytes = (uint64_t)g_count * ENTRY_SIZE;
        if (!g_count || index_bytes > (64u << 20) || g_index_off < sizeof h) why = "a damaged header";
        else if (!(g_index = malloc((size_t)index_bytes))) why = "no memory for the index";
        else if (plat_file_pread(f, g_index, (uint32_t)index_bytes, g_index_off) != (int64_t)index_bytes) why = "a short index";
    }
    if (why) {
        rt_log("gfx_shader: %s: %s; not used", path, why);
        free(g_index);
        g_index = NULL;
        g_count = 0;
        plat_file_close(f);
        return 0;
    }
    g_file = f;
    rt_log("gfx_shader: shader pack %s: %u entries", path, g_count);
    return 1;
}

int gfx_spirv_pack_active(void) { return g_file != NULL; }

static int cmp_entry(const uint8_t key[32], int kind, const uint8_t *e) {
    int c = memcmp(key, e, 32);
    return c ? c : kind - (int)e[32];
}

uint8_t *gfx_spirv_pack_read(const uint8_t key[32], int kind, uint64_t *size) {
    if (!g_file) return NULL;
    uint32_t lo = 0, hi = g_count;
    const uint8_t *e = NULL;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const uint8_t *m = g_index + (size_t)mid * ENTRY_SIZE;
        int c = cmp_entry(key, kind, m);
        if (!c) { e = m; break; }
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    if (!e) return NULL;
    uint32_t codec = e[33], raw = rd32(e + 36), stored = rd32(e + 40);
    uint64_t off = rd64(e + 48);
    if (off + stored > g_index_off || raw > (256u << 20) || (codec == 0 && stored != raw) || codec > 1) return NULL;
    uint8_t *z = codec ? malloc(stored ? stored : 1) : NULL;
    uint8_t *out = malloc((size_t)raw + 1);   // NUL-terminated as plat_file_read's (the reflection is parsed as text)
    int ok = out && (!codec || z);
    uint8_t *dst = codec ? z : out;
    if (ok && stored && plat_file_pread(g_file, dst, stored, off) != (int64_t)stored) ok = 0;
    if (ok && codec) {   // the frame carries its checksum: a damaged entry fails here
        size_t n = ZSTD_decompress(out, raw, z, stored);
        ok = !ZSTD_isError(n) && n == raw;
    }
    free(z);
    if (!ok) {
        free(out);
        return NULL;
    }
    out[raw] = 0;
    *size = raw;
    return out;
}
