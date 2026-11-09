/* nvsh shader cache: the game's programs translated offline (`nvsh cache`), looked up at run time
 * by the hash of their machine code. Plain C, header only, so the runtime needs no C++ (D-034).
 *
 * File layout (little-endian, all offsets from the start of the file):
 *   NvshCacheHeader
 *   NvshCacheEntry[count], sorted by hash
 *   per entry: NvshCacheReflect at reflect_offset, SPIR-V words at spirv_offset (4-byte aligned)
 * Entries for programs that did not translate have spirv_words = 0 and the reason in
 * reflect.message. The file is derived from game data: it lives outside the repository. */
#ifndef NVSH_CACHE_H
#define NVSH_CACHE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nvsh.h"

#define NVSH_CACHE_MAGIC 0x48434853564e4d4bull /* "KMNVSHCH" */
#define NVSH_CACHE_VERSION 3u

typedef struct {
    uint64_t magic;
    uint32_t version;
    uint32_t count;
    uint32_t flags;      /* NVSH_FLAG_* the programs were translated with */
    uint32_t reserved[3];
} NvshCacheHeader;

typedef struct {
    uint64_t hash;           /* nvsh_cache_hash of the program */
    uint32_t status;         /* NVSH_* status of the translation */
    uint32_t spirv_words;    /* 0 if not translated */
    uint64_t spirv_offset;
    uint64_t reflect_offset; /* NvshCacheReflect */
} NvshCacheEntry;

/* NvshOutput without the pointer: reflection the runtime needs to bind resources. */
typedef struct {
    uint32_t status, notes, stage;
    uint32_t input_count;
    NvshVarying inputs[NVSH_MAX_VARYINGS];
    uint32_t output_count;
    NvshVarying outputs[NVSH_MAX_VARYINGS];
    uint32_t builtin_inputs, builtin_outputs;
    uint32_t cbuf_count;
    NvshCbuf cbufs[NVSH_MAX_CBUFS];
    uint32_t texture_count;
    NvshTexture textures[NVSH_MAX_TEXTURES];
    int32_t error_index;
    uint32_t code_bytes;
    char message[256];
    uint32_t ssbo_mask;  /* version 2 */
    uint32_t ssbo_written;  /* version 3: storage-buffer slots stored to */
    uint32_t image_count;   /* version 3: storage images */
    NvshTexture images[NVSH_MAX_IMAGES];
    uint32_t mesh_info;     /* task / mesh stages (D-045; was reserved, zero in older caches): NvshOutput.mesh_info */
    uint32_t reserved[1];
} NvshCacheReflect;

#ifdef __cplusplus
static_assert(sizeof(NvshCacheHeader) == 32 && sizeof(NvshCacheEntry) == 32, "cache layout");
#else
_Static_assert(sizeof(NvshCacheHeader) == 32 && sizeof(NvshCacheEntry) == 32, "cache layout");
#endif

/* The program's size in bytes (0x80-byte header + instructions up to and including the closing
 * branch-to-self), or 0 if no end is found within `limit` bytes. Same rule as the translator's
 * parse_program (gfx/shader/src/decode.cpp): BRA (op 0x147, form 4), guard PT, offset -16. */
static inline size_t nvsh_cache_program_size(const void *code, size_t limit) {
    const uint8_t *p = (const uint8_t *)code;
    for (size_t off = 0x80; off + 16 <= limit; off += 16) {
        uint64_t lo, hi;
        memcpy(&lo, p + off, 8);
        memcpy(&hi, p + off + 8, 8);
        unsigned op = (unsigned)(lo & 0x1ff), form = (unsigned)((lo >> 9) & 7), pred = (unsigned)((lo >> 12) & 7);
        int neg = (int)((lo >> 15) & 1);
        uint64_t raw = (lo >> 32) | ((hi & 0xffff) << 32); /* bits 32..79 */
        int64_t rel = (int64_t)(raw << 16) >> 16;
        if (op == 0x147 && form == 4 && pred == 7 && !neg && rel == -16) return off + 16;
    }
    return 0;
}

/* FNV-1a 64 over the program's bytes: the cache key (NvshOutput.code_hash, `nvsh extract` names). */
static inline uint64_t nvsh_cache_hash(const void *code, size_t size) {
    const uint8_t *p = (const uint8_t *)code;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < size; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

/* Binary search in a loaded cache; NULL if absent or the file is not a cache. */
static inline const NvshCacheEntry *nvsh_cache_find(const void *file, size_t size, uint64_t hash) {
    const NvshCacheHeader *h = (const NvshCacheHeader *)file;
    if (size < sizeof *h || h->magic != NVSH_CACHE_MAGIC || h->version != NVSH_CACHE_VERSION) return 0;
    if (sizeof *h + (uint64_t)h->count * sizeof(NvshCacheEntry) > size) return 0;
    const NvshCacheEntry *e = (const NvshCacheEntry *)(h + 1);
    size_t lo = 0, hi = h->count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (e[mid].hash < hash) lo = mid + 1;
        else hi = mid;
    }
    return lo < h->count && e[lo].hash == hash ? &e[lo] : 0;
}

#endif
