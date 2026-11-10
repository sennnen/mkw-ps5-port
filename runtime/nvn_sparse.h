/* Sparse (virtual) textures, D-051: NVN textures with flag 0x20 that live in virtual memory pools
 * and are only partly backed by memory. runtime/nvn_sparse.c keeps what the game maps (per
 * texture, per 64 KiB tile), and puts the mapped tiles that hold data into the texture's Vulkan
 * image. */
#ifndef MKW_NVN_SPARSE_H
#define MKW_NVN_SPARSE_H
#include "nvn_vk.h"
#include "vk.h"

/* ---- from boot.c ---- */
/* 0 restores the behaviour before D-051 (MKW_NO_SPARSE=1 / game/nosparse.txt): sparse textures
 * over 128 MB are not made and their draws sample the stand-in. Default 1. */
void nvnsp_set_enabled(int on);
int nvnsp_enabled(void);

/* ---- from nvn.c (the NVN front end) ---- */
/* nvnTextureInitialize of a texture with the sparse flag: its description, its GPU address (in a
 * virtual pool), and the SDK's own answer to nvnTextureBuilderGetSparseTileLayout (4 ints). */
void nvnsp_texture_created(uint64_t tex, const TexInfo *ti, uint64_t gpu, const int32_t sdk_layout[4]);
void nvnsp_texture_finalized(uint64_t tex);
/* nvnMemoryPoolMapVirtual, one request: [vgpu, vgpu + size) now shows the physical GPU range
 * starting at pgpu (0 = unmapped). Called in the order the page table changes. */
void nvnsp_mapped(uint64_t vgpu, uint64_t size, uint64_t pgpu);
/* nvnMemoryPoolFlushMappedRange: the CPU says it wrote [gpu, gpu + size) of a pool. */
void nvnsp_flushed(uint64_t gpu, uint64_t size);
/* nvnTextureGetSparseTileLayout was called (diagnostics). */
void nvnsp_layout_asked(uint64_t tex, const int32_t answer[4]);

/* nvnCommandBufferCopyTextureToTexture (diagnostics: copies from or into sparse textures). Views
 * are NVNtextureView words (16 bytes) or NULL; regions x, y, z, width, height, depth. */
void nvnsp_copy_seen(uint64_t src, const uint32_t *sview, const int32_t *sr, uint64_t dst, const uint32_t *dview, const int32_t *dr, uint32_t flags);

/* ---- from nvn_vk.c (the Vulkan backend) ---- */
/* How to make the image of a sparse texture: *skip = the number of top mip levels to leave out so
 * that the image stays within the budget (0: whole). conv: the nvtex_conversion of its format on
 * this host; source: the GPU samples it (0: render target or copy destination, never reduced).
 * Returns -1 when the texture is not a known sparse texture, the path is off, or nothing fits:
 * the caller then does what it did before D-051. */
int nvnsp_plan(uint64_t tex, int conv, int source, uint32_t *skip);
/* The next nvnsp_plan of this texture with source 0 is for the destination of a copy, not for a
 * render target: such an image may leave out top levels (copies into them are dropped). */
void nvnsp_copy_dst(uint64_t tex);
/* A copy into the texture was replayed (done 1) or dropped because its level is left out (0). */
void nvnsp_copy_done(uint64_t tex, int done);
/* The image is asked for as a colour target (kind 1) or a storage image (kind 2): counted. */
void nvnsp_used(uint64_t tex, int kind);
/* The image of a sparse texture, once made (nvn_vk.c owns it and releases it under vk_lock). */
typedef struct {
    VkImage img;
    uint32_t skip, levels, layers;  /* levels: of the image (the texture's minus skip) */
    int conv;                       /* nvtex_conversion: ASTC decoded and re-encoded to BC3 when NVTEX_CONV_ASTC_RGBA8 */
    uint64_t bytes;                 /* device memory */
} NvnspImage;
void nvnsp_image_made(uint64_t tex, const NvnspImage *im);
/* Upload the mapped tiles whose data changed since the last call. Takes vk_lock itself (the
 * caller must not hold it); bounded per frame. Returns the number of tiles and tails uploaded. */
int nvnsp_sync(uint64_t tex);
/* The sampler words (nvn_vk.c sampler_for: LOD min, max, bias as floats, ...) for an image that
 * leaves out `skip` top levels: LOD values the game gives count from the texture's level 0, the
 * image's level 0 is the texture's level `skip`. Returns out. */
const uint32_t *nvnsp_sampler(const uint32_t *words, uint32_t skip, uint32_t out[6]);
/* A draw samples the texture (diagnostics: which programs sample sparse textures, how often the
 * stand-in was used). stage: 0 vertex, 1 fragment; sampler: its 6 words, or NULL when the
 * stand-in is sampled; view: the 4 NVNtextureView words of its pool entry. Not a sparse texture:
 * nothing happens. */
void nvnsp_sampled(uint64_t tex, uint64_t program_hash, int stage, int view_type, const uint32_t *sampler, const uint32_t *view);
/* Every present: starts a new frame's upload time budget; reports every 600 presents (every 120
 * and in more detail with MKW_SPARSE_LOG=1). */
void nvnsp_present(uint64_t presents);
#endif
