/* Vertex shaders for integer vertex attribute formats (D-046).
 *
 * NVN attribute formats say how the hardware fills the words a vertex shader loads: float,
 * normalized and int-to-float (*_UI2F / *_I2F, Vulkan USCALED / SSCALED) formats give floats; the
 * integer formats (R8UI ... RGBA32I, RGB10A2UI/I) give the integer itself, zero- or sign-extended,
 * which the shader then uses as an integer (the game's skinning shaders index bone matrices with
 * RGBA8UI attributes). Translated vertex shaders declare every generic input as a float vec4
 * (the translator does not know the formats); a float input fed by an integer format is undefined
 * in Vulkan, and MoltenVK refuses the pipeline. For pipelines whose attributes use integer
 * formats this makes a variant of the vertex shader with those inputs retyped to uvec4 / ivec4
 * (gfx/shader/include/nvsh_vinput.h), so the shader sees the same words as on the console. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "nvn_vinput.h"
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

typedef struct { int entry; uint32_t um, sm; VkShaderModule m; } Variant;
static Variant *variants;
static uint32_t nvariants, capvariants;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

VkShaderModule nvn_vinput_module(int entry, uint32_t uint_mask, uint32_t sint_mask) {
    VkShaderModule m = VK_NULL_HANDLE;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < nvariants; i++)
        if (variants[i].entry == entry && variants[i].um == uint_mask && variants[i].sm == sint_mask) {
            m = variants[i].m;
            pthread_mutex_unlock(&lock);
            return m;
        }
    const uint32_t *w;
    uint32_t nw;
    uint32_t *code = 0;
    if (shader_get(entry, &w, &nw) && w && nw >= 5 && (code = malloc(nw * 4))) {
        memcpy(code, w, nw * 4);
        if (nvsh_vinput_retype(code, nw, uint_mask, sint_mask)) {
            VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nw * 4, .pCode = code};
            if (vkCreateShaderModule(vk.dev, &ci, NULL, &m)) m = VK_NULL_HANDLE;
        } else {
            static int logged;
            if (logged++ < 8) rt_log("nvn-vk: vertex shader %d: integer attributes (uint 0x%x, sint 0x%x) cannot be retyped", entry, uint_mask, sint_mask);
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
    variants[nvariants++] = (Variant){entry, uint_mask, sint_mask, m};
    pthread_mutex_unlock(&lock);
    return m;
}
