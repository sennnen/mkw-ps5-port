/* NVN command recording and replay on Vulkan (D-029). NVN command buffers are recorded into
 * host-side segments; the handle EndRecording returns names a segment, and QueueSubmitCommands
 * replays the segments it is given (CallCommands nests them) into one Vulkan command buffer.
 * QueuePresentTexture shows the window's texture on the display (runtime/vk.c).
 *
 * Executed so far: render-target selection, colour clears, texture-to-texture copies, present.
 * Draws and dispatches are counted, not executed (they need the shader translator). Textures used
 * as render targets or copy endpoints get a Vulkan image of their size, created on first use, in
 * the GENERAL layout throughout; formats are approximated as RGBA16F until the NVN format enum is
 * mapped (UNVERIFIED), which is enough for clears, copies and display.
 *
 * Argument orders are NVN1's public C API (UNVERIFIED for NVN2; consistent with what the game
 * passes so far). */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn_sparse.h"
#include "mesh_link.h"
#include "nvn_vinput.h"
#include "nvn_vk.h"
#include "nvsh_float_controls.h"
#include "nvtex.h"
#include "shaders.h"
#include "vk.h"

/* ---- textures -> Vulkan images ----
 * Each NVN texture the GPU touches gets a Vulkan image, created on first use with the format,
 * type, levels and layers nvtex (gfx/texture, docs/TEXTURES.md) derives from the NVN format. A
 * texture first used as a source (copy source, later: sampled) gets its guest memory uploaded:
 * unswizzled from block-linear, ASTC decoded where the host has no ASTC (the PS5). A render target
 * keeps what the GPU draws (its guest memory is not read back). nvnTextureWriteTexels marks the
 * image for another upload at its next use as a source. */
typedef struct {
    uint64_t tex;
    VkImage img;
    VkDeviceMemory mem;
    uint32_t w, h, depth, layers, levels, format, vkfmt;
    VkImageAspectFlags aspect;
    int conv;          /* nvtex_conversion */
    int uploaded;      /* guest contents in the image */
    int dirty;         /* written by the CPU since */
    TexInfo info;
    VkImageView views[8], rt_view;  /* sampling views by (type, swizzle, levels); the render-target view */
    VkImageView sviews[3];          /* storage views (level 0, identity swizzle): 2D, 2D array, 3D */
    int view_types[8];
    uint32_t view_sw[8], view_lv[8];
    uint64_t drawn, skipped[8];     /* diagnostics: draws into it as colour target 0, by skip reason */
    uint32_t skip;                  /* top mip levels left out (CPU-decoded textures over 4096 texels) */
    uint64_t bytes;                 /* device memory held */
    /* Views of a layer range (NVNtextureView layers: the game samples single layers of its sparse
     * world arrays as 2D textures, D-051), and views beyond the 8 above. */
    struct XView { int type; uint32_t sw, lv, ly; VkImageView v; } *xv;
    uint32_t nxv, capxv;
} TexImage;
static TexImage *texs;
static uint64_t image_bytes, image_count;  /* live device memory in images (diagnostics) */
static int ntex, captex;
static pthread_mutex_t tex_lock = PTHREAD_MUTEX_INITIALIZER;

static TexInfo (*tex_info)(CpuState *c, uint64_t tex);
static uint64_t failed[256];  /* textures whose image could not be made (tex_image) */
static unsigned nfailed;

#ifdef __APPLE__
#define NVTEX_HOST NVTEX_HOST_MAC
#else
#define NVTEX_HOST NVTEX_HOST_PS5
#endif

/* NVN texture targets (nvtex.h, the SDK's order). */
static int is_3d(uint32_t target) { return target == NVTEX_TARGET_3D; }
static int is_1d(uint32_t target) { return target == NVTEX_TARGET_1D || target == NVTEX_TARGET_1D_ARRAY; }
static int is_cube(uint32_t target) { return target == NVTEX_TARGET_CUBEMAP || target == NVTEX_TARGET_CUBEMAP_ARRAY; }
static int has_layers(uint32_t target) {
    return target == NVTEX_TARGET_1D_ARRAY || target == NVTEX_TARGET_2D_ARRAY || target == NVTEX_TARGET_2D_MULTISAMPLE_ARRAY ||
           is_cube(target);
}

/* nvtex's description of an NVN texture. 0 on success. */
static int tex_desc(const TexInfo *t, nvtex_desc *d) {
    memset(d, 0, sizeof *d);
    if (!nvtex_info(t->format)) return -1;
    d->format = t->format;
    d->width = t->w ? t->w : 1;
    d->height = t->h ? t->h : 1;
    d->depth = is_3d(t->target) && t->depth ? t->depth : 1;
    d->layers = has_layers(t->target) && t->depth ? t->depth : 1;
    d->levels = t->levels ? t->levels : 1;
    d->samples = t->samples;
    /* NVN 1 texture flags (UNVERIFIED on NVN2): 1 display, 2 video decode, 4 image, 8 compressible,
     * 0x10 linear (pitch-linear rows), 0x20 sparse. */
    if ((t->flags & 0x10) && t->stride) d->pitch = t->stride;
    if (t->packaged) nvtex_desc_set_packaged_layout(d, t->layout);
    else nvtex_desc_pick_block_dims(d, t->target);
    return 0;
}

/* Optimal-tiling features of a format, asked once per core format (asked per draw before D-043). */
static VkFormatFeatureFlags features(uint32_t vkfmt) {
    static uint32_t known[256];  /* features | 1u << 31 once asked (bit 31 is not a feature bit) */
    uint32_t k = vkfmt < 256 ? __atomic_load_n(&known[vkfmt], __ATOMIC_RELAXED) : 0;
    if (k) return k & ~(1u << 31);
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vk.phys, (VkFormat)vkfmt, &fp);
    if (vkfmt < 256) __atomic_store_n(&known[vkfmt], (uint32_t)fp.optimalTilingFeatures | 1u << 31, __ATOMIC_RELAXED);
    return fp.optimalTilingFeatures;
}

/* Upload buffers are released when their frame completes (D-043). So that a burst of uploads does
 * not hold them all at once (the PS5 is short of memory, D-037), the GPU is waited for whenever
 * more than UPLOAD_BUDGET bytes of them are outstanding: before D-043 each was freed at once. */
#define UPLOAD_BUDGET (128ull << 20)
static uint64_t upload_pending, upload_flushes;
/* Copy the guest contents of every level and layer into the image (image in GENERAL layout,
 * vk_lock held, no rendering open in the frame: the copy is recorded into it). 0 on success. */
static int upload(TexImage *t) {
    const TexInfo *ti = &t->info;
    nvtex_desc d;
    const nvtex_format_info *fi = nvtex_info(ti->format);
    if (!ti->storage || !fi || tex_desc(ti, &d) || t->conv == NVTEX_CONV_UNSUPPORTED || t->conv == NVTEX_CONV_PAD_RGBA ||
        (fi->flags & (NVTEX_F_DEPTH | NVTEX_F_STENCIL)) || ti->samples > 1)
        return -1;
    uint64_t need = nvtex_storage_size(&d);
    if (ti->storage_size && need > ti->storage_size) {
        static int logged;
        if (logged++ < 8) rt_log("nvn-vk: texture 0x%llx: layout needs %llu bytes, storage is %llu: not uploaded",
                                 (unsigned long long)t->tex, (unsigned long long)need, (unsigned long long)ti->storage_size);
        return -1;
    }
    int astc = t->conv == NVTEX_CONV_ASTC_RGBA8;
    /* Staging size: every level of every layer, linear (RGBA8 for decoded ASTC). */
    uint64_t total = 0;
    for (uint32_t l = t->skip; l < d.levels; l++) {
        nvtex_level lv;
        if (nvtex_level_info(&d, l, &lv)) return -1;
        uint64_t one = astc ? nvtex_bc3_size(lv.width, lv.height) * lv.depth : t->conv == 100 ? (uint64_t)lv.width * lv.height * lv.depth
                                                                                                    : nvtex_linear_size(&d, l);
        total += ((one + 15) & ~15ull) * d.layers;
    }
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = total,
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(vk.dev, &bci, NULL, &buf)) return -1;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(vk.dev, buf, &mr);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory mem;
    if (mai.memoryTypeIndex == ~0u || vkAllocateMemory(vk.dev, &mai, NULL, &mem)) { vkDestroyBuffer(vk.dev, buf, NULL); return -1; }
    vkBindBufferMemory(vk.dev, buf, mem, 0);
    uint8_t *map;
    vkMapMemory(vk.dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&map);
    VkBufferImageCopy regions[16 * 6];
    uint32_t nreg = 0;
    uint64_t off = 0;
    uint8_t *tmp = 0, *rgba_tmp = 0;
    int ok = 1;
    long bad_blocks = 0;
    const void *src = (const void *)(uintptr_t)ti->storage;
    size_t src_size = (size_t)(ti->storage_size ? ti->storage_size : need);
    for (uint32_t l = t->skip; l < d.levels && ok; l++) {
        nvtex_level lv;
        nvtex_level_info(&d, l, &lv);
        uint64_t lin = nvtex_linear_size(&d, l);
        int bc4 = t->conv == 100;
        uint64_t one = astc ? nvtex_bc3_size(lv.width, lv.height) * lv.depth : bc4 ? (uint64_t)lv.width * lv.height * lv.depth : lin;
        if ((astc || bc4) && !(tmp = realloc(tmp, lin))) { ok = 0; break; }
        if (astc && !(rgba_tmp = realloc(rgba_tmp, (size_t)lv.width * lv.height * 4))) { ok = 0; break; }
        for (uint32_t a = 0; a < d.layers; a++) {
            uint8_t *dst = map + off;
            if (nvtex_unswizzle(&d, l, a, src, src_size, astc || bc4 ? tmp : dst, 0)) { ok = 0; break; }
            if (bc4)
                for (uint32_t y = 0; y < lv.height; y++)
                    for (uint32_t x = 0; x < lv.width; x++) {
                        const uint8_t *q = tmp + ((uint64_t)(y / 4) * lv.blocks_x + x / 4) * 8;
                        uint32_t r0 = q[0], r1 = q[1], pal[8] = {r0, r1};
                        for (int k = 2; k < 8; k++)
                            pal[k] = r0 > r1 ? ((8 - k) * r0 + (k - 1) * r1) / 7 : k < 6 ? ((6 - k) * r0 + (k - 1) * r1) / 5 : k == 6 ? 0 : 255;
                        uint64_t bits = 0;
                        for (int k = 0; k < 6; k++) bits |= (uint64_t)q[2 + k] << (8 * k);
                        dst[(uint64_t)y * lv.width + x] = (uint8_t)pal[(bits >> (3 * ((y % 4) * 4 + x % 4))) & 7];
                    }
            if (astc) {
                for (uint32_t z = 0; z < lv.depth; z++) {
                    long e = nvtex_decode_astc(tmp + (uint64_t)z * lv.row_bytes * lv.blocks_y, lv.width, lv.height, fi->block_w,
                                               fi->block_h, (fi->flags & NVTEX_F_SRGB) != 0, rgba_tmp, 0);
                    if (e > 0) bad_blocks += e;
                    nvtex_encode_bc3(rgba_tmp, lv.width, lv.height, 0, dst + (uint64_t)z * nvtex_bc3_size(lv.width, lv.height));
                }
            }
            /* MKW_DUMP_UPLOADS=<dir>: level 0 of the first ASTC textures uploaded, decoded on the CPU. */
            static int ndump;
            const char *ud = getenv("MKW_DUMP_UPLOADS");
            if (ud && l == 0 && a == 0 && (fi->flags & NVTEX_F_ASTC) && ndump < 12 && lv.width >= 64) {
                uint8_t *rgba = malloc((size_t)lv.width * lv.height * 4);
                if (rgba) {
                    nvtex_decode_astc(astc ? tmp : dst, lv.width, lv.height, fi->block_w, fi->block_h, 1, rgba, 0);
                    char pth[512];
                    snprintf(pth, sizeof pth, "%s/upload-%02d-%ux%u-f%u-bh%u-packaged%u-%x.ppm", ud, ndump++, lv.width, lv.height, ti->format,
                             d.block_h_log2, ti->packaged, ti->layout);
                    FILE *uf = fopen(pth, "wb");
                    if (uf) {
                        fprintf(uf, "P6\n%u %u\n255\n", lv.width, lv.height);
                        for (uint64_t q = 0; q < (uint64_t)lv.width * lv.height; q++) {
                            uint8_t o3[3];
                            for (int k = 0; k < 3; k++) o3[k] = (uint8_t)((rgba[4 * q + k] * rgba[4 * q + 3] + 128 * (255 - rgba[4 * q + 3])) / 255);
                            fwrite(o3, 1, 3, uf);
                        }
                        fclose(uf);
                    }
                    free(rgba);
                }
            }
            static int nbc4;
            if (ud && l == 0 && a == 0 && ti->format == 73 && nbc4 < 6 && lv.width >= 64) {  /* RGTC1: decode red to grey */
                char pth[512];
                snprintf(pth, sizeof pth, "%s/bc4-%02d-%ux%u.ppm", ud, nbc4++, lv.width, lv.height);
                FILE *uf = fopen(pth, "wb");
                if (uf) {
                    fprintf(uf, "P6\n%u %u\n255\n", lv.width, lv.height);
                    const uint8_t *blk = dst;
                    for (uint32_t y = 0; y < lv.height; y++)
                        for (uint32_t x = 0; x < lv.width; x++) {
                            const uint8_t *q = blk + ((uint64_t)(y / 4) * lv.blocks_x + x / 4) * 8;
                            uint32_t r0 = q[0], r1 = q[1], pal[8];
                            pal[0] = r0; pal[1] = r1;
                            for (int k = 2; k < 8; k++)
                                pal[k] = r0 > r1 ? ((8 - k) * r0 + (k - 1) * r1) / 7 : k < 6 ? ((6 - k) * r0 + (k - 1) * r1) / 5 : k == 6 ? 0 : 255;
                            uint64_t bits = 0;
                            for (int k = 0; k < 6; k++) bits |= (uint64_t)q[2 + k] << (8 * k);
                            uint32_t idx = (uint32_t)(bits >> (3 * ((y % 4) * 4 + x % 4))) & 7;
                            uint8_t g3[3] = {(uint8_t)pal[idx], (uint8_t)pal[idx], (uint8_t)pal[idx]};
                            fwrite(g3, 1, 3, uf);
                        }
                    fclose(uf);
                }
            }
            /* One region per level covers all layers when layers are contiguous in the buffer. */
            if (nreg < sizeof regions / sizeof regions[0])
                regions[nreg++] = (VkBufferImageCopy){
                    .bufferOffset = off,
                    .imageSubresource = {t->aspect, l - t->skip, a, 1},
                    .imageExtent = {lv.width, lv.height, lv.depth}};
            off += (one + 15) & ~15ull;
        }
    }
    free(tmp);
    free(rgba_tmp);
    if (ok && nreg) {  /* recorded into the frame, ahead of the draws that sample it (D-043) */
        VkCommandBuffer cb = vk_cmd();
        vk_barrier(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, t->aspect);  /* after earlier frames' reads */
        vkCmdCopyBufferToImage(cb, buf, t->img, VK_IMAGE_LAYOUT_GENERAL, nreg, regions);
        vk_barrier(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, t->aspect);
    }
    vk_defer(VK_DEAD_BUFFER, (uint64_t)buf);  /* freed when the frame completes (the memory is unmapped with it) */
    vk_defer(VK_DEAD_MEMORY, (uint64_t)mem);
    upload_pending += total;
    if (upload_pending > UPLOAD_BUDGET) {  /* callers are outside replay: the frame may end here */
        vk_idle();
        upload_pending = 0;
        upload_flushes++;
    }
    static uint64_t uploads;
    if (ok && (__atomic_add_fetch(&uploads, 1, __ATOMIC_RELAXED) <= 16 || bad_blocks))
        rt_log("nvn-vk: uploaded texture 0x%llx (%s %ux%u, %u levels, %u layers%s)%s", (unsigned long long)t->tex, fi->name,
               t->w, t->h, d.levels, d.layers, astc ? ", ASTC to BC3" : "", bad_blocks ? ", has ASTC error blocks" : "");
    return ok ? 0 : -1;
}

/* texs by NVN texture (D-043: replay looked textures up by a linear search, per bound texture per
 * draw). Index + 1 per slot, -1 for a removed entry; tex_lock held. Rebuilt when removed entries
 * pile up; past half full, lookups fall back to the linear search. */
#define TIDX_CAP (1u << 16)
static int32_t tidx[TIDX_CAP];
static uint32_t tidx_live, tidx_used;
static uint32_t tidx_slot(uint64_t tex) { return (uint32_t)((tex * 0x9e3779b97f4a7c15ull) >> 48); }
static int tidx_find(uint64_t tex) {
    if (tidx_live >= TIDX_CAP / 2) {
        for (int i = 0; i < ntex; i++) if (texs[i].tex == tex) return i;
        return -1;
    }
    for (uint32_t h = tidx_slot(tex), n = 0; n < TIDX_CAP && tidx[h]; n++, h = (h + 1) & (TIDX_CAP - 1))
        if (tidx[h] > 0 && texs[tidx[h] - 1].tex == tex) return tidx[h] - 1;
    return -1;
}
static void tidx_put(uint64_t tex, int i) {
    uint32_t h = tidx_slot(tex);
    while (tidx[h] > 0) h = (h + 1) & (TIDX_CAP - 1);
    if (!tidx[h]) tidx_used++;
    tidx[h] = i + 1;
}
static void tidx_add(uint64_t tex, int i) {
    if (tidx_used + 1 >= TIDX_CAP / 2) {  /* rebuild without the removed entries */
        memset(tidx, 0, sizeof tidx);
        tidx_used = tidx_live = 0;
        for (int k = 0; k < ntex; k++) if (texs[k].tex && k != i && tidx_live < TIDX_CAP / 2 - 1) { tidx_put(texs[k].tex, k); tidx_live++; }
    }
    if (tidx_live >= TIDX_CAP / 2 - 1) { tidx_live = TIDX_CAP / 2; return; }  /* full: linear search from now on */
    tidx_put(tex, i);
    tidx_live++;
}
static void tidx_del(uint64_t tex) {
    if (tidx_live >= TIDX_CAP / 2) return;
    for (uint32_t h = tidx_slot(tex), n = 0; n < TIDX_CAP && tidx[h]; n++, h = (h + 1) & (TIDX_CAP - 1))
        if (tidx[h] > 0 && texs[tidx[h] - 1].tex == tex) { tidx[h] = -1; tidx_live--; return; }
}

/* The image for an NVN texture, made on first use; `source`: the GPU reads it, so its guest
 * contents must be in the image. vk_lock must not be held (creation and uploads submit work). */
static TexImage *tex_image(CpuState *c, uint64_t tex, int source) {
    if (!tex) return 0;
    TexImage *found = 0;
    pthread_mutex_lock(&tex_lock);
    int fi0 = tidx_find(tex);
    if (fi0 >= 0) found = &texs[fi0];
    pthread_mutex_unlock(&tex_lock);
    if (found) {
        if (source && (!found->uploaded || found->dirty)) {
            vk_lock();
            if (!found->uploaded || found->dirty) {
                found->dirty = 0;
                found->uploaded = upload(found) == 0 || found->uploaded;
            }
            vk_unlock();
        }
        if (source && (found->info.flags & 0x20)) nvnsp_sync(tex);  /* sparse textures (D-051): tiles mapped or written since */
        return found;
    }
    /* Textures whose image could not be made are not tried again (each try costs allocations). */
    for (unsigned i = 0; i < nfailed && i < 256; i++) if (failed[i] == tex) return 0;
    TexInfo ti = tex_info(c, tex);
    if (!ti.w || !ti.h || ti.w > 16384 || ti.h > 16384) return 0;
    if (ti.target == NVTEX_TARGET_BUFFER) return 0;
    TexImage t = {.tex = tex, .info = ti, .w = ti.w, .h = is_1d(ti.target) ? 1 : ti.h, .format = ti.format};
    t.depth = is_3d(ti.target) && ti.depth ? ti.depth : 1;
    t.layers = has_layers(ti.target) && ti.depth ? ti.depth : 1;
    t.levels = ti.levels ? ti.levels : 1;
    if (t.levels > 16) t.levels = 16;
    if (t.layers > 2048) t.layers = 1;
    uint32_t vkfmt = 0;
    t.conv = (int)nvtex_upload_plan(ti.format, NVTEX_HOST, &vkfmt);
    if (ti.format == 73 && getenv("MKW_DECODE_BC4")) { vkfmt = VK_FORMAT_R8_UNORM; t.conv = 100; }  /* diagnostics: BC4 decoded on the CPU */
    static int astc_bc3 = -1;  /* MKW_ASTC_TO_BC3=1 exercises the PS5's path on the Mac */
    if (astc_bc3 < 0) astc_bc3 = getenv("MKW_ASTC_TO_BC3") != 0;
    const nvtex_format_info *afi = nvtex_info(ti.format);
    if (astc_bc3 && afi && (afi->flags & NVTEX_F_ASTC)) t.conv = NVTEX_CONV_ASTC_RGBA8;
    /* ASTC decoded on the CPU is re-encoded to BC3: a quarter of RGBA8's memory (D-036). */
    if (t.conv == NVTEX_CONV_ASTC_RGBA8 && afi)
        vkfmt = (afi->flags & NVTEX_F_SRGB) ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    const nvtex_format_info *fi = nvtex_info(ti.format);
    VkFormatFeatureFlags ff = vkfmt ? features(vkfmt) : 0;
    if (!vkfmt || t.conv == NVTEX_CONV_UNSUPPORTED || !(ff & (VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                                                VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))) {
        static int logged;
        if (logged++ < 16) rt_log("nvn-vk: texture 0x%llx: NVN format %u (%s) has no host format: RGBA16F stand-in",
                                  (unsigned long long)tex, ti.format, fi ? fi->name : "unknown");
        vkfmt = VK_FORMAT_R16G16B16A16_SFLOAT;
        t.conv = NVTEX_CONV_UNSUPPORTED;
        ff = features(vkfmt);
    }
    t.vkfmt = vkfmt;
    /* Sparse textures (D-051, nvn_sparse.c): the image starts at the first mip level whose chain
     * fits the budget; the mapped tiles are uploaded into it by nvnsp_sync. */
    uint32_t sp_skip = 0;
    int sparse = (ti.flags & 0x20) && nvnsp_plan(tex, t.conv, source, &sp_skip) == 0;
    for (uint32_t s = 0; sparse && s < sp_skip && t.levels > 1; s++) {
        t.skip++;
        t.levels--;
        t.w = t.w > 1 ? t.w / 2 : 1;
        t.h = t.h > 1 ? t.h / 2 : 1;
    }
    /* CPU-decoded ASTC (the PS5) over 4096 texels: start at the first mip level that fits, so one
     * texture cannot take 256 MB (8192x8192 RGBA8); without such levels the texture is not uploaded. */
    while (t.conv == NVTEX_CONV_ASTC_RGBA8 && (t.w > 4096 || t.h > 4096) && t.levels > 1) {
        t.skip++;
        t.levels--;
        t.w = t.w > 1 ? t.w / 2 : 1;
        t.h = t.h > 1 ? t.h / 2 : 1;
    }
    if (t.skip) rt_log("nvn-vk: texture 0x%llx: %ux%u ASTC decoded from mip level %u (%ux%u)", (unsigned long long)tex, ti.w, ti.h, t.skip, t.w, t.h);
    if (t.conv == NVTEX_CONV_ASTC_RGBA8 && (t.w > 4096 || t.h > 4096)) { source = 0; rt_log("nvn-vk: texture 0x%llx too large to decode: left empty", (unsigned long long)tex); }
    int depth_fmt = fi && (fi->flags & (NVTEX_F_DEPTH | NVTEX_F_STENCIL)) && t.conv != NVTEX_CONV_UNSUPPORTED;
    t.aspect = !depth_fmt ? VK_IMAGE_ASPECT_COLOR_BIT
               : (fi->flags & NVTEX_F_DEPTH) && (fi->flags & NVTEX_F_STENCIL) ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
               : (fi->flags & NVTEX_F_DEPTH) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if ((ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && ti.samples <= 1) usage |= VK_IMAGE_USAGE_STORAGE_BIT;  /* compute images (D-040) */
    VkSampleCountFlagBits samples = ti.samples >= 2 && ti.samples <= 16 ? (VkSampleCountFlagBits)ti.samples : VK_SAMPLE_COUNT_1_BIT;
    if (samples != VK_SAMPLE_COUNT_1_BIT) t.levels = 1;
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                             .flags = is_cube(ti.target) && t.layers % 6 == 0 && t.w == t.h ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
                             .imageType = is_3d(ti.target) ? VK_IMAGE_TYPE_3D : is_1d(ti.target) ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
                             .format = (VkFormat)vkfmt, .extent = {t.w, t.h, t.depth}, .mipLevels = t.levels,
                             .arrayLayers = t.layers, .samples = samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                             .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    if (vkCreateImage(vk.dev, &ici, NULL, &t.img)) {
        rt_log("nvn-vk: texture 0x%llx: vkCreateImage failed (format %u, %ux%ux%u, %u levels, %u layers)", (unsigned long long)tex,
               vkfmt, t.w, t.h, t.depth, t.levels, t.layers);
        failed[nfailed++ % 256] = tex;
        return 0;
    }
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(vk.dev, t.img, &mr);
    /* Single images over 256 MB, and sparse textures (flag 0x20: only partly resident on the
     * console) over 128 MB, are not made: the stand-in is sampled instead. Allocating them whole
     * exhausted the PS5's memory (a 6 GB sparse array). Smaller sparse textures are made whole:
     * among them the title scene's 512x512x101 depth array and 512x512 terrain textures. */
    /* A sparse texture that nvn_sparse.c planned (D-051) is within its budget, whatever that is set to. */
    if (!sparse && (((ti.flags & 0x20) && mr.size > (128ull << 20)) || mr.size > (256ull << 20))) {
        static int logged;
        if (logged++ < 12) rt_log("nvn-vk: texture 0x%llx not made (%s, %llu MB: %s %ux%u, %u layers)", (unsigned long long)tex,
                                  (ti.flags & 0x20) ? "sparse" : "too large", (unsigned long long)(mr.size >> 20), fi ? fi->name : "?", t.w, t.h, t.layers);
        vkDestroyImage(vk.dev, t.img, NULL);
        failed[nfailed++ % 256] = tex;
        return 0;
    }
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    if (mai.memoryTypeIndex == ~0u || vkAllocateMemory(vk.dev, &mai, NULL, &t.mem)) {
        rt_log("nvn-vk: texture 0x%llx: no memory for %llu bytes (%s %ux%ux%u, %u levels, %u layers, target %u, VkFormat %u, conv %d); %llu images hold %llu MB",
               (unsigned long long)tex, (unsigned long long)mr.size, fi ? fi->name : "?", t.w, t.h, t.depth, t.levels, t.layers, ti.target, vkfmt, t.conv,
               (unsigned long long)image_count, (unsigned long long)(image_bytes >> 20));
        vkDestroyImage(vk.dev, t.img, NULL);
        failed[nfailed++ % 256] = tex;
        return 0;
    }
    vkBindImageMemory(vk.dev, t.img, t.mem, 0);
    t.bytes = mr.size;
    __atomic_add_fetch(&image_bytes, mr.size, __ATOMIC_RELAXED);
    __atomic_add_fetch(&image_count, 1, __ATOMIC_RELAXED);
    /* To GENERAL, cleared (colour to opaque black, depth to 1), then the guest contents for sources. */
    vk_lock();
    VkCommandBuffer cb = vk_cmd();  /* recorded into the frame (D-043) */
    vk_barrier(cb, t.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, t.aspect);
    VkImageSubresourceRange all = {t.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (t.aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        if (!(fi && (fi->flags & NVTEX_F_COMPRESSED))) {  /* compressed images (BC3 from ASTC included) are not cleared */
            VkClearColorValue z = {{0, 0, 0, 1}};
            vkCmdClearColorImage(cb, t.img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &all);
        }
    } else {
        VkClearDepthStencilValue z = {1, 0};
        vkCmdClearDepthStencilImage(cb, t.img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &all);
    }
    if (source) t.uploaded = upload(&t) == 0;
    if (ti.flags & 0x20) t.uploaded = 1;  /* sparse: no memory of its own to upload from; tiles come through nvnsp_sync (D-051) */
    vk_unlock();
    pthread_mutex_lock(&tex_lock);
    int oi = tidx_find(tex);  /* another thread made it meanwhile */
    if (oi >= 0) {
        TexImage *other = &texs[oi];
        pthread_mutex_unlock(&tex_lock);
        vk_lock();
        vk_defer(VK_DEAD_IMAGE, (uint64_t)t.img);
        vk_defer(VK_DEAD_MEMORY, (uint64_t)t.mem);
        vk_unlock();
        return other;
    }
    NvnspImage spim = {.img = t.img, .skip = t.skip, .levels = t.levels, .layers = t.layers, .conv = t.conv, .bytes = t.bytes};
    for (int i = 0; i < ntex; i++)  /* a slot freed by nvnvk_texture_finalized */
        if (!texs[i].tex && !texs[i].img) {
            texs[i] = t;
            tidx_add(tex, i);
            pthread_mutex_unlock(&tex_lock);
            if (sparse) { nvnsp_image_made(tex, &spim); if (source) nvnsp_sync(tex); }  /* D-051 */
            return &texs[i];
        }
    if (ntex == captex) {
        /* Entries are referenced by pointer from recorded ops: grow by chunks that never move. */
        captex = captex ? captex * 2 : 256;
        TexImage *n = calloc((size_t)captex, sizeof *n);
        if (texs) memcpy(n, texs, (size_t)ntex * sizeof *n);
        texs = n;  /* the old array is kept (pointers into it stay valid) */
    }
    texs[ntex] = t;
    tidx_add(tex, ntex);
    TexImage *r = &texs[ntex++];
    pthread_mutex_unlock(&tex_lock);
    if (sparse) { nvnsp_image_made(tex, &spim); if (source) nvnsp_sync(tex); }  /* D-051 */
    rt_log("nvn-vk: image for texture 0x%llx: %s %ux%ux%u, %u levels, %u layers, target %u, VkFormat %u, swizzle %u %u %u %u, flags 0x%x%s",
           (unsigned long long)tex, fi ? fi->name : "?", t.w, t.h, t.depth, t.levels, t.layers, ti.target, vkfmt, ti.swizzle[0], ti.swizzle[1],
           ti.swizzle[2], ti.swizzle[3], ti.flags, t.uploaded ? ", contents uploaded" : "");
    return r;
}

/* Lookup only (replay runs with vk_lock held; images were made before). */
static TexImage *tex_find(uint64_t tex) {
    TexImage *r = 0;
    pthread_mutex_lock(&tex_lock);
    int i = tidx_find(tex);
    if (i >= 0) r = &texs[i];
    pthread_mutex_unlock(&tex_lock);
    return r;
}

/* nvnTextureFinalize: the texture's image, views and memory are released (the game streams
 * textures in and out; keeping every image ran the PS5 out of memory after ~2 minutes). Done under
 * vk_lock, so no replay is recording with them; frames in flight may still read them, so the
 * Vulkan objects go when the current frame completes. Recorded ops look images up by texture. */
void nvnvk_texture_finalized(uint64_t tex) {
    if (!tex) return;
    vk_lock();
    pthread_mutex_lock(&tex_lock);
    for (int i = 0; i < ntex; i++) {
        TexImage *t = &texs[i];
        if (t->tex != tex) continue;
        /* Frames in flight may still use them: destroyed when the current frame completes (D-043). */
        for (int k = 0; k < 8; k++) vk_defer(VK_DEAD_VIEW, (uint64_t)t->views[k]);
        for (uint32_t k = 0; k < t->nxv; k++) vk_defer(VK_DEAD_VIEW, (uint64_t)t->xv[k].v);
        free(t->xv);
        vk_defer(VK_DEAD_VIEW, (uint64_t)t->rt_view);
        for (int k = 0; k < 3; k++) vk_defer(VK_DEAD_VIEW, (uint64_t)t->sviews[k]);
        vk_defer(VK_DEAD_IMAGE, (uint64_t)t->img);
        vk_defer(VK_DEAD_MEMORY, (uint64_t)t->mem);
        if (t->mem) { __atomic_sub_fetch(&image_bytes, t->bytes, __ATOMIC_RELAXED); __atomic_sub_fetch(&image_count, 1, __ATOMIC_RELAXED); }
        tidx_del(tex);
        memset(t, 0, sizeof *t);
    }
    for (unsigned i = 0; i < nfailed && i < 256; i++) if (failed[i] == tex) failed[i] = 0;
    pthread_mutex_unlock(&tex_lock);
    vk_unlock();
}

void nvnvk_texture_written(uint64_t tex) {
    pthread_mutex_lock(&tex_lock);
    for (int i = 0; i < ntex; i++)
        if (texs[i].tex == tex) texs[i].dirty = 1;
    pthread_mutex_unlock(&tex_lock);
}

int nvnvk_write_texels(const TexInfo *t, const int32_t *r, const void *data, uint64_t row_stride, uint64_t image_stride) {
    nvtex_desc d;
    const nvtex_format_info *fi = nvtex_info(t->format);
    if (!t->storage || !fi || tex_desc(t, &d)) return -1;
    nvtex_level lv;
    if (nvtex_level_info(&d, 0, &lv)) return -1;
    if (r[0] < 0 || r[1] < 0 || r[2] < 0 || r[3] <= 0 || r[4] <= 0 || r[5] <= 0) return -1;
    uint32_t bw = fi->block_w, bh = fi->block_h, bpb = fi->bytes_per_block;
    uint32_t x0 = (uint32_t)r[0] / bw, y0 = (uint32_t)r[1] / bh, z0 = (uint32_t)r[2];
    uint32_t nx = ((uint32_t)r[3] + bw - 1) / bw, ny = ((uint32_t)r[4] + bh - 1) / bh, nz = (uint32_t)r[5];
    if (x0 + nx > lv.blocks_x || y0 + ny > lv.blocks_y || z0 + nz > lv.depth * d.layers) return -1;
    uint64_t rs = row_stride ? row_stride : (uint64_t)nx * bpb, is = image_stride ? image_stride : rs * ny;
    uint8_t *base = (uint8_t *)(uintptr_t)t->storage;
    uint64_t limit = t->storage_size ? t->storage_size : nvtex_storage_size(&d);
    for (uint32_t z = 0; z < nz; z++) {
        /* z counts slices of a 3D texture or layers of an array (one level-0 slice each). */
        uint32_t zz = z0 + z, layer = d.depth > 1 ? 0 : zz, slice = d.depth > 1 ? zz : 0;
        uint64_t lbase = (uint64_t)layer * nvtex_layer_stride(&d) + lv.offset;
        for (uint32_t y = 0; y < ny; y++) {
            const uint8_t *row = (const uint8_t *)data + z * is + y * rs;
            for (uint32_t x = 0; x < nx; x++) {
                uint64_t o = d.pitch ? lbase + (uint64_t)slice * d.pitch * lv.blocks_y + (uint64_t)(y0 + y) * d.pitch + (uint64_t)(x0 + x) * bpb
                                     : lbase + nvtex_blocklinear_offset(&lv, bpb, x0 + x, y0 + y, slice);
                if (o + bpb > limit) return -1;
                memcpy(base + o, row + (uint64_t)x * bpb, bpb);
            }
        }
    }
    return 0;
}

/* ---- recording ----
 * Each command buffer records ops into a segment; state is captured by value at record time
 * (state objects are decoded from their words, layouts in nvn_vk.h). */
enum {
    OP_TARGETS, OP_CLEAR, OP_COPY, OP_CALL, OP_CLEAR_DS, OP_PROGRAM, OP_VATTRIB, OP_VSTREAM, OP_VBUF, OP_UBO, OP_TEX,
    OP_STATE, OP_VIEWPORT, OP_SCISSOR, OP_DEPTH_RANGE, OP_POOL, OP_DRAW, OP_UBO_UPDATE, OP_SSBO, OP_DISPATCH, OP_IMAGE,
    OP_BLEND_COLOR, OP_STENCIL, OP_PUSH, OP_RCOND, OP_REPORT,
    OP_MESH,  /* DrawMeshTasks (D-045): draw.first, draw.count = first workgroup, workgroups */
};
typedef struct {
    uint32_t type;
    union {
        struct { uint64_t color[8], depth; uint32_t n; } targets;
        struct { uint32_t index, mask; float rgba[4]; } clear;
        struct { float depth; uint32_t dmask, stencil, smask; } clear_ds;
        struct { uint64_t src, dst; int32_t sr[6], dr[6]; uint32_t slevel, dlevel; } copy;
        struct { uint64_t handle; } call;
        struct { uint64_t prog; uint32_t stages; } program;
        struct { uint32_t n; uint32_t w[16]; } vattrib;
        struct { uint32_t first, n; uint32_t stride[8], divisor[8]; } vstream;
        struct { uint32_t index; uint64_t addr, size; } vbuf;
        struct { uint32_t stage, index; uint64_t addr, size; } ubo;  /* also OP_SSBO */
        struct { uint32_t stage, index; uint64_t handle; } tex;  /* also OP_IMAGE */
        struct { uint32_t x, y, z; uint64_t indirect; } dispatch;
        struct { uint32_t kind, w0, w1; } state;
        struct { uint32_t index; float v[4]; } viewport;
        struct { uint32_t index; int32_t s[4]; } scissor;
        struct { float n, f; } depth_range;
        struct { float c[4]; } blend_color;
        struct { uint32_t kind, faces, value; } stencil;  /* kind: 0 reference, 1 compare mask, 2 write mask */
        struct { uint32_t kind; uint64_t pool; } pool;
        struct { uint32_t mode; uint64_t addr; } rcond;  /* mode 0 draw if equal, 1 if not equal, 2 SetRenderEnable(addr != 0); OP_REPORT: mode = counter type */
        struct { uint64_t addr; uint32_t size; void *data; } update;  /* data owned by the op */
        NvnvkDraw draw;
    };
} Op;

#define SEG_MAGIC 0x5345474dull
typedef struct Seg { uint64_t magic, id; Op *ops; uint32_t n, cap; } Seg;

/* The live segments: a ring, so memory stays bounded; a handle whose segment was recycled is
 * detected (id mismatch) and skipped with a message. */
#define RING 8192
static Seg *ring[RING];
static uint64_t seg_next = 1;
static pthread_mutex_t seg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t seg_use = PTHREAD_RWLOCK_INITIALIZER;  /* held for reading by every submit */
static Seg *seg_dead;  /* recycled segments waiting to be freed, linked through magic (seg_lock) */
static void seg_reap(void);

typedef struct { Seg *cur; uint32_t last_n; } Rec;  /* per command buffer, kept in its object (nvn.c allocates NVNVK_REC_SIZE) */
static Seg *seg_new(void) {
    Seg *s = calloc(1, sizeof *s);
    s->magic = SEG_MAGIC;
    return s;
}
static Op *seg_push(Seg *s, uint32_t type) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 16;
        s->ops = realloc(s->ops, s->cap * sizeof *s->ops);
    }
    Op *op = &s->ops[s->n++];
    op->type = type;
    return op;
}

