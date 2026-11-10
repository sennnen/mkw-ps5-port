/* nvtex: NVN 2 textures in guest memory -> data a Vulkan image can be uploaded from.
 *
 * Standalone C11, no dependencies, no allocation. Three parts:
 *   - the NVN format table (nvtex_info): NVN format value -> Vulkan format, block size, flags;
 *   - NVIDIA block-linear layout (nvtex_layout_*, nvtex_unswizzle / nvtex_swizzle): GOB-based
 *     layout with block width/height/depth, mip levels and array layers, as the SDK lays them out;
 *   - an ASTC LDR decoder (nvtex_decode_astc) for hosts without ASTC (the PS5).
 * Evidence for every value is in docs/TEXTURES.md. Thread-safe: no global state is written. */
#ifndef NVTEX_H
#define NVTEX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- formats ---- */

enum {
    NVTEX_FORMAT_COUNT = 163, /* the SDK's format table has 163 entries (0 = none) */

    NVTEX_F_COMPRESSED = 1u << 0,  /* block-compressed (block_w x block_h texels per block) */
    NVTEX_F_SRGB       = 1u << 1,
    NVTEX_F_ASTC       = 1u << 2,
    NVTEX_F_BC         = 1u << 3,
    NVTEX_F_DEPTH      = 1u << 4,
    NVTEX_F_STENCIL    = 1u << 5,
    NVTEX_F_INTEGER    = 1u << 6,  /* UINT / SINT */
    NVTEX_F_TEXTURE    = 1u << 7,  /* the SDK's table marks it usable as a texture */
    NVTEX_F_VERTEX     = 1u << 8,  /* vertex-attribute-only format (no texture use) */
    NVTEX_F_RGB3       = 1u << 9,  /* three components without padding (R8G8B8, R16G16B16, R32G32B32) */
    NVTEX_F_X          = 1u << 10, /* has an unused (X) channel: alpha must read as 1 (view swizzle) */
    NVTEX_F_SWIZZLED   = 1u << 11, /* NVN's component order differs from vk_format's (BGR forms): see TEXTURES.md */
    NVTEX_F_UNVERIFIED = 1u << 12, /* meaning not established from the binary: name is a guess */
};

typedef struct {
    uint16_t nvn;             /* NVN format value (index into the table) */
    uint8_t bytes_per_block;  /* bytes per texel, or per compressed block */
    uint8_t block_w, block_h; /* texels per block: 1x1 for uncompressed */
    uint8_t hw_format;        /* NVIDIA texture-header format code from the SDK's table (0 = none) */
    uint32_t flags;           /* NVTEX_F_* */
    uint32_t vk_format;       /* VkFormat with the same memory layout; 0 if none */
    const char *name;         /* our name (NVN 1 style, assigned from the decoded properties) */
} nvtex_format_info;

/* NULL for values outside the table or format 0. */
const nvtex_format_info *nvtex_info(uint32_t nvn_format);

/* What a host has to do before uploading. */
typedef enum { NVTEX_HOST_PS5 = 0, NVTEX_HOST_MAC = 1 } nvtex_host;
typedef enum {
    NVTEX_CONV_NONE = 0,     /* upload as is (after unswizzling) as `vk_format` */
    NVTEX_CONV_ASTC_RGBA8,   /* decode with nvtex_decode_astc, upload R8G8B8A8_UNORM/_SRGB */
    NVTEX_CONV_PAD_RGBA,     /* RGB3: add a fourth component (nvtex_pad_rgba), upload the RGBA form */
    NVTEX_CONV_DEPTH_WIDEN,  /* D24 forms: no 24-bit depth on the host; use the D32F form (render targets) */
    NVTEX_CONV_UNSUPPORTED,  /* no host format */
} nvtex_conversion;

/* The VkFormat to create the image with on `host` and the conversion the data needs. */
nvtex_conversion nvtex_upload_plan(uint32_t nvn_format, nvtex_host host, uint32_t *vk_format);

