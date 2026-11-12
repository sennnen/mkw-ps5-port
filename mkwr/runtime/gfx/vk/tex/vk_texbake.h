// Baked textures (MKW_TEX_BAKED, ours, D-103): the GPU-ready form of the game's ASTC textures, made offline from the
// RomFS's BNTX files by tools/ps5/bake-textures.sh and found at upload by the content of the texture's storage. Shared
// by the runtime (vk_texbake.c, vk_tex_image.c) and the baker (tools/ps5/bake-textures.c): the file format, and the
// image kind create_tex picks for an ASTC texture, so both sides pick the same one. docs/TEXTURE_BAKE.md.
#pragma once
#include <stdint.h>
#include <string.h>

// ---- the pack file (texbake.pak, beside romfs.img): blobs, then the index, then the footer; little-endian.
#define TEXBAKE_MAGIC 0x314b4142585444ull   // "DTXBAK1"
#define TEXBAKE_VERSION 1
enum { TEXBAKE_RGBA8 = 0, TEXBAKE_BC7 = 1, TEXBAKE_BC1 = 2 };   // = Tex.f.astc_bc7 of the image the runtime makes
typedef struct {
    uint64_t magic;
    uint32_t version, count;          // index entries
    uint64_t index_off, index_bytes;
} TexBakeFooter;
// One texture. Sorted by hash (then the rest), for a binary search; one storage may have entries for several shapes.
typedef struct {
    uint64_t hash;                    // XXH3_64bits of the texture's storage, storage bytes from its start (the same hash
                                      // the runtime's MKW_TEX_HASH takes of t->mem over t->L.size)
    uint64_t off;                     // the blob: nframes x {u32 zbytes, u32 raw}, then the zstd frames
    uint32_t zbytes, raw, storage, nframes;
    uint16_t format, width, height, depth, levels, layers;   // NVN format; levels and layers as the upload has them
    uint8_t kind, target, flags, pad;
} TexBakeEntry;
// flags: another texture of the RomFS has the same shape and MKW_TEX_BAKED_STATIC sample (texbake_sample_gather) but
// other content, so the sample cannot tell a swap between them: such an image keeps the full storage checks.
#define TEXBAKE_F_SAMPLE_AMBIGUOUS 1
_Static_assert(sizeof(TexBakeEntry) == 48, "TexBakeEntry");
_Static_assert(sizeof(TexBakeFooter) == 32, "TexBakeFooter");
// The decoded data: every region of the upload in its order (levels, then layers), each in frames that hold whole rows
// of blocks (BC: 4 texel rows; RGBA8: 1) of that region only (a 3D level: one frame of all its slices). A frame is at
// most TEXBAKE_FRAME bytes decoded, so a piece of an upload never needs more staging than that (MKW_STAGING_MAX_MIB).
#define TEXBAKE_FRAME (2u << 20)

// Bytes of one row of blocks of a level w texels wide, and the texel rows it covers.
static inline uint32_t texbake_row_bytes(int kind, uint32_t w) {
    return kind == TEXBAKE_RGBA8 ? w * 4 : (w + 3) / 4 * (kind == TEXBAKE_BC1 ? 8u : 16u);
}
static inline uint32_t texbake_row_texels(int kind) { return kind == TEXBAKE_RGBA8 ? 1 : 4; }

// MKW_TEX_BAKED_STATIC's sample of a storage: 64 pieces of 64 bytes spread over it (all of it up to 4 KiB) gathered into
// buf (4096 bytes); the caller hashes the n bytes returned. The baker checks on the whole RomFS that no two ASTC textures
// of one shape differ but share the sample (bake-textures scan: "sample collisions").
#define TEXBAKE_SAMPLE 4096
static inline uint32_t texbake_sample_gather(const void *mem, uint64_t size, uint8_t *buf) {
    if (size <= TEXBAKE_SAMPLE) { memcpy(buf, mem, (size_t)size); return (uint32_t)size; }
    for (uint64_t k = 0; k < 64; k++) memcpy(buf + 64 * k, (const uint8_t *)mem + ((size - 64) * k / 63 & ~15ull), 64);
    return TEXBAKE_SAMPLE;
}