/* Handle = (id << 13) | ring slot, so a stale handle is recognised. */
static uint64_t seg_publish(Seg *s) {
    pthread_mutex_lock(&seg_lock);
    s->id = seg_next++;
    unsigned slot = (unsigned)(s->id % RING);
    Seg *old = ring[slot];
    ring[slot] = s;
    /* A recycled segment may still be read by a submit on another thread (prepare / replay walk
     * it): it is freed only when no submit is in progress (seg_use; a use-after-free in prepare
     * crashed the PS5 every few runs). */
    if (old) { old->magic = (uint64_t)(uintptr_t)seg_dead; seg_dead = old; }
    pthread_mutex_unlock(&seg_lock);
    seg_reap();
    return (s->id << 13) | slot;
}
/* Frees the recycled segments if no submit is reading segments now. */
static void seg_reap(void) {
    Seg *dead = 0;
    pthread_mutex_lock(&seg_lock);
    if (seg_dead && pthread_rwlock_trywrlock(&seg_use) == 0) { dead = seg_dead; seg_dead = 0; pthread_rwlock_unlock(&seg_use); }
    pthread_mutex_unlock(&seg_lock);
    while (dead) {
        Seg *next = (Seg *)(uintptr_t)dead->magic;
        for (uint32_t i = 0; i < dead->n; i++)
            if (dead->ops[i].type == OP_UBO_UPDATE || dead->ops[i].type == OP_PUSH) free(dead->ops[i].update.data);
        free(dead->ops);
        free(dead);
        dead = next;
    }
}
static Seg *seg_get(uint64_t h) {
    Seg *s = ring[h & (RING - 1)];
    return s && s->id == h >> 13 ? s : 0;
}

/* ---- the NVN entry points (called from nvn.c with the command buffer's Rec) ---- */
static uint64_t draws, draws_done, indirect_done, dispatches, dispatches_done, presents, submits;
static uint64_t cs_no_shader, cs_untranslated, cs_pipeline, cs_data;  /* dispatches skipped, by reason */
static uint64_t rc_skip_draw, rc_skip_clear, rc_evals, rc_off, rc_unreadable;  /* conditional rendering (D-053) */
static uint64_t standins, standin_log;
static uint64_t si_nohandle, si_nopool, si_noimage, si_noview;  /* stand-ins by cause */
static uint64_t skip_no_shader, skip_untranslated, skip_mode, skip_target, skip_data, skip_indirect;  /* indirect: also draws not executed (rt_draws off) */
void nvnvk_count_draw(void) { __atomic_add_fetch(&draws, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&skip_indirect, 1, __ATOMIC_RELAXED); }
void nvnvk_count_dispatch(void) { __atomic_add_fetch(&dispatches, 1, __ATOMIC_RELAXED); }

void nvnvk_begin(void *rec) { Rec *r = rec; if (!r->cur) r->cur = seg_new(); }
static uint32_t last_ops;
uint32_t nvnvk_last_ops(void) { return last_ops; }
uint64_t nvnvk_presents(void) { return presents; }
static int trace_handles(void) {
    static int t = -1;
    if (t < 0) t = getenv("MKW_HANDLE_TRACE") ? 1 : 0;
    return t && presents > 1500 && presents < 1503;
}
uint64_t nvnvk_end(void *rec) {
    Rec *r = rec;
    Seg *s = r->cur ? r->cur : seg_new();
    r->cur = 0;
    r->last_n = s->n;
    last_ops = s->n;
    uint64_t h = seg_publish(s);
    if (trace_handles()) {
        uint32_t nd = 0;
        for (uint32_t k = 0; k < s->n; k++) nd += s->ops[k].type == OP_DRAW;
        rt_log("handle trace: end 0x%llx: %u ops, %u draws (thread 0x%x)", (unsigned long long)h, s->n, nd, thread_current() ? thread_current()->handle : 0);
    }
    return h;
}
static Seg *cur(void *rec) { Rec *r = rec; if (!r->cur) r->cur = seg_new(); return r->cur; }
uint32_t nvnvk_rec_ops(void *rec) { Rec *r = rec; return r->cur ? r->cur->n : r->last_n; }

void nvnvk_targets(void *rec, uint32_t n, const uint64_t *colors, uint64_t depth) {
    Op *op = seg_push(cur(rec), OP_TARGETS);
    op->targets.n = n > 8 ? 8 : n;
    for (uint32_t i = 0; i < 8; i++) op->targets.color[i] = colors && i < op->targets.n ? colors[i] : 0;
    op->targets.depth = depth;
}
void nvnvk_clear(void *rec, uint32_t index, const float *rgba, uint32_t mask) {
    Op *op = seg_push(cur(rec), OP_CLEAR);
    op->clear.index = index;
    op->clear.mask = mask;
    memcpy(op->clear.rgba, rgba, 16);
}
void nvnvk_clear_ds(void *rec, float depth, uint32_t dmask, uint32_t stencil, uint32_t smask) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_CLEAR_DS);
    op->clear_ds.depth = depth; op->clear_ds.dmask = dmask; op->clear_ds.stencil = stencil; op->clear_ds.smask = smask;
}
void nvnvk_copy(void *rec, uint64_t src, const int32_t *sr, uint32_t slevel, uint64_t dst, const int32_t *dr, uint32_t dlevel) {
    Op *op = seg_push(cur(rec), OP_COPY);
    op->copy.src = src;
    op->copy.dst = dst;
    op->copy.slevel = slevel;
    op->copy.dlevel = dlevel;
    memcpy(op->copy.sr, sr, 24);
    memcpy(op->copy.dr, dr, 24);
}
void nvnvk_call(void *rec, uint64_t handle) {
    if (trace_handles()) rt_log("handle trace: call 0x%llx", (unsigned long long)handle);
    seg_push(cur(rec), OP_CALL)->call.handle = handle;
}
void nvnvk_program(void *rec, uint64_t prog, uint32_t stages) {
    if (!rt_draws) return;
    Op *op = seg_push(cur(rec), OP_PROGRAM);
    op->program.prog = prog;
    op->program.stages = stages;
}
void nvnvk_vattrib(void *rec, uint32_t n, const uint32_t *w) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_VATTRIB);
    op->vattrib.n = n > 16 ? 16 : n;
    memcpy(op->vattrib.w, w, op->vattrib.n * 4);
}
void nvnvk_vstream(void *rec, uint32_t n, const uint32_t *pairs) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    for (uint32_t first = 0; first < n && first < 16; first += 8) {
        Op *op = seg_push(cur(rec), OP_VSTREAM);
        op->vstream.first = first;
        op->vstream.n = n - first > 8 ? 8 : n - first;
        for (uint32_t i = 0; i < op->vstream.n; i++) {
            op->vstream.stride[i] = pairs[2 * (first + i)];
            op->vstream.divisor[i] = pairs[2 * (first + i) + 1];
        }
    }
}
void nvnvk_vbuf(void *rec, uint32_t index, uint64_t addr, uint64_t size) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_VBUF);
    op->vbuf.index = index; op->vbuf.addr = addr; op->vbuf.size = size;
}
void nvnvk_ubo(void *rec, uint32_t stage, uint32_t index, uint64_t addr, uint64_t size) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_UBO);
    op->ubo.stage = stage; op->ubo.index = index; op->ubo.addr = addr; op->ubo.size = size;
}
void nvnvk_ssbo(void *rec, uint32_t stage, uint32_t index, uint64_t addr, uint64_t size) {
    if (!rt_draws) return;
    Op *op = seg_push(cur(rec), OP_SSBO);
    op->ubo.stage = stage; op->ubo.index = index; op->ubo.addr = addr; op->ubo.size = size;
}
void nvnvk_tex(void *rec, uint32_t stage, uint32_t index, uint64_t handle) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_TEX);
    op->tex.stage = stage; op->tex.index = index; op->tex.handle = handle;
}
void nvnvk_state(void *rec, uint32_t kind, uint32_t w0, uint32_t w1) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_STATE);
    op->state.kind = kind; op->state.w0 = w0; op->state.w1 = w1;
}
void nvnvk_viewport(void *rec, uint32_t index, const float *v) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_VIEWPORT);
    op->viewport.index = index;
    memcpy(op->viewport.v, v, 16);
}
void nvnvk_scissor(void *rec, uint32_t index, const int32_t *s) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_SCISSOR);
    op->scissor.index = index;
    memcpy(op->scissor.s, s, 16);
}
void nvnvk_depth_range(void *rec, float n, float f) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_DEPTH_RANGE);
    op->depth_range.n = n; op->depth_range.f = f;
}
/* Conditional rendering and counter reports, in replay order (D-053). SetRenderEnableConditional
 * compares the 64-bit words at addr and addr + 16 when the replay reaches it (NVN1's modes: 0 draws
 * if equal, 1 if not equal; kartnative reads the same for NVN2); ReportCounter writes {value 0,
 * time} at the replay, so a condition after it in the submission sees it, as on the GPU. MKW wraps
 * clears of its scene target in such conditions; drawn anyway they wipe the shaded scene. */
void nvnvk_render_cond(void *rec, uint32_t mode, uint64_t addr) {
    if (!rt_draws) return;
    Op *op = seg_push(cur(rec), OP_RCOND);
    op->rcond.mode = mode; op->rcond.addr = addr;
}
void nvnvk_report(void *rec, uint32_t type, uint64_t addr) {
    if (!rt_draws) return;
    Op *op = seg_push(cur(rec), OP_REPORT);
    op->rcond.mode = type; op->rcond.addr = addr;
}
/* PushGraphicsConstants (D-053): Ampere's root table, read by graphics programs as constant banks
 * 24 + slot; eight blocks of 256 bytes kept in the replay state. */
void nvnvk_push_constants(void *rec, uint32_t slot, uint32_t offset, const void *data, uint32_t size) {
    if (!rt_draws || !data || size < 4 || slot > 7 || offset >= 256) return;
    if (size > 256) size = 256;
    if (offset + size > 256) size = 256 - offset;
    void *copy = malloc(size);
    if (!copy) return;
    memcpy(copy, data, size);
    Op *op = seg_push(cur(rec), OP_PUSH);
    op->update.addr = slot | offset << 8;
    op->update.size = size;
    op->update.data = copy;
}
void nvnvk_blend_color(void *rec, const float *rgba) {
    if (!rt_draws) return;
    Op *op = seg_push(cur(rec), OP_BLEND_COLOR);
    memcpy(op->blend_color.c, rgba, 16);
}
void nvnvk_stencil(void *rec, uint32_t kind, uint32_t faces, uint32_t value) {
    if (!rt_draws) return;
    Op *op = seg_push(cur(rec), OP_STENCIL);
    op->stencil.kind = kind; op->stencil.faces = faces; op->stencil.value = value;
}
void nvnvk_pool(void *rec, uint32_t kind, uint64_t pool) {
    if (!rt_draws) return;  /* draw state is only needed when draws execute */
    Op *op = seg_push(cur(rec), OP_POOL);
    op->pool.kind = kind; op->pool.pool = pool;
}
/* nvnCommandBufferUpdateUniformBuffer: data written into the buffer at this point of the command
 * stream. Copied now (the caller's memory may be reused), written to guest memory during replay. */
void nvnvk_ubo_update(void *rec, uint64_t addr, const void *data, uint32_t size) {
    if (!rt_draws || !data || !size || size > (1u << 20)) return;
    void *copy = malloc(size);
    if (!copy) return;
    memcpy(copy, data, size);
    Op *op = seg_push(cur(rec), OP_UBO_UPDATE);
    op->update.addr = addr;
    op->update.size = size;
    op->update.data = copy;
}

void nvnvk_image(void *rec, uint32_t stage, uint32_t index, uint64_t handle) {
    if (!rt_draws) return;
    Op *op = seg_push(cur(rec), OP_IMAGE);
    op->tex.stage = stage; op->tex.index = index; op->tex.handle = handle;
}
void nvnvk_dispatch(void *rec, uint32_t x, uint32_t y, uint32_t z, uint64_t indirect) {
    if (!rt_draws) return;
    Op *op = seg_push(cur(rec), OP_DISPATCH);
    op->dispatch.x = x; op->dispatch.y = y; op->dispatch.z = z; op->dispatch.indirect = indirect;
}

static uint64_t mesh_draws;  /* DrawMeshTasks calls (also counted in draws) */
void nvnvk_draw_mesh(void *rec, uint32_t first, uint32_t count) {
    __atomic_add_fetch(&draws, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&mesh_draws, 1, __ATOMIC_RELAXED);
    if (!rt_draws) { __atomic_add_fetch(&skip_indirect, 1, __ATOMIC_RELAXED); return; }
    Op *op = seg_push(cur(rec), OP_MESH);
    memset(&op->draw, 0, sizeof op->draw);
    op->draw.first = first;
    op->draw.count = count;
}

void nvnvk_draw(void *rec, const NvnvkDraw *d) {
    __atomic_add_fetch(&draws, 1, __ATOMIC_RELAXED);
    if (!rt_draws) { __atomic_add_fetch(&skip_indirect, 1, __ATOMIC_RELAXED); return; }
    seg_push(cur(rec), OP_DRAW)->draw = *d;
}

static uint32_t origin_mode = 0, depth_mode = 0;  /* NVN 1 defaults: lower left, near at -w */
void nvnvk_set_modes(int origin, int depth) {
    if (origin >= 0) origin_mode = (uint32_t)origin;
    if (depth >= 0) depth_mode = (uint32_t)depth;
    rt_log("nvn-vk: window origin mode %u, depth mode %u", origin_mode, depth_mode);
}

/* ---- texture and sampler pools: (pool, id) -> texture / sampler, registered by the CPU ---- */
typedef struct { uint64_t key; uint64_t obj; uint32_t w[6]; } PoolEnt;  /* sampler: builder words */
#define POOL_CAP (1u << 20)
static PoolEnt *pool_tab;
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t pool_key(int sampler, uint64_t pool, uint32_t id) { return (pool << 1 | (uint64_t)sampler) * 0x100000ull + id + 1; }
static PoolEnt *pool_slot(uint64_t key, int insert) {
    if (!pool_tab) { if (!insert) return 0; pool_tab = calloc(POOL_CAP, sizeof *pool_tab); }
    uint32_t h = (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 44);
    for (uint32_t n = 0; n < POOL_CAP; n++, h = (h + 1) & (POOL_CAP - 1)) {
        if (pool_tab[h].key == key) return &pool_tab[h];
        if (!pool_tab[h].key) { if (!insert) return 0; pool_tab[h].key = key; return &pool_tab[h]; }
    }
    return 0;
}
/* view: the NVNtextureView's 16 bytes, or NULL (layout from the SDK's setters, sdk+0x5c9560..0x5c95fc:
 * u64 at +0: bits 0-15 base layer, 16-31 layers, 32-39 base level, 40-47 levels, 48-55 target, flags
 * 56 levels set, 57 layers set, 58 format set, 59 swizzle set, 61 target set; +8 format; +12..15
 * swizzle R, G, B, A). */
void nvnvk_register_texture(uint64_t pool, uint32_t id, uint64_t tex, const void *view) {
    pthread_mutex_lock(&pool_lock);
    PoolEnt *e = pool_slot(pool_key(0, pool, id & 0xfffff), 1);
    if (e) {
        e->obj = tex;
        memset(e->w, 0, sizeof e->w);
        if (view) memcpy(e->w, view, 16);
    }
    pthread_mutex_unlock(&pool_lock);
}
void nvnvk_register_sampler(uint64_t pool, uint32_t id, uint64_t sampler, const uint32_t *words) {
    pthread_mutex_lock(&pool_lock);
    PoolEnt *e = pool_slot(pool_key(1, pool, id & 0xfff), 1);
    if (e) { e->obj = sampler; memcpy(e->w, words, sizeof e->w); }
    pthread_mutex_unlock(&pool_lock);
}
static int pool_get(int sampler, uint64_t pool, uint32_t id, PoolEnt *out) {
    pthread_mutex_lock(&pool_lock);
    PoolEnt *e = pool_slot(pool_key(sampler, pool, id), 0);
    if (e) *out = *e;
    pthread_mutex_unlock(&pool_lock);
    return e != 0;
}

/* ---- replay state ---- */
#define NSTAGE 8  /* NVN shader stages (NVN 1 order, UNVERIFIED): vertex, fragment, geometry, tess control, tess eval, compute; task, mesh (D-045) */
#define NVN_TASK 6
#define NVN_MESH 7
#define NVN_COMPUTE 5
typedef struct { uint64_t addr, size; } Range;
typedef struct {
    TexImage *color[8], *depth;
    uint32_t n;
    int rendering;
    int entry[8];                 /* hardware stage (NVSH_STAGE_*) -> shader cache entry, -1 none */
    uint64_t bank1[8];            /* hardware stage -> its program's constant bank 1 (CPU address) */
    uint32_t bank1_size[8];
    /* The bound task [0] and mesh [1] programs' control-section values (D-045, runtime/shaders.h). */
    struct { uint32_t local, payload, vertices, primitives; uint8_t topology, has_task, npp, pp[NVSH_MESH_PERPRIM]; } ms[2];
    uint32_t cs_local[3], cs_shared, cs_bank0;  /* the bound compute program's control-section values (D-040) */
    uint8_t cs_nubo, cs_nssbo, cs_ntex, cs_nimg;
    uint32_t nattr, attr[16];
    uint32_t stride[16], divisor[16];
    Range vbuf[16];
    Range ubo[NSTAGE][18];
    Range ssbo[NSTAGE][16];
    uint64_t tex[NSTAGE][32];
    uint64_t img[NSTAGE][8];
    uint32_t blend[8][2], color_w, cmask, depth0, depth1, poly;
    float vp[4];
    int32_t sc[4];
    int have_vp, have_sc;
    float dn, df;
    float blend_color[4];
    uint32_t stencil[3][2];  /* [reference, compare mask, write mask][front, back] */
    uint64_t push[8][32];    /* PushGraphicsConstants: root table slot k = constant bank 24 + k (D-053) */
    int render_off;          /* conditional rendering switched drawing off (D-053) */
    uint64_t texpool, smppool;
    uint64_t last_prog; uint32_t last_stages;  /* diagnostics */
} State;
static void state_init(State *st) {
    memset(st, 0, sizeof *st);
    for (int i = 0; i < 8; i++) st->entry[i] = -1;
    for (int t = 0; t < 8; t++) { st->blend[t][0] = 0x110c0000u | (uint32_t)t; st->blend[t][1] = 0x01020102u; }  /* SetDefaults */
    st->color_w = 0x08030000u;
    st->cmask = 0xffffffffu;
    st->depth0 = 0x22;
    st->depth1 = 0x11181118u;
    st->poly = 0x14;
    st->df = 1;
    for (int f = 0; f < 2; f++) { st->stencil[0][f] = 0; st->stencil[1][f] = st->stencil[2][f] = 0xff; }
}

/* ---- per-frame staging: uniform, vertex and index data copied from guest memory ----
 * One buffer per frame in flight (D-043): a frame's copies stay intact until the GPU has read
 * them. The current frame's buffer is in stg_buf / stg_map / stg_size. */
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; uint64_t size; } StgSlot;
static StgSlot stg_slots[8];
static VkBuffer stg_buf;
static uint8_t *stg_map;
static uint64_t stg_size, stg_used, stg_want;
static int stg_full;
static uint64_t stg_peak;  /* most staging one frame used */
static void stg_open(int slot) {  /* the slot's frame is complete: its buffer is free */
    StgSlot *s = &stg_slots[slot & 7];
    if (stg_want > s->size || !s->buf) {
        if (s->buf) { vkDestroyBuffer(vk.dev, s->buf, NULL); vkFreeMemory(vk.dev, s->mem, NULL); s->buf = VK_NULL_HANDLE; }
        uint64_t sz = s->size ? s->size : 64ull << 20;
        while (sz < stg_want) sz *= 2;
        s->size = 0;
        VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sz,
                                  .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                           VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                           VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
        if (!vkCreateBuffer(vk.dev, &bci, NULL, &s->buf)) {
            VkMemoryRequirements mr;
            vkGetBufferMemoryRequirements(vk.dev, s->buf, &mr);
            VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                        .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
            if (mai.memoryTypeIndex == ~0u || vkAllocateMemory(vk.dev, &mai, NULL, &s->mem)) {
                vkDestroyBuffer(vk.dev, s->buf, NULL);
                s->buf = VK_NULL_HANDLE;
            } else {
                vkBindBufferMemory(vk.dev, s->buf, s->mem, 0);
                vkMapMemory(vk.dev, s->mem, 0, VK_WHOLE_SIZE, 0, (void **)&s->map);
                s->size = sz;
                rt_log("nvn-vk: staging buffer %llu MB (frame slot %d)", (unsigned long long)(sz >> 20), slot);
            }
        } else s->buf = VK_NULL_HANDLE;
    }
    stg_buf = s->buf;
    stg_map = s->map;
    stg_size = s->size;
    if (stg_used > stg_peak) stg_peak = stg_used;  /* the previous frame's use (diagnostics) */
    stg_used = 0;
    stg_full = !s->buf;  /* no staging: this frame's draws and dispatches are skipped */
}
/* Room for n bytes at `align`; offset, or ~0 when full this submit (grown for the next one). */
static uint64_t stg_alloc(uint64_t n, uint64_t align) {
    uint64_t o = (stg_used + align - 1) & ~(align - 1);
    if (o + n > stg_size) {
        stg_full = 1;
        stg_want = stg_size * 2;
        return ~0ull;
    }
    stg_used = o + n;
    return o;
}
/* ---- memory pools as Vulkan buffers (D-039) ----
 * Each NVN memory pool with CPU storage gets a VkBuffer importing that host memory
 * (VK_EXT_external_memory_host; the range is widened to the import alignment), made on first use.
 * Uniform, storage, vertex, index and indirect data are then read by the GPU where the game wrote
 * them: no copies, and GPU writes (compute) are visible to later reads and to the CPU. A pool whose
 * import fails falls back to the per-submit staging copies. */
typedef struct { uint64_t gpu, size, storage; VkBuffer buf; VkDeviceMemory mem; uint64_t off; int state; uint64_t used_seq; } VkPool;  /* used_seq: last frame that bound it (D-043) */
#define MAX_VKPOOLS 16384  /* live pools; slots of finalized pools are reused */
static VkPool vpools[MAX_VKPOOLS];
static int nvpools;
static pthread_mutex_t vpool_lock = PTHREAD_MUTEX_INITIALIZER;
/* Live pools in GPU-address order (pools do not overlap, as in nvn.c's list): replay finds the pool
 * of an address by bisection (a linear search over every slot, several times per draw, before
 * D-043). vpool_lock held. */
static struct { uint64_t gpu; int slot; } vidx[MAX_VKPOOLS];
static int nvidx;
static int vidx_pos(uint64_t gpu) {  /* entries before the result start at or below gpu */
    int lo = 0, hi = nvidx;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (vidx[mid].gpu <= gpu) lo = mid + 1; else hi = mid;
    }
    return lo;
}

void nvnvk_pool_created(uint64_t gpu, uint64_t storage, uint64_t size) {
    if (!storage || !size) return;
    pthread_mutex_lock(&vpool_lock);
    int slot = -1;
    for (int i = 0; i < nvpools; i++) if (!vpools[i].gpu) { slot = i; break; }
    if (slot < 0 && nvpools < MAX_VKPOOLS) slot = nvpools++;
    if (slot >= 0) {
        vpools[slot] = (VkPool){.gpu = gpu, .size = size, .storage = storage};
        int at = vidx_pos(gpu);
        memmove(&vidx[at + 1], &vidx[at], (size_t)(nvidx - at) * sizeof vidx[0]);
        vidx[at].gpu = gpu; vidx[at].slot = slot;
        nvidx++;
    } else {
        static int logged;
        if (!logged++) rt_log("nvn-vk: more than %d live memory pools: the rest are read through copies", MAX_VKPOOLS);
    }
    pthread_mutex_unlock(&vpool_lock);
}
/* nvnMemoryPoolFinalize. Submitted work may still read or write the game's memory through the pool's
 * buffer, and from now on the game may reuse that memory and nvn.c no longer translates the pool's
 * addresses (D-049): the one place where a finalized resource waits for the GPU (D-043). The wait
 * is for the last frame that bound the pool (ended first if it is the one being recorded), so
 * pools that were not used lately, or never imported, cost nothing. vk_lock is held throughout: no
 * new use can be recorded meanwhile. Textures need no wait: their Vulkan objects are destroyed
 * when the frame completes (nvnvk_texture_finalized), and their texels were copied at upload. */
static uint64_t pool_waits;  /* diagnostics */
void nvnvk_pool_destroyed(uint64_t gpu) {
    vk_lock();
    uint64_t seq = 0;
    pthread_mutex_lock(&vpool_lock);
    for (int i = 0; i < nvpools; i++)
        if (vpools[i].gpu == gpu && vpools[i].buf && vpools[i].used_seq > seq) seq = vpools[i].used_seq;
    pthread_mutex_unlock(&vpool_lock);
    if (seq > vk_frame_done()) { pool_waits++; vk_wait_frame(seq); }
    pthread_mutex_lock(&vpool_lock);
    for (int i = 0; i < nvpools; i++)
        if (vpools[i].gpu == gpu) {
            if (vpools[i].buf) vkDestroyBuffer(vk.dev, vpools[i].buf, NULL);
            if (vpools[i].mem) vkFreeMemory(vk.dev, vpools[i].mem, NULL);
            memset(&vpools[i], 0, sizeof vpools[i]);
            for (int k = 0; k < nvidx; k++)
                if (vidx[k].slot == i) { memmove(&vidx[k], &vidx[k + 1], (size_t)(nvidx - k - 1) * sizeof vidx[0]); nvidx--; break; }
        }
    pthread_mutex_unlock(&vpool_lock);
    vk_unlock();
}
/* Import a pool's memory (vk_lock held). */
static int vpool_import(VkPool *p) {
    if (p->state) return p->state > 0;
    p->state = -1;
    if (!vk.host_import || !vkGetMemoryHostPointerPropertiesEXT) return 0;
    uint64_t a = vk.host_align, base = p->storage & ~(a - 1), end = (p->storage + p->size + a - 1) & ~(a - 1);
    host_touch((void *)(uintptr_t)base, end - base);  /* the GPU maps these pages: they must exist (D-050) */
    VkMemoryHostPointerPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (vkGetMemoryHostPointerPropertiesEXT(vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)base, &hp))
        return 0;
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = end - base,
                              .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vkCreateBuffer(vk.dev, &bci, NULL, &p->buf)) { p->buf = VK_NULL_HANDLE; return 0; }
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(vk.dev, p->buf, &mr);
    uint32_t type = vk_memory_type(hp.memoryTypeBits & mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = (void *)(uintptr_t)base};
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = end - base, .memoryTypeIndex = type};
    if (type == ~0u || vkAllocateMemory(vk.dev, &mai, NULL, &p->mem)) {
        vkDestroyBuffer(vk.dev, p->buf, NULL);
        p->buf = VK_NULL_HANDLE;
        static int logged;
        if (logged++ < 4) rt_log("nvn-vk: memory pool at 0x%llx (%llu MB): host import failed; data is copied", (unsigned long long)p->storage,
                                 (unsigned long long)(p->size >> 20));
        return 0;
    }
    vkBindBufferMemory(vk.dev, p->buf, p->mem, 0);
    p->off = p->storage - base;
    p->state = 1;
    static uint64_t imported;
    imported += p->size;
    static int n;
    if (n++ < 6) rt_log("nvn-vk: memory pool at 0x%llx (%llu MB) imported as a buffer (%llu MB in all so far)", (unsigned long long)p->storage,
                        (unsigned long long)(p->size >> 20), (unsigned long long)(imported >> 20));
    return 1;
}
/* The pool buffer and offset holding guest GPU range [gpu, gpu + size), if imported (vk_lock held). */
static VkPool *pool_find(uint64_t gpu, uint64_t size) {
    pthread_mutex_lock(&vpool_lock);
    int at = vidx_pos(gpu);
    VkPool *p = at ? &vpools[vidx[at - 1].slot] : 0;
    if (p && !(p->gpu && gpu + size <= p->gpu + p->size)) p = 0;
    pthread_mutex_unlock(&vpool_lock);
    return p;
}
static int pool_range(uint64_t gpu, uint64_t size, uint64_t align, VkBuffer *buf, uint64_t *off) {
    VkPool *p = pool_find(gpu, size);
    if (!p) {  /* a virtual pool's mapped pages, or the 4 GiB rule (nvn.c) */
        uint64_t phys = nvn_gpu_resolve(gpu, size);
        if (phys) { gpu = phys; p = pool_find(gpu, size); }
    }
    if (!p || !vpool_import(p)) return 0;
    uint64_t o = p->off + (gpu - p->gpu);
    if (align && o % align) return 0;
    *buf = p->buf;
    *off = o;
    p->used_seq = vk_frame_next();  /* bound by the frame being recorded (nvnvk_pool_destroyed) */
    return 1;
}
/* Why pool_range fails for (gpu, size, align) (diagnostics). */
static const char *pool_why(uint64_t gpu, uint64_t size, uint64_t align) {
    uint64_t phys = nvn_gpu_resolve(gpu, size);
    if (phys) gpu = phys;
    pthread_mutex_lock(&vpool_lock);
    VkPool *p = 0, *near = 0;
    for (int i = 0; i < nvpools; i++) {
        if (vpools[i].gpu && gpu >= vpools[i].gpu && gpu + size <= vpools[i].gpu + vpools[i].size) { p = &vpools[i]; break; }
        if (vpools[i].gpu && gpu >= vpools[i].gpu && gpu < vpools[i].gpu + vpools[i].size) near = &vpools[i];
    }
    pthread_mutex_unlock(&vpool_lock);
    if (!p) return near ? "range runs past the end of its pool" : "in no known pool";
    if (p->state < 0) return "pool not imported";
    if (align && (p->off + (gpu - p->gpu)) % align) return "misaligned";
    return "ok";
}

/* ---- progress marks: which submit the GPU is in (D-043) ----
 * Submits are not waited for, so a GPU failure is noticed later, by a wait or a submit that has
 * nothing to do with the work that failed. To name that work all the same, the GPU itself notes
 * its progress in a small host-visible buffer (vkCmdUpdateBuffer, a few words): each submit's
 * number when its commands start and again when they have finished (after a full barrier, so the
 * work before the mark is complete when the mark is written), and, at level 2, the number of each
 * dispatch before it starts. After a failure the CPU reads the words: the submit that started and
 * did not finish is the one that failed (loss_report). Level 3 also marks every mesh draw, which
 * ends and reopens rendering around each one (diagnostics only: slow).
 * MKW_GPU_MARKS / game/gpumarks.txt: 0 none, 1 submits, 2 and dispatches (default; 1 on the Mac,
 * where each mark is a blit pass of its own), 3 and mesh draws. Words: */
enum { MARK_STARTED, MARK_FINISHED, MARK_DISP_SUBMIT, MARK_DISP, MARK_MESH_SUBMIT, MARK_MESH, MARK_WORDS = 16 };
static VkBuffer mark_buf;
static VkDeviceMemory mark_mem;
static volatile uint32_t *mark_map;
static int mark_level = -1;
static uint32_t mark_submit;  /* the number of the submit being replayed, as the marks carry it */
static void marks_init(void) {  /* vk_lock held */
    if (mark_level >= 0) return;
#ifdef __APPLE__
    mark_level = 1;
#else
    mark_level = 2;
#endif
    const char *e = getenv("MKW_GPU_MARKS");
    if (e && *e >= '0' && *e <= '3') mark_level = *e - '0';
    if (!mark_level) return;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = MARK_WORDS * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vkCreateBuffer(vk.dev, &bci, NULL, &mark_buf)) { mark_buf = VK_NULL_HANDLE; mark_level = 0; return; }
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(vk.dev, mark_buf, &mr);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    void *map = NULL;
    if (mai.memoryTypeIndex == ~0u || vkAllocateMemory(vk.dev, &mai, NULL, &mark_mem) || vkBindBufferMemory(vk.dev, mark_buf, mark_mem, 0) ||
        vkMapMemory(vk.dev, mark_mem, 0, VK_WHOLE_SIZE, 0, &map)) {
        vkDestroyBuffer(vk.dev, mark_buf, NULL);
        mark_buf = VK_NULL_HANDLE;
        mark_level = 0;
        rt_log("nvn-vk: no progress marks (buffer not made): a GPU failure report lists the submits in flight instead of naming one");
        return;
    }
    mark_map = map;
    memset(map, 0, MARK_WORDS * 4);
    rt_log("nvn-vk: GPU progress marks at level %d", mark_level);
}
/* Record a mark: `n` words from `word` on. Not inside rendering. Nothing else reads the buffer on the
 * GPU, so no barrier follows and `bar_clean` is left alone. */
static void mark(VkCommandBuffer cb, uint32_t word, uint32_t a, uint32_t b, uint32_t n) {
    if (!mark_buf) return;
    uint32_t v[2] = {a, b};
    vkCmdUpdateBuffer(cb, mark_buf, word * 4, n * 4, v);
}

/* Replay orders everything with full barriers (every command's writes before every later access).
 * A barrier right after another, with no command between, adds nothing and is left out (D-043):
 * replay sets `bar_clean` after a barrier and clears it whenever it records a command (rendering
 * begun, dispatch, copy, clear, buffer update), and at the start of each submit's replay. Images
 * stay in the GENERAL layout, so one global memory barrier also covers image accesses. */
static int bar_clean;
static void memory_barrier(VkCommandBuffer cb) {
    if (bar_clean) return;
    VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    bar_clean = 1;
}

/* ---- CPU reads of memory the GPU may write (D-043) ----
 * With frames in flight, work submitted earlier may still be running when replay reads guest
 * memory on the CPU (staging copies of ranges that cannot be bound in place, an indirect draw
 * count on a device without drawIndirectCount). The GPU writes guest memory only through imported
 * pools (stores and atomics of compute and fragment shaders, UpdateUniformBuffer). Those writes are
 * noted by range (resolved GPU address): a set of disjoint intervals in address order (ranges
 * that overlap or touch are merged), each with the last frame submitted that writes it and whether
 * the command buffer being recorded does. A CPU read overlapping a range that submitted work may
 * not have finished writing waits for the queue first, so it sees what it saw when every submit
 * waited. Writes in the command buffer being recorded are not waited for (they come after the
 * read, as before). Intervals leave when their frame is known complete; if the set is full all the
 * same, every imported pool counts as written until the frame of that moment completes. */
typedef struct { uint64_t addr, end, sub; uint32_t rec; } WRange;  /* sub: last submitted frame writing it (0 none); rec: being recorded */
#define WR_CAP 1024
static WRange gw[WR_CAP];
static uint32_t gw_n, gw_peak;
static uint64_t wr_all_seq;  /* overflow: every imported pool counts as written by this frame (~0: the one being recorded) */
static uint64_t wr_overflows, read_waits;  /* diagnostics: overflows; CPU reads that waited for the queue */
static uint64_t gpu_addr(uint64_t gpu, uint64_t size) { uint64_t p = nvn_gpu_resolve(gpu, size); return p ? p : gpu; }
static uint32_t wr_first(uint64_t a) {  /* the first interval that ends at or after a */
    uint32_t lo = 0, hi = gw_n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (gw[mid].end < a) lo = mid + 1; else hi = mid;
    }
    return lo;
}
static void wr_prune(void) {  /* drop the intervals whose writes are known complete */
    uint64_t done = vk_frame_done();
    uint32_t k = 0;
    for (uint32_t i = 0; i < gw_n; i++)
        if (gw[i].rec || gw[i].sub > done) gw[k++] = gw[i];
    gw_n = k;
    if (wr_all_seq && wr_all_seq != ~0ull && wr_all_seq <= done) wr_all_seq = 0;
}
static void gpu_wrote(uint64_t gpu, uint64_t size) {  /* replay recorded a GPU write of guest memory */
    if (!size) return;
    uint64_t a = gpu_addr(gpu, size), e = a + size;
    uint32_t i = wr_first(a), j = i;
    while (j < gw_n && gw[j].addr <= e) j++;
    if (j == i + 1 && gw[i].rec && gw[i].addr <= a && e <= gw[i].end) return;  /* known */
    if (j == i) {  /* nothing overlaps or touches: a new interval at i */
        if (gw_n == WR_CAP) wr_prune(), i = wr_first(a);
        if (gw_n == WR_CAP) { wr_all_seq = ~0ull; wr_overflows++; return; }  /* resolved at the kick */
        memmove(&gw[i + 1], &gw[i], (gw_n - i) * sizeof gw[0]);
        gw[i] = (WRange){a, e, 0, 1};
        if (++gw_n > gw_peak) gw_peak = gw_n;
        return;
    }
    WRange m = {a < gw[i].addr ? a : gw[i].addr, e, 0, 1};
    for (uint32_t k = i; k < j; k++) {
        if (gw[k].end > m.end) m.end = gw[k].end;
        if (gw[k].sub > m.sub) m.sub = gw[k].sub;
    }
    gw[i] = m;
    memmove(&gw[i + 1], &gw[j], (gw_n - j) * sizeof gw[0]);
    gw_n -= j - i - 1;
}
static void gpu_writes_kick(void) {  /* the open command buffer is about to be submitted (vk_lock held) */
    uint64_t seq = vk_frame_next();
    for (uint32_t i = 0; i < gw_n; i++) if (gw[i].rec) { gw[i].sub = seq; gw[i].rec = 0; }
    if (wr_all_seq == ~0ull) wr_all_seq = seq;
    wr_prune();
}
/* Whether [gpu, gpu + size) overlaps a noted write: bit 0 by submitted work that may not have
 * finished, bit 1 by the command buffer being recorded. */