/* ---- layout ----
 * Block-linear (the default for NVN textures): memory is made of GOBs, 64 bytes x 8 rows (512 bytes).
 * GOBs are grouped into blocks of (1 << block_w_log2) x (1 << block_h_log2) x (1 << block_d_log2)
 * GOBs; blocks are laid out row by row, then slice by slice. Per mip level, block dimensions shrink
 * to fit the level. Levels follow each other within a layer; layers follow each other at a stride
 * aligned to one level-0 block. Pitch-linear textures (NVN linear flag, `pitch` != 0) are rows
 * `pitch` bytes apart. All sizes are in bytes. */
typedef struct {
    uint32_t format;          /* NVN format */
    uint32_t width, height;   /* texels at level 0 */
    uint32_t depth;           /* 3D depth at level 0 (1 for non-3D) */
    uint32_t layers;          /* array layers (6 per cube face set); 1 for non-arrays */
    uint32_t levels;          /* mip levels (>= 1) */
    uint32_t samples;         /* 0 or 1, or 2/4/8/16 for multisample textures */
    uint8_t block_w_log2, block_h_log2, block_d_log2; /* GOBs per block at level 0 */
    uint32_t pitch;           /* 0 = block-linear; else pitch-linear with this row stride */
} nvtex_desc;

typedef struct {
    uint64_t offset;          /* byte offset of the level within a layer */
    uint64_t size;            /* bytes the level occupies (block-linear, all slices) */
    uint32_t width, height, depth;      /* texels */
    uint32_t blocks_x, blocks_y;        /* elements (texels or compressed blocks) per row / column */
    uint32_t row_bytes;                 /* blocks_x * bytes_per_block: one tightly packed row */
    uint32_t gobs_x;                    /* width in GOBs, aligned to the block width */
    uint8_t block_w_log2, block_h_log2, block_d_log2; /* effective for this level */
} nvtex_level;

/* NVN packaged texture layout (nvnTextureBuilderSetPackagedTextureLayout, BNTX BRTI +0x34):
 * a 16-bit value, nibble 0 = block height, nibble 1 = block depth, nibble 2 = block width (log2). */
void nvtex_desc_set_packaged_layout(nvtex_desc *d, uint32_t layout);

/* Target values, NVN texture targets as the SDK's layout code switches on them. */
enum { NVTEX_TARGET_1D = 0, NVTEX_TARGET_2D, NVTEX_TARGET_3D, NVTEX_TARGET_1D_ARRAY,
       NVTEX_TARGET_2D_ARRAY, NVTEX_TARGET_2D_MULTISAMPLE, NVTEX_TARGET_2D_MULTISAMPLE_ARRAY,
       NVTEX_TARGET_RECTANGLE, NVTEX_TARGET_CUBEMAP, NVTEX_TARGET_CUBEMAP_ARRAY, NVTEX_TARGET_BUFFER };

/* The SDK's choice of block dimensions for a texture without a packaged layout (sdk+0x612220,
 * called from the layout code at sdk+0x59c154): block height from 1.5 x the level-0 height in
 * elements (>= 128: 16 GOBs, > 63: 8, > 31: 4, > 15: 2, else 1); 3D textures instead get block
 * height 1 and a block depth from 1.5 x the depth. Not covered: sparse textures and the SDK's
 * size-minimising flags (bits 9 and 13 of the builder flags); see TEXTURES.md. */
void nvtex_desc_pick_block_dims(nvtex_desc *d, uint32_t target);

/* Sparse textures (NVN texture flag 0x20). The SDK's tile choice (sdk+0x59c2e0, used by
 * nvnTextureBuilderGetSparseTileLayout and, through sdk+0x59c154, by the layout code): a tile is
 * one block of 64 KiB, its GOB dimensions chosen from the bytes per element; the tiled levels are
 * those at least one tile wide, high and deep; the rest (the mip tail) follows with shrinking
 * blocks. Sets d's block dimensions and returns the number of tiled levels; 0 (d untouched) when
 * the texture has none (too small, 1D or buffer targets, 12-byte elements): the caller then uses
 * its packaged layout or nvtex_desc_pick_block_dims. Tile sizes are in texels. */
