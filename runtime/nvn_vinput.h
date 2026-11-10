/* Vertex shaders for integer vertex attribute formats (D-046): see nvn_vinput.c. */
#ifndef MKW_NVN_VINPUT_H
#define MKW_NVN_VINPUT_H
#include <stdint.h>

#include "vk.h"

/* Adds attribute location `loc` with NVN format `nvn_format` to the masks of locations fed by
 * unsigned / signed integer formats (left unchanged for float, normalized and scaled formats). */
void nvn_vinput_note(uint32_t loc, uint32_t nvn_format, uint32_t *uint_mask, uint32_t *sint_mask);
/* The vertex shader of cache entry `entry` with the inputs at those locations retyped to uvec4 /
 * ivec4, and the inputs at the locations in missing_mask (read by the shader, no attribute in
 * the pipeline) replaced by the constant (0, 0, 0, 1); VK_NULL_HANDLE if it cannot be made (then
 * the caller keeps the plain module). */
VkShaderModule nvn_vinput_module(int entry, uint32_t uint_mask, uint32_t sint_mask, uint32_t missing_mask);
/* Locations the vertex shader of cache entry `vs` reads that have no usable attribute in attr[16]
 * (the pipeline key's encoding: (format << 8 | stream) + 1, 0 unused). */
uint32_t nvn_vinput_missing(int vs, const uint32_t *attr);
/* Fragment outputs against the colour targets (D-046): clears the write-mask bits of every target
 * and component that the fragment shader of cache entry `fs` does not write (its program header's
 * output map), so they keep their old value instead of receiving undefined data. cfmt: the
 * targets' VkFormats, for a diagnostic about integer targets (float outputs: still a mismatch). */
void nvn_vinput_fs_targets(int fs, uint32_t ncolor, const uint32_t *cfmt, VkPipelineColorBlendAttachmentState *cb);
#endif