static int wr_overlap(uint64_t gpu, uint64_t size) {
    if (!gw_n) return 0;
    uint64_t a = gpu_addr(gpu, size), e = a + size, done = vk_frame_done();
    int r = 0;
    for (uint32_t i = wr_first(a + 1); i < gw_n && gw[i].addr < e; i++) r |= (gw[i].sub > done ? 1 : 0) | (gw[i].rec ? 2 : 0);
    return r;
}
static void *gpu_read(uint64_t gpu, uint64_t size) {
    int wait = wr_overlap(gpu, size) & 1;
    if (!wait && wr_all_seq && wr_all_seq != ~0ull && wr_all_seq > vk_frame_done()) {
        VkPool *p = pool_find(gpu_addr(gpu, size), size);
        wait = p && p->state > 0;
    }
    if (wait) {
        if (++read_waits <= 4)
            rt_log("nvn-vk: CPU read of 0x%llx (+0x%llx) written by submitted GPU work: waiting for the queue", (unsigned long long)gpu,
                   (unsigned long long)size);
        vk_queue_idle();  /* everything submitted is complete now */
        uint32_t k = 0;
        for (uint32_t i = 0; i < gw_n; i++) if (gw[i].rec) { gw[i].sub = 0; gw[k++] = gw[i]; }
        gw_n = k;
        if (wr_all_seq != ~0ull) wr_all_seq = 0;
    }
    return nvn_gpu_cpu(gpu, size);
}

/* Uniform buffers are copied when the submit is replayed (a snapshot, as the GPU saw them when every
 * submit waited), except ranges that GPU work recorded or submitted earlier writes and that has not
 * finished (UpdateUniformBuffer, compute stores): those are bound in place, in GPU order (D-039).
 * With frames in flight the GPU reads later than the submit; on the console the game's own syncs
 * keep it from rewriting data the GPU has not read, but our GPU may run later relative to the game
 * than the console's, and another NVN 2 title was seen rewriting uniform blocks right after its
 * submit (docs/REFERENCES.md; UNVERIFIED for this one). Vertex, index, storage and indirect data
 * stay bound in place (D-039). MKW_UBO_IN_PLACE=1 (game/uboinplace.txt) binds uniform ranges in
 * place too. D-043. */
static int ubo_in_place(uint64_t gpu, uint64_t size) {
    static int all = -1;
    if (all < 0) all = getenv("MKW_UBO_IN_PLACE") != 0;
    if (all || (wr_all_seq && (wr_all_seq == ~0ull || wr_all_seq > vk_frame_done()))) return 1;
    return wr_overlap(gpu, size) != 0;
}

/* Guest GPU memory -> staging (deduplicated per submit by address and size). */
/* Entries are valid for the current generation only: a new submit (or a CPU write of guest memory)
 * starts a new generation instead of clearing the table (a 400 KB memset per submit before D-043). */
typedef struct { uint64_t addr, size, off; uint32_t gen; } StgEnt;
#define STG_CAP 16384
static StgEnt stg_tab[STG_CAP];
static uint32_t stg_gen = 1;
static uint64_t stg_copy(uint64_t gpu, uint64_t size, uint64_t align) {
    uint32_t h = (uint32_t)(((gpu ^ size * 31) * 0x9e3779b97f4a7c15ull) >> 50) & (STG_CAP - 1);
    for (uint32_t k = 0; k < 8; k++) {
        StgEnt *e = &stg_tab[(h + k) & (STG_CAP - 1)];
        if (e->gen != stg_gen) break;
        if (e->addr == gpu && e->size == size && e->off % align == 0) return e->off;
    }
    const void *src = gpu_read(gpu, size);
    if (!src) return ~0ull;
    uint64_t o = stg_alloc(size, align);
    if (o == ~0ull) return o;
    memcpy(stg_map + o, src, size);
    for (uint32_t k = 0; k < 8; k++) {
        StgEnt *e = &stg_tab[(h + k) & (STG_CAP - 1)];
        if (e->gen != stg_gen || k == 7) { *e = (StgEnt){gpu, size, o, stg_gen}; break; }
    }
    return o;
}

/* Small constant blocks written per draw (bank 1: the program's constants; bank 2: the bound
 * texture handles; zeros for unbound uniform banks), shared by the draws of a generation that need
 * the same bytes, so their descriptor sets come out equal and are reused (desc_set). */
typedef struct { uint32_t gen, kind, range, nh; uint64_t a, off; uint64_t h[32]; } BlkEnt;
#define BLK_CAP 2048
static BlkEnt blk_tab[BLK_CAP];
static uint64_t blk_get(uint32_t kind, uint64_t a, uint32_t range, const uint64_t *h, uint32_t nh, uint64_t align, int *fresh) {
    uint64_t x = (kind * 0x100000001b3ull ^ a) * 0x9e3779b97f4a7c15ull ^ range;
    for (uint32_t i = 0; i < nh; i++) x = (x ^ h[i]) * 0x9e3779b97f4a7c15ull;
    uint32_t s = (uint32_t)(x >> 53) & (BLK_CAP - 1);
    BlkEnt *free_e = 0;
    for (uint32_t k = 0; k < 8; k++) {
        BlkEnt *e = &blk_tab[(s + k) & (BLK_CAP - 1)];
        if (e->gen != stg_gen) { free_e = e; break; }
        if (e->kind == kind && e->a == a && e->range == range && e->nh == nh && e->off % align == 0 && !memcmp(e->h, h, nh * 8)) {
            *fresh = 0;
            return e->off;
        }
    }
    uint64_t o = stg_alloc(range, align);
    *fresh = 1;
    if (o != ~0ull && free_e) {
        free_e->gen = stg_gen; free_e->kind = kind; free_e->a = a; free_e->range = range; free_e->nh = nh; free_e->off = o;
        memcpy(free_e->h, h, nh * 8);
    }
    return o;
}
static void stg_clear_tab(void) { stg_gen++; }

/* ---- shaders, layouts, pipelines ---- */
typedef struct { int vs, fs; VkDescriptorSetLayout dsl; VkPipelineLayout pl; uint32_t nb; VkDescriptorSetLayoutBinding b[96]; } DLayout;
static DLayout *layouts;
static uint32_t nlayouts, caplayouts;
static VkShaderModule *modules;  /* by cache entry */
static uint32_t nmodules;

/* MKW_DRAW_DEBUG=1: every fragment shader replaced by this one (solid magenta to locations 0-3),
 * depth test, culling and blending off, full-target viewport: shows where geometry lands. SPIR-V of
 *   #version 450 / layout(location = 0..3) out vec4 o0..o3; void main() { o0 = vec4(1, 0, 1, 1); o1 = o2 = o3 = o0; }
 * (glslangValidator 16.x, our own source). */
static const uint32_t solid_fs[] = {
    0x07230203, 0x00010300, 0x0008000b, 0x00000013, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0009000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000d, 0x0000000f,
    0x00000011, 0x00030010, 0x00000004, 0x00000007, 0x00030003, 0x00000002, 0x000001c2, 0x00040005,
    0x00000004, 0x6e69616d, 0x00000000, 0x00030005, 0x00000009, 0x0000306f, 0x00030005, 0x0000000d,
    0x0000316f, 0x00030005, 0x0000000f, 0x0000326f, 0x00030005, 0x00000011, 0x0000336f, 0x00040047,
    0x00000009, 0x0000001e, 0x00000000, 0x00040047, 0x0000000d, 0x0000001e, 0x00000001, 0x00040047,
    0x0000000f, 0x0000001e, 0x00000002, 0x00040047, 0x00000011, 0x0000001e, 0x00000003, 0x00020013,
    0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006, 0x00000020, 0x00040017,
    0x00000007, 0x00000006, 0x00000004, 0x00040020, 0x00000008, 0x00000003, 0x00000007, 0x0004003b,
    0x00000008, 0x00000009, 0x00000003, 0x0004002b, 0x00000006, 0x0000000a, 0x3f800000, 0x0004002b,
    0x00000006, 0x0000000b, 0x00000000, 0x0007002c, 0x00000007, 0x0000000c, 0x0000000a, 0x0000000b,
    0x0000000a, 0x0000000a, 0x0004003b, 0x00000008, 0x0000000d, 0x00000003, 0x0004003b, 0x00000008,
    0x0000000f, 0x00000003, 0x0004003b, 0x00000008, 0x00000011, 0x00000003, 0x00050036, 0x00000002,
    0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0003003e, 0x00000009, 0x0000000c,
    0x0004003d, 0x00000007, 0x0000000e, 0x00000009, 0x0003003e, 0x0000000d, 0x0000000e, 0x0004003d,
    0x00000007, 0x00000010, 0x00000009, 0x0003003e, 0x0000000f, 0x00000010, 0x0004003d, 0x00000007,
    0x00000012, 0x00000009, 0x0003003e, 0x00000011, 0x00000012, 0x000100fd, 0x00010038};
/* MKW_DRAW_DEBUG=3: fragment shaders replaced by this one: the varying at location 0 as colour
 *   layout(location = 0) in vec4 v; ... o0 = vec4(fract(v.x), fract(v.y), 0.25, 1); */
static const uint32_t uv_fs[] = {
    0x07230203, 0x00010300, 0x0008000b, 0x00000019, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0007000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000b, 0x00030010,
    0x00000004, 0x00000007, 0x00030003, 0x00000002, 0x000001c2, 0x00040005, 0x00000004, 0x6e69616d,
    0x00000000, 0x00030005, 0x00000009, 0x0000306f, 0x00030005, 0x0000000b, 0x00000076, 0x00040047,
    0x00000009, 0x0000001e, 0x00000000, 0x00040047, 0x0000000b, 0x0000001e, 0x00000000, 0x00020013,
    0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006, 0x00000020, 0x00040017,
    0x00000007, 0x00000006, 0x00000004, 0x00040020, 0x00000008, 0x00000003, 0x00000007, 0x0004003b,
    0x00000008, 0x00000009, 0x00000003, 0x00040020, 0x0000000a, 0x00000001, 0x00000007, 0x0004003b,
    0x0000000a, 0x0000000b, 0x00000001, 0x00040015, 0x0000000c, 0x00000020, 0x00000000, 0x0004002b,
    0x0000000c, 0x0000000d, 0x00000000, 0x00040020, 0x0000000e, 0x00000001, 0x00000006, 0x0004002b,
    0x0000000c, 0x00000012, 0x00000001, 0x0004002b, 0x00000006, 0x00000016, 0x3e800000, 0x0004002b,
    0x00000006, 0x00000017, 0x3f800000, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
    0x000200f8, 0x00000005, 0x00050041, 0x0000000e, 0x0000000f, 0x0000000b, 0x0000000d, 0x0004003d,
    0x00000006, 0x00000010, 0x0000000f, 0x0006000c, 0x00000006, 0x00000011, 0x00000001, 0x0000000a,
    0x00000010, 0x00050041, 0x0000000e, 0x00000013, 0x0000000b, 0x00000012, 0x0004003d, 0x00000006,
    0x00000014, 0x00000013, 0x0006000c, 0x00000006, 0x00000015, 0x00000001, 0x0000000a, 0x00000014,
    0x00070050, 0x00000007, 0x00000018, 0x00000011, 0x00000015, 0x00000016, 0x00000017, 0x0003003e,
    0x00000009, 0x00000018, 0x000100fd, 0x00010038};
/* MKW_DRAW_DEBUG=5: varyings 1 (x, y) and 2 (x) as colour: o0 = vec4(fract(v1.x), fract(v1.y), fract(v2.x), 1). */
static const uint32_t uv2_fs[] = {
    0x07230203, 0x00010300, 0x0008000b, 0x0000001c, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0008000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000b, 0x00000016,
    0x00030010, 0x00000004, 0x00000007, 0x00030003, 0x00000002, 0x000001c2, 0x00040005, 0x00000004,
    0x6e69616d, 0x00000000, 0x00030005, 0x00000009, 0x0000306f, 0x00030005, 0x0000000b, 0x00003176,
    0x00030005, 0x00000016, 0x00003276, 0x00040047, 0x00000009, 0x0000001e, 0x00000000, 0x00040047,
    0x0000000b, 0x0000001e, 0x00000001, 0x00040047, 0x00000016, 0x0000001e, 0x00000002, 0x00020013,
    0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006, 0x00000020, 0x00040017,
    0x00000007, 0x00000006, 0x00000004, 0x00040020, 0x00000008, 0x00000003, 0x00000007, 0x0004003b,
    0x00000008, 0x00000009, 0x00000003, 0x00040020, 0x0000000a, 0x00000001, 0x00000007, 0x0004003b,
    0x0000000a, 0x0000000b, 0x00000001, 0x00040015, 0x0000000c, 0x00000020, 0x00000000, 0x0004002b,
    0x0000000c, 0x0000000d, 0x00000000, 0x00040020, 0x0000000e, 0x00000001, 0x00000006, 0x0004002b,
    0x0000000c, 0x00000012, 0x00000001, 0x0004003b, 0x0000000a, 0x00000016, 0x00000001, 0x0004002b,
    0x00000006, 0x0000001a, 0x3f800000, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
    0x000200f8, 0x00000005, 0x00050041, 0x0000000e, 0x0000000f, 0x0000000b, 0x0000000d, 0x0004003d,
    0x00000006, 0x00000010, 0x0000000f, 0x0006000c, 0x00000006, 0x00000011, 0x00000001, 0x0000000a,
    0x00000010, 0x00050041, 0x0000000e, 0x00000013, 0x0000000b, 0x00000012, 0x0004003d, 0x00000006,
    0x00000014, 0x00000013, 0x0006000c, 0x00000006, 0x00000015, 0x00000001, 0x0000000a, 0x00000014,
    0x00050041, 0x0000000e, 0x00000017, 0x00000016, 0x0000000d, 0x0004003d, 0x00000006, 0x00000018,
    0x00000017, 0x0006000c, 0x00000006, 0x00000019, 0x00000001, 0x0000000a, 0x00000018, 0x00070050,
    0x00000007, 0x0000001b, 0x00000011, 0x00000015, 0x00000019, 0x0000001a, 0x0003003e, 0x00000009,
    0x0000001b, 0x000100fd, 0x00010038};
/* MKW_DRAW_DEBUG=6: fragment texture 1 (binding 65, 193 after the move) at varying 2: o0 = vec4(t.a, t.r, 0.5, 1). */
static const uint32_t mask_fs[] = {
    0x07230203, 0x00010300, 0x0008000b, 0x00000022, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0007000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000010, 0x00000016, 0x00030010,
    0x00000004, 0x00000007, 0x00030003, 0x00000002, 0x000001c2, 0x00040005, 0x00000004, 0x6e69616d,
    0x00000000, 0x00030005, 0x00000009, 0x00000074, 0x00030005, 0x0000000d, 0x0000006d, 0x00030005,
    0x00000010, 0x00003276, 0x00030005, 0x00000016, 0x0000306f, 0x00040047, 0x0000000d, 0x00000021,
    0x00000041, 0x00040047, 0x0000000d, 0x00000022, 0x00000000, 0x00040047, 0x00000010, 0x0000001e,
    0x00000002, 0x00040047, 0x00000016, 0x0000001e, 0x00000000, 0x00020013, 0x00000002, 0x00030021,
    0x00000003, 0x00000002, 0x00030016, 0x00000006, 0x00000020, 0x00040017, 0x00000007, 0x00000006,
    0x00000004, 0x00040020, 0x00000008, 0x00000007, 0x00000007, 0x00090019, 0x0000000a, 0x00000006,
    0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x0003001b, 0x0000000b,
    0x0000000a, 0x00040020, 0x0000000c, 0x00000000, 0x0000000b, 0x0004003b, 0x0000000c, 0x0000000d,
    0x00000000, 0x00040020, 0x0000000f, 0x00000001, 0x00000007, 0x0004003b, 0x0000000f, 0x00000010,
    0x00000001, 0x00040017, 0x00000011, 0x00000006, 0x00000002, 0x00040020, 0x00000015, 0x00000003,
    0x00000007, 0x0004003b, 0x00000015, 0x00000016, 0x00000003, 0x00040015, 0x00000017, 0x00000020,
    0x00000000, 0x0004002b, 0x00000017, 0x00000018, 0x00000003, 0x00040020, 0x00000019, 0x00000007,
    0x00000006, 0x0004002b, 0x00000017, 0x0000001c, 0x00000000, 0x0004002b, 0x00000006, 0x0000001f,
    0x3f000000, 0x0004002b, 0x00000006, 0x00000020, 0x3f800000, 0x00050036, 0x00000002, 0x00000004,
    0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003b, 0x00000008, 0x00000009, 0x00000007,
    0x0004003d, 0x0000000b, 0x0000000e, 0x0000000d, 0x0004003d, 0x00000007, 0x00000012, 0x00000010,
    0x0007004f, 0x00000011, 0x00000013, 0x00000012, 0x00000012, 0x00000000, 0x00000001, 0x00050057,
    0x00000007, 0x00000014, 0x0000000e, 0x00000013, 0x0003003e, 0x00000009, 0x00000014, 0x00050041,
    0x00000019, 0x0000001a, 0x00000009, 0x00000018, 0x0004003d, 0x00000006, 0x0000001b, 0x0000001a,
    0x00050041, 0x00000019, 0x0000001d, 0x00000009, 0x0000001c, 0x0004003d, 0x00000006, 0x0000001e,
    0x0000001d, 0x00070050, 0x00000007, 0x00000021, 0x0000001b, 0x0000001e, 0x0000001f, 0x00000020,
    0x0003003e, 0x00000016, 0x00000021, 0x000100fd, 0x00010038};
static int draw_debug = -1;
static int dbg_on(void) { if (draw_debug < 0) draw_debug = getenv("MKW_DRAW_DEBUG") ? atoi(getenv("MKW_DRAW_DEBUG")) : 0; return draw_debug; }

/* The fragment stage's bindings are moved up by FS_BIND so both stages share one set. */
#define FS_BIND 128
static VkShaderModule shader_module(int entry, int fragment) {
    if (entry < 0) return VK_NULL_HANDLE;
    if ((uint32_t)entry >= nmodules) {
        uint32_t n = (uint32_t)entry + 1024;
        modules = realloc(modules, n * sizeof *modules);
        memset(modules + nmodules, 0, (n - nmodules) * sizeof *modules);
        nmodules = n;
    }
    if (modules[entry]) return modules[entry];
    const uint32_t *w;
    uint32_t nw;
    if (!shader_get(entry, &w, &nw) || !w || nw < 5) return VK_NULL_HANDLE;
    /* MKW_SHADER_OVERRIDE=<cache entry>:<file.spv> (diagnostics): use a hand-edited module for one entry. */
    static uint32_t *ov_words;
    static uint32_t ov_n;
    static int ov_entry = -2;
    if (ov_entry == -2) {
        ov_entry = -1;
        const char *e = getenv("MKW_SHADER_OVERRIDE");
        if (e && strchr(e, ':')) {
            ov_entry = atoi(e);
            FILE *f = fopen(strchr(e, ':') + 1, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                fseek(f, 0, SEEK_SET);
                ov_words = malloc((size_t)sz);
                ov_n = (uint32_t)(fread(ov_words, 1, (size_t)sz, f) / 4);
                fclose(f);
                rt_log("nvn-vk: shader override for entry %d: %u words", ov_entry, ov_n);
            }
        }
    }
    if (entry == ov_entry && ov_words) { w = ov_words; nw = ov_n; }
    else if (fragment && dbg_on() == 3) { w = uv_fs; nw = sizeof uv_fs / 4; }
    else if (fragment && dbg_on() == 5) { w = uv2_fs; nw = sizeof uv2_fs / 4; }
    else if (fragment && dbg_on() == 6) { w = mask_fs; nw = sizeof mask_fs / 4; }
    else if (fragment && dbg_on() && dbg_on() < 3) { w = solid_fs; nw = sizeof solid_fs / 4; }  /* 4: real shaders, state off */
    uint32_t *code = malloc(nw * 4);
    memcpy(code, w, nw * 4);
    if (fragment)
        for (uint32_t i = 5; i < nw;) {
            uint32_t op = code[i] & 0xffff, len = code[i] >> 16;
            if (!len) break;
            if (op == 71 && len >= 4 && code[i + 2] == 33) code[i + 3] += FS_BIND;  /* OpDecorate Binding */
            i += len;
        }
    if (!vk.float_preserve) nw = (uint32_t)nvsh_float_controls_strip(code, nw);  /* D-046 */
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nw * 4, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(vk.dev, &ci, NULL, &m)) m = VK_NULL_HANDLE;
    free(code);
    modules[entry] = m;
    return m;
}

/* Layouts by (vs, fs) (fs -2: compute): an index over `layouts` (searched linearly per draw before D-043). */
#define LIDX_CAP 65536
static uint32_t *lidx;  /* layout index + 1, 0 empty */
static uint32_t lidx_slot(int vs, int fs) { return (uint32_t)((((uint64_t)(uint32_t)vs << 32 | (uint32_t)fs) * 0x9e3779b97f4a7c15ull) >> 48); }
static DLayout *layout_find(int vs, int fs) {
    if (!lidx) return 0;
    for (uint32_t h = lidx_slot(vs, fs), n = 0; n < LIDX_CAP && lidx[h]; n++, h = (h + 1) & (LIDX_CAP - 1)) {
        DLayout *L = &layouts[lidx[h] - 1];
        if (L->vs == vs && L->fs == fs) return L;
    }
    for (uint32_t i = LIDX_CAP / 2; i < nlayouts; i++)  /* beyond the index */
        if (layouts[i].vs == vs && layouts[i].fs == fs) return &layouts[i];
    return 0;
}
static DLayout *layout_add(const DLayout *L) {
    if (nlayouts == caplayouts) {
        caplayouts = caplayouts ? caplayouts * 2 : 256;
        DLayout *n = malloc(caplayouts * sizeof *n);
        if (layouts) memcpy(n, layouts, nlayouts * sizeof *n);
        layouts = n;  /* old array kept: pointers stay valid */
    }
    layouts[nlayouts] = *L;
    if (!lidx) lidx = calloc(LIDX_CAP, sizeof *lidx);
    if (nlayouts < LIDX_CAP / 2) {
        uint32_t h = lidx_slot(L->vs, L->fs);
        while (lidx[h]) h = (h + 1) & (LIDX_CAP - 1);
        lidx[h] = nlayouts + 1;
    }
    return &layouts[nlayouts++];
}
static DLayout *layout_for(int vs, int fs) {
    DLayout *found = layout_find(vs, fs);
    if (found) return found;
    DLayout L;
    memset(&L, 0, sizeof L);
    L.vs = vs; L.fs = fs;
    int ents[2] = {vs, fs};
    for (int k = 0; k < 2; k++) {
        const NvshCacheReflect *r = shader_get(ents[k], 0, 0);
        if (!r) continue;
        VkShaderStageFlags sf = k ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        uint32_t base = k ? FS_BIND : 0;
        for (uint32_t i = 0; i < r->cbuf_count && L.nb < 96; i++)
            L.b[L.nb++] = (VkDescriptorSetLayoutBinding){base + r->cbufs[i].binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, sf, NULL};
        for (uint32_t i = 0; i < r->texture_count && L.nb < 96; i++)
            L.b[L.nb++] = (VkDescriptorSetLayoutBinding){base + r->textures[i].binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, sf, NULL};
        for (uint32_t i = 0; i < 32 && L.nb < 96; i++)  /* storage-buffer slots (D-038), uniform buffers read as storage 16.. (D-040) */
            if (r->ssbo_mask >> i & 1) L.b[L.nb++] = (VkDescriptorSetLayoutBinding){base + 96 + i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL};
    }
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = L.nb, .pBindings = L.b};
    if (vkCreateDescriptorSetLayout(vk.dev, &dci, NULL, &L.dsl)) return 0;
    VkPipelineLayoutCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &L.dsl};
    if (vkCreatePipelineLayout(vk.dev, &pci, NULL, &L.pl)) return 0;
    return layout_add(&L);
}

typedef struct {
    int32_t vs, fs;
    uint32_t topology, nattr;
    uint32_t attr[16];         /* location -> (format << 8 | stream) + 1, 0 unused; offset below */
    uint32_t attr_off[16];
    uint32_t stride[16], divisor[16];  /* per stream, 0 unused */
    uint32_t blend[8][2], color_w, cmask, depth0, depth1, poly;
    uint32_t ncolor, cfmt[8], dfmt, samples;
} PKey;
typedef struct { PKey k; VkPipeline p; } PEnt;
#define PIPE_CAP 16384
static PEnt *pipes;
static uint32_t npipes;
static uint64_t pkey_hash(const PKey *k) {  /* word-wise (PKey is 32-bit words, zero-filled) */
    const uint32_t *w = (const uint32_t *)k;
    uint64_t h = 0x243f6a8885a308d3ull;
    for (size_t i = 0; i < sizeof *k / 4; i++) h = (h ^ w[i]) * 0x9e3779b97f4a7c15ull;
    return h ^ h >> 29;
}

static VkBlendFactor blend_factor(uint32_t f) {
    switch (f) {  /* NVN 1 values (UNVERIFIED on NVN2; ZERO = 1 and ONE = 2 match the SDK's defaults) */
    case 1: return VK_BLEND_FACTOR_ZERO; case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR; case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA; case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA; case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR; case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 16: return VK_BLEND_FACTOR_SRC1_COLOR; case 17: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 18: return VK_BLEND_FACTOR_SRC1_ALPHA; case 19: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR; case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA; case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp blend_op(uint32_t e) {
    switch (e) { case 2: return VK_BLEND_OP_SUBTRACT; case 3: return VK_BLEND_OP_REVERSE_SUBTRACT; case 4: return VK_BLEND_OP_MIN;
                 case 5: return VK_BLEND_OP_MAX; default: return VK_BLEND_OP_ADD; }
}
static VkCompareOp compare_op(uint32_t f) { return f >= 1 && f <= 8 ? (VkCompareOp)(f - 1) : VK_COMPARE_OP_ALWAYS; }  /* NEVER = 1 .. ALWAYS = 8 */
static VkStencilOp stencil_op(uint32_t o) {
    switch (o) { case 2: return VK_STENCIL_OP_ZERO; case 3: return VK_STENCIL_OP_REPLACE; case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
                 case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP; case 6: return VK_STENCIL_OP_INVERT;
                 case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP; case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP; default: return VK_STENCIL_OP_KEEP; }
}

/* Pipelines compiled in earlier runs (MKW_PIPELINE_CACHE, set by the boot to <game>/pipelines.bin):
 * a VkPipelineCache loaded at the first pipeline and written back every 600 presents, so a run
 * does not recompile everything (the drivers check the data belongs to them). */
/* CPU time (diagnostics, D-043): in pipeline creation; in nvnvk_submit; recording (replay with the
 * lock held, less pipeline creation and waits for the GPU). */
static uint64_t compile_ns, submit_ns, rec_ns;
static VkPipelineCache pcache;
static int pcache_state;  /* 0 not loaded, 1 loaded */
static size_t pcache_saved;
static VkPipelineCache pipeline_cache(void) {
    if (pcache_state) return pcache;
    pcache_state = 1;
    const char *path = getenv("MKW_PIPELINE_CACHE");
    void *data = 0;
    size_t n = 0;
    FILE *f = path ? fopen(path, "rb") : 0;
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0 && (data = malloc((size_t)sz))) n = fread(data, 1, (size_t)sz, f);
        fclose(f);
    }
    VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = n, .pInitialData = data};
    if (vkCreatePipelineCache(vk.dev, &ci, NULL, &pcache)) {
        ci.initialDataSize = 0;
        ci.pInitialData = 0;
        if (vkCreatePipelineCache(vk.dev, &ci, NULL, &pcache)) pcache = VK_NULL_HANDLE;
    }
    rt_log("nvn-vk: pipeline cache %s: %zu bytes loaded", path ? path : "(none)", n);
    pcache_saved = n;
    free(data);
    return pcache;
}
static void pipeline_cache_save(void) {
    const char *path = getenv("MKW_PIPELINE_CACHE");
    if (!pcache || !path) return;
    size_t n = 0;
    if (vkGetPipelineCacheData(vk.dev, pcache, &n, NULL) || n <= pcache_saved) return;
    void *data = malloc(n);
    if (!data) return;
    if (!vkGetPipelineCacheData(vk.dev, pcache, &n, data)) {
        char tmp[600];
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        FILE *f = fopen(tmp, "wb");
        if (f) {
            size_t w = fwrite(data, 1, n, f);
            fclose(f);
            if (w == n && !rename(tmp, path)) { pcache_saved = n; rt_log("nvn-vk: pipeline cache written: %zu bytes", n); }
        }
    }
    free(data);
}

/* mp: a mesh-shader pipeline (D-045): task / mesh / fragment stages from mesh_stages, no vertex input. */
typedef struct MeshPipe MeshPipe;
typedef struct MeshBuild MeshBuild;
static uint32_t mesh_stages(const MeshPipe *mp, MeshBuild *mb, VkPipelineShaderStageCreateInfo *stages);
static MeshBuild *mesh_build_new(void);
static VkPipeline pipeline_make(const PKey *k, DLayout *L, const MeshPipe *mp);
static VkPipeline pipeline_for(const PKey *k, DLayout *L) { return pipeline_make(k, L, NULL); }
static VkPipeline pipeline_make(const PKey *k, DLayout *L, const MeshPipe *mp) {
    if (!pipes) pipes = calloc(PIPE_CAP, sizeof *pipes);
    static uint32_t last = ~0u;  /* consecutive draws mostly share their state (D-043) */
    if (last != ~0u && !memcmp(&pipes[last].k, k, sizeof *k)) return pipes[last].p;
    uint32_t h = (uint32_t)(pkey_hash(k) & (PIPE_CAP - 1));
    for (uint32_t n = 0; n < PIPE_CAP; n++, h = (h + 1) & (PIPE_CAP - 1)) {
        if (!pipes[h].p) break;
        if (!memcmp(&pipes[h].k, k, sizeof *k)) { last = h; return pipes[h].p; }
    }
    if (npipes >= PIPE_CAP / 2) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo stages[3] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = mp ? VK_NULL_HANDLE : shader_module(k->vs, 0), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = mp ? VK_NULL_HANDLE : shader_module(k->fs, 1), .pName = "main"}};
    uint32_t nstages = 2;
    MeshBuild *mb = mp ? mesh_build_new() : NULL;
    if (mp) nstages = mb ? mesh_stages(mp, mb, stages) : 0;
    else if (!stages[0].module || !stages[1].module) return VK_NULL_HANDLE;
    if (!mp) {   /* Inputs fed by integer attribute formats, or by no attribute at all: a vertex shader with
         * them retyped / made constants (D-046). */
        uint32_t um = 0, sm = 0, miss = nvn_vinput_missing(k->vs, k->attr);
        for (uint32_t l = 0; l < 16; l++)
            if (k->attr[l]) nvn_vinput_note(l, (k->attr[l] - 1) >> 8, &um, &sm);
        VkShaderModule vm = um | sm | miss ? nvn_vinput_module(k->vs, um, sm, miss) : VK_NULL_HANDLE;
        if (vm) stages[0].module = vm;
    }
    /* 32-lane subgroups for stages whose code uses cross-lane operations (D-041), where allowed. */
    static const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rs32 = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = 32};
    for (int k2 = 0; k2 < 2 && !mp; k2++) {
        const NvshCacheReflect *rr = shader_get(k2 ? k->fs : k->vs, 0, 0);
        if (rr && (rr->notes & NVSH_NOTE_SUBGROUP) && vk.subgroup_size != 32) {
            if (!(vk.subgroup32 & stages[k2].stage)) return VK_NULL_HANDLE;  /* see compute_pipeline: not run */
            stages[k2].pNext = &rs32;
        }
    }
    VkVertexInputAttributeDescription va[16];
    VkVertexInputBindingDescription vb[16];
    uint32_t na = 0, nb = 0, used = 0;
    for (uint32_t l = 0; l < 16; l++) {
        if (!k->attr[l]) continue;
        uint32_t fmt = (k->attr[l] - 1) >> 8, stream = (k->attr[l] - 1) & 0xff;
        const nvtex_format_info *fi = nvtex_info(fmt);
        if (!fi || !fi->vk_format) continue;
        va[na++] = (VkVertexInputAttributeDescription){l, stream, (VkFormat)fi->vk_format, k->attr_off[l]};
        used |= 1u << stream;
    }
    for (uint32_t s = 0; s < 16; s++)
        if (used >> s & 1)
            vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], k->divisor[s] ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = (VkPrimitiveTopology)k->topology,
                                                 .primitiveRestartEnable = k->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                                                                           k->topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP};
    VkPipelineViewportDepthClipControlCreateInfoEXT dcc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT,
                                                           .negativeOneToOne = VK_TRUE};
    VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1,
                                             .pNext = depth_mode == 0 && vk.depth_clip_control ? &dcc : NULL};
    uint32_t cull = k->poly & 3, mode = (k->poly >> 3) & 3;
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = !vk.features.fillModeNonSolid || mode == 2 ? VK_POLYGON_MODE_FILL
                                                                : mode == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_POINT,
                                                 .cullMode = (VkCullModeFlags)cull,  /* NONE 0, FRONT 1, BACK 2, both 3: same bits */
                                                 .frontFace = (k->poly >> 2) & 1 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE,
                                                 .lineWidth = 1};
    /* MKW_MESH_DEBUG / game/meshdebug.txt (diagnostics for the PS5's hang in mesh draws): 1 mesh
     * pipelines discard before rasterisation, 2 they cull every triangle. */
    static int mesh_debug = -1;
    if (mesh_debug < 0) mesh_debug = getenv("MKW_MESH_DEBUG") ? atoi(getenv("MKW_MESH_DEBUG")) : 0;
    if (mp && mesh_debug == 1) rs.rasterizerDiscardEnable = VK_TRUE;
    if (mp && mesh_debug == 2) rs.cullMode = VK_CULL_MODE_FRONT_AND_BACK;
    /* Flat inputs from the primitive's last vertex, as on the console (D-046, UNVERIFIED; 532 of the
     * game's 7,022 fragment programs have flat inputs). */
    static const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv_last = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT,
        .provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT};
    if (vk.provoking_last) rs.pNext = &pv_last;
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = k->samples ? (VkSampleCountFlagBits)k->samples : VK_SAMPLE_COUNT_1_BIT};
    VkStencilOpState front = {stencil_op((k->depth1 >> 4) & 15), stencil_op((k->depth1 >> 12) & 15), stencil_op((k->depth1 >> 8) & 15),
                              compare_op(k->depth1 & 15), 0xff, 0xff, 0};
    VkStencilOpState back = {stencil_op((k->depth1 >> 20) & 15), stencil_op((k->depth1 >> 28) & 15), stencil_op((k->depth1 >> 24) & 15),
                             compare_op((k->depth1 >> 16) & 15), 0xff, 0xff, 0};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                                .depthTestEnable = k->dfmt && (k->depth0 & 1), .depthWriteEnable = k->dfmt && (k->depth0 & 2),
                                                .depthCompareOp = compare_op((k->depth0 >> 4) & 15),
                                                .stencilTestEnable = k->dfmt && (k->depth0 & 4), .front = front, .back = back};
    VkPipelineColorBlendAttachmentState cb[8];
    for (uint32_t t = 0; t < k->ncolor; t++) {
        uint32_t w0 = k->blend[t][0], w1 = k->blend[t][1];
        cb[t] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = (k->color_w >> (8 + t)) & 1,
            .srcColorBlendFactor = blend_factor(w1 & 0x7f), .dstColorBlendFactor = blend_factor((w1 >> 8) & 0x7f),
            .colorBlendOp = blend_op((w0 >> 24) & 7),
            .srcAlphaBlendFactor = blend_factor((w1 >> 16) & 0x7f), .dstAlphaBlendFactor = blend_factor((w1 >> 24) & 0x7f),
            .alphaBlendOp = blend_op((w0 >> 28) & 7),
            .colorWriteMask = (k->cmask >> (4 * t)) & 15};
        if (!vk.features.dualSrcBlend && (cb[t].srcColorBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR || cb[t].dstColorBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR))
            cb[t].blendEnable = 0;
    }
    if (!vk.features.independentBlend)
        for (uint32_t t = 1; t < k->ncolor; t++) cb[t] = cb[0];
    nvn_vinput_fs_targets(k->fs, k->ncolor, k->cfmt, cb);  /* D-046: what the fragment shader does not write is not written */
    if (dbg_on()) {
        rs.cullMode = VK_CULL_MODE_NONE;
        ds.depthTestEnable = ds.depthWriteEnable = ds.stencilTestEnable = VK_FALSE;
        for (uint32_t t = 0; t < k->ncolor; t++) { cb[t].blendEnable = VK_FALSE; cb[t].colorWriteMask = 15; }
    }
    VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                               .attachmentCount = k->ncolor, .pAttachments = cb};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                            VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 6, .pDynamicStates = dyn};
    VkFormat cf[8];
    for (uint32_t t = 0; t < k->ncolor; t++) cf[t] = (VkFormat)k->cfmt[t];
    const nvtex_format_info *dfi = 0;
    (void)dfi;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = cf, .depthAttachmentFormat = (VkFormat)k->dfmt,
                                        .stencilAttachmentFormat = k->dfmt == VK_FORMAT_D24_UNORM_S8_UINT || k->dfmt == VK_FORMAT_D32_SFLOAT_S8_UINT ||
                                                                           k->dfmt == VK_FORMAT_S8_UINT ? (VkFormat)k->dfmt : VK_FORMAT_UNDEFINED};
    if (k->dfmt == VK_FORMAT_S8_UINT) ri.depthAttachmentFormat = VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo gp = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = nstages,
                                       .pStages = stages, .pVertexInputState = mp ? NULL : &vi, .pInputAssemblyState = mp ? NULL : &ia, .pViewportState = &vps,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cbs, .pDynamicState = &dy, .layout = L->pl};
    VkPipeline p = VK_NULL_HANDLE;
    uint64_t t0 = host_ticks_ns();
    VkResult r = nstages ? vkCreateGraphicsPipelines(vk.dev, pipeline_cache(), 1, &gp, NULL, &p) : VK_ERROR_UNKNOWN;
    compile_ns += host_ticks_ns() - t0;
    free(mb);
    if (r) {
        static int logged;
        if (nstages && logged++ < 8) rt_log("nvn-vk: vkCreateGraphicsPipelines failed (%d) for shaders %d/%d%s", r, k->vs, k->fs, mp ? " (mesh)" : "");
        p = VK_NULL_HANDLE;
    }
    pipes[h].k = *k;
    pipes[h].p = p ? p : (VkPipeline)(uintptr_t)1;  /* remember failures */
    npipes++;
    if (npipes % 256 == 0) rt_log("nvn-vk: %u pipelines", npipes);
    return p;
}

