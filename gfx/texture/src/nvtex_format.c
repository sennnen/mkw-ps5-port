/* The NVN 2 format table. Values and properties are from the SDK's own format table
 * (sdk+0xd934b8, 163 entries of 44 bytes, indexed by format: component bit widths, bytes per
 * block, block size, numeric type, sRGB flag, texture-header format and swizzle) and from the
 * game's nn::gfx -> NVN conversion table (main+0x299e18c). Names are ours, assigned from those
 * properties (they follow the NVN 1 naming, whose order the table matches). Evidence and the
 * unverified points: docs/TEXTURES.md. tools/textool `sdkcheck` re-derives every row from the
 * binary. */
#include "nvtex.h"
#include "nvtex_vk.h"

#define C   NVTEX_F_COMPRESSED
#define S   NVTEX_F_SRGB
#define AS  (NVTEX_F_ASTC | NVTEX_F_COMPRESSED | NVTEX_F_TEXTURE)
#define BC  (NVTEX_F_BC | NVTEX_F_COMPRESSED | NVTEX_F_TEXTURE)
#define DP  (NVTEX_F_DEPTH | NVTEX_F_TEXTURE)
#define ST  (NVTEX_F_STENCIL | NVTEX_F_TEXTURE)
#define I   NVTEX_F_INTEGER
#define T   NVTEX_F_TEXTURE
#define V   NVTEX_F_VERTEX
#define R3  NVTEX_F_RGB3
#define X   NVTEX_F_X
#define SW  NVTEX_F_SWIZZLED
#define U   NVTEX_F_UNVERIFIED

#define E(n, nm, bpb, bw, bh, hw, fl, vk) [n] = {n, bpb, bw, bh, hw, fl, vk, nm}
#define ASTC(n, nm, bw, bh, hw, i) \
    E(n, "RGBA_ASTC_" nm, 16, bw, bh, hw, AS, VKF_ASTC_4x4_UNORM_BLOCK + 2 * (i)), \
    E(n + 14, "RGBA_ASTC_" nm "_SRGB", 16, bw, bh, hw, AS | S, VKF_ASTC_4x4_UNORM_BLOCK + 2 * (i) + 1)