typedef struct { uint32_t tiled_levels, tile_w, tile_h, tile_d; } nvtex_sparse_layout;
uint32_t nvtex_desc_pick_sparse(nvtex_desc *d, uint32_t target, nvtex_sparse_layout *out);
/* 0 on success, -1 for an invalid description (unknown format, zero sizes, level out of range). */
int nvtex_level_info(const nvtex_desc *d, uint32_t level, nvtex_level *out);
uint64_t nvtex_layer_size(const nvtex_desc *d);   /* all levels of one layer */
uint64_t nvtex_layer_stride(const nvtex_desc *d); /* distance between layers */
uint64_t nvtex_storage_size(const nvtex_desc *d); /* all layers (layout bytes only: the SDK may
                                                     round storage up further, e.g. to 64 KiB) */
/* Bytes of one level of one layer in tightly packed linear form: rows of blocks_x elements,
 * blocks_y rows per slice, `depth` slices. This is what nvtex_unswizzle writes with dst_pitch 0. */
uint64_t nvtex_linear_size(const nvtex_desc *d, uint32_t level);

/* Block-linear (or pitch-linear) level `level` of layer `layer` -> linear rows. `src` is the start
 * of the texture's storage (layer 0, level 0); `src_size` bounds every read. `dst_pitch` is the
 * distance between rows in `dst` (0 = row_bytes); slices follow each other every
 * dst_pitch * blocks_y bytes. Returns 0, or -1 if the description is invalid or the level does
 * not fit in src_size. */
int nvtex_unswizzle(const nvtex_desc *d, uint32_t level, uint32_t layer, const void *src,
                    size_t src_size, void *dst, size_t dst_pitch);
/* The inverse: linear rows -> the level inside the texture's storage (for CPU writes). */
int nvtex_swizzle(const nvtex_desc *d, uint32_t level, uint32_t layer, const void *src,
                  size_t src_pitch, void *dst, size_t dst_size);

/* Byte offset of element (x, y, z) of a level relative to the level's start (block-linear).
 * x, y in elements, z in slices. Exposed for tests and for partial updates. */
uint64_t nvtex_blocklinear_offset(const nvtex_level *lv, uint32_t bytes_per_block, uint32_t x,
                                  uint32_t y, uint32_t z);

/* ---- conversions ---- */

/* Decode a level of ASTC blocks (rows of ceil(w / block_w) blocks, 16 bytes each, tightly packed)
 * to RGBA8 texels, `dst_pitch` bytes between rows (0 = width * 4). LDR profile: HDR endpoint
 * modes and HDR void-extent blocks decode to the error colour (magenta), as on an LDR-only
 * decoder. srgb != 0: decode as an sRGB format (8-bit sRGB values out, for an _SRGB image).
 * Returns the number of blocks that decoded to the error colour, or -1 for bad arguments. */
long nvtex_decode_astc(const void *blocks, uint32_t width, uint32_t height, uint32_t block_w,
                       uint32_t block_h, int srgb, uint8_t *dst, size_t dst_pitch);

/* One ASTC block to block_w * block_h texels of 16-bit UNORM RGBA (the precision the ASTC
 * specification decodes to before format conversion), row-major. Returns 0; 1 for the error
 * colour of an invalid block; 2 for the error colour of an HDR block (HDR endpoint mode or HDR
 * void extent, which the LDR profile does not decode). For tests and for UNORM16 output. */
int nvtex_decode_astc_block16(const uint8_t block[16], uint32_t block_w, uint32_t block_h, int srgb,
                              uint16_t *rgba16);

/* RGBA8 texels -> BC3 (DXT5) blocks, for hosts that sample BC but not ASTC (the PS5): a fast
 * fixed-quality encoder. pitch 0 = width * 4. dst holds nvtex_bc3_size(width, height) bytes. */
size_t nvtex_bc3_size(uint32_t width, uint32_t height);
void nvtex_encode_bc3(const uint8_t *rgba, uint32_t width, uint32_t height, size_t pitch, uint8_t *dst);

/* RGB3 -> RGBA: `count` elements of three `component_bytes`-byte components; the fourth is
 * `one` (the format's 1: 0xff, 0xffff, 0x3f800000, ...). */
void nvtex_pad_rgba(const void *src, void *dst, size_t count, uint32_t component_bytes, uint32_t one);

#ifdef __cplusplus
}
#endif
#endif