/* ---- descriptors ---- */
/* Descriptor sets by content (D-043): within a frame, a draw whose descriptors equal an earlier
 * draw's (same layout, buffers, offsets, ranges, views, samplers) binds that draw's set instead of
 * allocating and writing a new one. Sets live in the frame's pools, so the cache is emptied when the
 * frame's slot is reopened; objects a set refers to are destroyed only then (vk_defer). The key
 * holds every descriptor's handles and numbers, compared in full. */
typedef struct { uint64_t h; VkDescriptorSetLayout dsl; VkDescriptorSet set; uint32_t n, off; } SetEnt;
#define SETC_CAP 16384
static SetEnt *setc;
static uint32_t setc_n;
static uint64_t *setc_keys;  /* 4 words per descriptor */
static uint32_t setc_used, setc_cap;
static uint64_t setc_hits, setc_misses;  /* diagnostics */
static void setc_reset(void) { if (setc && setc_n) memset(setc, 0, SETC_CAP * sizeof *setc); setc_n = 0; setc_used = 0; }
static VkDescriptorSet alloc_set(VkDescriptorSetLayout l);
static VkDescriptorSet desc_set(VkDescriptorSetLayout dsl, VkWriteDescriptorSet *wr, uint32_t nwr) {
    uint64_t key[96 * 4];
    for (uint32_t i = 0; i < nwr; i++) {
        uint64_t *k = key + 4 * i;
        k[0] = (uint64_t)wr[i].dstBinding << 32 | (uint32_t)wr[i].descriptorType;
        if (wr[i].pBufferInfo) { k[1] = (uint64_t)wr[i].pBufferInfo->buffer; k[2] = wr[i].pBufferInfo->offset; k[3] = wr[i].pBufferInfo->range; }
        else { k[1] = (uint64_t)wr[i].pImageInfo->sampler; k[2] = (uint64_t)wr[i].pImageInfo->imageView; k[3] = wr[i].pImageInfo->imageLayout; }
    }
    uint64_t h = (uint64_t)dsl * 0x9e3779b97f4a7c15ull ^ nwr;
    for (uint32_t i = 0; i < 4 * nwr; i++) h = (h ^ key[i]) * 0x9e3779b97f4a7c15ull;
    h ^= h >> 31;
    if (!setc) setc = calloc(SETC_CAP, sizeof *setc);
    uint32_t s = (uint32_t)h & (SETC_CAP - 1);
    for (uint32_t k = 0; k < 16; k++, s = (s + 1) & (SETC_CAP - 1)) {
        SetEnt *e = &setc[s];
        if (!e->set) break;
        if (e->h == h && e->dsl == dsl && e->n == nwr && !memcmp(setc_keys + e->off, key, 32 * nwr)) { setc_hits++; return e->set; }
    }
    setc_misses++;
    VkDescriptorSet set = alloc_set(dsl);
    if (!set) return VK_NULL_HANDLE;
    for (uint32_t i = 0; i < nwr; i++) wr[i].dstSet = set;
    vkUpdateDescriptorSets(vk.dev, nwr, wr, 0, NULL);
    if (!setc[s].set && setc_n < SETC_CAP / 2) {
        if (setc_used + 4 * nwr > setc_cap) {
            setc_cap = setc_cap ? setc_cap * 2 : 1u << 18;
            setc_keys = realloc(setc_keys, setc_cap * sizeof *setc_keys);
        }
        memcpy(setc_keys + setc_used, key, 32 * nwr);
        setc[s] = (SetEnt){h, dsl, set, nwr, setc_used};
        setc_used += 4 * nwr;
        setc_n++;
    }
    return set;
}

/* Pools per frame in flight (D-043): a frame's sets are reset only when the frame has completed. */
static VkDescriptorPool dpool_slots[8][64];
static uint32_t ndpool_slots[8];
static VkDescriptorPool *dpools = dpool_slots[0];
static uint32_t *ndpools_p = &ndpool_slots[0], dpool_cur;
#define ndpools (*ndpools_p)
static VkDescriptorSet alloc_set(VkDescriptorSetLayout l) {
    for (;;) {
        if (dpool_cur == ndpools) {
            if (ndpools == 64) return VK_NULL_HANDLE;
            VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 65536}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 65536},
                                          {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32768}};
            VkDescriptorPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 16384, .poolSizeCount = 3, .pPoolSizes = ps};
            if (vkCreateDescriptorPool(vk.dev, &pci, NULL, &dpools[ndpools])) return VK_NULL_HANDLE;
            ndpools++;
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpools[dpool_cur],
                                          .descriptorSetCount = 1, .pSetLayouts = &l};
        VkDescriptorSet s;
        if (!vkAllocateDescriptorSets(vk.dev, &ai, &s)) return s;
        dpool_cur++;
    }
}
static void dpools_open(int slot) {  /* the slot's frame is complete */
    dpools = dpool_slots[slot & 7];
    ndpools_p = &ndpool_slots[slot & 7];
    for (uint32_t i = 0; i < ndpools; i++) vkResetDescriptorPool(vk.dev, dpools[i], 0);
    dpool_cur = 0;
    setc_reset();
}
#undef ndpools

/* Samplers from the sampler builder's words (+8 LOD min, +12 LOD max, +16 bias, +20 anisotropy as
 * floats; +44 wrap S/T/R in bits 0-11, min filter 16-19, mag 20-23, compare mode 24-25, func 26-29;
 * verified from the SDK's setters, sdk+0x5c6220..). Enum values are NVN 1's (UNVERIFIED). */
typedef struct { uint32_t w[6]; VkSampler s; } SampEnt;
static SampEnt samps[1024];
static uint32_t nsamps;
static VkSamplerAddressMode wrap_mode(uint32_t m) {
    switch (m) { case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT; case 6: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                 case 2: case 3: case 4: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
                 case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; }
}
static uint16_t samp_idx[4096];  /* sampler index + 1 by hash of the words (D-043: was a linear search per texture) */
static uint32_t samp_slot(const uint32_t *w) {
    uint64_t h = 0;
    for (int i = 0; i < 6; i++) h = (h ^ w[i]) * 0x9e3779b97f4a7c15ull;
    return (uint32_t)(h >> 52);
}
static VkSampler sampler_for(const uint32_t *w) {
    for (uint32_t h = samp_slot(w), n = 0; n < 4096 && samp_idx[h]; n++, h = (h + 1) & 4095)
        if (!memcmp(samps[samp_idx[h] - 1].w, w, sizeof samps[0].w)) return samps[samp_idx[h] - 1].s;
    float f[4];
    memcpy(f, w, 16);  /* w[0..3] = builder +8..+20 */
    uint32_t m = w[4];
    uint32_t minf = (m >> 16) & 15, magf = (m >> 20) & 15;
    VkSamplerCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .magFilter = magf == 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                              .minFilter = minf == 1 || minf == 3 || minf == 5 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                              .mipmapMode = minf == 4 || minf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = wrap_mode(m & 15), .addressModeV = wrap_mode((m >> 4) & 15), .addressModeW = wrap_mode((m >> 8) & 15),
                              .mipLodBias = f[2], .anisotropyEnable = vk.features.samplerAnisotropy && f[3] > 1.0f, .maxAnisotropy = f[3] > 16 ? 16 : f[3],
                              .compareEnable = ((m >> 24) & 3) != 0, .compareOp = compare_op((m >> 26) & 15),
                              .minLod = f[0], .maxLod = minf <= 1 ? 0.25f : f[1], .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK};
    if (ci.maxLod < ci.minLod) ci.maxLod = ci.minLod;
    VkSampler s = VK_NULL_HANDLE;
    vkCreateSampler(vk.dev, &ci, NULL, &s);
    if (nsamps < 1024) {
        memcpy(samps[nsamps].w, w, sizeof samps[nsamps].w);
        samps[nsamps++].s = s;
        uint32_t h = samp_slot(w);
        while (samp_idx[h]) h = (h + 1) & 4095;
        samp_idx[h] = (uint16_t)nsamps;
    }
    return s;
}

/* Image views: per image and view type (level 0 .. all, layers all). */
static TexImage dummy;
static VkImageView image_view_v(TexImage *t, VkImageViewType type, const uint32_t *view);
static VkImageView image_view(TexImage *t, VkImageViewType type) { return image_view_v(t, type, 0); }
static VkImageView image_view_v(TexImage *t, VkImageViewType type, const uint32_t *view) {
    if (!t) return VK_NULL_HANDLE;
    /* View key: type, swizzle bytes and level range when the NVN view sets them. */
    uint64_t vw = view ? (uint64_t)view[0] | (uint64_t)view[1] << 32 : 0;
    uint32_t vsw = view && (vw >> 59 & 1) ? view[3] : 0;
    uint32_t base_level = view && (vw >> 56 & 1) ? (uint32_t)(vw >> 32 & 0xff) : 0, nlev = view && (vw >> 56 & 1) ? (uint32_t)(vw >> 40 & 0xff) : 0;
    if (t->skip && (t->info.flags & 0x20) && nlev) {  /* D-051: the view's levels are the texture's; the image starts at level skip */
        uint32_t end = base_level + nlev > t->skip ? base_level + nlev - t->skip : 1;
        base_level = base_level > t->skip ? base_level - t->skip : 0;
        nlev = end > base_level ? end - base_level : 1;
    }
    if (base_level >= t->levels) base_level = 0;
    if (!nlev || base_level + nlev > t->levels) nlev = t->levels - base_level;
    /* The view's layers (word 0: first layer in bits 0-15, count in 16-31, set when bit 57 is). */
    int single = type == VK_IMAGE_VIEW_TYPE_2D || type == VK_IMAGE_VIEW_TYPE_3D || type == VK_IMAGE_VIEW_TYPE_1D;
    uint32_t base_layer = view && (vw >> 57 & 1) ? view[0] & 0xffff : 0, nlay = view && (vw >> 57 & 1) ? view[0] >> 16 : 0;
    if (base_layer >= t->layers) base_layer = 0;
    if (single) nlay = 1;
    else if (type == VK_IMAGE_VIEW_TYPE_CUBE) nlay = 6;
    else if (!nlay || base_layer + nlay > t->layers) nlay = t->layers - base_layer;
    uint32_t ly = base_layer ? base_layer | nlay << 16 : 0;  /* 0: from the first layer, as before */
    for (int i = 0; i < 8 && !ly; i++)
        if (t->views[i] && t->view_types[i] == (int)type && t->view_sw[i] == vsw && t->view_lv[i] == (base_level | nlev << 8)) return t->views[i];
    for (uint32_t i = 0; i < t->nxv; i++)
        if (t->xv[i].type == (int)type && t->xv[i].sw == vsw && t->xv[i].lv == (base_level | nlev << 8) && t->xv[i].ly == ly) return t->xv[i].v;
    /* View types the image allows (no 2D views of 3D images: not created 2D_ARRAY_COMPATIBLE). */
    int is3 = t->depth > 1 || is_3d(t->info.target), is1 = is_1d(t->info.target);
    int want3 = type == VK_IMAGE_VIEW_TYPE_3D, want1 = type == VK_IMAGE_VIEW_TYPE_1D || type == VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    if (is3 != want3 || is1 != want1) {
        static uint64_t mismatches;
        if (mismatches++ < 8) rt_log("nvn-vk: texture target %u sampled as view type %d: stand-in used", t->info.target, (int)type);
        return VK_NULL_HANDLE;
    }
    /* The texture's component swizzle (NVN 1 values, UNVERIFIED on NVN 2: 0 zero, 1 one, 2 R, 3 G, 4 B, 5 A). */
    static const VkComponentSwizzle sw_map[6] = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R,
                                                 VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    VkComponentMapping cm = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
    uint32_t sz[4] = {t->info.swizzle[0], t->info.swizzle[1], t->info.swizzle[2], t->info.swizzle[3]};
    if (vsw) for (int k = 0; k < 4; k++) sz[k] = vsw >> (8 * k) & 0xff;  /* the view's swizzle replaces the texture's */
    if (t != &dummy && sz[0] < 6 && sz[1] < 6 && sz[2] < 6 && sz[3] < 6 && (sz[0] | sz[1] | sz[2] | sz[3]))
        cm = (VkComponentMapping){sw_map[sz[0]], sw_map[sz[1]], sw_map[sz[2]], sw_map[sz[3]]};
    VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img, .viewType = type,
                                .format = (VkFormat)t->vkfmt, .components = cm,
                                .subresourceRange = {t->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : t->aspect, base_level,
                                                     nlev, base_layer, ly ? nlay : single ? 1 : type == VK_IMAGE_VIEW_TYPE_CUBE ? 6 : t->layers}};
    if (type == VK_IMAGE_VIEW_TYPE_CUBE && base_layer + 6 > t->layers) return VK_NULL_HANDLE;
    if (type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY && (t->layers % 6 || !vk.features.imageCubeArray)) return VK_NULL_HANDLE;
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(vk.dev, &ci, NULL, &v)) return VK_NULL_HANDLE;
    for (int i = 0; i < 8 && !ly; i++)
        if (!t->views[i]) { t->views[i] = v; t->view_types[i] = (int)type; t->view_sw[i] = vsw; t->view_lv[i] = base_level | nlev << 8; return v; }
    if (t->nxv == t->capxv) {
        uint32_t cap = t->capxv ? t->capxv * 2 : 16;
        struct XView *nx = realloc(t->xv, cap * sizeof *nx);
        if (!nx) return v;
        t->xv = nx;
        t->capxv = cap;
    }
    t->xv[t->nxv++] = (struct XView){(int)type, vsw, base_level | nlev << 8, ly, v};
    return v;
}
/* A render target's view: level 0, layer 0. */
static VkImageView target_view(TexImage *t) {
    if (!t) return VK_NULL_HANDLE;
    if (!t->rt_view) {
        VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                    .format = (VkFormat)t->vkfmt, .subresourceRange = {t->aspect, 0, 1, 0, 1}};
        vkCreateImageView(vk.dev, &ci, NULL, &t->rt_view);
    }
    return t->rt_view;
}

/* A 1x1 black stand-in for textures that cannot be resolved. */
static TexImage dummy;
static int dummy_ready;
static void dummy_init(void) {
    if (dummy_ready) return;
    dummy_ready = -1;
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
                             .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1}, .mipLevels = 1,
                             .arrayLayers = 6, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                             .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    if (vkCreateImage(vk.dev, &ici, NULL, &dummy.img)) return;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(vk.dev, dummy.img, &mr);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    if (vkAllocateMemory(vk.dev, &mai, NULL, &dummy.mem)) return;
    vkBindImageMemory(vk.dev, dummy.img, dummy.mem, 0);
    VkCommandBuffer cb = vk_begin();
    vk_barrier(cb, dummy.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
    int white = getenv("MKW_STANDIN_WHITE") != 0, green = getenv("MKW_STANDIN_GREEN") != 0;  /* diagnostics */
    VkClearColorValue z = {{white ? 1.0f : 0.0f, white || green ? 1.0f : 0.0f, white ? 1.0f : 0.0f, 1}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6};
    vkCmdClearColorImage(cb, dummy.img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &all);
    vk_submit_wait(cb, VK_NULL_HANDLE, VK_NULL_HANDLE);
    dummy.w = dummy.h = dummy.depth = dummy.levels = 1;
    dummy.layers = 6;
    dummy.vkfmt = VK_FORMAT_R8G8B8A8_UNORM;
    dummy.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    dummy.info.target = NVTEX_TARGET_2D;
    dummy_ready = 1;
}

/* ---- replay ---- */
static void end_rendering(VkCommandBuffer cb, State *st) {
    if (!st->rendering) return;
    vkCmdEndRendering(cb);
    st->rendering = 0;
    memory_barrier(cb);  /* one global barrier for all targets (was one image barrier per target) */
}
/* Colour targets: 2D (or array, layer 0) colour images; rendering into slices of 3D images needs
 * 2D views of 3D images, which Metal (the Mac) does not allow: not drawn yet. */
static int target_ok(const TexImage *t) {
    if (t && t->skip && (t->info.flags & 0x20)) return 0;  /* sparse textures (D-051): an image without its top levels is not drawn into */
    return t &&(features(t->vkfmt) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) && t->aspect == VK_IMAGE_ASPECT_COLOR_BIT && t->depth == 1 &&
           !is_3d(t->info.target);
}
static int begin_rendering(VkCommandBuffer cb, State *st) {
    if (st->rendering) return 1;
    VkRenderingAttachmentInfo ca[8];
    uint32_t w = ~0u, h = ~0u;
    for (uint32_t i = 0; i < st->n; i++) {
        TexImage *t = target_ok(st->color[i]) ? st->color[i] : 0;
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = target_view(t),
                                            .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        if (t) { if (t->w < w) w = t->w; if (t->h < h) h = t->h; }
    }
    VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    int has_d = st->depth && (st->depth->aspect & VK_IMAGE_ASPECT_DEPTH_BIT), has_s = st->depth && (st->depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
    if (st->depth && st->depth->depth == 1) {
        da.imageView = target_view(st->depth);
        if (st->depth->w < w) w = st->depth->w;
        if (st->depth->h < h) h = st->depth->h;
    }
    if (w == ~0u) return 0;
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = st->n, .pColorAttachments = ca, .pDepthAttachment = has_d ? &da : NULL,
                          .pStencilAttachment = has_s ? &da : NULL};
    vkCmdBeginRendering(cb, &ri);
    st->rendering = 1;
    bar_clean = 0;
    return 1;
}

static VkPrimitiveTopology topology(uint32_t mode, int *ok) {
    *ok = 1;
    switch (mode) {  /* NVN 1 (GL order), UNVERIFIED */
    case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 2: case 3: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case 4: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case 6: if (vk.portability) *ok = 0; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    case 10: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
    case 11: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
    case 12: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
    case 13: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
    default: *ok = 0; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

/* The texture for a handle (texture id in bits 0-19, sampler id in 20-31, nvn.c) in the bound pools. */
static TexImage *handle_texture_view(CpuState *c, const State *st, uint64_t handle, int create, uint32_t *view) {
    PoolEnt e;
    if (!handle || !pool_get(0, st->texpool, (uint32_t)(handle & 0xfffff), &e) || !e.obj) return 0;
    if (view) memcpy(view, e.w, 16);
    return create ? tex_image(c, e.obj, 1) : tex_find(e.obj);
}
static TexImage *handle_texture(CpuState *c, const State *st, uint64_t handle, int create) { return handle_texture_view(c, st, handle, create, 0); }

static uint32_t align_ubo(void) { uint32_t a = (uint32_t)vk.props.limits.minUniformBufferOffsetAlignment; return a < 16 ? 16 : a; }

enum { SK_NO_SHADER, SK_UNTRANSLATED, SK_MODE, SK_TARGET, SK_DATA, SK_PIPELINE };
/* What each dispatch of the current submit ran with, as the CPU saw it at replay (diagnostics for a
 * GPU failure: a loop bound or a group count read from memory decides how long a dispatch runs). */
typedef struct {
    int cs;
    uint8_t indirect, have_ig;
    uint32_t g[3], ig[3], local[3], shared;
    uint64_t ua[4], sa[4];
    uint32_t us[4], u[4][4], ss[4];
    uint8_t uup[4];  /* the words come from an UpdateUniformBuffer earlier in the submit */
} CsTrace;
static CsTrace cs_trace[512];
static uint32_t cs_trace_n;
/* UpdateUniformBuffer calls of the current submit (they reach the pool in GPU order, so the CPU
 * does not see them at replay), and the compute entries the submit did not run. */
static struct { uint64_t addr; uint32_t size, w[4]; } upd_trace[256];
static uint32_t upd_trace_n;
static struct { int cs; uint8_t why; } cs_missed[64];
static uint32_t cs_missed_n;
static void cs_miss(int cs, int why) {
    if (cs_missed_n < 64) { cs_missed[cs_missed_n].cs = cs; cs_missed[cs_missed_n++].why = (uint8_t)why; }
}
static void cs_trace_log(const CsTrace *q, uint32_t index) {
    rt_log("  cs %d #%u: groups %u %u %u%s%s local %u %u %u shared %u", q->cs, index, q->have_ig ? q->ig[0] : q->g[0],
           q->have_ig ? q->ig[1] : q->g[1], q->have_ig ? q->ig[2] : q->g[2], q->indirect ? " indirect" : "",
           q->indirect && !q->have_ig ? " (arguments unreadable)" : "", q->local[0], q->local[1], q->local[2], q->shared);
    for (uint32_t u = 0; u < 4; u++)
        if (q->ua[u]) {
            char where[160] = "";
            nvn_gpu_describe(q->ua[u], where, sizeof where);
            rt_log("    ubo %u 0x%llx +0x%x%s: %08x %08x %08x %08x (%s)", u, (unsigned long long)q->ua[u], q->us[u],
                   q->uup[u] ? " (updated in this submit)" : "", q->u[u][0], q->u[u][1], q->u[u][2], q->u[u][3], where);
        }
    for (uint32_t u = 0; u < 4; u++)
        if (q->sa[u]) rt_log("    ssbo %u 0x%llx +0x%x", u, (unsigned long long)q->sa[u], q->ss[u]);
}
static int last_draw_vs = -1, last_draw_fs = -1;
/* Diagnostics: draws skipped per untranslated shader (cache entry), reported with the reason. */
static uint64_t *blocked;
static uint32_t nblocked;
static void block_count(int entry) {
    if (entry < 0) return;
    if ((uint32_t)entry >= nblocked) {
        uint32_t n = (uint32_t)entry + 4096;
        blocked = realloc(blocked, n * sizeof *blocked);
        memset(blocked + nblocked, 0, (n - nblocked) * sizeof *blocked);
        nblocked = n;
    }
    blocked[entry]++;
}
static void block_report(void) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < nblocked; i++) total += blocked[i];
    if (!total) return;
    rt_log("nvn-vk: draws blocked by untranslated shaders: %llu; top:", (unsigned long long)total);
    for (int r = 0; r < 25; r++) {
        uint32_t bi = 0;
        for (uint32_t i = 0; i < nblocked; i++) if (blocked[i] > blocked[bi]) bi = i;
        if (!blocked[bi]) break;
        const NvshCacheReflect *rf = shader_get((int)bi, 0, 0);
        rt_log("  blocked %8llu  entry %u stage %u insn %d: %s", (unsigned long long)blocked[bi], bi, rf ? rf->stage : 99,
               rf ? rf->error_index : -1, rf ? rf->message : "?");
        blocked[bi] = 0;
    }
    memset(blocked, 0, nblocked * sizeof *blocked);
}
static void skip(State *st, int why, uint64_t *counter) {
    (*counter)++;
    if (st->n && st->color[0]) st->color[0]->skipped[why]++;
}
/* Graphics state bound in the command buffer being recorded (reset at each submit's replay): equal
 * binds and dynamic state are not recorded again (D-043). */
