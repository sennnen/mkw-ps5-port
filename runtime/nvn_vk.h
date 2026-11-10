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
    uint32_t swizzle[4];         /* builder +64..+76: source of R, G, B, A (NVN 1 values: 0 zero, 1 one, 2 R .. 5 A) */
} TexInfo;

void nvnvk_set_tex_info(TexInfo (*f)(CpuState *c, uint64_t tex));

void nvnvk_begin(void *rec);
uint64_t nvnvk_end(void *rec);
/* State objects as their words (layouts verified from the SDK's setters, sdk+0x5c69a0..0x5c70e0):
 * blend (8 bytes): w0 bits 0-2 target, 24-26 colour equation, 28-30 alpha equation; w1 bytes =
 *   src colour, dst colour, src alpha, dst alpha factors (7 bits each);
 * colour (4): bits 8-15 blend enable per target, 16-23 logic op, 24-27 alpha test;
 * channel mask (4): 4 bits per target (R, G, B, A from bit 0);
 * depth/stencil (8): w0 bit 0 depth test, 1 depth write, 2 stencil test, 4-7 depth func; w1 front
 *   (bits 0-15) and back (16-31) faces: func, fail op, depth-fail op, pass op (4 bits each);
 * polygon (4): bits 0-1 cull, 2 front face (1 = CCW), 3-4 polygon mode;
 * vertex attribute (4 per attribute): bits 0-4 stream, 6 set, 7-20 offset, 21-30 format;
 * vertex stream (8 per stream): stride, divisor. Enum values: NVN 1's (UNVERIFIED on NVN2, but
 * every default the SDK writes decodes to NVN 1's default). */
enum { NVNVK_BLEND = 1, NVNVK_COLOR, NVNVK_CMASK, NVNVK_DEPTH, NVNVK_POLY };
typedef struct {
    uint32_t mode, index_type, indexed, first, count;
    int32_t base_vertex;
    uint32_t base_instance, instances;
    uint64_t index_addr;
    uint64_t indirect_addr;   /* != 0: arguments read by the GPU there (NVN/GL layout = Vulkan's) */
    uint64_t count_addr;      /* != 0: draw count read there (MultiDraw*IndirectCount) */
    uint32_t max_draws, stride; /* multi-draw indirect: up to max_draws records, stride bytes apart */
} NvnvkDraw;

void nvnvk_targets(void *rec, uint32_t n, const uint64_t *colors, uint64_t depth);
void nvnvk_clear_ds(void *rec, float depth, uint32_t dmask, uint32_t stencil, uint32_t smask);
void nvnvk_program(void *rec, uint64_t prog, uint32_t stage_bits);
void nvnvk_vattrib(void *rec, uint32_t n, const uint32_t *words);
void nvnvk_vstream(void *rec, uint32_t n, const uint32_t *stride_divisor_pairs);
void nvnvk_vbuf(void *rec, uint32_t index, uint64_t addr, uint64_t size);
void nvnvk_ubo(void *rec, uint32_t stage, uint32_t index, uint64_t addr, uint64_t size);
void nvnvk_tex(void *rec, uint32_t stage, uint32_t index, uint64_t handle);
void nvnvk_ssbo(void *rec, uint32_t stage, uint32_t index, uint64_t addr, uint64_t size);
void nvnvk_state(void *rec, uint32_t kind, uint32_t w0, uint32_t w1);
void nvnvk_viewport(void *rec, uint32_t index, const float *xywh);
void nvnvk_scissor(void *rec, uint32_t index, const int32_t *xywh);
void nvnvk_hang_check(void);  /* watchdog: report a submit stuck in the driver (the GPU hung in earlier work) */
void nvnvk_depth_range(void *rec, float n, float f);
void nvnvk_blend_color(void *rec, const float *rgba);
void nvnvk_render_cond(void *rec, uint32_t mode, uint64_t addr);  /* mode 0 if equal, 1 if not equal, 2 SetRenderEnable(addr != 0) */
void nvnvk_report(void *rec, uint32_t type, uint64_t addr);      /* ReportCounter in replay order */
void nvnvk_push_constants(void *rec, uint32_t slot, uint32_t offset, const void *data, uint32_t size);  /* root table slot = bank 24 + slot */
void nvnvk_stencil(void *rec, uint32_t kind, uint32_t faces, uint32_t value);  /* kind: 0 reference, 1 compare mask, 2 write mask */
void nvnvk_pool(void *rec, uint32_t kind, uint64_t pool);   /* kind 0 texture pool, 1 sampler pool */
void nvnvk_draw(void *rec, const NvnvkDraw *d);
/* nvnCommandBufferDrawMeshTasks(first, count) (D-045): `count` workgroups of the bound task stage, or
 * of the mesh stage when the program has no task stage, numbered from `first`. */
