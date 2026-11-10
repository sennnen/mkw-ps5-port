/* Shader interfaces against pipeline state (D-046): vertex shaders for integer vertex attribute
 * formats, and fragment outputs against the colour write masks (at the end).
 *
 * NVN attribute formats say how the hardware fills the words a vertex shader loads: float,
 * normalized and int-to-float (*_UI2F / *_I2F, Vulkan USCALED / SSCALED) formats give floats; the
 * integer formats (R8UI ... RGBA32I, RGB10A2UI/I) give the integer itself, zero- or sign-extended,
 * which the shader then uses as an integer (the game's skinning shaders index bone matrices with
 * RGBA8UI attributes). Translated vertex shaders declare every generic input as a float vec4
 * (the translator does not know the formats); a float input fed by an integer format is undefined
 * in Vulkan, and MoltenVK refuses the pipeline. For pipelines whose attributes use integer
 * formats this makes a variant of the vertex shader with those inputs retyped to uvec4 / ivec4
 * (gfx/shader/include/nvsh_vinput.h), so the shader sees the same words as on the console.
 *
 * Inputs the shader reads at locations where the pipeline enables no attribute (undefined in
 * Vulkan; Metal refuses the pipeline) become the constant (0, 0, 0, 1) in the same variant
 * (UNVERIFIED that this is the console's value for a disabled attribute). */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "nvn_vinput.h"
#include "nvsh_float_controls.h"
#include "nvsh_vinput.h"
#include "nvtex.h"
#include "rt.h"
#include "shaders.h"

void nvn_vinput_note(uint32_t loc, uint32_t nvn_format, uint32_t *uint_mask, uint32_t *sint_mask) {
    const nvtex_format_info *fi = nvtex_info(nvn_format);
    if (!fi || !fi->vk_format || loc >= 32) return;
    switch ((VkFormat)fi->vk_format) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        *uint_mask |= 1u << loc;
        break;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8_SINT: case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16_SINT: case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32_SINT: case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_A2B10G10R10_SINT_PACK32:
        *sint_mask |= 1u << loc;
        break;
    default:
        break;
    }
}

uint32_t nvn_vinput_missing(int vs, const uint32_t *attr) {
    const NvshCacheReflect *r = shader_get(vs, 0, 0);
    uint32_t missing = 0;
    if (!r || r->stage != NVSH_STAGE_VERTEX) return 0;
    for (uint32_t i = 0; i < r->input_count && i < NVSH_MAX_VARYINGS; i++) {
        uint32_t l = r->inputs[i].location;
        if (l >= 32) continue;
        const nvtex_format_info *fi = l < 16 && attr[l] ? nvtex_info((attr[l] - 1) >> 8) : 0;
        if (!fi || !fi->vk_format) missing |= 1u << l;
    }
    return missing;
}

typedef struct { int entry; uint32_t um, sm, miss; VkShaderModule m; } Variant;
static Variant *variants;
static uint32_t nvariants, capvariants;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

VkShaderModule nvn_vinput_module(int entry, uint32_t uint_mask, uint32_t sint_mask, uint32_t missing_mask) {
    VkShaderModule m = VK_NULL_HANDLE;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < nvariants; i++)
        if (variants[i].entry == entry && variants[i].um == uint_mask && variants[i].sm == sint_mask && variants[i].miss == missing_mask) {
            m = variants[i].m;
            pthread_mutex_unlock(&lock);
            return m;
        }
    const uint32_t *w;
    uint32_t nw;
    uint32_t *code = 0;
    if (shader_get(entry, &w, &nw) && w && nw >= 5 && (code = malloc(((size_t)nw + 32) * 4))) {
        nw = (uint32_t)nvsh_vinput_defaults(w, nw, missing_mask, code);
        if (nw && nvsh_vinput_retype(code, nw, uint_mask, sint_mask)) {
            if (!vk.float_preserve) nw = (uint32_t)nvsh_float_controls_strip(code, nw);
            VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nw * 4, .pCode = code};
            if (vkCreateShaderModule(vk.dev, &ci, NULL, &m)) m = VK_NULL_HANDLE;
        } else {
            static int logged;
            if (logged++ < 8)
                rt_log("nvn-vk: vertex shader %d: inputs cannot be retyped (integer attributes: uint 0x%x, sint 0x%x; no attribute: 0x%x)",
                       entry, uint_mask, sint_mask, missing_mask);
        }
        free(code);
    }
    if (nvariants == capvariants) {
        uint32_t n = capvariants ? capvariants * 2 : 64;
        Variant *v = realloc(variants, n * sizeof *v);
        if (!v) { pthread_mutex_unlock(&lock); return m; }
        variants = v;
        capvariants = n;
    }
    variants[nvariants++] = (Variant){entry, uint_mask, sint_mask, missing_mask, m};
    pthread_mutex_unlock(&lock);
    return m;
}

/* A colour target, or a component of one, that the fragment program's header does not list as
 * written: on the console it keeps its old value (UNVERIFIED: the other NVN 2 port's finding;
 * 1,871 of the game's 7,022 fragment programs write only some components of a target, 91 skip a
 * target). In Vulkan such an output is undefined, so the write mask is cleared for it; drivers
 * that already do this (RADV derives a mask from the shader) are unaffected. */
void nvn_vinput_fs_targets(int fs, uint32_t ncolor, const uint32_t *cfmt, VkPipelineColorBlendAttachmentState *cb) {
    const NvshCacheReflect *r = shader_get(fs, 0, 0);
    if (!r || r->stage != NVSH_STAGE_FRAGMENT) return;
    uint32_t written[8] = {0};
    for (uint32_t i = 0; i < r->output_count && i < NVSH_MAX_VARYINGS; i++)
        if (r->outputs[i].location < 8) written[r->outputs[i].location] |= r->outputs[i].component_mask & 15;
    for (uint32_t t = 0; t < ncolor && t < 8; t++) {
        cb[t].colorWriteMask &= written[t];
        /* Float outputs into an integer target are a type mismatch like integer vertex inputs
         * (not handled yet: reported so that it is known whether the game does it). */
        VkFormat f = (VkFormat)cfmt[t];
        int integer = 0;
        switch (f) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
            integer = 1;
            break;
        default:
            break;
        }
        if (integer && cb[t].colorWriteMask) {
            static int logged;
            if (logged++ < 8) rt_log("nvn-vk: fragment shader %d writes float outputs to integer colour target %u (format %d)", fs, t, (int)f);
        }
    }
}