static struct {
    VkPipeline pipe;
    VkPipelineLayout pl;
    VkDescriptorSet set;
    uint32_t first_vb, nvb;
    VkBuffer vbufs[16];
    VkDeviceSize voffs[16];
    VkBuffer ibuf;
    VkDeviceSize ioff;
    VkIndexType itype;
    VkViewport vp;
    VkRect2D sc;
    float blend_color[4];
    uint32_t stencil[3][2];
    int have_vp, have_sc, have_dyn;
} gs;
static void bind_index(VkCommandBuffer cb, VkBuffer b, VkDeviceSize off, VkIndexType type) {
    if (gs.ibuf == b && gs.ioff == off && gs.itype == type) return;
    vkCmdBindIndexBuffer(cb, b, off, type);
    gs.ibuf = b; gs.ioff = off; gs.itype = type;
}
static void do_draw(CpuState *c, VkCommandBuffer cb, State *st, const NvnvkDraw *d) {
    (void)c;
    int vs = st->entry[NVSH_STAGE_VERTEX], fs = st->entry[NVSH_STAGE_FRAGMENT];
    if (vs < 0 || fs < 0) {
        static int nlog = -1;
        if (nlog < 0) nlog = getenv("MKW_NOSHADER_LOG") ? atoi(getenv("MKW_NOSHADER_LOG")) : 0;
        if (nlog > 0 && presents > 300) {
            nlog--;
            ShaderProgram sp;
            int have = shader_program_get(st->last_prog, &sp);
            rt_log("no shader: vs %d fs %d; last program 0x%llx stages 0x%x (%s, %u stages)", vs, fs, (unsigned long long)st->last_prog, st->last_stages,
                   have ? "known" : "unknown", have ? sp.count : 0);
            for (uint32_t i = 0; have && i < sp.count; i++)
                rt_log("  stage %u: hash %016llx kind %d entry %d", i, (unsigned long long)sp.hash[i], sp.stage[i], sp.entry[i]);
        }
        skip(st, SK_NO_SHADER, &skip_no_shader);
        return;
    }
    const uint32_t *w;
    uint32_t nw;
    const NvshCacheReflect *rv = shader_get(vs, &w, &nw);
    if (!rv || !w) { block_count(vs); skip(st, SK_UNTRANSLATED, &skip_untranslated); return; }
    const NvshCacheReflect *rf = shader_get(fs, &w, &nw);
    if (!rf || !w) { block_count(fs); skip(st, SK_UNTRANSLATED, &skip_untranslated); return; }
    int ok;
    VkPrimitiveTopology topo = topology(d->mode, &ok);
    if (!ok) { skip(st, SK_MODE, &skip_mode); return; }
    if (!st->n && !st->depth) { skip(st, SK_TARGET, &skip_target); return; }
    PKey k;
    memset(&k, 0, sizeof k);
    k.vs = vs; k.fs = fs; k.topology = (uint32_t)topo;
    for (uint32_t a = 0; a < st->nattr && a < 16; a++) {
        uint32_t aw = st->attr[a];
        if (!(aw & 0x40)) continue;
        int read = 0;
        for (uint32_t i = 0; i < rv->input_count; i++) if (rv->inputs[i].location == a) read = 1;
        if (!read) continue;
        uint32_t stream = aw & 31, fmt = (aw >> 21) & 0x3ff;
        k.attr[a] = (fmt << 8 | stream) + 1;
        k.attr_off[a] = (aw >> 7) & 0x3fff;
        k.stride[stream] = st->stride[stream];
        k.divisor[stream] = st->divisor[stream];
    }
    memcpy(k.blend, st->blend, sizeof k.blend);
    k.color_w = st->color_w; k.cmask = st->cmask; k.depth0 = st->depth0; k.depth1 = st->depth1; k.poly = st->poly;
    uint32_t tw = 0, th = 0;
    k.ncolor = st->n;
    for (uint32_t i = 0; i < st->n; i++) {
        k.cfmt[i] = target_ok(st->color[i]) ? st->color[i]->vkfmt : 0;
        if (st->color[i] && !tw) { tw = st->color[i]->w; th = st->color[i]->h; }
        if (st->color[i] && st->color[i]->info.samples > 1) k.samples = st->color[i]->info.samples;
    }
    if (st->depth) {
        k.dfmt = st->depth->vkfmt;
        if (!tw) { tw = st->depth->w; th = st->depth->h; }
    }
    DLayout *L = layout_for(vs, fs);
    if (!L) { skip(st, SK_UNTRANSLATED, &skip_untranslated); return; }
    VkPipeline p = pipeline_for(&k, L);
    if (!p || p == (VkPipeline)(uintptr_t)1) { skip(st, SK_PIPELINE, &skip_untranslated); return; }
    /* Descriptors: uniform banks from the bound buffers, driver bank 2 with the bound texture handles
     * at 32 + 8 * slot (inferred from the shaders' handle offsets, UNVERIFIED), textures. */
    VkDescriptorSet set = VK_NULL_HANDLE;  /* made (or found) once the descriptors are known: desc_set */
    VkWriteDescriptorSet wr[96];
    VkDescriptorBufferInfo bi[96];
    VkDescriptorImageInfo ii[96];
    uint32_t nwr = 0;
    const NvshCacheReflect *refl[2] = {rv, rf};
    const int nvn_stage[2] = {0, 1};
    for (int s = 0; s < 2; s++) {
        const NvshCacheReflect *r = refl[s];
        uint32_t base = s ? FS_BIND : 0;
        int ns = nvn_stage[s];
        for (uint32_t i = 0; i < r->cbuf_count && nwr < 96; i++) {
            const NvshCbuf *cb_ = &r->cbufs[i];
            uint64_t off = ~0ull, range = cb_->size ? cb_->size : 16;
            VkBuffer dbuf = stg_buf;
            if (range > 65536) range = 65536;
            if (cb_->bank >= 3 && cb_->bank - 3 < 18) {
                Range u = st->ubo[ns][cb_->bank - 3];
                VkBuffer pb;
                uint64_t po, pn = u.size < range ? u.size : range;
                if (u.addr && pn && ubo_in_place(u.addr, pn) && pool_range(u.addr, pn, align_ubo(), &pb, &po)) {
                    dbuf = pb;
                    off = po;
                    range = (pn + 15) & ~15ull;
                } else if (u.addr && u.size) {
                    uint64_t n = u.size < range ? u.size : range;
                    off = stg_copy(u.addr, n, align_ubo());
                    if (off != ~0ull && n < range) {
                        /* Pad to the declared size (reads beyond the bound range give zeros). */
                        int fresh;
                        uint64_t o2 = blk_get(4, u.addr, (uint32_t)range, &n, 1, align_ubo(), &fresh);
                        if (o2 != ~0ull && fresh) { memcpy(stg_map + o2, stg_map + off, n); memset(stg_map + o2 + n, 0, range - n); }
                        if (o2 != ~0ull) off = o2;
                    }
                }
            } else if (cb_->bank >= 24 && cb_->bank < 32) {  /* pushed constants (D-053) */
                int fresh;
                const uint64_t *pw = st->push[cb_->bank - 24];
                off = blk_get(5, cb_->bank, (uint32_t)range, pw, 32, align_ubo(), &fresh);
                if (off != ~0ull && fresh) {
                    memset(stg_map + off, 0, range);
                    memcpy(stg_map + off, pw, range < 256 ? range : 256);
                }
            } else if (cb_->bank == 1) {  /* blocks shared by equal draws (blk_get, D-043) */
                int hw = s ? NVSH_STAGE_FRAGMENT : NVSH_STAGE_VERTEX, fresh;
                uint64_t n = st->bank1_size[hw] < range ? st->bank1_size[hw] : range;
                off = blk_get(1, st->bank1[hw], (uint32_t)range, &n, 1, align_ubo(), &fresh);
                if (off != ~0ull && fresh) {
                    memset(stg_map + off, 0, range);
                    if (st->bank1[hw] && n) memcpy(stg_map + off, (const void *)(uintptr_t)st->bank1[hw], n);
                }
            } else if (cb_->bank == 2) {
                uint32_t nslot = range >= 40 ? (uint32_t)((range - 32) / 8) : 0;
                if (nslot > 32) nslot = 32;
                int fresh;
                off = blk_get(2, 0, (uint32_t)range, st->tex[ns], nslot, align_ubo(), &fresh);
                if (off != ~0ull && fresh) {
                    memset(stg_map + off, 0, range);
                    memcpy(stg_map + off + 32, st->tex[ns], 8 * nslot);
                }
            }
            if (off == ~0ull) {  /* nothing bound: zeros */
                int fresh;
                off = blk_get(3, 0, (uint32_t)range, 0, 0, align_ubo(), &fresh);
                if (off == ~0ull) { skip(st, SK_DATA, &skip_data); return; }
                if (fresh) memset(stg_map + off, 0, range);
            }
            bi[nwr] = (VkDescriptorBufferInfo){dbuf, off, range};
            wr[nwr] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = base + cb_->binding,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[nwr]};
            nwr++;
        }
        for (uint32_t i = 0; i < r->texture_count && nwr < 96; i++) {
            const NvshTexture *tx = &r->textures[i];
            uint64_t handle = 0;
            if (tx->handle_bank == 2 && tx->handle_offset >= 32 && (tx->handle_offset - 32) / 8 < 32) handle = st->tex[ns][(tx->handle_offset - 32) / 8];
            uint32_t tview[4] = {0};
            TexImage *t = handle_texture_view(c, st, handle, 0, tview);
            VkImageViewType vt = tx->dim == NVSH_TEX_3D ? VK_IMAGE_VIEW_TYPE_3D
                                 : tx->dim == NVSH_TEX_CUBE ? (tx->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                                 : tx->dim == NVSH_TEX_1D ? (tx->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                                 : tx->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            static long force_standin = -2;  /* MKW_FORCE_STANDIN=<NVN format>, or 0 for all */
            if (force_standin == -2) force_standin = getenv("MKW_FORCE_STANDIN") ? atol(getenv("MKW_FORCE_STANDIN")) : -1;
            static long force_w = -1;
            if (force_w < 0) force_w = getenv("MKW_FORCE_STANDIN_W") ? atol(getenv("MKW_FORCE_STANDIN_W")) : 0;
            int forced = t && ((force_standin >= 0 && (force_standin == 0 || (long)t->format == force_standin)) || (force_w && (long)t->w == force_w));
            VkImageView v = t && !forced && !(t->aspect & VK_IMAGE_ASPECT_STENCIL_BIT && !(t->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) ? image_view_v(t, vt, tview) : VK_NULL_HANDLE;
            if (!v) {
                standins++;
                if (!handle) si_nohandle++;
                else if (!t) {
                    PoolEnt pe2;
                    if (pool_get(0, st->texpool, (uint32_t)(handle & 0xfffff), &pe2) && pe2.obj) {
                        si_noimage++;
                        nvnsp_sampled(pe2.obj, shader_hash(s ? fs : vs), s, (int)vt, 0, tview);  /* sparse textures (D-051) */
                        static int nlog;
                        if (nlog++ < 12) {
                            TexInfo ti2 = tex_info(c, pe2.obj);
                            int fl = 0;
                            for (unsigned q = 0; q < nfailed && q < 256; q++) if (failed[q] == pe2.obj) fl = 1;
                            rt_log("nvn-vk: no image for texture 0x%llx: %s %ux%ux%u target %u levels %u flags 0x%x storage 0x%llx%s (fs %d slot of handle 0x%llx)",
                                   (unsigned long long)pe2.obj, nvtex_info(ti2.format) ? nvtex_info(ti2.format)->name : "?", ti2.w, ti2.h, ti2.depth,
                                   ti2.target, ti2.levels, ti2.flags, (unsigned long long)ti2.storage, fl ? ", creation failed earlier" : "", fs,
                                   (unsigned long long)handle);
                        }
                    } else si_nopool++;
                }
                else si_noview++;
                if (t && standin_log++ < 6) rt_log("nvn-vk: stand-in for %s %ux%u target %u layers %u, view type %d", nvtex_info(t->format) ? nvtex_info(t->format)->name : "?",
                                                   t->w, t->h, t->info.target, t->layers, (int)vt);
                VkImageViewType dt = vt == VK_IMAGE_VIEW_TYPE_3D || vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_VIEW_TYPE_2D : vt;
                v = dummy_ready > 0 ? image_view(&dummy, dt) : VK_NULL_HANDLE;
                if (!v) { skip(st, SK_DATA, &skip_data); return; }
            }
            PoolEnt se;
            static const uint32_t def_sampler[6] = {0, 0x447a0000u /* 1000.0 */, 0, 0x3f800000u, 0x08110111u, 0};
            const uint32_t *sw = pool_get(1, st->smppool, (uint32_t)(handle >> 20) & 0xfff, &se) ? se.w : def_sampler;
            uint32_t sw_skip[6];
            if (t && (t->info.flags & 0x20)) {  /* sparse textures (D-051): LOD values count from the image's first level */
                nvnsp_sampled(t->tex, shader_hash(s ? fs : vs), s, (int)vt, sw, tview);
                if (t->skip) sw = nvnsp_sampler(sw, t->skip, sw_skip);
            }
            ii[nwr] = (VkDescriptorImageInfo){sampler_for(sw), v, VK_IMAGE_LAYOUT_GENERAL};
            wr[nwr] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = base + tx->binding,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[nwr]};
            nwr++;
        }
        for (uint32_t i = 0; i < 32 && nwr < 96; i++) {  /* storage buffers (slots 16..: uniform buffers read as storage) */
            if (!(r->ssbo_mask >> i & 1)) continue;
            Range sb = i < 16 ? st->ssbo[ns][i] : st->ubo[ns][i - 16];
            uint64_t sa = (uint64_t)vk.props.limits.minStorageBufferOffsetAlignment;
            if (sa < 16) sa = 16;
            uint64_t n = sb.size ? (sb.size > (64ull << 20) ? (64ull << 20) : sb.size) : 0;
            VkBuffer sbuf = stg_buf;
            uint64_t off = ~0ull;
            if (sb.addr && n && pool_range(sb.addr, n, sa, &sbuf, &off)) {
                if (r->ssbo_written >> i & 1) gpu_wrote(sb.addr, n);  /* D-043 */
            } else {
                sbuf = stg_buf;
                off = sb.addr && n ? stg_copy(sb.addr, n, sa) : ~0ull;
            }
            if (off == ~0ull) {  /* nothing bound: one zero word */
                n = 16;
                off = stg_alloc(n, sa);
                if (off == ~0ull) { skip(st, SK_DATA, &skip_data); return; }
                memset(stg_map + off, 0, n);
            }
            bi[nwr] = (VkDescriptorBufferInfo){sbuf, off, (n + 3) & ~3ull};
            wr[nwr] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = base + 96 + i,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[nwr]};
            nwr++;
        }
    }
    /* Vertex and index data. */
    VkBuffer vbufs[16];
    VkDeviceSize voffs[16];
    uint32_t nvb = 0, first_vb = 0;
    uint32_t used = 0;
    for (uint32_t l = 0; l < 16; l++) if (k.attr[l]) used |= 1u << ((k.attr[l] - 1) & 0xff);
    for (uint32_t s = 0; s < 16; s++) {
        if (!(used >> s & 1)) continue;
        Range vb = st->vbuf[s];
        VkBuffer vbb = stg_buf;
        uint64_t off = ~0ull;
        if (!(vb.addr && vb.size && pool_range(vb.addr, vb.size, 0, &vbb, &off))) {
            vbb = stg_buf;
            off = vb.addr && vb.size ? stg_copy(vb.addr, vb.size, 16) : ~0ull;
        }
        if (off == ~0ull) { skip(st, SK_DATA, &skip_data); return; }
        if (!nvb) first_vb = s;
        while (first_vb + nvb < s) { vbufs[nvb] = stg_buf; voffs[nvb++] = 0; }
        vbufs[nvb] = vbb;
        voffs[nvb++] = off;
    }
    uint64_t ioff = 0;
    VkBuffer ibuf = stg_buf;
    VkIndexType itype = VK_INDEX_TYPE_UINT16;
    VkBuffer indbuf = VK_NULL_HANDLE, cntbuf = VK_NULL_HANDLE;
    uint64_t indoff = 0, cntoff = 0;
    if (d->indirect_addr) {  /* indirect: arguments, count and indices must be in imported pools */
        uint64_t span = (uint64_t)(d->max_draws ? d->max_draws - 1 : 0) * d->stride + (d->indexed ? 20 : 16);
        if (!pool_range(d->indirect_addr, span, 4, &indbuf, &indoff) || (d->count_addr && !pool_range(d->count_addr, 4, 4, &cntbuf, &cntoff)) ||
            (d->indexed && (d->index_type == 0 || !pool_range(d->index_addr, 4, d->index_type == 1 ? 2 : 4, &ibuf, &ioff)))) {
            static int logged;
            char where[200];
            nvn_gpu_describe(d->index_addr, where, sizeof where);
            char w2[200];
            nvn_gpu_describe(d->index_addr - 0x100000000ull, w2, sizeof w2);
            if (logged < 12) rt_log("nvn-vk: indices 0x%llx: %s; 4 GiB lower: %s", (unsigned long long)d->index_addr, where, w2);
            if (logged++ < 12)
                rt_log("nvn-vk: indirect draw skipped: arguments 0x%llx x%u stride %u: %s; count 0x%llx: %s; indices 0x%llx type %u: %s",
                       (unsigned long long)d->indirect_addr, d->max_draws, d->stride, pool_why(d->indirect_addr, span, 4), (unsigned long long)d->count_addr,
                       d->count_addr ? pool_why(d->count_addr, 4, 4) : "-", (unsigned long long)d->index_addr, d->index_type,
                       d->indexed ? (d->index_type == 0 ? "8-bit indices" : pool_why(d->index_addr, 4, d->index_type == 1 ? 2 : 4)) : "-");
            skip(st, SK_DATA, &skip_data);
            return;
        }
        itype = d->index_type == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    } else if (d->indexed && d->index_type != 0 && pool_range(d->index_addr, (uint64_t)d->count * (d->index_type == 1 ? 2 : 4), d->index_type == 1 ? 2 : 4, &ibuf, &ioff)) {
        itype = d->index_type == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    } else if (d->indexed) {
        ibuf = stg_buf;
        uint32_t isz = d->index_type == 0 ? 1 : d->index_type == 1 ? 2 : 4;
        const uint8_t *src = gpu_read(d->index_addr, (uint64_t)d->count * isz);
        if (!src) { skip(st, SK_DATA, &skip_data); return; }
        if (isz == 1) {  /* 8-bit indices widened to 16 bits */
            ioff = stg_alloc((uint64_t)d->count * 2, 4);
            if (ioff == ~0ull) { skip(st, SK_DATA, &skip_data); return; }
            for (uint32_t i = 0; i < d->count; i++) ((uint16_t *)(stg_map + ioff))[i] = src[i] == 0xff ? 0xffff : src[i];
        } else {
            ioff = stg_alloc((uint64_t)d->count * isz, 4);
            if (ioff == ~0ull) { skip(st, SK_DATA, &skip_data); return; }
            memcpy(stg_map + ioff, src, (uint64_t)d->count * isz);
            itype = isz == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        }
    }
    if (!begin_rendering(cb, st)) { skip(st, SK_TARGET, &skip_target); return; }
    static int dlog = -1;
    if (dlog < 0) dlog = getenv("MKW_DRAW_LOG") ? atoi(getenv("MKW_DRAW_LOG")) : 0;
    static long dlog_w = -1;
    if (dlog_w < 0) dlog_w = getenv("MKW_DRAW_LOG_W") ? atol(getenv("MKW_DRAW_LOG_W")) : 0;
    static long dlog_after = -1;
    if (dlog_after < 0) dlog_after = getenv("MKW_DRAW_LOG_AFTER") ? atol(getenv("MKW_DRAW_LOG_AFTER")) : 300;
    if (dlog > 0 && presents > (uint64_t)dlog_after && (!dlog_w || (long)tw == dlog_w)) {
        dlog--;
        rt_log("draw log: mode %u indexed %u type %u count %u first %u basev %d inst %u/%u; vs %d (%u inputs) fs %d; target %ux%u fmt %u",
               d->mode, d->indexed, d->index_type, d->count, d->first, d->base_vertex, d->base_instance, d->instances, vs, rv->input_count, fs,
               tw, th, k.cfmt[0]);
        for (uint32_t l = 0; l < 16; l++) {
            if (!k.attr[l]) continue;
            uint32_t fmt = (k.attr[l] - 1) >> 8, sidx = (k.attr[l] - 1) & 0xff;
            Range vbr = st->vbuf[sidx];
            const float *v0 = vbr.addr ? nvn_gpu_cpu(vbr.addr + k.attr_off[l], 16) : 0;
            const uint16_t *hv = vbr.addr ? nvn_gpu_cpu(vbr.addr, 48) : 0;
            if (hv) rt_log("  halves: %04x %04x %04x %04x %04x %04x %04x %04x | %04x %04x %04x %04x %04x %04x %04x %04x | %04x %04x %04x %04x %04x %04x %04x %04x",
                           hv[0], hv[1], hv[2], hv[3], hv[4], hv[5], hv[6], hv[7], hv[8], hv[9], hv[10], hv[11], hv[12], hv[13], hv[14], hv[15],
                           hv[16], hv[17], hv[18], hv[19], hv[20], hv[21], hv[22], hv[23]);
            rt_log("  attr %u: format %u (%s) stream %u offset %u stride %u; buffer 0x%llx +0x%llx; first %g %g %g %g", l, fmt,
                   nvtex_info(fmt) ? nvtex_info(fmt)->name : "?", sidx, k.attr_off[l], k.stride[sidx], (unsigned long long)vbr.addr,
                   (unsigned long long)vbr.size, v0 ? v0[0] : -1, v0 ? v0[1] : -1, v0 ? v0[2] : -1, v0 ? v0[3] : -1);
        }
        for (uint32_t i = 0; i < rv->input_count; i++) rt_log("  vs input location %u mask %x", rv->inputs[i].location, rv->inputs[i].component_mask);
        for (uint32_t i = 0; i < rv->cbuf_count; i++) {
            const NvshCbuf *q = &rv->cbufs[i];
            Range u = q->bank >= 3 && q->bank - 3 < 18 ? st->ubo[0][q->bank - 3] : (Range){0, 0};
            const float *f = u.addr ? nvn_gpu_cpu(u.addr, 16) : 0;
            rt_log("  vs cbuf bank %u size %u: bound 0x%llx +0x%llx: %g %g %g %g", q->bank, q->size, (unsigned long long)u.addr,
                   (unsigned long long)u.size, f ? f[0] : -1, f ? f[1] : -1, f ? f[2] : -1, f ? f[3] : -1);
        }
        if (st->bank1[NVSH_STAGE_VERTEX]) {
            const uint32_t *b1 = (const uint32_t *)(uintptr_t)st->bank1[NVSH_STAGE_VERTEX];
            rt_log("  vs bank1 at 0x%llx (%u bytes): %x %x %x %x %x %x", (unsigned long long)st->bank1[NVSH_STAGE_VERTEX],
                   st->bank1_size[NVSH_STAGE_VERTEX], b1[0], b1[1], b1[2], b1[3], b1[4], b1[5]);
        } else rt_log("  vs bank1: none");
        for (uint32_t i = 0; i < rf->cbuf_count; i++) {
            const NvshCbuf *q = &rf->cbufs[i];
            Range u = q->bank >= 3 && q->bank - 3 < 18 ? st->ubo[1][q->bank - 3] : (Range){0, 0};
            const float *f = u.addr ? nvn_gpu_cpu(u.addr, 32) : 0;
            rt_log("  fs cbuf bank %u size %u: bound 0x%llx +0x%llx: %g %g %g %g %g %g %g %g", q->bank, q->size, (unsigned long long)u.addr,
                   (unsigned long long)u.size, f ? f[0] : -1, f ? f[1] : -1, f ? f[2] : -1, f ? f[3] : -1, f ? f[4] : -1, f ? f[5] : -1,
                   f ? f[6] : -1, f ? f[7] : -1);
        }
        for (int sx = 0; sx < 2; sx++) {
            const NvshCacheReflect *rr = refl[sx];
            for (uint32_t i = 0; i < rr->texture_count; i++) {
                const NvshTexture *tx = &rr->textures[i];
                uint64_t hd = tx->handle_bank == 2 && tx->handle_offset >= 32 ? st->tex[sx][(tx->handle_offset - 32) / 8 & 31] : 0;
                uint32_t vv[4] = {0};
                TexImage *ti2 = handle_texture_view(c, st, hd, 0, vv);
                rt_log("    view %08x %08x %08x %08x", vv[0], vv[1], vv[2], vv[3]);
                rt_log("  %s texture %u: bank %u off 0x%x dim %u flags %u: handle 0x%llx -> %s %ux%u fmt %u (drawn %llu, uploaded %d, storage 0x%llx)",
                       sx ? "fs" : "vs", i, tx->handle_bank, tx->handle_offset, tx->dim, tx->flags, (unsigned long long)hd, ti2 ? "image" : "none",
                       ti2 ? ti2->w : 0, ti2 ? ti2->h : 0, ti2 ? ti2->format : 0, ti2 ? (unsigned long long)ti2->drawn : 0ull, ti2 ? ti2->uploaded : -1,
                       ti2 ? (unsigned long long)ti2->info.storage : 0ull);

            }
        }
        rt_log("  viewport %g %g %g %g (have %d) scissor %d %d %d %d (have %d) depth %g..%g poly 0x%x depth0 0x%x", st->vp[0], st->vp[1],
               st->vp[2], st->vp[3], st->have_vp, st->sc[0], st->sc[1], st->sc[2], st->sc[3], st->have_sc, st->dn, st->df, st->poly, st->depth0);
    }
    last_draw_vs = vs; last_draw_fs = fs;
    set = desc_set(L->dsl, wr, nwr);
    if (!set) { skip(st, SK_DATA, &skip_data); return; }
    /* Binds and dynamic state that equal what this command buffer has bound are not repeated (D-043). */
    if (gs.pipe != p) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p); gs.pipe = p; }
    if (gs.set != set || gs.pl != L->pl) { vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, L->pl, 0, 1, &set, 0, NULL); gs.set = set; gs.pl = L->pl; }
    if (nvb && (gs.first_vb != first_vb || gs.nvb != nvb || memcmp(gs.vbufs, vbufs, nvb * sizeof *vbufs) || memcmp(gs.voffs, voffs, nvb * sizeof *voffs))) {
        vkCmdBindVertexBuffers(cb, first_vb, nvb, vbufs, voffs);
        gs.first_vb = first_vb; gs.nvb = nvb;
        memcpy(gs.vbufs, vbufs, nvb * sizeof *vbufs);
        memcpy(gs.voffs, voffs, nvb * sizeof *voffs);
    }
    /* Viewport and scissor (D-035): memory layout as NVN's. Upper-left origin: flipped viewport
     * (negative height); lower-left: as given. */
    float vx = st->have_vp ? st->vp[0] : 0, vy = st->have_vp ? st->vp[1] : 0;
    float vw = st->have_vp ? st->vp[2] : (float)tw, vh = st->have_vp ? st->vp[3] : (float)th;
    if (dbg_on() >= 2) { vx = 0; vy = 0; vw = (float)tw; vh = (float)th; }
    VkViewport vp = origin_mode == 1 ? (VkViewport){vx, vy + vh, vw, -vh, st->dn, st->df} : (VkViewport){vx, vy, vw, vh, st->dn, st->df};
    if (vp.minDepth < 0) vp.minDepth = 0;
    if (vp.maxDepth > 1) vp.maxDepth = 1;
    if (!gs.have_vp || memcmp(&gs.vp, &vp, sizeof vp)) { vkCmdSetViewport(cb, 0, 1, &vp); gs.vp = vp; gs.have_vp = 1; }
    VkRect2D sc = {{0, 0}, {tw, th}};
    if (st->have_sc) {
        int32_t x = st->sc[0] < 0 ? 0 : st->sc[0], y = st->sc[1] < 0 ? 0 : st->sc[1];
        int32_t w2 = st->sc[2], h2 = st->sc[3];
        if (x + w2 > (int32_t)tw) w2 = (int32_t)tw - x;
        if (y + h2 > (int32_t)th) h2 = (int32_t)th - y;
        sc = (VkRect2D){{x, y}, {w2 > 0 ? (uint32_t)w2 : 0, h2 > 0 ? (uint32_t)h2 : 0}};
    }
    if (dbg_on() >= 2) sc = (VkRect2D){{0, 0}, {tw, th}};
    if (!gs.have_sc || memcmp(&gs.sc, &sc, sizeof sc)) { vkCmdSetScissor(cb, 0, 1, &sc); gs.sc = sc; gs.have_sc = 1; }
    if (!gs.have_dyn || memcmp(gs.blend_color, st->blend_color, sizeof gs.blend_color)) {
        vkCmdSetBlendConstants(cb, st->blend_color);
        memcpy(gs.blend_color, st->blend_color, sizeof gs.blend_color);
    }
    if (!gs.have_dyn || memcmp(gs.stencil, st->stencil, sizeof gs.stencil)) {
        for (int f = 0; f < 2; f++) {
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            vkCmdSetStencilReference(cb, face, st->stencil[0][f]);
            vkCmdSetStencilCompareMask(cb, face, st->stencil[1][f]);
            vkCmdSetStencilWriteMask(cb, face, st->stencil[2][f]);
        }
        memcpy(gs.stencil, st->stencil, sizeof gs.stencil);
    }
    gs.have_dyn = 1;
    uint32_t inst = d->instances ? d->instances : 1;
    if (d->indirect_addr) {
        if (d->indexed) bind_index(cb, ibuf, ioff, itype);
        if (d->count_addr && vk.draw_indirect_count && vkCmdDrawIndexedIndirectCount && d->indexed)
            vkCmdDrawIndexedIndirectCount(cb, indbuf, indoff, cntbuf, cntoff, d->max_draws, d->stride);
        else if (d->indexed && d->count_addr) {
            /* No indirect count on this device: the count is read now (written by the CPU or an earlier submit). */
            const uint32_t *cnt = gpu_read(d->count_addr, 4);
            uint32_t n = cnt ? *cnt : 0;
            if (n > d->max_draws) n = d->max_draws;
            if (n) vkCmdDrawIndexedIndirect(cb, indbuf, indoff, n, d->stride);
        } else if (d->indexed)
            vkCmdDrawIndexedIndirect(cb, indbuf, indoff, d->max_draws ? d->max_draws : 1, d->stride);
        else
            vkCmdDrawIndirect(cb, indbuf, indoff, d->max_draws ? d->max_draws : 1, d->stride);
        draws_done++;
        indirect_done++;
        if (st->n && st->color[0]) st->color[0]->drawn++;
        return;
    }
    if (d->indexed) {
        bind_index(cb, ibuf, ioff, itype);
        vkCmdDrawIndexed(cb, d->count, inst, 0, d->base_vertex, d->base_instance);
    } else {
        vkCmdDraw(cb, d->count, inst, d->first, d->base_instance);
    }
    draws_done++;
    if (st->n && st->color[0]) st->color[0]->drawn++;
}

/* ---- mesh-shader draws (D-045) ----
 * nvnCommandBufferDrawMeshTasks(first, count) runs `count` workgroups of the bound task stage, each
 * of which launches mesh workgroups, or of the mesh stage when the program has none. On Vulkan:
 * VK_EXT_mesh_shader, one graphics pipeline of task (optional), mesh and fragment stages, the
 * translated modules linked per pipeline (runtime/mesh_link.c): the mesh module's vertex and
 * primitive limits and its per-primitive outputs come from the program's control section and its
 * per-primitive header (runtime/shaders.h), and the fragment inputs those outputs feed become
 * PerPrimitiveEXT. Bindings: the mesh stage's as the vertex stage's, the fragment stage's at
 * FS_BIND, the task stage's at TS_BIND, from the bindings of NVN stages 7, 1 and 6.
 * Switches: MKW_NO_MESH (or <game>/nomesh.txt: the extension is not even enabled),
 * MKW_SKIP_MESH=<mesh cache entry>,... (<game>/skipmesh.txt; -1 = all), MKW_MESH_LOG=<n> (the first
 * n program combinations drawn described; <game>/meshlog.txt = 20), MKW_MESH_DRYRUN=<dir> (on a device without mesh shaders:
 * every program combination drawn is linked as it would be and the modules written there for
 * spirv-val; game-derived files, so a directory outside the repository). Nothing here has run on
 * a device yet (MoltenVK has no mesh shaders): UNVERIFIED on the PS5. */
#define TS_BIND 256
static uint64_t mesh_done, mesh_nodev, mesh_refused, mesh_first, mesh_skiplist;
static uint64_t mesh_submit0;  /* mesh_done when the current submit began */
static int last_mesh[3] = {-1, -1, -1};  /* task, mesh, fragment entries of the last mesh draw (diagnostics) */
#define MESH_TRACE 64
static int mesh_trace[MESH_TRACE][3];  /* the same for the current submit's first mesh draws (GPU failure report) */

static int mesh_on(void) { return vk.mesh && vkCmdDrawMeshTasksEXT; }
static const char *mesh_dry(void) {
    static const char *dir;
    static int init;
    if (!init) { init = 1; dir = getenv("MKW_MESH_DRYRUN"); }
    return !mesh_on() && dir && *dir ? dir : NULL;
}

static void mesh_bind(State *st, const ShaderProgram *sp, uint32_t i) {
    int k = sp->stage[i] == NVSH_STAGE_MESH;
    st->ms[k].local = sp->local[i][0];
    st->ms[k].payload = sp->ms_payload[i];
    st->ms[k].vertices = sp->ms_vertices[i];
    st->ms[k].primitives = sp->ms_primitives[i];
    st->ms[k].topology = sp->ms_topology[i];
    st->ms[k].has_task = sp->ms_has_task[i];
    st->ms[k].npp = sp->ms_npp[i];
    memcpy(st->ms[k].pp, sp->ms_pp[i], sizeof st->ms[k].pp);
}

/* What a mesh pipeline is made from besides the draw state (in its PKey: vs = the mesh entry,
 * topology = MESH_TOPOLOGY, these words in attr_off / stride). */
#define MESH_TOPOLOGY 0x4853454du
struct MeshPipe {
    int32_t ts, ms, fs;                  /* cache entries; ts -1: no task stage */
    uint32_t tlocal, mlocal;             /* workgroup sizes */
    uint32_t payload_words, vertices, primitives;
    uint32_t nv, npp;                    /* per-vertex output slots (reflection), per-primitive outputs */
    uint8_t pp[NVSH_MESH_PERPRIM];       /* generic * 4 + component of per-primitive output j */
};
struct MeshBuild {  /* what the stage descriptions point at until the pipeline is created */
    uint32_t tspec[4], mspec[9];
    VkSpecializationMapEntry tme[4], mme[9];
    VkSpecializationInfo tsi, msi;
};
static MeshBuild *mesh_build_new(void) { return calloc(1, sizeof(MeshBuild)); }

/* Linked modules, by (cache entry, kind: 0 task, 1 mesh, 2 fragment, link parameters). */
typedef struct { int32_t entry; uint32_t kind; uint64_t key; VkShaderModule m; } MeshMod;
static MeshMod *mesh_mods;
static uint32_t nmesh_mods, cap_mesh_mods;
static VkShaderModule mesh_mod_find(int entry, uint32_t kind, uint64_t key) {
    for (uint32_t i = 0; i < nmesh_mods; i++)
        if (mesh_mods[i].entry == entry && mesh_mods[i].kind == kind && mesh_mods[i].key == key) return mesh_mods[i].m;
    return VK_NULL_HANDLE;
}
static VkShaderModule mesh_mod_make(int entry, uint32_t kind, uint64_t key, const uint32_t *w, uint32_t nw) {
    uint32_t *nofc = NULL;  /* without the float-controls mode where the device lacks it (D-046) */
    if (!vk.float_preserve && (nofc = malloc((size_t)nw * 4))) {
        memcpy(nofc, w, (size_t)nw * 4);
        nw = (uint32_t)nvsh_float_controls_strip(nofc, nw);
        w = nofc;
    }
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = (size_t)nw * 4, .pCode = w};
    VkShaderModule m = VK_NULL_HANDLE;
    if (mesh_dry()) {  /* written out instead of given to the device */
        char path[600];
        snprintf(path, sizeof path, "%s/%s-%d-%016llx.spv", mesh_dry(), kind == 0 ? "task" : kind == 1 ? "mesh" : "frag", entry, (unsigned long long)key);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(w, 4, nw, f); fclose(f); }
        m = (VkShaderModule)(uintptr_t)1;
    } else if (vkCreateShaderModule(vk.dev, &ci, NULL, &m)) { free(nofc); return VK_NULL_HANDLE; }
    free(nofc);
    if (nmesh_mods == cap_mesh_mods) {
        cap_mesh_mods = cap_mesh_mods ? cap_mesh_mods * 2 : 64;
        mesh_mods = realloc(mesh_mods, cap_mesh_mods * sizeof *mesh_mods);
    }
    mesh_mods[nmesh_mods++] = (MeshMod){entry, kind, key, m};
    return m;
}

/* The pipeline's stages (task, mesh, fragment), 0 when they cannot be made. */
static uint32_t mesh_stages(const MeshPipe *mp, MeshBuild *mb, VkPipelineShaderStageCreateInfo *stages) {
    static int logged;
    const uint32_t *wt = NULL, *wm = NULL, *wf = NULL;
    uint32_t nt = 0, nm = 0, nf = 0;
    const NvshCacheReflect *rt = mp->ts >= 0 ? shader_get(mp->ts, &wt, &nt) : NULL;
    const NvshCacheReflect *rm = shader_get(mp->ms, &wm, &nm), *rf = shader_get(mp->fs, &wf, &nf);
    if (!rm || !wm || !rf || !wf || (mp->ts >= 0 && (!rt || !wt))) return 0;
    /* Where each per-primitive placeholder of the mesh module goes: output j to its generic's
     * location and component, the unused ones to locations nothing else uses. */
    uint8_t loc[MESH_LINK_MAX], comp[MESH_LINK_MAX];
    uint32_t vertex_locs = 0, prim_locs = 0;
    for (uint32_t i = 0; i < rm->output_count; i++) vertex_locs |= 1u << (rm->outputs[i].location & 31);
    for (uint32_t j = 0; j < mp->npp; j++) {
        loc[j] = mp->pp[j] >> 2;
        comp[j] = mp->pp[j] & 3;
        prim_locs |= 1u << loc[j];
    }
    if (vertex_locs & prim_locs) {
        if (logged++ < 8) rt_log("nvn-vk: mesh entry %d: outputs both per vertex and per primitive at one location (0x%x, 0x%x)", mp->ms, vertex_locs, prim_locs);
        return 0;
    }
    uint32_t j = mp->npp;
    for (int l = 31; l >= 0 && j < MESH_LINK_MAX; l--)
        if (!((vertex_locs | prim_locs) >> l & 1))
            for (uint32_t k = 0; k < 4 && j < MESH_LINK_MAX; k++, j++) { loc[j] = (uint8_t)l; comp[j] = (uint8_t)k; }
    if (j < MESH_LINK_MAX) return 0;
    uint32_t n = 0;
    static const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rs32 = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = 32};
    /* 32-lane subgroups where the code uses cross-lane operations (D-041). A task or mesh workgroup
     * of at most 32 threads sees the same lanes in a wider subgroup (UNVERIFIED), so it runs there
     * too; a larger one, or a fragment stage, does not. */
    const NvshCacheReflect *refl[3] = {rt, rm, rf};
    const VkShaderStageFlagBits bit[3] = {VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const uint32_t local[3] = {mp->tlocal, mp->mlocal, ~0u};
    const void *next[3] = {NULL, NULL, NULL};
    for (int s = 0; s < 3; s++) {
        if (!refl[s] || !(refl[s]->notes & NVSH_NOTE_SUBGROUP) || vk.subgroup_size == 32) continue;
        /* MKW_MESH_NO32 / game/meshno32.txt: task and mesh stages of at most 32 threads keep the
         * device's subgroup size (diagnostics: 32-lane geometry waves are suspected of hanging
         * the PS5's GPU when a mesh workgroup outputs primitives). */
        static int no32 = -1;
        if (no32 < 0) no32 = getenv("MKW_MESH_NO32") != 0;
        if (no32 && s < 2 && local[s] <= 32) continue;
        if (vk.subgroup32 & bit[s]) next[s] = &rs32;
        else if (local[s] > 32) {
            if (logged++ < 8) rt_log("nvn-vk: mesh pipeline %d/%d/%d: stage %d uses 32-lane subgroup operations; this device cannot require 32 lanes: not run", mp->ts, mp->ms, mp->fs, s);
            return 0;
        }
    }
    if (mp->ts >= 0) {
        VkShaderModule m = mesh_mod_find(mp->ts, 0, 0);
        if (!m) {
            uint32_t *code = malloc((size_t)nt * 4);
            if (!code) return 0;
            memcpy(code, wt, (size_t)nt * 4);
            mesh_link_bindings(code, nt, TS_BIND);
            m = mesh_mod_make(mp->ts, 0, 0, code, nt);
            free(code);
        }
        if (!m) return 0;
        mb->tspec[0] = mp->tlocal; mb->tspec[1] = 1; mb->tspec[2] = 1; mb->tspec[3] = mp->payload_words;
        static const uint32_t ids[4] = {0, 1, 2, 6};
        for (uint32_t i = 0; i < 4; i++) mb->tme[i] = (VkSpecializationMapEntry){ids[i], 4 * i, 4};
        mb->tsi = (VkSpecializationInfo){4, mb->tme, sizeof mb->tspec, mb->tspec};
        stages[n++] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = next[0],
                                                        .stage = VK_SHADER_STAGE_TASK_BIT_EXT, .module = m, .pName = "main", .pSpecializationInfo = &mb->tsi};
    }
    {
        uint32_t words[4 + 2 * MESH_LINK_MAX / 4] = {mp->vertices, mp->primitives, mp->npp, 0};
        memcpy(words + 4, loc, sizeof loc);
        memcpy(words + 4 + MESH_LINK_MAX / 4, comp, sizeof comp);
        uint64_t key = nvsh_cache_hash(words, sizeof words);
        VkShaderModule m = mesh_mod_find(mp->ms, 1, key);
        if (!m) {
            uint32_t *code = malloc((size_t)nm * 4);
            if (!code) return 0;
            memcpy(code, wm, (size_t)nm * 4);
            if (mesh_link_mesh(code, nm, mp->vertices, mp->primitives, loc, comp, mp->npp)) m = mesh_mod_make(mp->ms, 1, key, code, nm);
            else if (logged++ < 8) rt_log("nvn-vk: mesh entry %d: its module is not a translated mesh module", mp->ms);
            free(code);
        }
        if (!m) return 0;
        /* Specialization constants (gfx/shader/include/nvsh.h): the output memory is the vertex
         * blocks, then the per-primitive blocks. */
        uint32_t outmem = (mp->vertices + 31) / 32 * mp->nv * 32 + (mp->primitives + 31) / 32 * mp->npp * 32;
        /* MKW_MESH_DEBUG=3 (diagnostics): a module without per-primitive outputs writes its first
         * placeholder anyway (the PS5 hung on exactly the mesh programs that have none). */
        static int dbg3 = -1;
        if (dbg3 < 0) dbg3 = getenv("MKW_MESH_DEBUG") && atoi(getenv("MKW_MESH_DEBUG")) == 3;
        uint32_t npp_spec = dbg3 && !mp->npp ? 1 : mp->npp;
        const uint32_t v[9] = {mp->mlocal, 1, 1, mp->vertices, mp->primitives, mp->payload_words, outmem ? outmem : 1, npp_spec, 3 * mp->primitives};
        static const uint32_t ids[9] = {0, 1, 2, 4, 5, 6, 7, 8, 9};
        for (uint32_t i = 0; i < 9; i++) { mb->mspec[i] = v[i]; mb->mme[i] = (VkSpecializationMapEntry){ids[i], 4 * i, 4}; }
        mb->msi = (VkSpecializationInfo){9, mb->mme, sizeof mb->mspec, mb->mspec};
        stages[n++] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = next[1],
                                                        .stage = VK_SHADER_STAGE_MESH_BIT_EXT, .module = m, .pName = "main", .pSpecializationInfo = &mb->msi};
    }
    {
        VkShaderModule m = prim_locs ? mesh_mod_find(mp->fs, 2, prim_locs) : mesh_dry() ? (VkShaderModule)(uintptr_t)1 : shader_module(mp->fs, 1);
        if (!m && prim_locs) {
            uint32_t n2 = 0;
            uint32_t *code = mesh_link_fragment(wf, nf, prim_locs, &n2);
            if (code) {
                mesh_link_bindings(code, n2, FS_BIND);
                m = mesh_mod_make(mp->fs, 2, prim_locs, code, n2);
                free(code);
            } else if (logged++ < 8) rt_log("nvn-vk: fragment entry %d: no per-primitive inputs at locations 0x%x to link", mp->fs, prim_locs);
        }
        if (!m) return 0;
        stages[n++] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = next[2],
                                                        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = m, .pName = "main"};
    }
    return n;
}

/* One descriptor set for the three stages. */
typedef struct { int ts, ms, fs; DLayout *L; } MeshLayout;
static MeshLayout *mesh_layouts;
static uint32_t nmesh_layouts, cap_mesh_layouts;
static DLayout *mesh_layout(int ts, int ms, int fs) {
    for (uint32_t i = 0; i < nmesh_layouts; i++)
        if (mesh_layouts[i].ts == ts && mesh_layouts[i].ms == ms && mesh_layouts[i].fs == fs) return mesh_layouts[i].L;
    DLayout *L = calloc(1, sizeof *L);
    if (!L) return 0;
    L->vs = ms; L->fs = fs;
    const int ents[3] = {ms, fs, ts};
    const VkShaderStageFlags flags[3] = {VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_TASK_BIT_EXT};
    const uint32_t bases[3] = {0, FS_BIND, TS_BIND};
    int full = 0;
    for (int k = 0; k < 3; k++) {
        const NvshCacheReflect *r = ents[k] >= 0 ? shader_get(ents[k], 0, 0) : NULL;
        if (!r) continue;
        for (uint32_t i = 0; i < r->cbuf_count; i++) {
            if (L->nb == 96) { full = 1; break; }
            L->b[L->nb++] = (VkDescriptorSetLayoutBinding){bases[k] + r->cbufs[i].binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, flags[k], NULL};
        }
        for (uint32_t i = 0; i < r->texture_count; i++) {
            if (L->nb == 96) { full = 1; break; }
            L->b[L->nb++] = (VkDescriptorSetLayoutBinding){bases[k] + r->textures[i].binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, flags[k], NULL};
        }
        for (uint32_t i = 0; i < 32; i++) {
            if (!(r->ssbo_mask >> i & 1)) continue;
            if (L->nb == 96) { full = 1; break; }
            L->b[L->nb++] = (VkDescriptorSetLayoutBinding){bases[k] + 96 + i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, flags[k], NULL};
        }
    }
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = L->nb, .pBindings = L->b};
    VkPipelineLayoutCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &L->dsl};
    if (full || vkCreateDescriptorSetLayout(vk.dev, &dci, NULL, &L->dsl) || vkCreatePipelineLayout(vk.dev, &pci, NULL, &L->pl)) { free(L); L = 0; }
    if (nmesh_layouts == cap_mesh_layouts) {
        cap_mesh_layouts = cap_mesh_layouts ? cap_mesh_layouts * 2 : 64;
        mesh_layouts = realloc(mesh_layouts, cap_mesh_layouts * sizeof *mesh_layouts);
    }
    mesh_layouts[nmesh_layouts++] = (MeshLayout){ts, ms, fs, L};  /* a failure is remembered too */
    return L;
}

/* One stage's descriptor writes, as do_draw makes them for the vertex and fragment stages (a copy,
 * so that function stays as it is): ns the NVN stage whose bindings it uses, hw its hardware stage,
 * base its binding offset, table the bank-0 offset of its storage-buffer table (0: bank 0 reads as
 * zeros, as in do_draw; task and mesh programs get the bound ranges there, 64-bit address then
 * 32-bit size per slot, as compute programs do). 0 when the staging buffer is full. */