void nvnvk_draw_mesh(void *rec, uint32_t first, uint32_t count);
void nvnvk_ubo_update(void *rec, uint64_t addr, const void *data, uint32_t size);
void nvnvk_register_texture(uint64_t pool, uint32_t id, uint64_t tex, const void *view);
/* words: sampler builder +8, +12, +16, +20, +44, +48 */
void nvnvk_register_sampler(uint64_t pool, uint32_t id, uint64_t sampler, const uint32_t *words);
void nvnvk_set_modes(int origin, int depth);  /* nvnDeviceSetWindowOriginMode / SetDepthMode; -1 keeps */
void *nvn_gpu_cpu(uint64_t gpu, uint64_t size); /* nvn.c: GPU address -> CPU, NULL outside every pool */
void nvnvk_clear(void *rec, uint32_t index, const float *rgba, uint32_t mask);
/* Regions: x, y, z, width, height, depth in texels of the given mip level; z is the layer of an array. */
void nvnvk_copy(void *rec, uint64_t src, const int32_t *sr, uint32_t slevel, uint64_t dst, const int32_t *dr, uint32_t dlevel);
void nvnvk_call(void *rec, uint64_t handle);
void nvnvk_submit(CpuState *c, uint32_t n, const uint64_t *handles);
void nvnvk_present(CpuState *c, uint64_t tex);
/* CPU waits for the GPU (D-043: submitted work runs while the CPU continues). */
void nvnvk_fence_sync(uint64_t sync);  /* nvnQueueFenceSync: the sync signals when the work so far is done */
void nvnvk_sync_reset(uint64_t sync);  /* signalled (initialised, or handed out by the window) */
void nvnvk_sync_wait(uint64_t sync);   /* nvnSyncWait: until it signals */
void nvnvk_finish(void);               /* nvnQueueFinish: until everything submitted is done */
void nvnvk_count_draw(void);
void nvnvk_count_dispatch(void);
/* nvn.c: the physical GPU address of a range in a virtual pool's mapped pages, 0 if not mapped
 * (or not contiguous). */
uint64_t nvn_gpu_resolve(uint64_t gpu, uint64_t size);
void nvn_gpu_describe(uint64_t gpu, char *out, size_t n);
/* nvnCommandBufferDispatchCompute (groups x, y, z) or DispatchComputeIndirect (indirect = the GPU
 * address of the three group counts, x/y/z ignored). */
void nvnvk_dispatch(void *rec, uint32_t x, uint32_t y, uint32_t z, uint64_t indirect);
/* nvnCommandBufferBindImage: image handle for (stage, slot). */
void nvnvk_image(void *rec, uint32_t stage, uint32_t index, uint64_t handle);
/* The CPU changed a texture's memory (nvnTextureWriteTexels): its image is uploaded again at
 * its next use as a source. */
void nvnvk_texture_written(uint64_t tex);
void nvnvk_texture_finalized(uint64_t tex);
void nvnvk_pool_created(uint64_t gpu, uint64_t storage, uint64_t size);  /* memory pools (D-039) */
void nvnvk_pool_destroyed(uint64_t gpu);  /* nvnTextureFinalize: release its image */
/* Write a region (x, y, z, width, height, depth in texels) of level 0, layer 0 into the texture's
 * memory in its GPU layout. Rows `row_stride` bytes apart, slices `image_stride` (0 = packed).
 * 0 on success, -1 if the texture's layout or memory is not known. */
int nvnvk_write_texels(const TexInfo *t, const int32_t *region, const void *data, uint64_t row_stride, uint64_t image_stride);
/* Ops recorded in the command buffer's current (or last ended) segment: the "memory used" the game
 * reads back (it treats a command buffer that used no memory as empty and skips it). */
#define NVNVK_REC_SIZE 16
uint32_t nvnvk_rec_ops(void *rec);
uint32_t nvnvk_last_ops(void);    /* diagnostics */
uint64_t nvnvk_presents(void);
#endif
