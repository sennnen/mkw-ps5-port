# Textures: NVN 2 formats, block-linear layout, ASTC

`gfx/texture/` (library `nvtex`, C11, no dependencies, builds for the Mac and with prospero-clang
for the PS5: `tools/ps5/build-nvtex.sh`) turns an NVN texture in guest memory into data a Vulkan
image can be uploaded from. Established 2026-11-08 from the SDK in the dump (`sdk.img`), the game
(`main.img`) and every BNTX texture in the RomFS. Labels: **verified** = checked against the
game's data or the binary; **inferred** = read from the SDK's code but not checked against data
that tells the alternatives apart; **unverified** = assumption.

## Runtime use

In the port (`runtime/nvn_vk.c`, D-032): each NVN texture the GPU touches gets a Vulkan image with
the format, type, levels and layers from this library; a texture first used as a source has its
guest memory unswizzled (and ASTC decoded on the PS5) and uploaded; `nvnTextureWriteTexels` writes
block-linear into the texture's memory (as the driver does) and marks the image for another upload.
The texture's description comes from its builder copy (field offsets in `runtime/nvn_vk.h`,
verified from the SDK's getters).


```c
#include "nvtex.h"
nvtex_desc d = {.format = fmt, .width = w, .height = h, .depth = 1, .layers = n, .levels = L};
nvtex_desc_set_packaged_layout(&d, packaged);        /* textures from BNTX (SetPackagedTextureLayout) */
/* or nvtex_desc_pick_block_dims(&d, target);           textures the game sizes itself */
uint32_t vkfmt;
nvtex_conversion c = nvtex_upload_plan(fmt, NVTEX_HOST_PS5, &vkfmt);
nvtex_unswizzle(&d, level, layer, guest_storage, storage_size, linear, 0);
if (c == NVTEX_CONV_ASTC_RGBA8)
    nvtex_decode_astc(linear, lv.width, lv.height, info->block_w, info->block_h, srgb, rgba, 0);
```

- `nvtex_info(format)`: Vulkan format, bytes per block, block size, flags (sRGB, compressed, ASTC,
  depth, integer, X channel, BGR order, vertex-only), the NVIDIA texture-header format code.
- `nvtex_level_info` / `nvtex_layer_stride` / `nvtex_storage_size` / `nvtex_linear_size`: the layout.
- `nvtex_unswizzle` / `nvtex_swizzle`: block-linear (or pitch-linear when `pitch` is set) <->
  tightly packed rows; bounds-checked against the storage size. `nvtex_swizzle` is for CPU writes.
- `nvtex_decode_astc` (RGBA8) and `nvtex_decode_astc_block16` (the specification's 16-bit values).
- For a texture the runtime creates from a builder, the SDK's own layout code (sdk+0x5c9800, which
  `nvnTextureBuilderGetStorageSize` calls) computes the block dimensions into bytes +40..42 of its
  output (width, height, depth log2); calling it is the exact answer, `nvtex_desc_pick_block_dims`
  is our port of the common case.

## Format table

**Verified** against the binary by `textool sdkcheck` (ctest `texture-sdkcheck`), every row:

- The SDK's format table at **sdk+0xd934b8**: 163 entries of 44 bytes, indexed by NVN format value
  (found through `nvnTextureBuilderGetStorageSize`, sdk+0x5c92e0, which indexes it with the
  builder's format, `nvnTextureBuilderSetFormat` storing it at builder+56). Fields used:
  +0 capability flags (0x10 = usable as a texture, 0x20 = renderable; 0x04-only = vertex
  attribute formats); +8 low bytes = block width/height for compressed formats, high bytes and
  +12 = component bit widths R, G, B, A; +16 = bytes per block, bit 8 integer, bit 16 sRGB,
  bit 24 UNORM; +24 = vertex-attribute word (type in bits 27-29: 1 SNORM, 2 UNORM, 3 SINT, 4 UINT,
  5 USCALED, 6 SSCALED, 7 FLOAT); +36 = texture-header word 0 (format code in bits 0-6, component
  types in 3-bit fields from bit 7, swizzle from bit 19: 2 R, 3 G, 4 B, 5 A, 0 zero, 6/7 one).
- The game's **nn::gfx ImageFormat -> NVN format** table at **main+0x299e18c** (98 pairs). BNTX
  files store nn::gfx formats, so this gives the NVN value of every texture in the RomFS.
- Values seen at run time agree: window textures 37 = RGBA8, render targets 63 = R11G11B10F.

Names are ours. They follow NVN 1 naming because the table's order and properties match it
(R8 = 1 ... RGBA32I = 48, depth/stencil 49-54, packed 57-64, DXT/RGTC/BPTC 65-80, vertex
integer-to-float 81-108, RGBX 109-120, ASTC 121-148, BGR 149-156). Summary:

| Values | Formats | Vulkan |
|---|---|---|
| 1-24 | R/RG 8, 16, 32 in UNORM, SNORM, UI, I, F | R8_UNORM ... R32G32_SINT |
| 25-33 | RGB8, RGB16 (**vertex-only** in the SDK's table) | R8G8B8_*, R16G16B16_* |
| 34-36 | RGB32F/UI/I (vertex, buffer textures) | R32G32B32_* |
| 37-48 | RGBA 8, 16, 32 | R8G8B8A8_UNORM ... R32G32B32A32_SINT |
| 49-54 | STENCIL8, DEPTH16, DEPTH24, DEPTH32F, DEPTH24_STENCIL8, DEPTH32F_STENCIL8 | S8, D16, X8_D24, D32F, D24S8, D32FS8 |
| 55-56 | RGBX8_SRGB, RGBA8_SRGB | R8G8B8A8_SRGB |
| 57-64 | RGBA4, RGB5, RGB5A1, RGB565, RGB10A2, RGB10A2UI, R11G11B10F, RGB9E5F | A4B4G4R4, A1B5G5R5, B5G6R5, A2B10G10R10, B10G11R11, E5B9G9R9 |
| 65-80 | DXT1 (RGB/RGBA), DXT3, DXT5, sRGB forms, RGTC1/2 U/SN, BPTC UNORM/sRGB/SFLOAT/UFLOAT | BC1-BC7 |
| 81-108 | vertex-only UI2F/I2F (USCALED/SSCALED) forms, RGB10A2 SN/I/UI2F/I2F | *_USCALED, *_SSCALED (none for 32-bit) |
| 109-120 | RGBX 8/16/32 (fourth channel unused) | the RGBA forms, alpha forced to 1 |
| 121-134, 135-148 | ASTC 4x4, 5x4, 5x5, 6x5, 6x6, 8x5, 8x6, 8x8, 10x5, 10x6, 10x8, 10x10, 12x10, 12x12; then sRGB | ASTC_*_UNORM/SRGB_BLOCK |
| 149-156 | BGR565, BGR5, BGR5A1, A1BGR5, BGRX8, BGRA8, BGRX8_SRGB, BGRA8_SRGB | R5G6B5, A1R5G5B5, R5G5B5A1, B8G8R8A8 |
| 157-160 | **unknown** (not in NVN 1): 4x4 blocks with the DXT1 / DXT23 hardware formats and a flag (0x40) no other format has; nothing maps to them | none |
| 161-162 | one 64-bit integer component (hardware R32G32, swizzle R, G): R64I, R64UI by bytes | R64_SINT/UINT (**names unverified**) |

**Inferred**: packed formats' bit order. The hardware format names list components from the most
significant bits (A4B4G4R4 = R in bits 0-3), so NVN RGBA4 is Vulkan A4B4G4R4, RGB565 is B5G6R5,
RGB10A2 is A2B10G10R10; the BGR forms (texture-header swizzle B, G, R) map to the reversed Vulkan
forms. Not checked against data (no game texture uses them).

### Host plans (`nvtex_upload_plan`)

- PS5 (RADV, from `docs/hardware/vulkan-capdump.md`, verified on the console): no ASTC (decode to
  RGBA8 on the CPU), no three-component formats (pad to RGBA; only vertex/buffer formats are
  three-component in NVN), no D24 formats (use D32F / D32F_S8). BCn are all sampleable.
- Mac (MoltenVK on Apple M1): ASTC LDR and BC are sampled natively (seen in the ASTC check below);
  no three-component formats or D24 on Apple GPUs (**unverified** by a capability dump).

## Block-linear layout

Rules (`gfx/texture/src/nvtex_layout.c`):

1. A GOB is 64 bytes x 8 rows = 512 bytes. Inside it, byte (x, y) is at
   `(x/32)*256 + ((y/4)&1)*128 + ((x/16)&1)*64 + ((y/2)&1)*32 + (y&1)*16 + x%16` (aligned 16-byte
   runs stay contiguous). **This is not the Tegra X1 (Maxwell) GOB**, which has `((y/2)&1)*64 +
   ((x/16)&1)*32`: the Switch 2 swaps those two bits. Verified 2026-11-08: trying all 120 orders of
   the five bits that place a 16-byte unit, on two uncompressed 512x512 R16 shadow maps from the
   RomFS, this order gives by far the smoothest image (mean neighbour difference 462 and 160; the
   Maxwell order 1,180 and 349; the next best 602 and 208), and ASTC icons decode cleanly with it
   and scrambled with the Maxwell order (checked by eye). The level-size and offset checks below
   could not tell the two apart.
2. GOBs form blocks of 2^bw x 2^bh x 2^bd GOBs. Inside a block GOBs go down first, then across,
   then back; blocks go across a row, then down, then back. The level's width is padded to whole
   blocks horizontally, its rows to the block height, its slices to the block depth.
3. Per level, each block dimension shrinks while the level fits in half of it
   (`while (bh > 0 && rows_in_gobs <= 2^(bh-1)) bh--`, and the same for width and depth).
4. Levels follow each other inside a layer without extra alignment; layers are spaced by the
   layer size rounded up to one level-0 block (512 << (bw+bh+bd) bytes).
5. Block dimensions come from the texture: BNTX textures carry a **packaged layout** (BRTI +0x34),
   which the game passes to `nvnTextureBuilderSetPackagedTextureLayout` (sdk+0x5c9500): nibble 0 =
   block height, nibble 1 = block depth, nibble 2 = block width (log2); the SDK layout code uses
   them when nonzero (sdk+0x5c9a50). Otherwise the SDK chooses (sdk+0x612220, from sdk+0x59c154):
   block height from 1.5 x the level-0 height in elements (>= 128: 16 GOBs, > 63: 8, > 31: 4,
   > 15: 2, else 1), width 1; 3D textures get height 1 and a block depth from 1.5 x the depth
   (> 15: 16, > 7: 8, > 3: 4, > 1: 2). Multisample textures multiply width and height by the sample
   grid first (2: 2x1, 4: 2x2, 8: 4x2, 16: 4x4; sdk+0x59c1b0).

Evidence:

- **Verified** (rules 1-4 for bw = bd = 0, rule 5's packaged nibble 0): `textool scan` checks
  every BNTX texture in the RomFS: each level's offset (the BRTI level pointer table) and the total
  data size (BRTI +0x50) against the model, including 2D arrays and cube maps (layer stride rule 4).
  Results in "Survey" below. The GOB swizzle (rule 1) is verified indirectly: the ASTC textures
  decode on the Apple GPU from our unswizzled data to the same texels as our decoder (that would
  hold for any permutation of blocks), so it rests on the size checks and on the self-test's
  bijection checks; the visual check (rule 1 above) found and fixed the in-GOB order.
- **Inferred**: block width (rule 2's "across" order inside a block and its per-level reduction).
  Textures with block width > 1 GOB exist (packaged layouts 0x403 and 0x304: 16x8 and 8x16 GOBs,
  64 KiB, i.e. sparse-tile shaped; BC4 density maps), but their row widths make the alternatives
  produce the same offsets. Block depth: one 3D texture (packaged 0x40, block depth 16).
- **Verified** (rule 5's default choice): for the UI textures the file's block height equals the
  SDK's default choice in every case; for the other textures the converter often picks smaller
  block heights (counts in the survey), which is why the packaged layout must be honoured.
- **Sparse textures** (NVN texture flag 0x20, D-051; `nvtex_desc_pick_sparse`): the SDK
  (sdk+0x59c2e0, called by `nvnTextureBuilderGetSparseTileLayout` and, through sdk+0x59c154, by
  the layout code) makes one block exactly 64 KiB, a **tile**, with block dimensions chosen from
  the bytes per element: 2 or 4 bytes: 8 x 16 GOBs; 8 or 16: 16 x 8; 1 (and odd sizes): 4 x 32;
  3D textures get a block depth of 16 or 32 instead. In texels: R8 256x256, R16 / D16 256x128,
  RG16 / RGBA8 128x128, BC4 512x256, BC6H 256x256, ASTC 8x8 512x512. The tiled levels are those
  at least one tile wide and high; the smaller levels (the mip tail) follow with shrinking blocks
  (rule 3), and layers are a whole number of tiles apart (rule 4). `GetSparseTileLayout` answers
  four ints: tiled levels, tile width, height, depth in texels (NVN 1's
  NVNtextureSparseTileLayout). Verified: for every sparse texture the game makes up to its title
  screen (ten shapes, 180 textures) the model gives the SDK's four values and the SDK's storage
  size (`nvn-sparse: texture ... model agrees`; the values are in the self-test). The order of
  GOBs across a block more than one GOB wide stays inferred (no texel data was read through it).
- **Not covered**: the SDK's size-minimising flags (layout struct bits 9 and 13 recompute the size
  with block dimensions 0 and keep the smaller) and the storage-size rounding (64 KiB unless the
  memory kind is the device's generic kind, `runtime/nvn.c`).

## ASTC decoder

Written from the Khronos Data Format Specification's ASTC chapter (block modes, partitions and
the partition hash, integer sequence encoding, colour and weight unquantisation, endpoint modes,
weight infill, void extent). LDR profile; 2D block sizes 4x4 to 12x12 (all the NVN ASTC formats).
The game's ASTC formats: 4x4, 5x5, 6x6, 8x8 (UNORM and sRGB); no HDR blocks in any game texture.

**Verified bit-exactly against the Apple M1 GPU** (`textool astc-gpu`, ctest `texture-astc-gpu`:
Metal compute kernel sampling the ASTC texture at texel centres): 400k random blocks across all 14
block sizes, linear and sRGB (every block mode, partition count, endpoint mode and error case the
bits reach), and the ASTC textures of a RomFS sample (levels 0-1): 0 mismatches. Measured M1
behaviour the comparison accounts for:

- The M1 returns the top 12 bits of the specification's 16-bit result as UNORM12 (void-extent
  probes: v -> (v >> 4) / 4095), so the comparison is exact at 12 bits; sRGB colour channels
  are compared as 8-bit sRGB codes, sRGB alpha as UNORM8.
- HDR endpoint modes in an LDR format: the M1 decodes them; the specification's LDR profile gives
  the error colour. Not compared; the game has none.
- Void-extent blocks with bits 10-11 not both set are errors on the M1 (reserved bits); we do
  the same.

RGBA8 output: sRGB channels are the top 8 bits (the specification's sRGB rule); linear channels are
`round(v16 * 255 / 65535)`. The M1's own RGBA8 conversion (from 12 bits) differs by one step in
about 0.2% of texels; what the Switch 2's GPU returns is **unverified** (it needs a capture).

**Open point**: some game ASTC textures contain all-zero blocks (block mode 0 is reserved, so the
error colour, magenta, on the M1 and by the specification). Counts in the survey. If the Switch 2
shows them as something else (transparent black is a common hardware choice), a capture will tell;
`textool scan` reports them separately.

## Survey (textool scan, whole RomFS, 2026-11-08)

58,382 candidate files (230 archives opened), 58,329 BNTX files, **88,015 textures: every level
offset, layer stride and total size matches the model, every level unswizzles, every ASTC block
decodes; 0 failures, 0 unknown formats** (15 minutes with 4 threads on the M1).

| Format | NVN | Textures | Levels | ASTC blocks | All-zero blocks |
|---|---|---|---|---|---|
| R16 | 6 | 16,726 | 167,260 | | |
| RGBA_ASTC_8x8 | 128 | 25,459 | 203,836 | 123.4M | 469,853 |
| RGBA_ASTC_8x8_SRGB | 142 | 21,464 | 166,396 | 294.0M | 322,863 |
| RGBA_ASTC_4x4_SRGB | 135 | 4,913 | 4,981 | 43.5M | 329,600 |
| RGBA_ASTC_6x6 | 125 | 4,172 | 28,400 | 8.6M | 152,624 |
| RGTC1_UNORM (BC4) | 73 | 3,771 | 28,807 | | |
| BPTC_UFLOAT (BC6H) | 80 | 3,478 | 25,381 | | |
| RGBA_ASTC_6x6_SRGB | 139 | 3,290 | 23,722 | 17.0M | 180,667 |
| RGTC2_UNORM (BC5) | 75 | 1,490 | 10,309 | | |
| RGBA_DXT1_SRGB (BC1) | 70 | 1,259 | 8,401 | | |
| RG16 | 18 | 682 | 6,820 | | |
| RGBA_ASTC_5x5 | 123 | 451 | 3,665 | 4.0M | 22,479 |
| RGBA16F | 41 | 353 | 353 | | |
| BPTC_UNORM / _SRGB (BC7) | 77, 78 | 200 + 157 | 3,787 | | |
| R8 | 1 | 78 | 705 | | |
| RGBA_ASTC_4x4 | 121 | 53 | 119 | 1.7M | 2,408 |
| others (R8UI, RG8, RGBA8, RGBA16, RGBA32F, DXT1, DXT5_SRGB, RGTC2_SNORM) | | 20 | | | |

- ASTC is 66% of the textures and almost all of the texel data; the PS5 decodes it on the CPU
  (the decoder is the cost to watch at load time). 0.30% of ASTC blocks are all zero (the open
  point above): 1.48M of 492M.
- Texture types (nn::gfx ImageDimension): 2D 86,919, 1D 1, 3D 12, cube map 1,083.
- Packaged layouts (block height, depth, width log2): 0,0,0 36,316; 4,0,0 25,812; 3,0,0 9,132;
  2,0,0 7,074; 1,0,0 5,926; 3,0,4 2,731; 4,0,3 1,023; 0,4,0 1. The SDK's default block choice
  equals the file's for 77,753 textures and differs for 10,262, so the packaged layout must be
  used.

## Commands

- `build/gfx/texture/textool scan [--step N] [--out DIR]` (whole RomFS takes about 30 minutes on
  the M1; `--out` writes level 0 of each ASTC texture as PAM and refuses directories inside the
  repository).
- `build/gfx/texture/textool sdkcheck`, `build/gfx/texture/textool astc-gpu [--step N] [--random N]`.
- ctest: `texture-selftest`, `texture-vkcheck`, `texture-sdkcheck`, `texture-bntx` (1 file in 97),
  `texture-astc-gpu` (macOS); the dump-based ones are skipped without `MKW_DUMP_DIR`/`MKW_WORK_DIR`.