// ---- the image kind of an ASTC texture (vk_tex_image.c create_tex, PS5 defaults; the baker uses the same tests)
// 1 when no ASTC block of the storage can produce alpha below 1: every block is a void-extent block with alpha
// 0xffff or uses one partition (or several of one class, CEM selector 0) with a colour endpoint mode without alpha
// (CEM 0-3, 6-9, 11). Anything else (alpha modes 4, 5, 10, 12-15, mixed classes, reserved blocks) counts as alpha;
// blocks of zeros are layout padding, and storage of only zeros (not loaded yet) is not taken as opaque. Khronos Data
// Format Specification 1.3, ASTC section (block mode, CEM). (Moved from vk_tex_image.c.)
#define ASTC_ALPHA_CEM (1u << 4 | 1u << 5 | 1u << 10 | 1u << 12 | 1u << 13 | 1u << 14 | 1u << 15)
static inline int astc_opaque(const uint8_t *p, uint64_t size) {
    int any = 0;
    static const uint16_t alpha_cem = ASTC_ALPHA_CEM;
    for (uint64_t at = 0; at + 16 <= size; at += 16) {
        uint64_t lo, hi;
        memcpy(&lo, p + at, 8), memcpy(&hi, p + at + 8, 8);
        if ((lo & 0x1ff) == 0x1fc) {   // void extent: RGBA as four u16 in the top 64 bits
            if ((hi >> 48) != 0xffff) return 0;
            continue;
        }
        if (!lo && !hi) continue;   // layout padding between rows and levels
        if (!(lo & 0x7ff)) return 0;   // reserved block mode: the error colour
        unsigned parts = (unsigned)((lo >> 11) & 3) + 1, cem;
        if (parts == 1) cem = (unsigned)((lo >> 13) & 15);
        else if (((lo >> 23) & 3) == 0) cem = (unsigned)((lo >> 25) & 15);
        else return 0;
        if (alpha_cem >> cem & 1) return 0;
        any = 1;
    }
    return any;
}

// tex_astc.c
_Bool astc_block_alpha_one(const uint8_t block[16], uint32_t bw, uint32_t bh);

// 1 when every block of the storage decodes to alpha 255 (tex_astc.c, from each block's endpoints): the blocks
// astc_opaque takes as alpha because of their colour endpoint mode may still hold alpha 1 everywhere (728 of 768 ASTC
// images of the race stayed BC7 for their modes, bc1r; 552 of them decode to alpha 1, bca1). Decoding every texel took
// 5.4 s of the load on the replay thread (bca2). Storage is block-linear, but every 16 bytes is still one block.
static inline int astc_alpha_one(const uint8_t *p, uint64_t size, int bw, int bh) {
    int any = 0;
    for (uint64_t at = 0; at + 16 <= size; at += 16) {
        uint64_t lo, hi;
        memcpy(&lo, p + at, 8), memcpy(&hi, p + at + 8, 8);
        if (!lo && !hi) continue;   // layout padding; only zeros: not loaded yet, not opaque
        any = 1;
        // a single partition (or one class) without an alpha mode needs no decode (astc_opaque's test)
        if ((lo & 0x1ff) != 0x1fc && (lo & 0x7ff)) {
            unsigned parts = (unsigned)((lo >> 11) & 3) + 1, cem = 16;
            if (parts == 1) cem = (unsigned)((lo >> 13) & 15);
            else if (((lo >> 23) & 3) == 0) cem = (unsigned)((lo >> 25) & 15);
            if (cem < 16 && !(ASTC_ALPHA_CEM >> cem & 1)) continue;
        }
        if (!astc_block_alpha_one(p + at, (uint32_t)bw, (uint32_t)bh)) return 0;
    }
    return any;
}

// The kind create_tex gives a 2D (array, cube) ASTC texture of CPU storage with the PS5's defaults: MKW_ASTC_BC7 on,
// MKW_ASTC_RGBA_MAX_KB 0, MKW_ASTC_UI_RGBA 1024, MKW_ASTC_BC1 1, MKW_ASTC_BC1_BIG 0, not sparse, not GPU-only.
// target: NVNtextureTarget (1 = 2D).
static inline int texbake_kind(int target, uint32_t w, uint32_t h, uint32_t levels, const uint8_t *mem, uint64_t size,
                               int bw, int bh) {
    if ((uint64_t)w * h < 256u * 256u) return TEXBAKE_RGBA8;
    if (target == 1 && levels <= 1 && (uint64_t)w * h <= 1024u * 1024u) return TEXBAKE_RGBA8;
    if (w >= 4096 || h >= 4096) return TEXBAKE_BC7;
    return astc_opaque(mem, size) || astc_alpha_one(mem, size, bw, bh) ? TEXBAKE_BC1 : TEXBAKE_BC7;
}
