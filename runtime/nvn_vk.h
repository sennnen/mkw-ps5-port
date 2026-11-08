/* Between the NVN front end (nvn.c) and its Vulkan backend (nvn_vk.c, D-029). */
#ifndef MKW_NVN_VK_H
#define MKW_NVN_VK_H
#include "rt.h"

/* An NVN texture as the backend needs it, read from the texture's builder copy (nvn.c). Field
 * offsets of the SDK's texture builder (verified from its getters and setters, sdk+0x5c8ca0..
 * 0x5c9550): +16 memory pool, +24 offset, +32 flags, +36 target, +40 width, +44 height, +48 depth,
 * +52 levels, +56 format, +60 samples, +84 packaged layout (u16: bits 0-3 nonzero when set, the
 * layout value in bits 4-15), +88 stride. */
typedef struct {
    uint32_t w, h, depth;        /* depth: 3D depth, or the layer count of arrays and cube maps */
    uint32_t levels, format, target, samples, flags, stride;
    uint32_t packaged, layout;   /* packaged: the builder has a packaged layout (layout = its value) */
    uint64_t storage;            /* CPU address of the texture's memory (0 if the pool has none) */
    uint64_t storage_size;       /* nvnTextureBuilderGetStorageSize */
} TexInfo;

void nvnvk_set_tex_info(TexInfo (*f)(CpuState *c, uint64_t tex));

void nvnvk_begin(void *rec);
uint64_t nvnvk_end(void *rec);
void nvnvk_targets(void *rec, uint32_t n, const uint64_t *colors);
void nvnvk_clear(void *rec, uint32_t index, const float *rgba, uint32_t mask);
void nvnvk_copy(void *rec, uint64_t src, const int32_t *sr, uint64_t dst, const int32_t *dr);
void nvnvk_call(void *rec, uint64_t handle);
void nvnvk_submit(CpuState *c, uint32_t n, const uint64_t *handles);
void nvnvk_present(CpuState *c, uint64_t tex);
void nvnvk_count_draw(void);
void nvnvk_count_dispatch(void);
/* The CPU changed a texture's memory (nvnTextureWriteTexels): its image is uploaded again at
 * its next use as a source. */
void nvnvk_texture_written(uint64_t tex);
/* Write a region (x, y, z, width, height, depth in texels) of level 0, layer 0 into the texture's
 * memory in its GPU layout. Rows `row_stride` bytes apart, slices `image_stride` (0 = packed).
 * 0 on success, -1 if the texture's layout or memory is not known. */
int nvnvk_write_texels(const TexInfo *t, const int32_t *region, const void *data, uint64_t row_stride, uint64_t image_stride);
#endif