typedef struct { VkWriteDescriptorSet wr[192]; VkDescriptorBufferInfo bi[192]; VkDescriptorImageInfo ii[192]; uint32_t n; } MeshWrites;
static int mesh_stage_writes(CpuState *c, State *st, const NvshCacheReflect *r, int entry, int ns, int hw, uint32_t base, uint32_t table,
                             VkDescriptorSet set, MeshWrites *q) {
    for (uint32_t i = 0; i < r->cbuf_count && q->n < 192; i++) {
        const NvshCbuf *cb_ = &r->cbufs[i];
        uint64_t off = ~0ull, range = cb_->size ? cb_->size : 16;
        VkBuffer dbuf = stg_buf;
        if (range > 65536) range = 65536;
        if (cb_->bank >= 3 && cb_->bank - 3 < 18) {
            Range u = st->ubo[ns][cb_->bank - 3];
            VkBuffer pb;
            uint64_t po, pn = u.size < range ? u.size : range;
            if (u.addr && pn && ubo_in_place(u.addr, pn) && pool_range(u.addr, pn, align_ubo(), &pb, &po)) {
                dbuf = pb;
                off = po;
                range = (pn + 15) & ~15ull;
            } else if (u.addr && u.size) {  /* copied at replay, shared within the submit, as in do_draw (D-043) */
                off = stg_copy(u.addr, pn, align_ubo());
                if (off != ~0ull && pn < range) {
                    int fresh;
                    uint64_t o2 = blk_get(4, u.addr, (uint32_t)range, &pn, 1, align_ubo(), &fresh);
                    if (o2 != ~0ull && fresh) { memcpy(stg_map + o2, stg_map + off, pn); memset(stg_map + o2 + pn, 0, range - pn); }
                    if (o2 != ~0ull) off = o2;
                }
            }
        } else {
            off = stg_alloc(range, align_ubo());
            if (off != ~0ull) {
                uint8_t *t = stg_map + off;
                memset(t, 0, range);
                if (cb_->bank == 1) {
                    uint64_t n = st->bank1_size[hw] < range ? st->bank1_size[hw] : range;
                    if (st->bank1[hw] && n) memcpy(t, (const void *)(uintptr_t)st->bank1[hw], n);
                } else if (cb_->bank == 2) {
                    for (uint32_t slot = 0; slot < 32 && 32 + 8 * slot + 8 <= range; slot++) memcpy(t + 32 + 8 * slot, &st->tex[ns][slot], 8);
                } else if (cb_->bank == 0 && table) {
                    for (uint32_t slot = 0; slot < 16 && table + 16 * slot + 12 <= range; slot++) {
                        Range sb = st->ssbo[ns][slot];
                        uint32_t sz = sb.size > 0xffffffffull ? 0xffffffffu : (uint32_t)sb.size;
                        memcpy(t + table + 16 * slot, &sb.addr, 8);
                        memcpy(t + table + 16 * slot + 8, &sz, 4);
                    }
                }
            }
        }
        if (off == ~0ull) {  /* nothing bound: zeros */
            off = stg_alloc(range, align_ubo());
            if (off == ~0ull) return 0;
            memset(stg_map + off, 0, range);
        }
        q->bi[q->n] = (VkDescriptorBufferInfo){dbuf, off, range};
        q->wr[q->n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = base + cb_->binding,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &q->bi[q->n]};
        q->n++;
    }
    for (uint32_t i = 0; i < r->texture_count && q->n < 192; i++) {
        const NvshTexture *tx = &r->textures[i];
        uint64_t handle = 0;
        if (tx->handle_bank == 2 && tx->handle_offset >= 32 && (tx->handle_offset - 32) / 8 < 32) handle = st->tex[ns][(tx->handle_offset - 32) / 8];
        uint32_t tview[4] = {0};
        TexImage *t = handle_texture_view(c, st, handle, 0, tview);
        VkImageViewType vt = tx->dim == NVSH_TEX_3D ? VK_IMAGE_VIEW_TYPE_3D
                             : tx->dim == NVSH_TEX_CUBE ? (tx->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                             : tx->dim == NVSH_TEX_1D ? (tx->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                             : tx->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        VkImageView v = t && !(t->aspect & VK_IMAGE_ASPECT_STENCIL_BIT && !(t->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) ? image_view_v(t, vt, tview) : VK_NULL_HANDLE;
        if (!v) {
            standins++;
            if (!handle) si_nohandle++;
            else if (!t) si_noimage++;
            else si_noview++;
            VkImageViewType dt = vt == VK_IMAGE_VIEW_TYPE_3D || vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_VIEW_TYPE_2D : vt;
            v = dummy_ready > 0 ? image_view(&dummy, dt) : VK_NULL_HANDLE;
            if (!v) return 0;
        }
        PoolEnt se;
        static const uint32_t def_sampler[6] = {0, 0x447a0000u /* 1000.0 */, 0, 0x3f800000u, 0x08110111u, 0};
        const uint32_t *sw = pool_get(1, st->smppool, (uint32_t)(handle >> 20) & 0xfff, &se) ? se.w : def_sampler;
        q->ii[q->n] = (VkDescriptorImageInfo){sampler_for(sw), v, VK_IMAGE_LAYOUT_GENERAL};
        q->wr[q->n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = base + tx->binding,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &q->ii[q->n]};
        q->n++;
    }
    for (uint32_t i = 0; i < 32 && q->n < 192; i++) {  /* storage buffers (slots 16..: uniform buffers read as storage) */
        if (!(r->ssbo_mask >> i & 1)) continue;
        Range sb = i < 16 ? st->ssbo[ns][i] : st->ubo[ns][i - 16];
        uint64_t sa = (uint64_t)vk.props.limits.minStorageBufferOffsetAlignment;
        if (sa < 16) sa = 16;
        uint64_t n = sb.size ? (sb.size > (64ull << 20) ? (64ull << 20) : sb.size) : 0;
        VkBuffer sbuf = stg_buf;
        uint64_t off = ~0ull;
        if (sb.addr && n && pool_range(sb.addr, n, sa, &sbuf, &off)) {
            if (i < 16 && (r->ssbo_written >> i & 1)) gpu_wrote(sb.addr, n);  /* D-043: CPU reads of it wait for this work */
        } else {
            sbuf = stg_buf;
            off = sb.addr && n ? stg_copy(sb.addr, n, sa) : ~0ull;  /* reads only: writes are lost */
            static int logged;
            if ((r->ssbo_written >> i & 1) && logged++ < 8)
                rt_log("nvn-vk: mesh pipeline entry %d writes storage buffer %u (0x%llx +0x%llx) that is not in an imported pool", entry, i,
                       (unsigned long long)sb.addr, (unsigned long long)sb.size);
        }
        if (off == ~0ull) {  /* nothing bound: one zero word */
            n = 16;
            off = stg_alloc(n, sa);
            if (off == ~0ull) return 0;
            memset(stg_map + off, 0, n);
        }
        q->bi[q->n] = (VkDescriptorBufferInfo){sbuf, off, (n + 3) & ~3ull};
        q->wr[q->n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = base + 96 + i,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &q->bi[q->n]};
        q->n++;
    }
    return 1;
}

/* The device's limits against what the programs declare; a refusal is logged once per mesh entry. */
static int mesh_limits_ok(const MeshPipe *mp) {
    const VkPhysicalDeviceMeshShaderPropertiesEXT *l = &vk.mesh_props;
    uint64_t payload = (uint64_t)mp->payload_words * 4;
    uint64_t outmem = (uint64_t)((mp->vertices + 31) / 32 * mp->nv * 32 + (mp->primitives + 31) / 32 * mp->npp * 32);
    uint64_t shared = (outmem + 3ull * mp->primitives + 1) * 4;  /* the output memory, the index bytes (a word each), the count */
    const char *why = mp->ts >= 0 && vk.mesh < 2 ? "no task shaders" : !mp->vertices || !mp->primitives ? "no vertex or primitive limit"
                      : mp->vertices > l->maxMeshOutputVertices ? "vertices" : mp->primitives > l->maxMeshOutputPrimitives ? "primitives"
                      : mp->mlocal > l->maxMeshWorkGroupInvocations || mp->mlocal > l->maxMeshWorkGroupSize[0] ? "mesh workgroup size"
                      : shared > l->maxMeshSharedMemorySize ? "mesh shared memory"
                      : shared + payload > l->maxMeshPayloadAndSharedMemorySize ? "mesh payload and shared memory"
                      : mp->ts >= 0 && (mp->tlocal > l->maxTaskWorkGroupInvocations || mp->tlocal > l->maxTaskWorkGroupSize[0]) ? "task workgroup size"
                      : mp->ts >= 0 && (payload > l->maxTaskPayloadSize || payload + 4 > l->maxTaskPayloadAndSharedMemorySize) ? "task payload"
                      : mp->ts >= 0 && mp->tlocal > l->maxMeshWorkGroupCount[0] ? "mesh workgroups per task" : NULL;
    if (!why) return 1;
    static int32_t seen[64];
    static uint32_t nseen;
    for (uint32_t i = 0; i < nseen; i++) if (seen[i] == mp->ms) return 0;
    if (nseen < 64) {
        seen[nseen++] = mp->ms;
        rt_log("nvn-vk: mesh entry %d (task %d) is over this device's limits (%s): %u vertices, %u primitives, workgroups %u / %u, %llu bytes shared, %llu payload: not drawn",
               mp->ms, mp->ts, why, mp->vertices, mp->primitives, mp->tlocal, mp->mlocal, (unsigned long long)shared, (unsigned long long)payload);
    }
    return 0;
}

/* The task (0), mesh (1) and fragment (2) entries and reflections for a mesh draw with the bound
 * programs; the skip reason (SK_*) or -1 when they can be drawn. */
static int mesh_shaders(const State *st, int ent[3], const NvshCacheReflect *refl[3]) {
    ent[0] = st->ms[1].has_task ? st->entry[NVSH_STAGE_TASK] : -1;
    ent[1] = st->entry[NVSH_STAGE_MESH];
    ent[2] = st->entry[NVSH_STAGE_FRAGMENT];
    refl[0] = NULL;
    if (ent[1] < 0 || ent[2] < 0 || (st->ms[1].has_task && ent[0] < 0)) return SK_NO_SHADER;
    static const uint32_t want[3] = {NVSH_STAGE_TASK, NVSH_STAGE_MESH, NVSH_STAGE_FRAGMENT};
    for (int s = 0; s < 3; s++) {
        if (ent[s] < 0) continue;
        const uint32_t *w;
        uint32_t nw;
        refl[s] = shader_get(ent[s], &w, &nw);
        if (!refl[s] || !w) { block_count(ent[s]); return SK_UNTRANSLATED; }
        if (refl[s]->stage != want[s] || (s < 2 && refl[s]->image_count)) return SK_UNTRANSLATED;  /* a cache from before D-045, or images */
    }
    return -1;
}

/* What a mesh draw is given, as the CPU sees it when the draw is replayed (diagnostics, as CsTrace
 * for dispatches): the uniform buffers its task and mesh programs read (first 8 words) and their
 * storage buffers (first 4 words). A count or a bound read from one of these decides what the
 * programs do. */
typedef struct {
    int ent[3];
    uint32_t first, count, tlocal, mlocal, vertices, primitives, npp;
    uint32_t nb;
    struct { uint8_t stage, ssbo, index, have, upd; uint64_t addr; uint32_t size, w[8]; } b[16];
} MeshTrace;
static MeshTrace mesh_inputs[MESH_TRACE];  /* of the current submit's first mesh draws, as mesh_trace */
static void mesh_capture(MeshTrace *q, const State *st, const int ent[3], const NvshCacheReflect *const refl[3], uint32_t first, uint32_t count) {
    memset(q, 0, sizeof *q);
    memcpy(q->ent, ent, sizeof q->ent);
    q->first = first; q->count = count;
    q->tlocal = ent[0] >= 0 ? st->ms[0].local : 0; q->mlocal = st->ms[1].local;
    q->vertices = st->ms[1].vertices; q->primitives = st->ms[1].primitives; q->npp = st->ms[1].npp;
    for (int s = 0; s < 2; s++) {
        const NvshCacheReflect *r = refl[s];
        int ns = s ? NVN_MESH : NVN_TASK;
        for (uint32_t i = 0; r && i < r->cbuf_count + 32 && q->nb < 16; i++) {
            int ssbo = i >= r->cbuf_count;
            uint32_t index;
            Range u;
            if (!ssbo) {
                if (r->cbufs[i].bank < 3 || r->cbufs[i].bank - 3 >= 18) continue;
                index = r->cbufs[i].bank - 3;
                u = st->ubo[ns][index];
            } else {
                index = i - r->cbuf_count;
                if (!(r->ssbo_mask >> index & 1)) continue;
                u = index < 16 ? st->ssbo[ns][index] : st->ubo[ns][index - 16];
            }
            uint32_t k = q->nb++, nw = ssbo ? 4 : 8;
            q->b[k].stage = (uint8_t)s; q->b[k].ssbo = (uint8_t)ssbo; q->b[k].index = (uint8_t)index;
            q->b[k].addr = u.addr; q->b[k].size = u.size > 0xffffffffull ? 0xffffffffu : (uint32_t)u.size;
            const void *src = u.addr && u.size >= 4 * nw ? nvn_gpu_cpu(u.addr, 4 * nw) : NULL;
            if (src) { memcpy(q->b[k].w, src, 4 * nw); q->b[k].have = 1; }
            for (uint32_t j = upd_trace_n > 256 ? upd_trace_n - 256 : 0; !ssbo && j < upd_trace_n; j++)
                if (upd_trace[j % 256].addr == u.addr && upd_trace[j % 256].size >= 16) { memcpy(q->b[k].w, upd_trace[j % 256].w, 16); q->b[k].have = q->b[k].upd = 1; }
        }
    }
}
static void mesh_trace_log(const MeshTrace *q, const char *what) {
    rt_log("  mesh %s: task %d (%u threads) mesh %d (%u threads, %u vertices, %u primitives, %u per primitive) fs %d: %u workgroups from %u", what, q->ent[0],
           q->tlocal, q->ent[1], q->mlocal, q->vertices, q->primitives, q->npp, q->ent[2], q->count, q->first);
    for (uint32_t k = 0; k < q->nb; k++) {
        char where[160] = "";
        if (q->b[k].addr) nvn_gpu_describe(q->b[k].addr, where, sizeof where);
        if (q->b[k].ssbo)
            rt_log("    %s storage %u 0x%llx +0x%x: %08x %08x %08x %08x%s (%s)", q->b[k].stage ? "mesh" : "task", q->b[k].index, (unsigned long long)q->b[k].addr,
                   q->b[k].size, q->b[k].w[0], q->b[k].w[1], q->b[k].w[2], q->b[k].w[3], q->b[k].have ? "" : " (unreadable)", where);
        else
            rt_log("    %s ubo %u 0x%llx +0x%x%s: %08x %08x %08x %08x %08x %08x %08x %08x%s (%s)", q->b[k].stage ? "mesh" : "task", q->b[k].index,
                   (unsigned long long)q->b[k].addr, q->b[k].size, q->b[k].upd ? " (first 4 words updated in this submit)" : "", q->b[k].w[0], q->b[k].w[1],
                   q->b[k].w[2], q->b[k].w[3], q->b[k].w[4], q->b[k].w[5], q->b[k].w[6], q->b[k].w[7], q->b[k].have ? "" : " (unreadable)", where);
    }
}

static void mesh_pipe(const State *st, const int ent[3], const NvshCacheReflect *const refl[3], MeshPipe *mp) {
    *mp = (MeshPipe){.ts = ent[0], .ms = ent[1], .fs = ent[2], .tlocal = ent[0] >= 0 ? st->ms[0].local : 0, .mlocal = st->ms[1].local,
                     .vertices = st->ms[1].vertices, .primitives = st->ms[1].primitives, .nv = refl[1]->mesh_info & 0xff, .npp = st->ms[1].npp};
    /* Task and mesh declare the same payload: the larger of the two areas, in words. */
    uint32_t pay = st->ms[1].payload;
    if (ent[0] >= 0 && st->ms[0].payload > pay) pay = st->ms[0].payload;
    mp->payload_words = pay >= 4 ? pay / 4 : 1;
    memcpy(mp->pp, st->ms[1].pp, sizeof mp->pp);
}

/* MKW_MESH_DRYRUN: each program combination once, linked as for a pipeline. */
static void mesh_dry_run(const State *st) {
    int ent[3];
    const NvshCacheReflect *refl[3];
    int why = mesh_shaders(st, ent, refl);
    static int seen[256][3], nseen;
    for (int i = 0; i < nseen; i++) if (seen[i][0] == ent[0] && seen[i][1] == ent[1] && seen[i][2] == ent[2]) return;
    if (nseen == 256) return;
    memcpy(seen[nseen++], ent, sizeof ent);
    if (why >= 0) { rt_log("mesh dry run: task %d mesh %d fs %d: %s", ent[0], ent[1], ent[2], why == SK_NO_SHADER ? "no shader" : "untranslated"); return; }
    MeshPipe mp;
    mesh_pipe(st, ent, refl, &mp);
    MeshBuild *mb = mesh_build_new();
    VkPipelineShaderStageCreateInfo stages[3];
    uint32_t n = mb && st->ms[1].topology == 3 && mp.npp <= NVSH_MESH_PERPRIM ? mesh_stages(&mp, mb, stages) : 0;
    char pp[80] = "";
    for (uint32_t j = 0, o = 0; j < mp.npp && j < NVSH_MESH_PERPRIM && o + 6 < sizeof pp; j++) o += (uint32_t)snprintf(pp + o, sizeof pp - o, " %u.%u", mp.pp[j] >> 2, mp.pp[j] & 3);
    rt_log("mesh dry run: task %d (%u threads) mesh %d (%u threads, %u vertices, %u primitives, %u vertex slots, topology %u) fs %d; payload %u words; "
           "%u per primitive:%s; %u stages linked; mesh specialization %u %u %u %u %u %u %u %u %u", ent[0], mp.tlocal, ent[1], mp.mlocal, mp.vertices,
           mp.primitives, mp.nv, st->ms[1].topology, ent[2], mp.payload_words, mp.npp, pp, n, mb ? mb->mspec[0] : 0, mb ? mb->mspec[1] : 0,
           mb ? mb->mspec[2] : 0, mb ? mb->mspec[3] : 0, mb ? mb->mspec[4] : 0, mb ? mb->mspec[5] : 0, mb ? mb->mspec[6] : 0, mb ? mb->mspec[7] : 0,
           mb ? mb->mspec[8] : 0);
    free(mb);
}

static void do_mesh_draw(CpuState *c, VkCommandBuffer cb, State *st, uint32_t first, uint32_t count) {
    if (!mesh_on()) {
        mesh_nodev++;
        skip_indirect++;
        if (mesh_dry()) mesh_dry_run(st);
        return;
    }
    int ent[3];
    const NvshCacheReflect *refl[3];
    int why = mesh_shaders(st, ent, refl);
    if (why == SK_NO_SHADER) { skip(st, SK_NO_SHADER, &skip_no_shader); return; }
    if (why >= 0) { skip(st, SK_UNTRANSLATED, &skip_untranslated); return; }
    /* The list may also hold "max=<n>" (only the first n mesh draws of the run are executed) and
     * "only=<n>" (of the draws from the n-th on, only the n-th): for finding one draw that hangs
     * the GPU by its number. Draw numbers are logged with "mesh draw #<n>" from max / only on. */
    static int skip_list[64], nskip = -1;
    static long mesh_max = -1, mesh_only = -1;
    if (nskip < 0) {
        nskip = 0;
        for (const char *e = getenv("MKW_SKIP_MESH"); e && *e && nskip < 64;) {
            if (!strncmp(e, "max=", 4)) mesh_max = atol(e + 4);
            else if (!strncmp(e, "only=", 5)) mesh_only = atol(e + 5);
            else skip_list[nskip++] = atoi(e);
            e = strchr(e, ',');
            if (e) e++;
        }
    }
    for (int k = 0; k < nskip; k++) if (skip_list[k] == ent[1] || skip_list[k] == -1) { mesh_skiplist++; skip(st, SK_MODE, &skip_mode); return; }
    {
        static uint64_t ordinal;  /* mesh draws that got this far, executed or not */
        uint64_t n = ++ordinal;
        long from = mesh_only >= 0 ? mesh_only : mesh_max;
        if (from >= 0 && (long)n + 3 >= from && (long)n <= from + 12)
        {
            rt_log("mesh draw #%llu: task %d mesh %d fs %d, %u workgroups from %u, target %ux%u", (unsigned long long)n, ent[0], ent[1], ent[2],
                   count, first, st->n && st->color[0] ? st->color[0]->w : 0, st->n && st->color[0] ? st->color[0]->h : 0);
            rt_log("  state: %u colour targets (fmt %u, %u layers, %u levels, target 0x%llx), depth %s; blend %08x %08x, colour %08x, mask %08x, depth %08x %08x, poly %08x; viewport %g %g %g %g, scissor %d %d %d %d (%d/%d), range %g..%g",
                   st->n, st->n && st->color[0] ? st->color[0]->format : 0, st->n && st->color[0] ? st->color[0]->layers : 0,
                   st->n && st->color[0] ? st->color[0]->levels : 0, st->n && st->color[0] ? (unsigned long long)st->color[0]->tex : 0ull,
                   st->depth ? "yes" : "no", st->blend[0][0], st->blend[0][1], st->color_w, st->cmask, st->depth0, st->depth1, st->poly,
                   (double)st->vp[0], (double)st->vp[1], (double)st->vp[2], (double)st->vp[3], st->sc[0], st->sc[1], st->sc[2], st->sc[3],
                   st->have_vp, st->have_sc, (double)st->dn, (double)st->df);
        }
        if ((mesh_max >= 0 && (long)n > mesh_max) || (mesh_only >= 0 && (long)n >= mesh_only && (long)n != mesh_only)) {
            mesh_skiplist++;
            skip(st, SK_MODE, &skip_mode);
            return;
        }
    }
    MeshPipe mp;
    mesh_pipe(st, ent, refl, &mp);
    /* Triangles only (every mesh of the game); a per-primitive header we cannot use; workgroups
     * numbered from `first` (Vulkan numbers them from 0): refused. */
    if (st->ms[1].topology != 3 || mp.npp > NVSH_MESH_PERPRIM || first) {
        static int logged;
        if (logged++ < 8) rt_log("nvn-vk: mesh draw refused: mesh entry %d topology %u, %u per-primitive outputs, first %u", ent[1], st->ms[1].topology, mp.npp, first);
        if (first) mesh_first++;
        mesh_refused++;
        skip(st, SK_MODE, &skip_mode);
        return;
    }
    if (!count) return;
    if (count > (ent[0] >= 0 ? vk.mesh_props.maxTaskWorkGroupCount[0] : vk.mesh_props.maxMeshWorkGroupCount[0]) || !mesh_limits_ok(&mp)) {
        mesh_refused++;
        skip(st, SK_MODE, &skip_mode);
        return;
    }
    if (!st->n && !st->depth) { skip(st, SK_TARGET, &skip_target); return; }
    PKey k;
    memset(&k, 0, sizeof k);
    k.vs = ent[1]; k.fs = ent[2]; k.topology = MESH_TOPOLOGY; k.nattr = (uint32_t)(ent[0] + 1);
    k.attr_off[0] = mp.tlocal; k.attr_off[1] = mp.mlocal; k.attr_off[2] = mp.payload_words; k.attr_off[3] = mp.vertices;
    k.attr_off[4] = mp.primitives; k.attr_off[5] = mp.npp;
    memcpy(k.stride, mp.pp, sizeof mp.pp);
    memcpy(k.blend, st->blend, sizeof k.blend);
    k.color_w = st->color_w; k.cmask = st->cmask; k.depth0 = st->depth0; k.depth1 = st->depth1; k.poly = st->poly;
    uint32_t tw = 0, th = 0;
    k.ncolor = st->n;
    for (uint32_t i = 0; i < st->n; i++) {
        k.cfmt[i] = target_ok(st->color[i]) ? st->color[i]->vkfmt : 0;
        if (st->color[i] && !tw) { tw = st->color[i]->w; th = st->color[i]->h; }
        if (st->color[i] && st->color[i]->info.samples > 1) k.samples = st->color[i]->info.samples;
    }
    if (st->depth) {
        k.dfmt = st->depth->vkfmt;
        if (!tw) { tw = st->depth->w; th = st->depth->h; }
    }
    DLayout *L = mesh_layout(ent[0], ent[1], ent[2]);
    if (!L) { skip(st, SK_UNTRANSLATED, &skip_untranslated); return; }
    VkPipeline p = pipeline_make(&k, L, &mp);
    if (!p || p == (VkPipeline)(uintptr_t)1) { skip(st, SK_PIPELINE, &skip_untranslated); return; }
    VkDescriptorSet set = alloc_set(L->dsl);
    if (!set) { skip(st, SK_DATA, &skip_data); return; }
    static MeshWrites q;  /* replay runs under vk_lock */
    q.n = 0;
    if ((ent[0] >= 0 && !mesh_stage_writes(c, st, refl[0], ent[0], NVN_TASK, NVSH_STAGE_TASK, TS_BIND, 0x670, set, &q)) ||
        !mesh_stage_writes(c, st, refl[1], ent[1], NVN_MESH, NVSH_STAGE_MESH, 0, 0x770, set, &q) ||
        !mesh_stage_writes(c, st, refl[2], ent[2], 1, NVSH_STAGE_FRAGMENT, FS_BIND, 0, set, &q)) {
        skip(st, SK_DATA, &skip_data);
        return;
    }
    if (mark_level >= 3) {  /* diagnostics: a mark per mesh draw, outside rendering, after the work before it */
        end_rendering(cb, st);
        memory_barrier(cb);
        mark(cb, MARK_MESH_SUBMIT, mark_submit, (uint32_t)(mesh_done - mesh_submit0) + 1, 2);
    }
    if (!begin_rendering(cb, st)) { skip(st, SK_TARGET, &skip_target); return; }
    static int mlog = -1;
    if (mlog < 0) mlog = getenv("MKW_MESH_LOG") ? atoi(getenv("MKW_MESH_LOG")) : 0;
    static int mlogged[64][3], nmlogged;
    int mnew = mlog > 0 && nmlogged < 64;
    for (int i = 0; mnew && i < nmlogged; i++) mnew = memcmp(mlogged[i], ent, sizeof ent) != 0;
    if (mnew) {
        memcpy(mlogged[nmlogged++], ent, sizeof ent);
        mlog--;
        char pp[80] = "";
        for (uint32_t j = 0, o = 0; j < mp.npp && o + 6 < sizeof pp; j++) o += (uint32_t)snprintf(pp + o, sizeof pp - o, " %u.%u", mp.pp[j] >> 2, mp.pp[j] & 3);
        rt_log("mesh log: %u workgroups; task %d (%u threads) mesh %d (%u threads, %u vertices, %u primitives, %u vertex slots) fs %d; payload %u words; per primitive:%s; target %ux%u fmt %u",
               count, ent[0], mp.tlocal, ent[1], mp.mlocal, mp.vertices, mp.primitives, mp.nv, ent[2], mp.payload_words, pp, tw, th, k.cfmt[0]);
        MeshTrace mq;
        mesh_capture(&mq, st, ent, refl, first, count);
        mesh_trace_log(&mq, "log");
    }
    if (mesh_done - mesh_submit0 < MESH_TRACE) mesh_capture(&mesh_inputs[mesh_done - mesh_submit0], st, ent, refl, first, count);
    last_mesh[0] = ent[0]; last_mesh[1] = ent[1]; last_mesh[2] = ent[2];
    if (mesh_done - mesh_submit0 < MESH_TRACE) memcpy(mesh_trace[mesh_done - mesh_submit0], ent, sizeof ent);
    vkUpdateDescriptorSets(vk.dev, q.n, q.wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, L->pl, 0, 1, &set, 0, NULL);
    /* Viewport, scissor and the other dynamic state: as do_draw. */
    float vx = st->have_vp ? st->vp[0] : 0, vy = st->have_vp ? st->vp[1] : 0;
    float vw = st->have_vp ? st->vp[2] : (float)tw, vh = st->have_vp ? st->vp[3] : (float)th;
    if (dbg_on() >= 2) { vx = 0; vy = 0; vw = (float)tw; vh = (float)th; }
    VkViewport vp = origin_mode == 1 ? (VkViewport){vx, vy + vh, vw, -vh, st->dn, st->df} : (VkViewport){vx, vy, vw, vh, st->dn, st->df};
    if (vp.minDepth < 0) vp.minDepth = 0;
    if (vp.maxDepth > 1) vp.maxDepth = 1;
    vkCmdSetViewport(cb, 0, 1, &vp);
    VkRect2D sc = {{0, 0}, {tw, th}};
    if (st->have_sc && dbg_on() < 2) {
        int32_t x = st->sc[0] < 0 ? 0 : st->sc[0], y = st->sc[1] < 0 ? 0 : st->sc[1];
        int32_t w2 = st->sc[2], h2 = st->sc[3];
        if (x + w2 > (int32_t)tw) w2 = (int32_t)tw - x;
        if (y + h2 > (int32_t)th) h2 = (int32_t)th - y;
        sc = (VkRect2D){{x, y}, {w2 > 0 ? (uint32_t)w2 : 0, h2 > 0 ? (uint32_t)h2 : 0}};
    }
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdSetBlendConstants(cb, st->blend_color);
    for (int f = 0; f < 2; f++) {
        VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
        vkCmdSetStencilReference(cb, face, st->stencil[0][f]);
        vkCmdSetStencilCompareMask(cb, face, st->stencil[1][f]);
        vkCmdSetStencilWriteMask(cb, face, st->stencil[2][f]);
    }
    vkCmdDrawMeshTasksEXT(cb, count, 1, 1);
    memset(&gs, 0, sizeof gs);  /* bound behind do_draw's cache of what the command buffer has bound (D-043) */
    draws_done++;
    mesh_done++;
    if (st->n && st->color[0]) st->color[0]->drawn++;
}

static int tracing(void);
static const char *trace_why(uint64_t done0, uint64_t ns0, uint64_t un0, uint64_t md0, uint64_t tg0, uint64_t dt0);
static void trace_textures(CpuState *c, const State *st, const NvshCacheReflect *r, int ns, int compute, char *b, size_t n);
static void mesh_replay(CpuState *c, VkCommandBuffer cb, State *st, const Op *op) {
    uint64_t d0 = draws_done, a = skip_no_shader, b2 = skip_untranslated, m = skip_mode, tg = skip_target, dt = skip_data;
    if (!stg_full) do_mesh_draw(c, cb, st, op->draw.first, op->draw.count);
    else skip_data++;
    if (tracing()) {
        char tb[700] = "";
        static const int hw[3] = {NVSH_STAGE_TASK, NVSH_STAGE_MESH, NVSH_STAGE_FRAGMENT}, ns[3] = {NVN_TASK, NVN_MESH, 1};
        for (int s = 0; s < 3; s++) {  /* textures of the task, mesh and fragment stages, " |" between */
            const NvshCacheReflect *r = st->entry[hw[s]] >= 0 ? shader_get(st->entry[hw[s]], 0, 0) : 0;
            trace_textures(c, st, r, ns[s], 0, tb, sizeof tb);
            if (s < 2 && strlen(tb) + 3 < sizeof tb) strcat(tb, " |");
        }
        rt_log("trace: mesh draw -> %llx(%ux%u f%u)%s n%u task %d mesh %d fs %d %s count %u:%s", st->n && st->color[0] ? (unsigned long long)(st->color[0]->tex & 0xffffff) : 0ull,
               st->n && st->color[0] ? st->color[0]->w : 0, st->n && st->color[0] ? st->color[0]->h : 0, st->n && st->color[0] ? st->color[0]->format : 0,
               st->depth ? " +depth" : "", st->n, st->entry[NVSH_STAGE_TASK], st->entry[NVSH_STAGE_MESH], st->entry[NVSH_STAGE_FRAGMENT],
               !mesh_on() ? "SKIP no mesh shaders" : trace_why(d0, a, b2, m, tg, dt), op->draw.count, tb);
        int ent[3];
        const NvshCacheReflect *refl[3];
        if (mesh_shaders(st, ent, refl) < 0) {
            MeshTrace mq;
            mesh_capture(&mq, st, ent, refl, op->draw.first, op->draw.count);
            mesh_trace_log(&mq, "trace");
            /* MKW_MESH_DUMP=<dir> (diagnostics): the traced draws' buffers, whole, as
             * <n>-<task|mesh>-<ubo|ssbo><index>.bin, for evaluating a program's tests by hand. Game
             * data: a directory outside the repository. */
            static const char *dump;
            static int dump_init, dump_n;
            if (!dump_init) { dump_init = 1; dump = getenv("MKW_MESH_DUMP"); }
            for (uint32_t k = 0; dump && *dump && k < mq.nb; k++) {
                const void *src = mq.b[k].addr && mq.b[k].size && mq.b[k].size <= (16u << 20) ? nvn_gpu_cpu(mq.b[k].addr, mq.b[k].size) : NULL;
                char path[600];
                snprintf(path, sizeof path, "%s/%04d-%d-%s-%s%u.bin", dump, dump_n, mq.ent[1], mq.b[k].stage ? "mesh" : "task", mq.b[k].ssbo ? "ssbo" : "ubo", mq.b[k].index);
                FILE *f = src ? fopen(path, "wb") : NULL;
                if (f) { fwrite(src, 1, mq.b[k].size, f); fclose(f); }
            }
            dump_n++;
        }
        rt_log("trace:   state: poly 0x%x depth 0x%x 0x%x blend 0x%x 0x%x colour 0x%x mask 0x%x; viewport %g %g %g %g (%d) scissor %d %d %d %d (%d) depth range %g..%g; layers %u",
               st->poly, st->depth0, st->depth1, st->blend[0][0], st->blend[0][1], st->color_w, st->cmask, st->vp[0], st->vp[1], st->vp[2], st->vp[3], st->have_vp,
               st->sc[0], st->sc[1], st->sc[2], st->sc[3], st->have_sc, st->dn, st->df, st->n && st->color[0] ? st->color[0]->layers : 0);
    }
}

/* Before the command buffer opens: the images the draw's shaders sample (see prepare). */
static void mesh_prepare(CpuState *c, State *st) {
    if (!mesh_on()) return;
    int ent[3];
    const NvshCacheReflect *refl[3];
    if (mesh_shaders(st, ent, refl) >= 0) return;
    static const int ns[3] = {NVN_TASK, NVN_MESH, 1};
    for (int s = 0; s < 3; s++)
        for (uint32_t i = 0; refl[s] && ent[s] >= 0 && i < refl[s]->texture_count; i++) {
            const NvshTexture *tx = &refl[s]->textures[i];
            if (tx->handle_bank != 2 || tx->handle_offset < 32 || (tx->handle_offset - 32) / 8 >= 32) continue;
            uint64_t h = st->tex[ns[s]][(tx->handle_offset - 32) / 8];
            if (h) handle_texture(c, st, h, 1);
        }
}

/* ---- compute (D-040) ----
 * A compute program reads its resources from a table in driver bank 0 that NVN lays out per program
 * (sizes in its control section): a 16-byte header (group counts x, y, z at +4, +8, +12:
 * UNVERIFIED, from how the game's code uses them), 16-byte entries (64-bit address, 32-bit size)
 * for each uniform buffer then each storage buffer, then 8-byte texture handles, then 8-byte image
 * handles. Storage-buffer reads and writes through the table were bound to bindings 96 + entry by
 * the translator; textures and images are found here by their handle's table offset. */
static int cs_slot(const State *st, uint32_t bank, uint32_t off, int image) {
    if (bank != 0) return -1;
    uint32_t t0 = 0x10 + 16u * (st->cs_nubo + st->cs_nssbo), i0 = t0 + 8u * st->cs_ntex;
    if (!image) return off >= t0 && off < i0 && (off - t0) % 8 == 0 && (off - t0) / 8 < 32 ? (int)((off - t0) / 8) : -1;
    return off >= i0 && (off - i0) % 8 == 0 && (off - i0) / 8 < st->cs_nimg && (off - i0) / 8 < 8 ? (int)((off - i0) / 8) : -1;
}

static DLayout *layout_for_compute(int cs) {
    DLayout *found = layout_find(cs, -2);
    if (found) return found;
    const NvshCacheReflect *r = shader_get(cs, 0, 0);
    if (!r) return 0;
    DLayout L;
    memset(&L, 0, sizeof L);
    L.vs = cs; L.fs = -2;
    VkShaderStageFlags sf = VK_SHADER_STAGE_COMPUTE_BIT;
    for (uint32_t i = 0; i < r->cbuf_count && L.nb < 96; i++)
        L.b[L.nb++] = (VkDescriptorSetLayoutBinding){r->cbufs[i].binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, sf, NULL};
    for (uint32_t i = 0; i < r->texture_count && L.nb < 96; i++)
        L.b[L.nb++] = (VkDescriptorSetLayoutBinding){r->textures[i].binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, sf, NULL};
    for (uint32_t i = 0; i < 32 && L.nb < 96; i++)
        if (r->ssbo_mask >> i & 1) L.b[L.nb++] = (VkDescriptorSetLayoutBinding){96 + i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL};
    for (uint32_t i = 0; i < r->image_count && i < NVSH_MAX_IMAGES && L.nb < 96; i++)
        L.b[L.nb++] = (VkDescriptorSetLayoutBinding){r->images[i].binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, sf, NULL};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = L.nb, .pBindings = L.b};
    if (vkCreateDescriptorSetLayout(vk.dev, &dci, NULL, &L.dsl)) return 0;
    VkPipelineLayoutCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &L.dsl};
    if (vkCreatePipelineLayout(vk.dev, &pci, NULL, &L.pl)) return 0;
    return layout_add(&L);
}

/* Compute pipelines by (cache entry, workgroup size, shared memory): the translator left those as
 * specialization constants 0..3 (D-040). VK_NULL_HANDLE (remembered) when it cannot be made. */
typedef struct { int32_t cs; uint32_t lx, ly, lz, shared; VkPipeline p; int used; } CPipe;
#define CPIPE_CAP 4096
static CPipe cpipes[CPIPE_CAP];
static VkPipeline compute_pipeline(int cs, const State *st, DLayout *L) {
    uint32_t key[5] = {(uint32_t)cs, st->cs_local[0], st->cs_local[1], st->cs_local[2], st->cs_shared};
    uint32_t h = (uint32_t)(nvsh_cache_hash(key, sizeof key) % CPIPE_CAP);
    for (uint32_t n = 0; n < CPIPE_CAP; n++, h = (h + 1) % CPIPE_CAP) {
        CPipe *e = &cpipes[h];
        if (!e->used) break;
        if (e->cs == cs && e->lx == key[1] && e->ly == key[2] && e->lz == key[3] && e->shared == key[4]) return e->p;
    }
    if (cpipes[h].used) return VK_NULL_HANDLE;  /* table full */
    CPipe *e = &cpipes[h];
    *e = (CPipe){cs, key[1], key[2], key[3], key[4], VK_NULL_HANDLE, 1};
    const VkPhysicalDeviceLimits *lim = &vk.props.limits;
    uint64_t inv = (uint64_t)key[1] * key[2] * key[3];
    if (inv > lim->maxComputeWorkGroupInvocations || key[1] > lim->maxComputeWorkGroupSize[0] || key[2] > lim->maxComputeWorkGroupSize[1] ||
        key[3] > lim->maxComputeWorkGroupSize[2] || key[4] > lim->maxComputeSharedMemorySize) {
        rt_log("nvn-vk: compute entry %d: workgroup %ux%ux%u, %u bytes shared: over this device's limits", cs, key[1], key[2], key[3], key[4]);
        return VK_NULL_HANDLE;
    }
    VkShaderModule m = shader_module(cs, 0);
    if (!m) return VK_NULL_HANDLE;
    uint32_t spec[4] = {key[1], key[2], key[3], key[4] ? (key[4] + 3) / 4 : 1};
    VkSpecializationMapEntry me[4];
    for (uint32_t i = 0; i < 4; i++) me[i] = (VkSpecializationMapEntry){i, 4 * i, 4};
    VkSpecializationInfo si = {4, me, sizeof spec, spec};
    const NvshCacheReflect *rr = shader_get(cs, 0, 0);
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
                                                              .requiredSubgroupSize = 32};
    int need32 = rr && (rr->notes & NVSH_NOTE_SUBGROUP) && vk.subgroup_size != 32;
    if (need32 && !(vk.subgroup32 & VK_SHADER_STAGE_COMPUTE_BIT)) {
        /* Its cross-lane code (leader election loops over 32-bit masks) can loop forever with
         * more lanes than it sees: not run (seen as a lost device on the PS5's 64-lane default). */
        static int logged;
        if (logged++ < 4) rt_log("nvn-vk: compute entry %d uses 32-lane subgroup operations; this device cannot require 32 lanes: not run", cs);
        return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .pNext = need32 && (vk.subgroup32 & VK_SHADER_STAGE_COMPUTE_BIT) ? &rs : NULL,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main", .pSpecializationInfo = &si},
                                      .layout = L->pl};
    uint64_t t0 = host_ticks_ns();
    VkResult r = vkCreateComputePipelines(vk.dev, pipeline_cache(), 1, &ci, NULL, &e->p);
    compile_ns += host_ticks_ns() - t0;
    if (r) {
        static int logged;
        if (logged++ < 16) rt_log("nvn-vk: compute pipeline for entry %d failed (%d)", cs, (int)r);
        e->p = VK_NULL_HANDLE;
    }
    return e->p;
}

/* A storage view of level 0 with the identity swizzle (storage descriptors allow nothing else). */
static VkImageView storage_view(TexImage *t, VkImageViewType type) {
    int k = type == VK_IMAGE_VIEW_TYPE_3D ? 2 : type == VK_IMAGE_VIEW_TYPE_2D_ARRAY ? 1 : 0;
    if (t->sviews[k]) return t->sviews[k];
    if (t->info.flags & 0x20) {  /* sparse textures (D-051): an image without its top levels is not written to */
        nvnsp_used(t->tex, 2);
        if (t->skip) return VK_NULL_HANDLE;
    }
    if (!(features(t->vkfmt) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) || t->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return VK_NULL_HANDLE;
    int is3 = t->depth > 1 || is_3d(t->info.target);
    if (is3 != (k == 2)) return VK_NULL_HANDLE;
    VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img, .viewType = type,
                                .format = (VkFormat)t->vkfmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, k == 1 ? t->layers : 1}};
    if (vkCreateImageView(vk.dev, &ci, NULL, &t->sviews[k])) t->sviews[k] = VK_NULL_HANDLE;
    return t->sviews[k];
}