static const nvtex_format_info table[NVTEX_FORMAT_COUNT] = {
    E(1, "R8", 1, 1, 1, 0x1d, T, VKF_R8_UNORM),
    E(2, "R8SN", 1, 1, 1, 0x1d, T, VKF_R8_SNORM),
    E(3, "R8UI", 1, 1, 1, 0x1d, T | I, VKF_R8_UINT),
    E(4, "R8I", 1, 1, 1, 0x1d, T | I, VKF_R8_SINT),
    E(5, "R16F", 2, 1, 1, 0x1b, T, VKF_R16_SFLOAT),
    E(6, "R16", 2, 1, 1, 0x1b, T, VKF_R16_UNORM),
    E(7, "R16SN", 2, 1, 1, 0x1b, T, VKF_R16_SNORM),
    E(8, "R16UI", 2, 1, 1, 0x1b, T | I, VKF_R16_UINT),
    E(9, "R16I", 2, 1, 1, 0x1b, T | I, VKF_R16_SINT),
    E(10, "R32F", 4, 1, 1, 0x0f, T, VKF_R32_SFLOAT),
    E(11, "R32UI", 4, 1, 1, 0x0f, T | I, VKF_R32_UINT),
    E(12, "R32I", 4, 1, 1, 0x0f, T | I, VKF_R32_SINT),
    E(13, "RG8", 2, 1, 1, 0x18, T, VKF_R8G8_UNORM),
    E(14, "RG8SN", 2, 1, 1, 0x18, T, VKF_R8G8_SNORM),
    E(15, "RG8UI", 2, 1, 1, 0x18, T | I, VKF_R8G8_UINT),
    E(16, "RG8I", 2, 1, 1, 0x18, T | I, VKF_R8G8_SINT),
    E(17, "RG16F", 4, 1, 1, 0x0c, T, VKF_R16G16_SFLOAT),
    E(18, "RG16", 4, 1, 1, 0x0c, T, VKF_R16G16_UNORM),
    E(19, "RG16SN", 4, 1, 1, 0x0c, T, VKF_R16G16_SNORM),
    E(20, "RG16UI", 4, 1, 1, 0x0c, T | I, VKF_R16G16_UINT),
    E(21, "RG16I", 4, 1, 1, 0x0c, T | I, VKF_R16G16_SINT),
    E(22, "RG32F", 8, 1, 1, 0x04, T, VKF_R32G32_SFLOAT),
    E(23, "RG32UI", 8, 1, 1, 0x04, T | I, VKF_R32G32_UINT),
    E(24, "RG32I", 8, 1, 1, 0x04, T | I, VKF_R32G32_SINT),
    /* 25-33: three-component 8/16-bit formats, vertex attributes only in the SDK's table. */
    E(25, "RGB8", 3, 1, 1, 0, V | R3, VKF_R8G8B8_UNORM),
    E(26, "RGB8SN", 3, 1, 1, 0, V | R3, VKF_R8G8B8_SNORM),
    E(27, "RGB8UI", 3, 1, 1, 0, V | R3 | I, VKF_R8G8B8_UINT),
    E(28, "RGB8I", 3, 1, 1, 0, V | R3 | I, VKF_R8G8B8_SINT),
    E(29, "RGB16F", 6, 1, 1, 0, V | R3, VKF_R16G16B16_SFLOAT),
    E(30, "RGB16", 6, 1, 1, 0, V | R3, VKF_R16G16B16_UNORM),
    E(31, "RGB16SN", 6, 1, 1, 0, V | R3, VKF_R16G16B16_SNORM),
    E(32, "RGB16UI", 6, 1, 1, 0, V | R3 | I, VKF_R16G16B16_UINT),
    E(33, "RGB16I", 6, 1, 1, 0, V | R3 | I, VKF_R16G16B16_SINT),
    /* 34-36: vertex attributes and (hardware format 0x02) buffer textures, not 2D textures. */
    E(34, "RGB32F", 12, 1, 1, 0x02, V | R3, VKF_R32G32B32_SFLOAT),
    E(35, "RGB32UI", 12, 1, 1, 0x02, V | R3 | I, VKF_R32G32B32_UINT),
    E(36, "RGB32I", 12, 1, 1, 0x02, V | R3 | I, VKF_R32G32B32_SINT),
    E(37, "RGBA8", 4, 1, 1, 0x08, T, VKF_R8G8B8A8_UNORM),
    E(38, "RGBA8SN", 4, 1, 1, 0x08, T, VKF_R8G8B8A8_SNORM),
    E(39, "RGBA8UI", 4, 1, 1, 0x08, T | I, VKF_R8G8B8A8_UINT),
    E(40, "RGBA8I", 4, 1, 1, 0x08, T | I, VKF_R8G8B8A8_SINT),
    E(41, "RGBA16F", 8, 1, 1, 0x03, T, VKF_R16G16B16A16_SFLOAT),
    E(42, "RGBA16", 8, 1, 1, 0x03, T, VKF_R16G16B16A16_UNORM),
    E(43, "RGBA16SN", 8, 1, 1, 0x03, T, VKF_R16G16B16A16_SNORM),
    E(44, "RGBA16UI", 8, 1, 1, 0x03, T | I, VKF_R16G16B16A16_UINT),
    E(45, "RGBA16I", 8, 1, 1, 0x03, T | I, VKF_R16G16B16A16_SINT),
    E(46, "RGBA32F", 16, 1, 1, 0x01, T, VKF_R32G32B32A32_SFLOAT),
    E(47, "RGBA32UI", 16, 1, 1, 0x01, T | I, VKF_R32G32B32A32_UINT),
    E(48, "RGBA32I", 16, 1, 1, 0x01, T | I, VKF_R32G32B32A32_SINT),
    E(49, "STENCIL8", 1, 1, 1, 0x1d, ST | I, VKF_S8_UINT),
    E(50, "DEPTH16", 2, 1, 1, 0x3a, DP, VKF_D16_UNORM),
    E(51, "DEPTH24", 4, 1, 1, 0x2a, DP | X, VKF_X8_D24_UNORM_PACK32),
    E(52, "DEPTH32F", 4, 1, 1, 0x2f, DP, VKF_D32_SFLOAT),
    E(53, "DEPTH24_STENCIL8", 4, 1, 1, 0x2b, DP | NVTEX_F_STENCIL, VKF_D24_UNORM_S8_UINT),
    E(54, "DEPTH32F_STENCIL8", 8, 1, 1, 0x30, DP | NVTEX_F_STENCIL, VKF_D32_SFLOAT_S8_UINT),
    E(55, "RGBX8_SRGB", 4, 1, 1, 0x08, T | S | X, VKF_R8G8B8A8_SRGB),
    E(56, "RGBA8_SRGB", 4, 1, 1, 0x08, T | S, VKF_R8G8B8A8_SRGB),
    /* Packed formats: the hardware formats list components from the most significant bits
     * (A4B4G4R4 = R in bits 0-3), so the Vulkan forms are the A..R / B..R ones. */
    E(57, "RGBA4", 2, 1, 1, 0x12, T, VKF_A4B4G4R4_UNORM_PACK16),
    E(58, "RGB5", 2, 1, 1, 0x14, T | X, VKF_A1B5G5R5_UNORM_PACK16),
    E(59, "RGB5A1", 2, 1, 1, 0x14, T, VKF_A1B5G5R5_UNORM_PACK16),
    E(60, "RGB565", 2, 1, 1, 0x15, T, VKF_B5G6R5_UNORM_PACK16),
    E(61, "RGB10A2", 4, 1, 1, 0x09, T, VKF_A2B10G10R10_UNORM_PACK32),
    E(62, "RGB10A2UI", 4, 1, 1, 0x09, T | I, VKF_A2B10G10R10_UINT_PACK32),
    E(63, "R11G11B10F", 4, 1, 1, 0x21, T, VKF_B10G11R11_UFLOAT_PACK32),
    E(64, "RGB9E5F", 4, 1, 1, 0x20, T, VKF_E5B9G9R9_UFLOAT_PACK32),
    E(65, "RGB_DXT1", 8, 4, 4, 0x24, BC, VKF_BC1_RGB_UNORM_BLOCK),
    E(66, "RGBA_DXT1", 8, 4, 4, 0x24, BC, VKF_BC1_RGBA_UNORM_BLOCK),
    E(67, "RGBA_DXT3", 16, 4, 4, 0x25, BC, VKF_BC2_UNORM_BLOCK),
    E(68, "RGBA_DXT5", 16, 4, 4, 0x26, BC, VKF_BC3_UNORM_BLOCK),
    E(69, "RGB_DXT1_SRGB", 8, 4, 4, 0x24, BC | S, VKF_BC1_RGB_SRGB_BLOCK),
    E(70, "RGBA_DXT1_SRGB", 8, 4, 4, 0x24, BC | S, VKF_BC1_RGBA_SRGB_BLOCK),
    E(71, "RGBA_DXT3_SRGB", 16, 4, 4, 0x25, BC | S, VKF_BC2_SRGB_BLOCK),
    E(72, "RGBA_DXT5_SRGB", 16, 4, 4, 0x26, BC | S, VKF_BC3_SRGB_BLOCK),
    E(73, "RGTC1_UNORM", 8, 4, 4, 0x27, BC, VKF_BC4_UNORM_BLOCK),
    E(74, "RGTC1_SNORM", 8, 4, 4, 0x27, BC, VKF_BC4_SNORM_BLOCK),
    E(75, "RGTC2_UNORM", 16, 4, 4, 0x28, BC, VKF_BC5_UNORM_BLOCK),
    E(76, "RGTC2_SNORM", 16, 4, 4, 0x28, BC, VKF_BC5_SNORM_BLOCK),
    E(77, "BPTC_UNORM", 16, 4, 4, 0x17, BC, VKF_BC7_UNORM_BLOCK),
    E(78, "BPTC_UNORM_SRGB", 16, 4, 4, 0x17, BC | S, VKF_BC7_SRGB_BLOCK),
    E(79, "BPTC_SFLOAT", 16, 4, 4, 0x10, BC, VKF_BC6H_SFLOAT_BLOCK),
    E(80, "BPTC_UFLOAT", 16, 4, 4, 0x11, BC, VKF_BC6H_UFLOAT_BLOCK),
    /* 81-108: vertex-attribute-only integer-to-float forms (Vulkan USCALED / SSCALED). */
    E(81, "R8_UI2F", 1, 1, 1, 0, V, VKF_R8_USCALED),
    E(82, "R8_I2F", 1, 1, 1, 0, V, VKF_R8_SSCALED),
    E(83, "R16_UI2F", 2, 1, 1, 0, V, VKF_R16_USCALED),
    E(84, "R16_I2F", 2, 1, 1, 0, V, VKF_R16_SSCALED),
    E(85, "R32_UI2F", 4, 1, 1, 0, V, 0),
    E(86, "R32_I2F", 4, 1, 1, 0, V, 0),
    E(87, "RG8_UI2F", 2, 1, 1, 0, V, VKF_R8G8_USCALED),
    E(88, "RG8_I2F", 2, 1, 1, 0, V, VKF_R8G8_SSCALED),
    E(89, "RG16_UI2F", 4, 1, 1, 0, V, VKF_R16G16_USCALED),
    E(90, "RG16_I2F", 4, 1, 1, 0, V, VKF_R16G16_SSCALED),
    E(91, "RG32_UI2F", 8, 1, 1, 0, V, 0),
    E(92, "RG32_I2F", 8, 1, 1, 0, V, 0),
    E(93, "RGB8_UI2F", 3, 1, 1, 0, V | R3, VKF_R8G8B8_USCALED),
    E(94, "RGB8_I2F", 3, 1, 1, 0, V | R3, VKF_R8G8B8_SSCALED),
    E(95, "RGB16_UI2F", 6, 1, 1, 0, V | R3, VKF_R16G16B16_USCALED),
    E(96, "RGB16_I2F", 6, 1, 1, 0, V | R3, VKF_R16G16B16_SSCALED),
    E(97, "RGB32_UI2F", 12, 1, 1, 0, V | R3, 0),
    E(98, "RGB32_I2F", 12, 1, 1, 0, V | R3, 0),
    E(99, "RGBA8_UI2F", 4, 1, 1, 0, V, VKF_R8G8B8A8_USCALED),
    E(100, "RGBA8_I2F", 4, 1, 1, 0, V, VKF_R8G8B8A8_SSCALED),
    E(101, "RGBA16_UI2F", 8, 1, 1, 0, V, VKF_R16G16B16A16_USCALED),
    E(102, "RGBA16_I2F", 8, 1, 1, 0, V, VKF_R16G16B16A16_SSCALED),
    E(103, "RGBA32_UI2F", 16, 1, 1, 0, V, 0),
    E(104, "RGBA32_I2F", 16, 1, 1, 0, V, 0),
    E(105, "RGB10A2SN", 4, 1, 1, 0, V, VKF_A2B10G10R10_SNORM_PACK32),
    E(106, "RGB10A2I", 4, 1, 1, 0, V | I, VKF_A2B10G10R10_SINT_PACK32),
    E(107, "RGB10A2_UI2F", 4, 1, 1, 0, V, VKF_A2B10G10R10_USCALED_PACK32),
    E(108, "RGB10A2_I2F", 4, 1, 1, 0, V, VKF_A2B10G10R10_SSCALED_PACK32),
    /* 109-120: four-component storage with an unused fourth channel (alpha reads 1). */
    E(109, "RGBX8", 4, 1, 1, 0x08, T | X, VKF_R8G8B8A8_UNORM),
    E(110, "RGBX8SN", 4, 1, 1, 0x08, T | X, VKF_R8G8B8A8_SNORM),
    E(111, "RGBX8UI", 4, 1, 1, 0x08, T | X | I, VKF_R8G8B8A8_UINT),
    E(112, "RGBX8I", 4, 1, 1, 0x08, T | X | I, VKF_R8G8B8A8_SINT),
    E(113, "RGBX16F", 8, 1, 1, 0x03, T | X, VKF_R16G16B16A16_SFLOAT),
    E(114, "RGBX16", 8, 1, 1, 0x03, T | X, VKF_R16G16B16A16_UNORM),
    E(115, "RGBX16SN", 8, 1, 1, 0x03, T | X, VKF_R16G16B16A16_SNORM),
    E(116, "RGBX16UI", 8, 1, 1, 0x03, T | X | I, VKF_R16G16B16A16_UINT),
    E(117, "RGBX16I", 8, 1, 1, 0x03, T | X | I, VKF_R16G16B16A16_SINT),
    E(118, "RGBX32F", 16, 1, 1, 0x01, T | X, VKF_R32G32B32A32_SFLOAT),
    E(119, "RGBX32UI", 16, 1, 1, 0x01, T | X | I, VKF_R32G32B32A32_UINT),
    E(120, "RGBX32I", 16, 1, 1, 0x01, T | X | I, VKF_R32G32B32A32_SINT),
    ASTC(121, "4x4", 4, 4, 0x40, 0),
    ASTC(122, "5x4", 5, 4, 0x50, 1),
    ASTC(123, "5x5", 5, 5, 0x41, 2),
    ASTC(124, "6x5", 6, 5, 0x51, 3),
    ASTC(125, "6x6", 6, 6, 0x42, 4),
    ASTC(126, "8x5", 8, 5, 0x55, 5),
    ASTC(127, "8x6", 8, 6, 0x52, 6),
    ASTC(128, "8x8", 8, 8, 0x44, 7),
    ASTC(129, "10x5", 10, 5, 0x56, 8),
    ASTC(130, "10x6", 10, 6, 0x57, 9),
    ASTC(131, "10x8", 10, 8, 0x53, 10),
    ASTC(132, "10x10", 10, 10, 0x45, 11),
    ASTC(133, "12x10", 12, 10, 0x54, 12),
    ASTC(134, "12x12", 12, 12, 0x46, 13),
    /* 149-156: BGR component order (texture-header swizzle B, G, R). */
    E(149, "BGR565", 2, 1, 1, 0x15, T | SW, VKF_R5G6B5_UNORM_PACK16),
    E(150, "BGR5", 2, 1, 1, 0x14, T | SW | X, VKF_A1R5G5B5_UNORM_PACK16),
    E(151, "BGR5A1", 2, 1, 1, 0x14, T | SW, VKF_A1R5G5B5_UNORM_PACK16),
    E(152, "A1BGR5", 2, 1, 1, 0x13, T | SW, VKF_R5G5B5A1_UNORM_PACK16),
    E(153, "BGRX8", 4, 1, 1, 0x08, T | SW | X, VKF_B8G8R8A8_UNORM),
    E(154, "BGRA8", 4, 1, 1, 0x08, T | SW, VKF_B8G8R8A8_UNORM),
    E(155, "BGRX8_SRGB", 4, 1, 1, 0x08, T | SW | X | S, VKF_B8G8R8A8_SRGB),
    E(156, "BGRA8_SRGB", 4, 1, 1, 0x08, T | SW | S, VKF_B8G8R8A8_SRGB),
    /* 157-160: not in NVN 1. 4x4 blocks with the DXT1 / DXT23 hardware formats and a table flag
     * no other format has (0x40); the game's nn::gfx table maps nothing to them. Meaning unknown. */
    E(157, "UNKNOWN157_DXT1LIKE", 8, 4, 4, 0x24, C | T | U, 0),
    E(158, "UNKNOWN158_DXT3LIKE", 16, 4, 4, 0x25, C | T | U, 0),
    E(159, "UNKNOWN159_DXT1LIKE_SRGB", 8, 4, 4, 0x24, C | T | S | U, 0),
    E(160, "UNKNOWN160_DXT3LIKE_SRGB", 16, 4, 4, 0x25, C | T | S | U, 0),
    /* 161-162: one 64-bit integer component (hardware format R32G32, swizzle R, G). */
    E(161, "R64I", 8, 1, 1, 0x04, T | I | U, VKF_R64_SINT),
    E(162, "R64UI", 8, 1, 1, 0x04, T | I | U, VKF_R64_UINT),
};

