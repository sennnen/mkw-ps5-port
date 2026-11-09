/* Vertex shaders for integer vertex attribute formats (D-046): see nvn_vinput.c. */
#ifndef MKW_NVN_VINPUT_H
#define MKW_NVN_VINPUT_H
#include <stdint.h>

#include "vk.h"

/* Adds attribute location `loc` with NVN format `nvn_format` to the masks of locations fed by
 * unsigned / signed integer formats (left unchanged for float, normalized and scaled formats). */
void nvn_vinput_note(uint32_t loc, uint32_t nvn_format, uint32_t *uint_mask, uint32_t *sint_mask);
/* The vertex shader of cache entry `entry` with the inputs at those locations retyped to uvec4 /
 * ivec4; VK_NULL_HANDLE if it cannot be made (then the caller keeps the plain module). */
VkShaderModule nvn_vinput_module(int entry, uint32_t uint_mask, uint32_t sint_mask);
#endif