static void cs_capture(CsTrace *q, const State *st, const Op *op, int cs, const uint32_t *groups) {
    const int ns = NVN_COMPUTE;
    memset(q, 0, sizeof *q);
    q->cs = cs;
    q->indirect = op->dispatch.indirect != 0;
    memcpy(q->g, groups, 12);
    const uint32_t *ig = op->dispatch.indirect ? nvn_gpu_cpu(op->dispatch.indirect, 12) : NULL;
    if (ig) { memcpy(q->ig, ig, 12); q->have_ig = 1; }
    memcpy(q->local, st->cs_local, 12);
    q->shared = st->cs_shared;
    for (uint32_t k = 0; k < 4 && k < st->cs_nubo; k++) {
        Range u = st->ubo[ns][k];
        q->ua[k] = u.addr;
        q->us[k] = (uint32_t)u.size;
        const void *src = u.addr && u.size >= 16 ? nvn_gpu_cpu(u.addr, 16) : NULL;
        if (src) memcpy(q->u[k], src, 16);
        for (uint32_t j = upd_trace_n > 256 ? upd_trace_n - 256 : 0; j < upd_trace_n; j++)
            if (upd_trace[j % 256].addr == u.addr && upd_trace[j % 256].size >= 16) { memcpy(q->u[k], upd_trace[j % 256].w, 16); q->uup[k] = 1; }
    }
    for (uint32_t k = 0; k < 4 && k < st->cs_nssbo; k++) { q->sa[k] = st->ssbo[ns][k].addr; q->ss[k] = (uint32_t)st->ssbo[ns][k].size; }
}
static void do_dispatch(CpuState *c, VkCommandBuffer cb, State *st, const Op *op) {
    int cs = st->entry[NVSH_STAGE_COMPUTE];
    if (cs < 0) { cs_no_shader++; return; }
    {   /* MKW_CS_TRACE=<entry>: what the first dispatches of that entry are given (diagnostics). */
        static int want[4] = {-2, -1, -1, -1}, left[4] = {12, 12, 12, 12};
        if (want[0] == -2) {
            want[0] = -1;
            int n = 0;
            for (const char *e = getenv("MKW_CS_TRACE"); e && *e && n < 4;) {
                want[n++] = atoi(e);
                e = strchr(e, ',');
                if (e) e++;
            }
        }
        int wi = want[0] == cs ? 0 : want[1] == cs ? 1 : want[2] == cs ? 2 : want[3] == cs ? 3 : -1;
        if (wi >= 0 && left[wi] > 0) {
            CsTrace q;
            uint32_t g[3] = {op->dispatch.x, op->dispatch.y, op->dispatch.z};
            cs_capture(&q, st, op, cs, g);
            left[wi]--;
            rt_log("nvn-vk: submit %llu, present %llu:", (unsigned long long)submits, (unsigned long long)presents);
            cs_trace_log(&q, cs_trace_n);
        }
    }
    /* MKW_SKIP_CS=<entry>,<entry>,... (diagnostics): do not run these compute entries. */
    static int skip_list[64], nskip = -1;
    if (nskip < 0) {
        nskip = 0;
        for (const char *e = getenv("MKW_SKIP_CS"); e && *e && nskip < 64;) {
            skip_list[nskip++] = atoi(e);
            e = strchr(e, ',');
            if (e) e++;
        }
    }
    for (int k = 0; k < nskip; k++) if (skip_list[k] == cs || skip_list[k] == -1) { cs_miss(cs, 0); cs_untranslated++; return; }  /* -1: all */
    const uint32_t *w;
    uint32_t nw;
    const NvshCacheReflect *r = shader_get(cs, &w, &nw);
    if (!r || !w) { block_count(cs); cs_miss(cs, 1); cs_untranslated++; return; }
    DLayout *L = layout_for_compute(cs);
    VkPipeline p = L ? compute_pipeline(cs, st, L) : VK_NULL_HANDLE;
    if (!p) { cs_miss(cs, 2); cs_pipeline++; return; }
    VkDescriptorSet set = alloc_set(L->dsl);
    if (!set) { cs_miss(cs, 3); cs_data++; return; }
    static int clog = -1;
    if (clog < 0) clog = getenv("MKW_COMPUTE_LOG") ? atoi(getenv("MKW_COMPUTE_LOG")) : 0;
    int log = clog > 0 && presents > 300 ? (clog--, 1) : 0;
    VkWriteDescriptorSet wr[96];
    VkDescriptorBufferInfo bi[96];
    VkDescriptorImageInfo ii[96];
    uint32_t nwr = 0;
    const int ns = NVN_COMPUTE, hw = NVSH_STAGE_COMPUTE;
    uint64_t bank0_off = ~0ull;
    VkBuffer ib = VK_NULL_HANDLE;
    uint64_t io = 0;
    uint32_t groups[3] = {op->dispatch.x, op->dispatch.y, op->dispatch.z};
    if (op->dispatch.indirect && !pool_range(op->dispatch.indirect, 12, 4, &ib, &io)) {
        /* Arguments not in an imported pool: read now (written by the CPU or an earlier submit). */
        const uint32_t *g = gpu_read(op->dispatch.indirect, 12);
        if (!g) { cs_data++; return; }
        memcpy(groups, g, 12);
        ib = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0; i < r->cbuf_count && nwr < 96; i++) {
        const NvshCbuf *q = &r->cbufs[i];
        uint64_t off = ~0ull, range = q->size ? q->size : 16;
        VkBuffer dbuf = stg_buf;
        if (range > 65536) range = 65536;
        if (q->bank >= 3 && q->bank - 3 < 18) {
            Range u = st->ubo[ns][q->bank - 3];
            VkBuffer pb;
            uint64_t po, pn = u.size < range ? u.size : range;
            if (u.addr && pn && ubo_in_place(u.addr, pn) && pool_range(u.addr, pn, align_ubo(), &pb, &po)) { dbuf = pb; off = po; range = (pn + 15) & ~15ull; }
            else if (u.addr && u.size) {
                off = stg_alloc(range, align_ubo());
                const void *src = gpu_read(u.addr, pn);
                if (off != ~0ull) { memset(stg_map + off, 0, range); if (src) memcpy(stg_map + off, src, pn); }
            }
        } else if (q->bank == 1) {
            uint64_t n = st->bank1_size[hw] < range ? st->bank1_size[hw] : range;
            off = stg_alloc(range, align_ubo());
            if (off != ~0ull) { memset(stg_map + off, 0, range); if (st->bank1[hw] && n) memcpy(stg_map + off, (const void *)(uintptr_t)st->bank1[hw], n); }
        } else if (q->bank == 0) {
            off = stg_alloc(range, align_ubo());
            if (off != ~0ull) {
                uint8_t *t = stg_map + off;
                memset(t, 0, range);
                memcpy(t + 4, groups, 12);
                uint32_t e = 0;
                for (uint32_t k = 0; k < st->cs_nubo + st->cs_nssbo; k++, e++) {
                    Range u = k < st->cs_nubo ? (k < 18 ? st->ubo[ns][k] : (Range){0, 0}) : (k - st->cs_nubo < 16 ? st->ssbo[ns][k - st->cs_nubo] : (Range){0, 0});
                    uint32_t sz = u.size > 0xffffffffull ? 0xffffffffu : (uint32_t)u.size;
                    if (0x10 + 16 * e + 12 <= range) { memcpy(t + 0x10 + 16 * e, &u.addr, 8); memcpy(t + 0x18 + 16 * e, &sz, 4); }
                }
                uint32_t t0 = 0x10 + 16 * e;
                for (uint32_t k = 0; k < st->cs_ntex && k < 32; k++)
                    if (t0 + 8 * k + 8 <= range) memcpy(t + t0 + 8 * k, &st->tex[ns][k], 8);
                uint32_t i0 = t0 + 8u * st->cs_ntex;
                for (uint32_t k = 0; k < st->cs_nimg && k < 8; k++)
                    if (i0 + 8 * k + 8 <= range) memcpy(t + i0 + 8 * k, &st->img[ns][k], 8);
                bank0_off = off;
            }
        }
        if (off == ~0ull) {
            off = stg_alloc(range, align_ubo());
            if (off == ~0ull) { cs_data++; return; }
            memset(stg_map + off, 0, range);
        }
        bi[nwr] = (VkDescriptorBufferInfo){dbuf, off, range};
        wr[nwr] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = q->binding,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[nwr]};
        nwr++;
    }
    for (uint32_t i = 0; i < r->texture_count && nwr < 96; i++) {
        const NvshTexture *tx = &r->textures[i];
        int slot = cs_slot(st, tx->handle_bank, tx->handle_offset, 0);
        uint64_t handle = slot >= 0 ? st->tex[ns][slot] : 0;
        uint32_t tview[4] = {0};
        TexImage *t = handle_texture_view(c, st, handle, 0, tview);
        VkImageViewType vt = tx->dim == NVSH_TEX_3D ? VK_IMAGE_VIEW_TYPE_3D
                             : tx->dim == NVSH_TEX_CUBE ? (tx->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                             : tx->dim == NVSH_TEX_1D ? (tx->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                             : tx->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        VkImageView v = t && !(t->aspect & VK_IMAGE_ASPECT_STENCIL_BIT && !(t->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) ? image_view_v(t, vt, tview) : VK_NULL_HANDLE;
        if (!v) {
            standins++;
            VkImageViewType dt = vt == VK_IMAGE_VIEW_TYPE_3D || vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY ? VK_IMAGE_VIEW_TYPE_2D : vt;
            v = dummy_ready > 0 ? image_view(&dummy, dt) : VK_NULL_HANDLE;
            if (!v) { cs_data++; return; }
        }
        PoolEnt se;
        static const uint32_t def_sampler[6] = {0, 0x447a0000u, 0, 0x3f800000u, 0x08110111u, 0};
        const uint32_t *sw = pool_get(1, st->smppool, (uint32_t)(handle >> 20) & 0xfff, &se) ? se.w : def_sampler;
        uint32_t sw_skip[6];
        if (t && t->skip && (t->info.flags & 0x20)) sw = nvnsp_sampler(sw, t->skip, sw_skip);  /* sparse textures (D-051) */
        ii[nwr] = (VkDescriptorImageInfo){sampler_for(sw), v, VK_IMAGE_LAYOUT_GENERAL};
        wr[nwr] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = tx->binding,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[nwr]};
        nwr++;
    }
    for (uint32_t i = 0; i < r->image_count && i < NVSH_MAX_IMAGES && nwr < 96; i++) {
        const NvshTexture *im = &r->images[i];
        int slot = cs_slot(st, im->handle_bank, im->handle_offset, 1);
        uint64_t handle = slot >= 0 ? st->img[ns][slot] : 0;
        TexImage *t = handle_texture_view(c, st, handle, 0, 0);
        VkImageViewType vt = im->dim == NVSH_TEX_3D ? VK_IMAGE_VIEW_TYPE_3D : im->flags & NVSH_TEXF_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        VkImageView v = t ? storage_view(t, vt) : VK_NULL_HANDLE;
        if ((im->flags & NVSH_TEXF_ATOMIC) && t && t->vkfmt != VK_FORMAT_R32_UINT) v = VK_NULL_HANDLE;  /* declared R32ui (D-046) */
        if (!v) {
            static int logged;
            PoolEnt pe;
            int inpool = handle && pool_get(0, st->texpool, (uint32_t)(handle & 0xfffff), &pe);
            if (logged++ < 8) rt_log("nvn-vk: compute entry %d image %u (slot %d, handle 0x%llx, pool 0x%llx: %s): %s", cs, i, slot, (unsigned long long)handle,
                                     (unsigned long long)st->texpool, inpool ? "registered" : "not registered",
                                     !t ? "no image" : "no storage view for its format");
            if (t && logged < 16) rt_log("  image format %u (VkFormat %u) %ux%u layers %u target %u", t->format, t->vkfmt, t->w, t->h, t->layers, t->info.target);
            cs_data++;
            return;
        }
        ii[nwr] = (VkDescriptorImageInfo){VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
        wr[nwr] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = im->binding,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &ii[nwr]};
        nwr++;
    }
    for (uint32_t e = 0; e < 32 && nwr < 96; e++) {
        if (!(r->ssbo_mask >> e & 1)) continue;
        Range sb = e < st->cs_nubo ? (e < 18 ? st->ubo[ns][e] : (Range){0, 0})
                                   : (e - st->cs_nubo < 16 ? st->ssbo[ns][e - st->cs_nubo] : (Range){0, 0});
        uint64_t sa = (uint64_t)vk.props.limits.minStorageBufferOffsetAlignment;
        if (sa < 16) sa = 16;
        uint64_t n = sb.size ? (sb.size > (256ull << 20) ? (256ull << 20) : sb.size) : 0;
        VkBuffer sbuf = stg_buf;
        uint64_t off = ~0ull;
        if (sb.addr && n && pool_range(sb.addr, n, sa, &sbuf, &off)) {
            if (r->ssbo_written >> e & 1) gpu_wrote(sb.addr, n);  /* D-043 (noted even if the dispatch is then skipped) */
        } else {
            sbuf = stg_buf;
            off = sb.addr && n && n <= (64ull << 20) ? stg_copy(sb.addr, n, sa) : ~0ull;  /* reads only: writes are lost */
            if (r->ssbo_written >> e & 1) {
                static int logged;
                if (logged++ < 8) rt_log("nvn-vk: compute entry %d writes buffer entry %u (0x%llx +0x%llx) that is not in an imported pool", cs, e,
                                         (unsigned long long)sb.addr, (unsigned long long)sb.size);
            }
        }
        if (off == ~0ull) {
            n = 16;
            off = stg_alloc(n, sa);
            if (off == ~0ull) { cs_data++; return; }
            memset(stg_map + off, 0, n);
        }
        bi[nwr] = (VkDescriptorBufferInfo){sbuf, off, (n + 3) & ~3ull};
        wr[nwr] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 96 + e,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[nwr]};
        nwr++;
    }
    if (log)
        rt_log("compute log: entry %d groups %u %u %u%s local %u %u %u shared %u; table ubo %u ssbo %u tex %u img %u (%u bytes); reads %08x writes %08x, %u textures, %u images",
               cs, groups[0], groups[1], groups[2], op->dispatch.indirect ? (ib ? " (indirect)" : " (indirect, read now)") : "", st->cs_local[0],
               st->cs_local[1], st->cs_local[2], st->cs_shared, st->cs_nubo, st->cs_nssbo, st->cs_ntex, st->cs_nimg, st->cs_bank0, r->ssbo_mask,
               r->ssbo_written, r->texture_count, r->image_count);
    end_rendering(cb, st);
    vkUpdateDescriptorSets(vk.dev, nwr, wr, 0, NULL);
    if (ib && bank0_off != ~0ull) {  /* the group counts in the table come from the indirect arguments */
        VkBufferCopy bc = {io, bank0_off + 4, 12};
        vkCmdCopyBuffer(cb, ib, stg_buf, 1, &bc);
        bar_clean = 0;
    }
    memory_barrier(cb);  /* left out right after another barrier (consecutive dispatches) */
    if (mark_level >= 2) mark(cb, MARK_DISP_SUBMIT, mark_submit, cs_trace_n + 1, 2);  /* the work before it is complete: this dispatch starts */
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, L->pl, 0, 1, &set, 0, NULL);
    {
        CsTrace *q = &cs_trace[cs_trace_n++ % 512];
        cs_capture(q, st, op, cs, groups);
        uint64_t total = q->have_ig ? (uint64_t)q->ig[0] * q->ig[1] * q->ig[2] : (uint64_t)groups[0] * groups[1] * groups[2];
        static int big;
        if (total > (1u << 22) && big++ < 16)
            rt_log("nvn-vk: compute entry %d dispatches %llu groups (%u %u %u%s) in submit %llu", cs, (unsigned long long)total,
                   q->have_ig ? q->ig[0] : groups[0], q->have_ig ? q->ig[1] : groups[1], q->have_ig ? q->ig[2] : groups[2],
                   q->indirect ? ", indirect" : "", (unsigned long long)submits);
    }
    if (ib) vkCmdDispatchIndirect(cb, ib, io);
    else if (groups[0] && groups[1] && groups[2]) vkCmdDispatch(cb, groups[0], groups[1], groups[2]);
    bar_clean = 0;
    memory_barrier(cb);
    dispatches_done++;
}

/* BindProgram(program, stage bits): every stage in the mask is replaced by the program's shader for
 * it, or unbound when the program has none usable (its draws are then skipped rather than drawn
 * with a stale shader). Stage bits are NVN 1's (vertex 1, fragment 2, geometry 4, tess control 8,
 * tess evaluation 16): UNVERIFIED on NVN 2. A stage's identity comes from its program header. */
/* MKW_FRAME_TRACE=<present number> (diagnostics): every draw, dispatch, clear and copy replayed
 * between that present and the next, with targets, shaders, the images read and written, and
 * whether it executed (or the skip counter that moved). */
static long frame_trace = -2;
static int tracing(void) {
    static long frames = 1;  /* MKW_FRAME_TRACE_N: that many presents from there */
    if (frame_trace == -2) {
        frame_trace = getenv("MKW_FRAME_TRACE") ? atol(getenv("MKW_FRAME_TRACE")) : -1;
        if (getenv("MKW_FRAME_TRACE_N") && atol(getenv("MKW_FRAME_TRACE_N")) > 0) frames = atol(getenv("MKW_FRAME_TRACE_N"));
    }
    return frame_trace >= 0 && presents >= (uint64_t)frame_trace && presents < (uint64_t)(frame_trace + frames);
}
static uint64_t trace_sum(void) { return draws_done + skip_no_shader + skip_untranslated + skip_mode + skip_target + skip_data; }
static const char *trace_why(uint64_t done0, uint64_t ns0, uint64_t un0, uint64_t md0, uint64_t tg0, uint64_t dt0) {
    return draws_done != done0 ? "drawn" : skip_no_shader != ns0 ? "SKIP no shader" : skip_untranslated != un0 ? "SKIP untranslated/pipeline"
           : skip_mode != md0 ? "SKIP mode" : skip_target != tg0 ? "SKIP target" : skip_data != dt0 ? "SKIP data" : "SKIP ?";
}
static void trace_textures(CpuState *c, const State *st, const NvshCacheReflect *r, int ns, int compute, char *b, size_t n) {
    size_t o = strlen(b);
    for (uint32_t i = 0; r && i < r->texture_count && o + 40 < n; i++) {
        const NvshTexture *tx = &r->textures[i];
        int slot = compute ? cs_slot(st, tx->handle_bank, tx->handle_offset, 0)
                           : tx->handle_bank == 2 && tx->handle_offset >= 32 && (tx->handle_offset - 32) / 8 < 32 ? (int)((tx->handle_offset - 32) / 8) : -1;
        uint64_t h = slot >= 0 ? st->tex[ns][slot] : 0;
        TexImage *t = handle_texture_view(c, st, h, 0, 0);
        o += (size_t)snprintf(b + o, n - o, " r:%llx(%ux%u f%u)", t ? (unsigned long long)(t->tex & 0xffffff) : 0ull, t ? t->w : 0, t ? t->h : 0, t ? t->format : 0);
    }
}

/* The texture and sampler pools stay set across submits (GPU state), so a command buffer that sets
 * none uses the ones set last (seen: compute command buffers binding images). */
static uint64_t last_texpool, last_smppool;

static void bind_program(State *st, uint64_t prog, uint32_t stages) {
    static const uint32_t bit_of_hw[8] = {1, 8, 16, 4, 2, 0x20, 0x40, 0x80};  /* NVSH_STAGE_* -> NVN stage bit (compute 0x20, task 0x40, mesh 0x80) */
    for (int hw = 0; hw < 8; hw++)
        if (stages & bit_of_hw[hw]) { st->entry[hw] = -1; st->bank1[hw] = 0; st->bank1_size[hw] = 0; }
    ShaderProgram sp;
    if (!shader_program_get(prog, &sp)) return;
    for (uint32_t i = 0; i < sp.count; i++)
        if (sp.stage[i] >= 0 && sp.stage[i] < 8 && (stages & bit_of_hw[sp.stage[i]])) {
            st->entry[sp.stage[i]] = sp.entry[i];
            st->bank1[sp.stage[i]] = sp.bank1[i];
            st->bank1_size[sp.stage[i]] = sp.bank1_size[i];
            if (sp.stage[i] == NVSH_STAGE_COMPUTE) {
                memcpy(st->cs_local, sp.local[i], sizeof st->cs_local);
                st->cs_shared = sp.shared[i];
                st->cs_bank0 = sp.bank0_size[i];
                st->cs_nubo = sp.nubo[i]; st->cs_nssbo = sp.nssbo[i]; st->cs_ntex = sp.ntex[i]; st->cs_nimg = sp.nimg[i];
            }
            if (sp.stage[i] == NVSH_STAGE_TASK || sp.stage[i] == NVSH_STAGE_MESH) mesh_bind(st, &sp, i);
        }
}