const nvtex_format_info *nvtex_info(uint32_t f) {
    if (f == 0 || f >= NVTEX_FORMAT_COUNT || !table[f].name) return 0;
    return &table[f];
}

/* Host capabilities. PS5: docs/hardware/vulkan-capdump.md (RADV on the console): no ASTC, no
 * three-component formats, no D24. Mac: MoltenVK on Apple M1 (ASTC LDR and BC sampled; no
 * three-component formats; no D24 on Apple GPUs) -- UNVERIFIED by a capability dump. */
nvtex_conversion nvtex_upload_plan(uint32_t f, nvtex_host host, uint32_t *vk) {
    const nvtex_format_info *i = nvtex_info(f);
    if (vk) *vk = 0;
    if (!i || !i->vk_format) return NVTEX_CONV_UNSUPPORTED;
    if (i->flags & NVTEX_F_ASTC) {
        if (host == NVTEX_HOST_MAC) { if (vk) *vk = i->vk_format; return NVTEX_CONV_NONE; }
        if (vk) *vk = (i->flags & NVTEX_F_SRGB) ? VKF_R8G8B8A8_SRGB : VKF_R8G8B8A8_UNORM;
        return NVTEX_CONV_ASTC_RGBA8;
    }
    if (i->flags & NVTEX_F_RGB3) {
        uint32_t v = i->vk_format;
        /* the RGBA form of each RGB form: +14 for 8-bit, +7 for 16-bit, +3 for 32-bit */
        if (v >= VKF_R8G8B8_UNORM && v <= VKF_R8G8B8_SINT) v += VKF_R8G8B8A8_UNORM - VKF_R8G8B8_UNORM;
        else if (v >= VKF_R16G16B16_UNORM && v <= VKF_R16G16B16_SFLOAT) v += VKF_R16G16B16A16_UNORM - VKF_R16G16B16_UNORM;
        else if (v >= VKF_R32G32B32_UINT && v <= VKF_R32G32B32_SFLOAT) v += VKF_R32G32B32A32_UINT - VKF_R32G32B32_UINT;
        else return NVTEX_CONV_UNSUPPORTED;
        if (vk) *vk = v;
        return NVTEX_CONV_PAD_RGBA;
    }
    if (i->vk_format == VKF_X8_D24_UNORM_PACK32) { if (vk) *vk = VKF_D32_SFLOAT; return NVTEX_CONV_DEPTH_WIDEN; }
    if (i->vk_format == VKF_D24_UNORM_S8_UINT) { if (vk) *vk = VKF_D32_SFLOAT_S8_UINT; return NVTEX_CONV_DEPTH_WIDEN; }
    if (vk) *vk = i->vk_format;
    return NVTEX_CONV_NONE;
}

void nvtex_pad_rgba(const void *src, void *dst, size_t count, uint32_t cb, uint32_t one) {
    const uint8_t *s = src;
    uint8_t *d = dst;
    for (size_t i = 0; i < count; i++) {
        for (uint32_t b = 0; b < 3 * cb; b++) d[b] = s[b];
        for (uint32_t b = 0; b < cb; b++) d[3 * cb + b] = (uint8_t)(one >> (8 * b)); /* little-endian */
        s += 3 * cb;
        d += 4 * cb;
    }
}