static void replay(CpuState *c, VkCommandBuffer cb, Seg *s, State *st, int depth) {
    for (uint32_t i = 0; i < s->n; i++) {
        Op *op = &s->ops[i];
        switch (op->type) {
        case OP_TARGETS:
            end_rendering(cb, st);
            st->n = op->targets.n;
            for (uint32_t k = 0; k < 8; k++) st->color[k] = k < st->n && op->targets.color[k] ? tex_find(op->targets.color[k]) : 0;
            st->depth = op->targets.depth ? tex_find(op->targets.depth) : 0;
            break;
        case OP_CLEAR: {
            if (st->render_off) { rc_skip_clear++; break; }
            if (tracing()) rt_log("trace: clear %u of %llx rgba %g %g %g %g mask %x", op->clear.index,
                                  op->clear.index < st->n && st->color[op->clear.index] ? (unsigned long long)(st->color[op->clear.index]->tex & 0xffffff) : 0ull,
                                  op->clear.rgba[0], op->clear.rgba[1], op->clear.rgba[2], op->clear.rgba[3], op->clear.mask);
            if (op->clear.index >= st->n || !st->color[op->clear.index] || (op->clear.mask & 0xf) != 0xf) break;
            TexImage *t = st->color[op->clear.index];
            if (t->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !(features(t->vkfmt) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) break;
            end_rendering(cb, st);
            VkClearColorValue v;
            memcpy(v.float32, op->clear.rgba, 16);
            VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearColorImage(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &all);
            bar_clean = 0;
            memory_barrier(cb);
            break;
        }
        case OP_CLEAR_DS: {
            if (st->render_off) { rc_skip_clear++; break; }
            TexImage *t = st->depth;
            if (!t || t->aspect == VK_IMAGE_ASPECT_COLOR_BIT) break;
            end_rendering(cb, st);
            VkImageAspectFlags a = 0;
            if (op->clear_ds.dmask && (t->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) a |= VK_IMAGE_ASPECT_DEPTH_BIT;
            if (op->clear_ds.smask && (t->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) a |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (!a) break;
            VkClearDepthStencilValue v = {op->clear_ds.depth < 0 ? 0 : op->clear_ds.depth > 1 ? 1 : op->clear_ds.depth, op->clear_ds.stencil};
            VkImageSubresourceRange all = {a, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearDepthStencilImage(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &all);
            bar_clean = 0;
            memory_barrier(cb);
            break;
        }
        case OP_COPY: {
            if (tracing()) rt_log("trace: copy %llx -> %llx", (unsigned long long)(op->copy.src & 0xffffff), (unsigned long long)(op->copy.dst & 0xffffff));
            TexImage *a = tex_find(op->copy.src), *b = tex_find(op->copy.dst);
            if (!a || !b || a == b) break;
            int32_t sr[6], dr[6];  /* x, y, z, w, h, d */
            memcpy(sr, op->copy.sr, sizeof sr);
            memcpy(dr, op->copy.dr, sizeof dr);
            if (sr[3] <= 0 || sr[4] <= 0 || dr[3] <= 0 || dr[4] <= 0) break;
            /* The mip level (D-051: the game fills its sparse world textures with one copy per level and
             * layer) in the image, which may leave out top levels: copies of those levels are dropped. */
            if (op->copy.slevel < a->skip || op->copy.dlevel < b->skip || op->copy.slevel - a->skip >= a->levels ||
                op->copy.dlevel - b->skip >= b->levels) {
                nvnsp_copy_done(op->copy.dst, 0);
                break;
            }
            uint32_t sl = op->copy.slevel - a->skip, dl = op->copy.dlevel - b->skip;
            uint32_t sa = a->layers > 1 && sr[2] > 0 ? (uint32_t)sr[2] : 0, da = b->layers > 1 && dr[2] > 0 ? (uint32_t)dr[2] : 0;
            int32_t aw = (int32_t)(a->w >> sl ? a->w >> sl : 1), ah = (int32_t)(a->h >> sl ? a->h >> sl : 1);
            int32_t bw = (int32_t)(b->w >> dl ? b->w >> dl : 1), bh = (int32_t)(b->h >> dl ? b->h >> dl : 1);
            if (sr[0] < 0 || sr[1] < 0 || dr[0] < 0 || dr[1] < 0 || sr[0] + sr[3] > aw || sr[1] + sr[4] > ah ||
                dr[0] + dr[3] > bw || dr[1] + dr[4] > bh || a->aspect != b->aspect || sa >= a->layers || da >= b->layers)
                break;
            end_rendering(cb, st);
            if (a->vkfmt == b->vkfmt && sr[3] == dr[3] && sr[4] == dr[4]) {
                /* Compressed images copy whole blocks: the region grows to block edges (or the level's). */
                const nvtex_format_info *cfi = nvtex_info(a->format);
                int32_t kw = 1, kh = 1;
                if (cfi && (cfi->flags & NVTEX_F_COMPRESSED)) { kw = a->conv == NVTEX_CONV_ASTC_RGBA8 ? 4 : cfi->block_w; kh = a->conv == NVTEX_CONV_ASTC_RGBA8 ? 4 : cfi->block_h; }
                if (sr[0] % kw || dr[0] % kw || sr[1] % kh || dr[1] % kh) break;
                int32_t cw = (sr[3] + kw - 1) / kw * kw, chh = (sr[4] + kh - 1) / kh * kh;
                if (sr[0] + cw > aw) cw = aw - sr[0];
                if (dr[0] + cw > bw) cw = bw - dr[0];
                if (sr[1] + chh > ah) chh = ah - sr[1];
                if (dr[1] + chh > bh) chh = bh - dr[1];
                /* A partial block is copied where it is the last of the source or destination level
                 * (the game copies small textures into corners of larger levels; UNVERIFIED on the PS5's driver). */
                if ((cw % kw && sr[0] + cw != aw && dr[0] + cw != bw) || (chh % kh && sr[1] + chh != ah && dr[1] + chh != bh)) break;
                VkImageCopy cp = {.srcSubresource = {a->aspect, sl, sa, 1}, .srcOffset = {sr[0], sr[1], 0},
                                  .dstSubresource = {b->aspect, dl, da, 1}, .dstOffset = {dr[0], dr[1], 0},
                                  .extent = {(uint32_t)cw, (uint32_t)chh, 1}};
                vkCmdCopyImage(cb, a->img, VK_IMAGE_LAYOUT_GENERAL, b->img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
                nvnsp_copy_done(op->copy.dst, 1);
            } else if (sl || dl || sa || da) {
                static int logged;
                if (logged++ < 8) rt_log("nvn-vk: copy between VkFormat %u and %u, levels %u -> %u, layers %u -> %u: not done", a->vkfmt, b->vkfmt, sl, dl, sa, da);
                break;
            } else if ((features(a->vkfmt) & VK_FORMAT_FEATURE_BLIT_SRC_BIT) && (features(b->vkfmt) & VK_FORMAT_FEATURE_BLIT_DST_BIT) &&
                       nvtex_info(a->format) && nvtex_info(b->format) &&
                       ((nvtex_info(a->format)->flags ^ nvtex_info(b->format)->flags) & NVTEX_F_INTEGER) == 0) {
                VkImageBlit bl = {.srcSubresource = {a->aspect, 0, 0, 1},
                                  .srcOffsets = {{sr[0], sr[1], 0}, {sr[0] + sr[3], sr[1] + sr[4], 1}},
                                  .dstSubresource = {b->aspect, 0, 0, 1},
                                  .dstOffsets = {{dr[0], dr[1], 0}, {dr[0] + dr[3], dr[1] + dr[4], 1}}};
                int linear = a->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !(nvtex_info(a->format)->flags & NVTEX_F_INTEGER) &&
                             (features(a->vkfmt) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
                vkCmdBlitImage(cb, a->img, VK_IMAGE_LAYOUT_GENERAL, b->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                               linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
            } else {
                static int logged;
                if (logged++ < 8) rt_log("nvn-vk: copy between VkFormat %u and %u not possible on this host: skipped", a->vkfmt, b->vkfmt);
                break;
            }
            bar_clean = 0;
            memory_barrier(cb);
            break;
        }
        case OP_CALL: {
            Seg *t = seg_get(op->call.handle);
            if (t && depth < 8) replay(c, cb, t, st, depth + 1);
            break;
        }
        case OP_PROGRAM: bind_program(st, op->program.prog, op->program.stages); st->last_prog = op->program.prog; st->last_stages = op->program.stages; break;
        case OP_VATTRIB: st->nattr = op->vattrib.n; memcpy(st->attr, op->vattrib.w, op->vattrib.n * 4); break;
        case OP_VSTREAM:
            for (uint32_t k = 0; k < op->vstream.n; k++) {
                st->stride[op->vstream.first + k] = op->vstream.stride[k];
                st->divisor[op->vstream.first + k] = op->vstream.divisor[k];
            }
            break;
        case OP_VBUF: if (op->vbuf.index < 16) st->vbuf[op->vbuf.index] = (Range){op->vbuf.addr, op->vbuf.size}; break;
        case OP_UBO: if (op->ubo.stage < NSTAGE && op->ubo.index < 18) st->ubo[op->ubo.stage][op->ubo.index] = (Range){op->ubo.addr, op->ubo.size}; break;
        case OP_SSBO: if (op->ubo.stage < NSTAGE && op->ubo.index < 16) st->ssbo[op->ubo.stage][op->ubo.index] = (Range){op->ubo.addr, op->ubo.size}; break;
        case OP_TEX: if (op->tex.stage < NSTAGE && op->tex.index < 32) st->tex[op->tex.stage][op->tex.index] = op->tex.handle; break;
        case OP_IMAGE: if (op->tex.stage < NSTAGE && op->tex.index < 8) st->img[op->tex.stage][op->tex.index] = op->tex.handle; break;
        case OP_DISPATCH: {
            uint64_t e0 = dispatches_done, u0 = cs_untranslated, p0 = cs_pipeline, d0 = cs_data;
            if (!stg_full) do_dispatch(c, cb, st, op);
            else cs_data++;
            if (tracing()) {
                char tb[700] = "";
                const NvshCacheReflect *r = st->entry[NVSH_STAGE_COMPUTE] >= 0 ? shader_get(st->entry[NVSH_STAGE_COMPUTE], 0, 0) : 0;
                trace_textures(c, st, r, NVN_COMPUTE, 1, tb, sizeof tb);
                size_t o = strlen(tb);
                for (uint32_t i = 0; r && i < r->image_count && i < NVSH_MAX_IMAGES && o + 40 < sizeof tb; i++) {
                    int slot = cs_slot(st, r->images[i].handle_bank, r->images[i].handle_offset, 1);
                    TexImage *t = slot >= 0 ? handle_texture_view(c, st, st->img[NVN_COMPUTE][slot], 0, 0) : 0;
                    o += (size_t)snprintf(tb + o, sizeof tb - o, " img:%llx(%ux%u f%u)", t ? (unsigned long long)(t->tex & 0xffffff) : 0ull, t ? t->w : 0, t ? t->h : 0, t ? t->format : 0);
                }
                rt_log("trace: dispatch entry %d groups %u %u %u%s %s%s:%s", st->entry[NVSH_STAGE_COMPUTE], op->dispatch.x, op->dispatch.y, op->dispatch.z,
                       op->dispatch.indirect ? " indirect" : "", dispatches_done != e0 ? "run" : cs_untranslated != u0 ? "SKIP untranslated" : cs_pipeline != p0 ? "SKIP pipeline" : cs_data != d0 ? "SKIP data" : "SKIP no shader",
                       r && (r->ssbo_written) ? " (writes buffers)" : "", tb);
            }
            break;
        }
        case OP_STATE:
            switch (op->state.kind) {
            case NVNVK_BLEND: st->blend[op->state.w0 & 7][0] = op->state.w0; st->blend[op->state.w0 & 7][1] = op->state.w1; break;
            case NVNVK_COLOR: st->color_w = op->state.w0; break;
            case NVNVK_CMASK: st->cmask = op->state.w0; break;
            case NVNVK_DEPTH: st->depth0 = op->state.w0; st->depth1 = op->state.w1; break;
            case NVNVK_POLY: st->poly = op->state.w0; break;
            }
            break;
        case OP_VIEWPORT: if (op->viewport.index == 0) { memcpy(st->vp, op->viewport.v, 16); st->have_vp = 1; } break;
        case OP_SCISSOR: if (op->scissor.index == 0) { memcpy(st->sc, op->scissor.s, 16); st->have_sc = 1; } break;
        case OP_DEPTH_RANGE: st->dn = op->depth_range.n; st->df = op->depth_range.f; break;
        case OP_BLEND_COLOR: memcpy(st->blend_color, op->blend_color.c, 16); break;
        case OP_RCOND: {
            static int off_switch = -1;
            if (off_switch < 0) off_switch = getenv("MKW_NO_RCOND") != 0;
            if (op->rcond.mode == 2) { st->render_off = !op->rcond.addr; break; }
            rc_evals++;
            const uint64_t *w = nvn_gpu_cpu(op->rcond.addr, 24);
            if (!w) { rc_unreadable++; st->render_off = 0; break; }
            int equal = w[0] == w[2];
            st->render_off = off_switch ? 0 : op->rcond.mode == 0 ? !equal : equal;
            rc_off += st->render_off;
            break;
        }
        case OP_REPORT: {
            uint64_t *w = nvn_gpu_cpu(op->rcond.addr, 16);
            if (w) { w[0] = 0; w[1] = host_ticks_ns(); }
            break;
        }
        case OP_PUSH: {
            uint32_t slot = (uint32_t)op->update.addr & 7, off = (uint32_t)(op->update.addr >> 8) & 0xff;
            memcpy((uint8_t *)st->push[slot] + off, op->update.data, op->update.size);
            break;
        }
        case OP_STENCIL:
            /* Faces: bit 0 front, bit 1 back (the NVN 1 values; UNVERIFIED for NVN 2). */
            if (op->stencil.kind < 3)
                for (int f = 0; f < 2; f++)
                    if (op->stencil.faces >> f & 1) st->stencil[op->stencil.kind][f] = op->stencil.value;
            break;
        case OP_POOL:
            if (op->pool.kind) st->smppool = last_smppool = op->pool.pool;
            else st->texpool = last_texpool = op->pool.pool;
            break;
        case OP_UBO_UPDATE: {
            upd_trace[upd_trace_n % 256].addr = op->update.addr;
            upd_trace[upd_trace_n % 256].size = op->update.size;
            memcpy(upd_trace[upd_trace_n++ % 256].w, op->update.data, op->update.size < 16 ? op->update.size : 16);
            /* In GPU order on the pool buffer when it is imported; else written now (copies snapshot). */
            VkBuffer pb;
            uint64_t po;
            if (op->update.size % 4 == 0 && op->update.size <= 65536 && pool_range(op->update.addr, op->update.size, 4, &pb, &po)) {
                end_rendering(cb, st);
                vkCmdUpdateBuffer(cb, pb, po, op->update.size, op->update.data);
                bar_clean = 0;
                memory_barrier(cb);
                gpu_wrote(op->update.addr, op->update.size);
                break;
            }
            /* A CPU write into an imported pool that frames in flight may read: wait for them first (D-043). */
            VkPool *up = pool_find(op->update.addr, op->update.size);
            if (up && up->state > 0) vk_queue_idle();
            void *dst = gpu_read(op->update.addr, op->update.size);
            if (dst) memcpy(dst, op->update.data, op->update.size);
            stg_clear_tab();  /* copies of this range made earlier in the submit are stale now */
            break;
        }
        case OP_MESH: if (st->render_off) { rc_skip_draw++; break; } mesh_replay(c, cb, st, op); break;
        case OP_DRAW:
            if (st->render_off) { rc_skip_draw++; break; }
            if (tracing()) {
                uint64_t d0 = draws_done, a = skip_no_shader, b2 = skip_untranslated, m = skip_mode, tg = skip_target, dt = skip_data;
                if (!stg_full) do_draw(c, cb, st, &op->draw);
                else skip_data++;
                char tb[700] = "";
                const NvshCacheReflect *rf = st->entry[NVSH_STAGE_FRAGMENT] >= 0 ? shader_get(st->entry[NVSH_STAGE_FRAGMENT], 0, 0) : 0;
                const NvshCacheReflect *rvx = st->entry[NVSH_STAGE_VERTEX] >= 0 ? shader_get(st->entry[NVSH_STAGE_VERTEX], 0, 0) : 0;
                if (rvx && rvx->texture_count) {  /* the vertex stage's textures first, then " |" */
                    trace_textures(c, st, rvx, 0, 0, tb, sizeof tb);
                    if (strlen(tb) + 3 < sizeof tb) strcat(tb, " |");
                }
                trace_textures(c, st, rf, 1, 0, tb, sizeof tb);
                rt_log("trace: draw -> %llx(%ux%u f%u)%s n%u vs %d fs %d%s %s count %u inst %u:%s", st->n && st->color[0] ? (unsigned long long)(st->color[0]->tex & 0xffffff) : 0ull,
                       st->n && st->color[0] ? st->color[0]->w : 0, st->n && st->color[0] ? st->color[0]->h : 0, st->n && st->color[0] ? st->color[0]->format : 0,
                       st->depth ? " +depth" : "", st->n, st->entry[NVSH_STAGE_VERTEX], st->entry[NVSH_STAGE_FRAGMENT], op->draw.indirect_addr ? " indirect" : "",
                       trace_why(d0, a, b2, m, tg, dt), op->draw.count, op->draw.instances, tb);
            } else if (!stg_full) do_draw(c, cb, st, &op->draw);
            else skip_data++;
            break;
        }
    }
}

/* Before the command buffer opens: make every image the segments will use (creation and uploads
 * submit work of their own). Texture handles are resolved through the pools as bound in order. */
static void prepare(CpuState *c, Seg *s, State *st, int depth) {
    for (uint32_t k = 0; s && k < s->n; k++) {
        Op *op = &s->ops[k];
        switch (op->type) {
        case OP_TARGETS:
            for (uint32_t j = 0; j < op->targets.n; j++) tex_image(c, op->targets.color[j], 0);
            if (op->targets.depth) tex_image(c, op->targets.depth, 0);
            break;
        case OP_COPY:
            tex_image(c, op->copy.src, 1);
            nvnsp_copy_dst(op->copy.dst);  /* a sparse texture filled by copies may leave out top levels (D-051) */
            tex_image(c, op->copy.dst, 0);
            break;
        case OP_POOL: if (op->pool.kind) st->smppool = op->pool.pool; else st->texpool = op->pool.pool; break;
        /* Bindings are tracked as replay will see them; textures are made (and uploaded) only for
         * draws that will execute, for the slots their shaders really sample: binding alone is not
         * use, and every image costs memory (the PS5 ran out when every bound texture was made). */
        case OP_PROGRAM: bind_program(st, op->program.prog, op->program.stages); break;
        case OP_TEX: if (op->tex.stage < NSTAGE && op->tex.index < 32) st->tex[op->tex.stage][op->tex.index] = op->tex.handle; break;
        case OP_IMAGE: if (op->tex.stage < NSTAGE && op->tex.index < 8) st->img[op->tex.stage][op->tex.index] = op->tex.handle; break;
        case OP_DISPATCH: {
            const uint32_t *w;
            uint32_t nw;
            const NvshCacheReflect *r = shader_get(st->entry[NVSH_STAGE_COMPUTE], &w, &nw);
            if (!r || !w) break;
            for (uint32_t i = 0; i < r->texture_count; i++) {
                int slot = cs_slot(st, r->textures[i].handle_bank, r->textures[i].handle_offset, 0);
                if (slot >= 0 && st->tex[NVN_COMPUTE][slot]) handle_texture(c, st, st->tex[NVN_COMPUTE][slot], 1);
            }
            for (uint32_t i = 0; i < r->image_count && i < NVSH_MAX_IMAGES; i++) {
                int slot = cs_slot(st, r->images[i].handle_bank, r->images[i].handle_offset, 1);
                if (slot >= 0 && st->img[NVN_COMPUTE][slot]) handle_texture(c, st, st->img[NVN_COMPUTE][slot], 1);
            }
            break;
        }
        case OP_DRAW: {
            int ents[2] = {st->entry[NVSH_STAGE_VERTEX], st->entry[NVSH_STAGE_FRAGMENT]};
            const uint32_t *w;
            uint32_t nw;
            const NvshCacheReflect *r[2] = {shader_get(ents[0], &w, &nw), 0};
            if (!r[0] || !w) break;
            r[1] = shader_get(ents[1], &w, &nw);
            if (!r[1] || !w) break;
            for (int sx = 0; sx < 2; sx++)
                for (uint32_t i = 0; i < r[sx]->texture_count; i++) {
                    const NvshTexture *tx = &r[sx]->textures[i];
                    if (tx->handle_bank != 2 || tx->handle_offset < 32 || (tx->handle_offset - 32) / 8 >= 32) continue;
                    uint64_t h = st->tex[sx][(tx->handle_offset - 32) / 8];
                    if (h) handle_texture(c, st, h, 1);
                }
            break;
        }
        case OP_MESH: mesh_prepare(c, st); break;
        case OP_CALL: if (depth < 8) prepare(c, seg_get(op->call.handle), st, depth + 1); break;
        }
    }
}

/* ---- what the submits still on the GPU ran (diagnostics for a GPU failure) ----
 * A submit is no longer waited for (D-043), so a failure shows up later, at some wait or submit,
 * when the traces of the submit being replayed describe other work. Each submit's summary (compute
 * entries, the last dispatch of each entry with what it was given, entries not run, last draw,
 * mesh draws) is kept until its frame is known complete. When the device is first reported lost,
 * the progress marks (above) say which submit the GPU had started and not finished: that one is
 * reported, with its summary and the last dispatch (and, at mark level 3, mesh draw) it started.
 * Without marks, or when the marks show no submit running, the submits still in flight are
 * printed, oldest first: the GPU runs them in order, so the failing one is among them (with one
 * frame in flight that is the last submit, as before D-043). */
#define FLIGHT_CAP 32
typedef struct {
    uint64_t submit, frame, present, mesh;
    int vs, fs, mesh_e[3];
    uint32_t ndisp, nkept, cap, nmissed;
    CsTrace *disp;  /* its dispatches (the last 512), in order: dispatch `ndisp - nkept + i` is disp[i] */
    struct { int cs; uint8_t why; } missed[64];
    int meshes[MESH_TRACE][3];  /* task, mesh, fragment entries of its first mesh draws */
    MeshTrace *inputs;          /* what those draws were given (D-045), MESH_TRACE of them */
} Flight;
static Flight *flight;
static uint64_t flight_n;
static int loss_reported;
static void flight_note(uint64_t submit) {  /* the submit just replayed, about to be kicked (vk_lock held) */
    if (!flight) flight = calloc(FLIGHT_CAP, sizeof *flight);
    if (!flight) return;
    Flight *f = &flight[flight_n++ % FLIGHT_CAP];
    f->submit = submit;
    f->frame = vk_frame_next();
    f->present = presents;
    f->vs = last_draw_vs; f->fs = last_draw_fs;
    f->mesh = mesh_done - mesh_submit0;
    memcpy(f->mesh_e, last_mesh, sizeof f->mesh_e);
    memcpy(f->meshes, mesh_trace, (f->mesh < MESH_TRACE ? f->mesh : MESH_TRACE) * sizeof mesh_trace[0]);
    if (f->mesh && !f->inputs) f->inputs = malloc(MESH_TRACE * sizeof *f->inputs);
    if (f->inputs) memcpy(f->inputs, mesh_inputs, (f->mesh < MESH_TRACE ? f->mesh : MESH_TRACE) * sizeof mesh_inputs[0]);
    f->ndisp = cs_trace_n;
    f->nkept = cs_trace_n > 512 ? 512 : cs_trace_n;
    if (f->nkept > f->cap) {
        free(f->disp);
        f->cap = f->nkept < 32 ? 32 : f->nkept;
        f->disp = malloc(f->cap * sizeof *f->disp);
        if (!f->disp) f->cap = f->nkept = 0;
    }
    for (uint32_t i = 0; i < f->nkept; i++) f->disp[i] = cs_trace[(f->ndisp - f->nkept + i) % 512];
    f->nmissed = cs_missed_n;
    memcpy(f->missed, cs_missed, cs_missed_n * sizeof cs_missed[0]);
}
static const CsTrace *flight_disp(const Flight *f, uint32_t index) {  /* dispatch `index` of the submit, if kept */
    return index < f->ndisp && index >= f->ndisp - f->nkept ? &f->disp[index - (f->ndisp - f->nkept)] : 0;
}
static void flight_log(const Flight *f, const char *what) {
    /* The last dispatch of each compute entry, newest first (48 entries at most). */
    uint32_t idx[48], n = 0;
    for (uint32_t k = f->nkept; k > 0 && n < 48; k--) {
        int dup = 0;
        for (uint32_t j = 0; j < n && !dup; j++) dup = f->disp[idx[j]].cs == f->disp[k - 1].cs;
        if (!dup) idx[n++] = k - 1;
    }
    char b[1024] = "";
    for (uint32_t k = 0, o = 0; k < n && o + 24 < sizeof b; k++) o += (uint32_t)snprintf(b + o, sizeof b - o, " %d", f->disp[idx[k]].cs);
    rt_log("nvn-vk: %s submit %llu (frame %llu, after present %llu): %u dispatches; its compute entries, last first:%s; last draw (vs/fs) %d/%d; "
           "%llu mesh draws, the last one's task/mesh/fs entries %d/%d/%d", what, (unsigned long long)f->submit, (unsigned long long)f->frame,
           (unsigned long long)f->present, f->ndisp, b, f->vs, f->fs, (unsigned long long)f->mesh, f->mesh_e[0], f->mesh_e[1], f->mesh_e[2]);
    for (uint32_t k = 0; k < n; k++) cs_trace_log(&f->disp[idx[k]], f->ndisp - f->nkept + idx[k]);
    /* Its mesh draws (the first MESH_TRACE): the last one of each program combination with what it was given. */
    uint32_t nm = f->mesh < MESH_TRACE ? (uint32_t)f->mesh : MESH_TRACE;
    for (uint32_t k = nm; f->inputs && k > 0; k--) {
        int dup = 0;
        for (uint32_t j = nm; j > k && !dup; j--) dup = !memcmp(f->meshes[j - 1], f->meshes[k - 1], sizeof f->meshes[0]);
        if (!dup) mesh_trace_log(&f->inputs[k - 1], "draw");
    }
    for (uint32_t k = 0; k < f->nmissed; k++)
        rt_log("  cs %d not run (%s)", f->missed[k].cs, f->missed[k].why == 0 ? "skip list" : f->missed[k].why == 1 ? "untranslated" : f->missed[k].why == 2 ? "pipeline" : "data");
}
static void loss_report(void) {  /* after anything that can find the device lost (vk_lock held) */
    if (!vk.lost || loss_reported) return;
    loss_reported = 1;
    uint64_t done = vk_frame_done(), first = flight_n > FLIGHT_CAP ? flight_n - FLIGHT_CAP : 0;
    int named = 0;
    if (mark_map && flight) {
        uint32_t started = mark_map[MARK_STARTED], finished = mark_map[MARK_FINISHED];
        uint32_t dsub = mark_map[MARK_DISP_SUBMIT], disp = mark_map[MARK_DISP], msub = mark_map[MARK_MESH_SUBMIT], mesh = mark_map[MARK_MESH];
        const Flight *f = 0;
        for (uint64_t i = first; i < flight_n && !f; i++)
            if ((uint32_t)flight[i % FLIGHT_CAP].submit == started) f = &flight[i % FLIGHT_CAP];
        if (started != finished) {
            named = 1;
            rt_log("nvn-vk: the GPU failed in submit %u: by the marks the GPU writes, it had started submit %u and the last submit it finished was %u",
                   started, started, finished);
            if (f) flight_log(f, "the failing");
            else rt_log("nvn-vk: no trace is kept for submit %u (more than %d submits were in flight)", started, FLIGHT_CAP);
            if (mark_level >= 2 && dsub == started && disp) {
                const CsTrace *q = f ? flight_disp(f, disp - 1) : 0;
                rt_log("nvn-vk: the last dispatch the GPU started in it was #%u of %u%s", disp - 1, f ? f->ndisp : 0,
                       disp == (f ? f->ndisp : 0) ? " (its last: draws after it may be what failed)" : "");
                if (q) cs_trace_log(q, disp - 1);
            } else if (mark_level >= 2)
                rt_log("nvn-vk: the GPU had started no dispatch of it: the failure is in what comes before its first dispatch");
            if (mark_level >= 3 && msub == started && mesh) {
                if (f && mesh - 1 < MESH_TRACE && mesh - 1 < f->mesh)
                {
                    rt_log("nvn-vk: the last mesh draw the GPU started in it was #%u of %llu: task/mesh/fs entries %d/%d/%d", mesh - 1, (unsigned long long)f->mesh,
                           f->meshes[mesh - 1][0], f->meshes[mesh - 1][1], f->meshes[mesh - 1][2]);
                    if (f->inputs) mesh_trace_log(&f->inputs[mesh - 1], "draw the GPU was in");
                }
                else rt_log("nvn-vk: the last mesh draw the GPU started in it was #%u", mesh - 1);
            } else if (f && f->mesh && mark_level < 3)
                rt_log("nvn-vk: it has %llu mesh draws; MKW_GPU_MARKS=3 (game/gpumarks.txt with 3) marks each one, to name the one that fails (slow)",
                       (unsigned long long)f->mesh);
            char others[512] = "";
            for (uint64_t i = first, o = 0; i < flight_n && o + 24 < sizeof others; i++)
                if (flight[i % FLIGHT_CAP].frame > done && (uint32_t)flight[i % FLIGHT_CAP].submit != started)
                    o += (uint64_t)snprintf(others + o, sizeof others - o, " %llu", (unsigned long long)flight[i % FLIGHT_CAP].submit);
            if (others[0]) rt_log("nvn-vk: other submits not known complete (queued behind it, or finished before it):%s", others);
        } else
            rt_log("nvn-vk: the GPU failed with no submit running: by the marks the GPU writes, submit %u had finished and the next had not started "
                   "(what lies between: image setup and uploads recorded ahead of the next submit, the present blit)", finished);
    }
    int exact = vk_frames_in_flight() == 1;  /* every submit waited: the last one failed */
    if (named && exact && flight_n && mark_map && (uint32_t)flight[(flight_n - 1) % FLIGHT_CAP].submit != mark_map[MARK_STARTED]) {
        /* The one case where the CPU knows the answer by itself: a check of the marks. */
        rt_log("nvn-vk: the marks DISAGREE with the wait: with one frame in flight the submit that failed is the one just waited for, %llu",
               (unsigned long long)flight[(flight_n - 1) % FLIGHT_CAP].submit);
        named = 0;
    }
    if (named) return;
    if (exact && flight_n) first = flight_n - 1;
    uint32_t shown = 0;
    for (uint64_t i = first; i < flight_n && flight; i++) {
        const Flight *f = &flight[i % FLIGHT_CAP];
        if (!exact && f->frame <= done) continue;
        if (!shown++ && !exact)
            rt_log("nvn-vk: the submits that were running or queued when the GPU failed, oldest first (frames up to %llu had completed):", (unsigned long long)done);
        flight_log(f, exact ? "the GPU failed in" : " ");
    }
    if (!shown) rt_log("nvn-vk: the GPU failed with no submit of this backend in flight (frames up to %llu had completed)", (unsigned long long)done);
}
/* From the watchdog thread, without locks: a submit that has been inside the driver for 10 s means
 * the GPU is stuck in work submitted earlier (PS5: radv_ps5_submit spins, the console has killed
 * its system UI by then). The render thread will not come back, so the report is printed from
 * here, from the progress marks the GPU wrote. */
void nvnvk_hang_check(void) {
    uint64_t since = vk_submit_since;
    if (!since || loss_reported || host_ticks_ns() - since < 10000000000ull) return;
    rt_log("nvn-vk: a submit has been inside the driver for %llu s: the GPU is stuck in earlier work; the report follows",
           (unsigned long long)((host_ticks_ns() - since) / 1000000000ull));
    if (!vk.lost) vk.lost = -4;
    loss_report();
}

/* ---- frames in flight (D-043, runtime/vk.c) ----
 * A frame's slot opens when its previous use has completed: its staging buffer and descriptor
 * pools are free again. NVN submits are recorded into the open frame and submitted at once without
 * waiting; the frame ends at present (or when the CPU must wait for the GPU). */
static void frame_opened(int slot) {
    stg_open(slot);
    stg_clear_tab();
    dpools_open(slot);
}
static void frames_setup(void) {
    static int done;
    if (!done) { done = 1; vk_set_frame_hook(frame_opened); }
}

/* Syncs (nvnQueueFenceSync / nvnSyncWait): a sync names the frame that was open when it was
 * fenced; waiting for it waits for that frame. Syncs never fenced (or reset) are signalled. */
#define SYNC_CAP 4096
static struct { uint64_t sync, seq; } syncs[SYNC_CAP];
static uint64_t sync_waits, sync_blocked, sync_open;  /* diagnostics */
static pthread_mutex_t sync_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *sync_slot(uint64_t sync, int insert) {
    uint32_t h = (uint32_t)((sync * 0x9e3779b97f4a7c15ull) >> 52) & (SYNC_CAP - 1);
    for (uint32_t n = 0; n < SYNC_CAP; n++, h = (h + 1) & (SYNC_CAP - 1)) {
        if (syncs[h].sync == sync) return &syncs[h].seq;
        if (!syncs[h].sync) {
            if (!insert) return 0;
            syncs[h].sync = sync;
            return &syncs[h].seq;
        }
    }
    static int logged;
    if (insert && !logged++) rt_log("nvn-vk: more than %d sync objects: the rest never wait for the GPU", SYNC_CAP);
    return 0;
}
void nvnvk_fence_sync(uint64_t sync) {
    if (!sync || !vk_init()) return;
    vk_lock();
    uint64_t seq = vk_frame_seq();
    vk_unlock();
    pthread_mutex_lock(&sync_lock);
    uint64_t *s = sync_slot(sync, 1);
    if (s) *s = seq;
    pthread_mutex_unlock(&sync_lock);
}
void nvnvk_sync_reset(uint64_t sync) {
    pthread_mutex_lock(&sync_lock);
    uint64_t *s = sync_slot(sync, 0);
    if (s) *s = 0;
    pthread_mutex_unlock(&sync_lock);
}
void nvnvk_sync_wait(uint64_t sync) {
    pthread_mutex_lock(&sync_lock);
    uint64_t *s = sync_slot(sync, 0), seq = s ? *s : 0;
    pthread_mutex_unlock(&sync_lock);
    __atomic_add_fetch(&sync_waits, 1, __ATOMIC_RELAXED);
    if (!seq) return;
    vk_lock();
    if (vk_frame_done() < seq) {
        sync_blocked++;
        if (seq >= vk_frame_next()) sync_open++;  /* the frame was still being recorded: ended early */
        vk_wait_frame(seq);
        loss_report();
    }
    vk_unlock();
}
void nvnvk_finish(void) {
    if (!vk_init()) return;
    vk_lock();
    vk_idle();
    loss_report();
    vk_unlock();
}

static void submit_inner(CpuState *c, uint32_t n, const uint64_t *handles);
void nvnvk_submit(CpuState *c, uint32_t n, const uint64_t *handles) {
    pthread_rwlock_rdlock(&seg_use);
    submit_inner(c, n, handles);
    pthread_rwlock_unlock(&seg_use);
    seg_reap();
}
static void submit_inner(CpuState *c, uint32_t n, const uint64_t *handles) {
    if (!vk_init()) return;
    uint64_t t_submit = host_ticks_ns();
    __atomic_add_fetch(&submits, 1, __ATOMIC_RELAXED);
    if (trace_handles())
        for (uint32_t i = 0; i < n; i++) {
            Seg *sg = seg_get(handles[i]);
            char ty[256] = "";
            for (uint32_t k = 0, o = 0; sg && k < sg->n && o < 240; k++) o += (uint32_t)snprintf(ty + o, sizeof ty - o, "%u ", sg->ops[k].type);
            rt_log("handle trace: submit 0x%llx: ops %s", (unsigned long long)handles[i], ty);
        }
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("MKW_SUBMIT_DEBUG") ? atoi(getenv("MKW_SUBMIT_DEBUG")) : 0;
    if (dbg > 0) {
        dbg--;
        for (uint32_t i = 0; i < n; i++) {
            Seg *s = seg_get(handles[i]);
            uint32_t nd = 0, nc = 0;
            for (uint32_t k = 0; s && k < s->n; k++) { nd += s->ops[k].type == OP_DRAW; nc += s->ops[k].type == OP_CALL; }
            rt_log("submit debug: handle %u/%u 0x%llx: %s, %u ops, %u draws, %u calls", i, n, (unsigned long long)handles[i],
                   s ? "recorded" : "unknown", s ? s->n : 0, nd, nc);
        }
    }
    static int reupload = -1;
    if (reupload < 0) reupload = getenv("MKW_REUPLOAD") != 0;
    if (reupload) {
        pthread_mutex_lock(&tex_lock);
        for (int i = 0; i < ntex; i++) if (texs[i].uploaded) texs[i].dirty = 1;
        pthread_mutex_unlock(&tex_lock);
    }
    frames_setup();
    State pre;
    state_init(&pre);
    pre.texpool = last_texpool;
    pre.smppool = last_smppool;
    for (uint32_t i = 0; i < n; i++) prepare(c, seg_get(handles[i]), &pre, 0);
    vk_lock();
    uint64_t t_rec = host_ticks_ns(), w_rec = vk_wait_ns, c_rec = compile_ns, q_rec = vk_queue_ns;
    dummy_init();
    stg_clear_tab();
    VkCommandBuffer cb = vk_cmd();  /* the frame's (D-043): images made by prepare are initialised ahead in it */
    uint64_t submit_no = submits;
    marks_init();
    mark_submit = (uint32_t)submit_no;
    if (mark_level >= 1) mark(cb, MARK_STARTED, mark_submit, 0, 1);
    bar_clean = 0;
    memset(&gs, 0, sizeof gs);  /* a new command buffer each submit: nothing bound yet */
    cs_trace_n = 0;
    upd_trace_n = 0;
    cs_missed_n = 0;
    mesh_submit0 = mesh_done;
    State st;
    state_init(&st);
    st.texpool = last_texpool;
    st.smppool = last_smppool;
    static int stale;
    for (uint32_t i = 0; i < n; i++) {
        Seg *s = seg_get(handles[i]);
        if (!s) { if (stale++ < 5) rt_log("nvn-vk: submitted handle 0x%llx is no longer recorded", (unsigned long long)handles[i]); continue; }
        replay(c, cb, s, &st, 0);
    }
    end_rendering(cb, &st);
    if (mark_level >= 1) {
        memory_barrier(cb);  /* (unless one was just recorded) everything of this submit is complete ... */
        mark(cb, MARK_FINISHED, mark_submit, 0, 1);  /* ... when the GPU writes this */
    }
    gpu_writes_kick();
    flight_note(submit_no);
    vk_kick();  /* not waited for (D-043); with one frame in flight it waits, as before */
    static long fake_loss = -1;  /* MKW_FAKE_GPU_LOSS=<present>: pretend the device is lost from then on, to see the report (diagnostics) */
    if (fake_loss < 0) fake_loss = getenv("MKW_FAKE_GPU_LOSS") ? atol(getenv("MKW_FAKE_GPU_LOSS")) : 0;
    if (fake_loss && presents >= (uint64_t)fake_loss && !vk.lost) vk.lost = -4;
    loss_report();
    uint64_t t_end = host_ticks_ns();
    submit_ns += t_end - t_submit;
    rec_ns += (t_end - t_rec) - (vk_wait_ns - w_rec) - (compile_ns - c_rec) - (vk_queue_ns - q_rec);
    vk_unlock();
}

/* MKW_FRAME_DUMP=<dir>: every MKW_FRAME_DUMP_EVERY-th (default 120) presented image as a PPM
 * (Mac diagnostics; the files are game output: keep them outside the repository). */
/* Read level 0 / layer 0 of an image back to 8-bit RGB and write a PPM (diagnostics). Formats:
 * RGBA8/BGRA8 (as stored), B10G11R11 and RGBA16F (floats clamped to [0, 1] after x / (1 + x)
 * tone mapping so HDR targets stay visible). vk_lock held, no command buffer open. */
static float half_to_float(uint16_t h) {
    uint32_t e = (h >> 10) & 31, m = h & 1023, sgn = h >> 15;
    float v = e == 0 ? m / 16777216.0f : e == 31 ? 65504.0f : (1.0f + m / 1024.0f) * (float)(1u << e) / 32768.0f;
    return sgn ? -v : v;
}
static float uf11(uint32_t v, int mbits) {
    uint32_t e = v >> mbits, m = v & ((1u << mbits) - 1);
    if (e == 0) return m / (float)(1u << mbits) / 16384.0f;
    if (e == 31) return 65000.0f;
    return (1.0f + m / (float)(1u << mbits)) * (e >= 15 ? (float)(1u << (e - 15)) : 1.0f / (float)(1u << (15 - e)));
}
static int dump_image(TexImage *t, const char *path) {
    uint32_t bpp = t->vkfmt == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    if (t->vkfmt != VK_FORMAT_R8G8B8A8_UNORM && t->vkfmt != VK_FORMAT_R8G8B8A8_SRGB && t->vkfmt != VK_FORMAT_B8G8R8A8_UNORM &&
        t->vkfmt != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && t->vkfmt != VK_FORMAT_R16G16B16A16_SFLOAT)
        return -1;
    uint64_t size = (uint64_t)t->w * t->h * bpp;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(vk.dev, &bci, NULL, &buf)) return -1;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(vk.dev, buf, &mr);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(vk.dev, &mai, NULL, &mem)) { vkDestroyBuffer(vk.dev, buf, NULL); return -1; }
    vkBindBufferMemory(vk.dev, buf, mem, 0);
    VkCommandBuffer cb = vk_begin();
    VkBufferImageCopy r = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {t->w, t->h, 1}};
    vkCmdCopyImageToBuffer(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &r);
    vk_submit_wait(cb, VK_NULL_HANDLE, VK_NULL_HANDLE);
    uint8_t *p;
    vkMapMemory(vk.dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&p);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", t->w, t->h);
        for (uint64_t i = 0; i < (uint64_t)t->w * t->h; i++) {
            uint8_t o[3];
            if (bpp == 4 && t->vkfmt != VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
                const uint8_t *q = p + 4 * i;
                if (t->vkfmt == VK_FORMAT_B8G8R8A8_UNORM) { o[0] = q[2]; o[1] = q[1]; o[2] = q[0]; } else memcpy(o, q, 3);
            } else {
                float c[3];
                if (bpp == 8) { const uint16_t *q = (const uint16_t *)(p + 8 * i); for (int k = 0; k < 3; k++) c[k] = half_to_float(q[k]); }
                else { uint32_t v; memcpy(&v, p + 4 * i, 4); c[0] = uf11(v & 0x7ff, 6); c[1] = uf11((v >> 11) & 0x7ff, 6); c[2] = uf11(v >> 22, 5); }
                for (int k = 0; k < 3; k++) { float x = c[k] < 0 ? 0 : c[k]; x = x / (1 + x); o[k] = (uint8_t)(x * 255.0f + 0.5f); }
            }
            fwrite(o, 1, 3, f);
        }
        fclose(f);
    }
    vkUnmapMemory(vk.dev, mem);
    vkDestroyBuffer(vk.dev, buf, NULL);
    vkFreeMemory(vk.dev, mem, NULL);
    return f ? 0 : -1;
}

static void frame_dump(TexImage *t) {
    static const char *dir;
    static long every = -1;
    if (every < 0) {
        dir = getenv("MKW_FRAME_DUMP");
        const char *e = getenv("MKW_FRAME_DUMP_EVERY");
        every = e ? atol(e) : 120;
        if (every <= 0) every = 120;
    }
    if (!dir || !t || presents % (uint64_t)every != 1 || t->vkfmt != VK_FORMAT_R8G8B8A8_UNORM) return;
    vk_idle();  /* the frame and everything before it complete (D-043); the readbacks below are one-shot */
    uint64_t size = (uint64_t)t->w * t->h * 4;
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(vk.dev, &bci, NULL, &buf)) return;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(vk.dev, buf, &mr);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(vk.dev, &mai, NULL, &mem)) { vkDestroyBuffer(vk.dev, buf, NULL); return; }
    vkBindBufferMemory(vk.dev, buf, mem, 0);
    VkCommandBuffer cb = vk_begin();
    VkBufferImageCopy r = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {t->w, t->h, 1}};
    vkCmdCopyImageToBuffer(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &r);
    vk_submit_wait(cb, VK_NULL_HANDLE, VK_NULL_HANDLE);
    uint8_t *p;
    vkMapMemory(vk.dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&p);
    char path[512];
    snprintf(path, sizeof path, "%s/frame-%06llu.ppm", dir, (unsigned long long)presents);
    FILE *f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", t->w, t->h);
        for (uint64_t i = 0; i < (uint64_t)t->w * t->h; i++) fwrite(p + 4 * i, 1, 3, f);
        fclose(f);
        rt_log("nvn-vk: frame written to %s", path);
    }
    if (getenv("MKW_DUMP_BC4_GPU")) {  /* read BC4 images back from the GPU and decode the red channel */
        static int done;
        pthread_mutex_lock(&tex_lock);
        int n = ntex;
        pthread_mutex_unlock(&tex_lock);
        for (int i = 0; i < n && done < 3; i++) {
            TexImage *x = &texs[i];
            if (x->format != 73 || !x->uploaded || x->w < 64) continue;
            uint32_t bx = (x->w + 3) / 4, by = (x->h + 3) / 4;
            uint64_t size = (uint64_t)bx * by * 8;
            VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VkBuffer buf;
            if (vkCreateBuffer(vk.dev, &bci, NULL, &buf)) continue;
            VkMemoryRequirements mr;
            vkGetBufferMemoryRequirements(vk.dev, buf, &mr);
            VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                        .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
            VkDeviceMemory mem;
            if (vkAllocateMemory(vk.dev, &mai, NULL, &mem)) { vkDestroyBuffer(vk.dev, buf, NULL); continue; }
            vkBindBufferMemory(vk.dev, buf, mem, 0);
            VkCommandBuffer cb = vk_begin();
            VkBufferImageCopy r = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {x->w, x->h, 1}};
            vkCmdCopyImageToBuffer(cb, x->img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &r);
            vk_submit_wait(cb, VK_NULL_HANDLE, VK_NULL_HANDLE);
            uint8_t *q0;
            vkMapMemory(vk.dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&q0);
            uint64_t nz = 0;
            for (uint64_t k = 0; k < size; k++) nz += q0[k] != 0;
            rt_log("nvn-vk: BC4 readback %ux%u: %llu of %llu bytes non-zero; first block %02x %02x %02x %02x %02x %02x %02x %02x", x->w, x->h,
                   (unsigned long long)nz, (unsigned long long)size, q0[0], q0[1], q0[2], q0[3], q0[4], q0[5], q0[6], q0[7]);
            vkUnmapMemory(vk.dev, mem);
            vkDestroyBuffer(vk.dev, buf, NULL);
            vkFreeMemory(vk.dev, mem, NULL);
            done++;
        }
    }
    if (getenv("MKW_FRAME_DUMP_TARGETS")) {
        pthread_mutex_lock(&tex_lock);
        int n = ntex;
        pthread_mutex_unlock(&tex_lock);
        for (int i = 0; i < n; i++) {
            TexImage *x = &texs[i];
            if (!x->drawn || x == t || x->w < 64) continue;
            char tp[512];
            snprintf(tp, sizeof tp, "%s/frame-%06llu-target-%llx-%ux%u-f%u.ppm", dir, (unsigned long long)presents, (unsigned long long)x->tex,
                     x->w, x->h, x->format);
            if (!dump_image(x, tp)) rt_log("nvn-vk: target written to %s (%llu draws)", tp, (unsigned long long)x->drawn);
        }
    }
    vkUnmapMemory(vk.dev, mem);
    vkDestroyBuffer(vk.dev, buf, NULL);
    vkFreeMemory(vk.dev, mem, NULL);
}

void nvnvk_present(CpuState *c, uint64_t tex) {
    if (!vk_init()) return;
    frames_setup();
    TexImage *t = tex_image(c, tex, 0);
    vk_lock();
    ++presents;
    frame_dump(t);  /* waits for the GPU when it dumps */
    if (presents % 600 == 0) pipeline_cache_save();
    vk_present_image(t ? t->img : VK_NULL_HANDLE, t ? t->w : 1, t ? t->h : 1, VK_IMAGE_LAYOUT_GENERAL);
    loss_report();
    vk_unlock();
    if (presents % 600 == 1 && rt_draws) block_report();
    if (presents % 600 == 1) {
        /* Diagnostics: where draws went (colour target 0), busiest first. */
        pthread_mutex_lock(&tex_lock);
        for (int round = 0; round < 6; round++) {
            TexImage *best = 0;
            uint64_t bn = 0;
            for (int i = 0; i < ntex; i++) {
                uint64_t n = texs[i].drawn + texs[i].skipped[0] + texs[i].skipped[1] + texs[i].skipped[2] + texs[i].skipped[3] + texs[i].skipped[4] + texs[i].skipped[5];
                if ((n > bn || (&texs[i] == t && n)) && !texs[i].skipped[7]) { bn = n; best = &texs[i]; }
                if (&texs[i] == t && n) { best = &texs[i]; bn = n; break; }
            }
            if (!best) break;
            best->skipped[7] = 1;  /* reported this round */
            const nvtex_format_info *fi = nvtex_info(best->format);
            rt_log("nvn-vk: target 0x%llx%s %s %ux%u: %llu drawn; skipped %llu no shader, %llu untranslated, %llu mode, %llu target, %llu data, %llu pipeline",
                   (unsigned long long)best->tex, best == t ? " (presented)" : "", fi ? fi->name : "?", best->w, best->h,
                   (unsigned long long)best->drawn, (unsigned long long)best->skipped[0], (unsigned long long)best->skipped[1],
                   (unsigned long long)best->skipped[2], (unsigned long long)best->skipped[3], (unsigned long long)best->skipped[4],
                   (unsigned long long)best->skipped[5]);
            if (best == t) t = 0;
        }
        for (int i = 0; i < ntex; i++) { texs[i].skipped[7] = 0; texs[i].drawn = 0; memset(texs[i].skipped, 0, sizeof texs[i].skipped); }
        pthread_mutex_unlock(&tex_lock);
    }
    if (presents % 120 == 1)
        rt_log("nvn-vk: present %llu (texture 0x%llx); %llu submits, %llu draws, %llu executed; skipped: %llu no shader, %llu untranslated, "
               "%llu mode, %llu target, %llu data, %llu indirect/other; %llu dispatches recorded; %llu texture stand-ins; %llu indirect executed",
               (unsigned long long)presents, (unsigned long long)tex, (unsigned long long)submits, (unsigned long long)draws,
               (unsigned long long)draws_done, (unsigned long long)skip_no_shader, (unsigned long long)skip_untranslated,
               (unsigned long long)skip_mode, (unsigned long long)skip_target, (unsigned long long)skip_data,
               (unsigned long long)skip_indirect, (unsigned long long)dispatches, (unsigned long long)standins, (unsigned long long)indirect_done);
    if (presents % 120 == 1 && mesh_draws)
        rt_log("nvn-vk: mesh draws: %llu recorded, %llu executed; not run: %llu no mesh shaders on this device, %llu refused (limits, topology, "
               "%llu of them a first workgroup other than 0), %llu skip list; %s", (unsigned long long)mesh_draws, (unsigned long long)mesh_done,
               (unsigned long long)mesh_nodev, (unsigned long long)mesh_refused, (unsigned long long)mesh_first, (unsigned long long)mesh_skiplist,
               !rt_draws ? "draws are off" : "the rest are in the draw skip counts");
    if (presents % 600 == 1)
        rt_log("nvn-vk: texture stand-ins: %llu no handle bound, %llu handle not in the pool, %llu image not made, %llu no view", (unsigned long long)si_nohandle,
               (unsigned long long)si_nopool, (unsigned long long)si_noimage, (unsigned long long)si_noview);
    if (presents % 600 == 1) rt_log("nvn-vk: %llu images hold %llu MB of device memory", (unsigned long long)image_count, (unsigned long long)(image_bytes >> 20));
    nvnsp_present(presents);  /* sparse textures (D-051): upload time budget, report */
    if (presents % 120 == 1) {
        /* Where the CPU's time went (D-043). "Waiting for the GPU" is every wait: syncs, a frame slot
         * coming free, CPU reads of GPU-written memory, pool finalizes, frame dumps. */
        static uint64_t p0, s0, r0, c0, w0, d0, q0, f0, t0;
        uint64_t dd = draws_done + dispatches_done - d0, now = host_ticks_ns();
        rt_log("nvn-vk: CPU over the last %llu presents (%llu ms): %llu ms in submits, %llu ms recording (%.2f us per executed draw or dispatch, %llu), "
               "%llu ms in vkQueueSubmit, %llu ms compiling pipelines, %llu ms waiting for the GPU, %llu ms acquiring and presenting",
               (unsigned long long)(presents - p0), (unsigned long long)(t0 ? (now - t0) / 1000000 : 0), (unsigned long long)((submit_ns - s0) / 1000000),
               (unsigned long long)((rec_ns - r0) / 1000000), dd ? (double)(rec_ns - r0) / 1000.0 / (double)dd : 0.0, (unsigned long long)dd,
               (unsigned long long)((vk_queue_ns - q0) / 1000000), (unsigned long long)((compile_ns - c0) / 1000000),
               (unsigned long long)((vk_wait_ns - w0) / 1000000), (unsigned long long)((vk_flip_ns - f0) / 1000000));
        p0 = presents; s0 = submit_ns; r0 = rec_ns; c0 = compile_ns; w0 = vk_wait_ns; d0 = draws_done + dispatches_done;
        q0 = vk_queue_ns; f0 = vk_flip_ns; t0 = now;
    }
    if (presents % 600 == 1)
        rt_log("nvn-vk: %d frames in flight; sync waits %llu, %llu waited for the GPU (%llu on the frame being recorded); %llu CPU reads and "
               "%llu pool finalizes and %llu upload bursts waited; GPU-written ranges at most %u (%llu overflows); staging peak %llu KB per frame; "
               "descriptor sets %llu reused, %llu written", vk_frames_in_flight(), (unsigned long long)sync_waits, (unsigned long long)sync_blocked,
               (unsigned long long)sync_open, (unsigned long long)read_waits, (unsigned long long)pool_waits, (unsigned long long)upload_flushes,
               gw_peak, (unsigned long long)wr_overflows,
               (unsigned long long)(stg_peak >> 10), (unsigned long long)setc_hits, (unsigned long long)setc_misses);
    if (presents % 120 == 1) {
        rt_log("nvn-vk: conditional rendering: %llu conditions evaluated, %llu switched drawing off, %llu unreadable; skipped %llu draws, %llu clears",
               (unsigned long long)rc_evals, (unsigned long long)rc_off, (unsigned long long)rc_unreadable, (unsigned long long)rc_skip_draw,
               (unsigned long long)rc_skip_clear);
        rt_log("nvn-vk: dispatches: %llu recorded, %llu executed; skipped: %llu no shader, %llu untranslated, %llu pipeline, %llu data",
               (unsigned long long)dispatches, (unsigned long long)dispatches_done, (unsigned long long)cs_no_shader,
               (unsigned long long)cs_untranslated, (unsigned long long)cs_pipeline, (unsigned long long)cs_data);
    }
}

void nvnvk_set_tex_info(TexInfo (*f)(CpuState *c, uint64_t tex)) { tex_info = f; }
