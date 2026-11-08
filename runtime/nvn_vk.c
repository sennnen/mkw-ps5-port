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
#include <stdlib.h>
#include <string.h>

#include "nvn_vk.h"
#include "nvtex.h"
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
} TexImage;
static TexImage *texs;
static int ntex, captex;
static pthread_mutex_t tex_lock = PTHREAD_MUTEX_INITIALIZER;

static TexInfo (*tex_info)(CpuState *c, uint64_t tex);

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
    /* NVN_TEXTURE_FLAGS_LINEAR (NVN 1 value 1 << 3, UNVERIFIED on NVN2): pitch-linear rows. */
    if ((t->flags & 8) && t->stride) d->pitch = t->stride;
    if (t->packaged) nvtex_desc_set_packaged_layout(d, t->layout);
    else nvtex_desc_pick_block_dims(d, t->target);
    return 0;
}

static VkFormatFeatureFlags features(uint32_t vkfmt) {
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vk.phys, (VkFormat)vkfmt, &fp);
    return fp.optimalTilingFeatures;
}

/* Copy the guest contents of every level and layer into the image (image in GENERAL layout,
 * vk_lock held, no command buffer open). 0 on success. */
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
    for (uint32_t l = 0; l < d.levels; l++) {
        nvtex_level lv;
        if (nvtex_level_info(&d, l, &lv)) return -1;
        uint64_t one = astc ? (uint64_t)lv.width * lv.height * lv.depth * 4 : nvtex_linear_size(&d, l);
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
    uint8_t *tmp = 0;
    int ok = 1;
    long bad_blocks = 0;
    const void *src = (const void *)(uintptr_t)ti->storage;
    size_t src_size = (size_t)(ti->storage_size ? ti->storage_size : need);
    for (uint32_t l = 0; l < d.levels && ok; l++) {
        nvtex_level lv;
        nvtex_level_info(&d, l, &lv);
        uint64_t lin = nvtex_linear_size(&d, l);
        uint64_t one = astc ? (uint64_t)lv.width * lv.height * lv.depth * 4 : lin;
        if (astc && !(tmp = realloc(tmp, lin))) { ok = 0; break; }
        for (uint32_t a = 0; a < d.layers; a++) {
            uint8_t *dst = map + off;
            if (nvtex_unswizzle(&d, l, a, src, src_size, astc ? tmp : dst, 0)) { ok = 0; break; }
            if (astc) {
                for (uint32_t z = 0; z < lv.depth; z++) {
                    long e = nvtex_decode_astc(tmp + (uint64_t)z * lv.row_bytes * lv.blocks_y, lv.width, lv.height, fi->block_w,
                                               fi->block_h, (fi->flags & NVTEX_F_SRGB) != 0,
                                               dst + (uint64_t)z * lv.width * lv.height * 4, 0);
                    if (e > 0) bad_blocks += e;
                }
            }
            /* One region per level covers all layers when layers are contiguous in the buffer. */
            if (nreg < sizeof regions / sizeof regions[0])
                regions[nreg++] = (VkBufferImageCopy){
                    .bufferOffset = off,
                    .imageSubresource = {t->aspect, l, a, 1},
                    .imageExtent = {lv.width, lv.height, lv.depth}};
            off += (one + 15) & ~15ull;
        }
    }
    free(tmp);
    if (ok && nreg) {
        VkCommandBuffer cb = vk_begin();
        vkCmdCopyBufferToImage(cb, buf, t->img, VK_IMAGE_LAYOUT_GENERAL, nreg, regions);
        vk_barrier(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, t->aspect);
        vk_submit_wait(cb, VK_NULL_HANDLE, VK_NULL_HANDLE);
    }
    vkUnmapMemory(vk.dev, mem);
    vkDestroyBuffer(vk.dev, buf, NULL);
    vkFreeMemory(vk.dev, mem, NULL);
    static uint64_t uploads;
    if (ok && (__atomic_add_fetch(&uploads, 1, __ATOMIC_RELAXED) <= 16 || bad_blocks))
        rt_log("nvn-vk: uploaded texture 0x%llx (%s %ux%u, %u levels, %u layers%s)%s", (unsigned long long)t->tex, fi->name,
               t->w, t->h, d.levels, d.layers, astc ? ", ASTC decoded" : "", bad_blocks ? ", has ASTC error blocks" : "");
    return ok ? 0 : -1;
}

/* The image for an NVN texture, made on first use; `source`: the GPU reads it, so its guest
 * contents must be in the image. vk_lock must not be held (creation and uploads submit work). */
static TexImage *tex_image(CpuState *c, uint64_t tex, int source) {
    if (!tex) return 0;
    TexImage *found = 0;
    pthread_mutex_lock(&tex_lock);
    for (int i = 0; i < ntex; i++)
        if (texs[i].tex == tex) { found = &texs[i]; break; }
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
        return found;
    }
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
    int depth_fmt = fi && (fi->flags & (NVTEX_F_DEPTH | NVTEX_F_STENCIL)) && t.conv != NVTEX_CONV_UNSUPPORTED;
    t.aspect = !depth_fmt ? VK_IMAGE_ASPECT_COLOR_BIT
               : (fi->flags & NVTEX_F_DEPTH) && (fi->flags & NVTEX_F_STENCIL) ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
               : (fi->flags & NVTEX_F_DEPTH) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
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
        return 0;
    }
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(vk.dev, t.img, &mr);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    if (mai.memoryTypeIndex == ~0u || vkAllocateMemory(vk.dev, &mai, NULL, &t.mem)) { vkDestroyImage(vk.dev, t.img, NULL); return 0; }
    vkBindImageMemory(vk.dev, t.img, t.mem, 0);
    /* To GENERAL, cleared (colour to opaque black, depth to 1), then the guest contents for sources. */
    vk_lock();
    VkCommandBuffer cb = vk_begin();
    vk_barrier(cb, t.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, t.aspect);
    VkImageSubresourceRange all = {t.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    if (t.aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        if (!(fi && (fi->flags & NVTEX_F_COMPRESSED)) || t.conv == NVTEX_CONV_ASTC_RGBA8) {
            VkClearColorValue z = {{0, 0, 0, 1}};
            vkCmdClearColorImage(cb, t.img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &all);
        }
    } else {
        VkClearDepthStencilValue z = {1, 0};
        vkCmdClearDepthStencilImage(cb, t.img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &all);
    }
    vk_submit_wait(cb, VK_NULL_HANDLE, VK_NULL_HANDLE);
    if (source) t.uploaded = upload(&t) == 0;
    vk_unlock();
    pthread_mutex_lock(&tex_lock);
    for (int i = 0; i < ntex; i++)  /* another thread made it meanwhile */
        if (texs[i].tex == tex) { pthread_mutex_unlock(&tex_lock); vkDestroyImage(vk.dev, t.img, NULL); vkFreeMemory(vk.dev, t.mem, NULL); return &texs[i]; }
    if (ntex == captex) {
        /* Entries are referenced by pointer from recorded ops: grow by chunks that never move. */
        captex = captex ? captex * 2 : 256;
        TexImage *n = calloc((size_t)captex, sizeof *n);
        if (texs) memcpy(n, texs, (size_t)ntex * sizeof *n);
        texs = n;  /* the old array is kept (pointers into it stay valid) */
    }
    texs[ntex] = t;
    TexImage *r = &texs[ntex++];
    pthread_mutex_unlock(&tex_lock);
    rt_log("nvn-vk: image for texture 0x%llx: %s %ux%ux%u, %u levels, %u layers, target %u, VkFormat %u%s", (unsigned long long)tex,
           fi ? fi->name : "?", t.w, t.h, t.depth, t.levels, t.layers, ti.target, vkfmt, t.uploaded ? ", contents uploaded" : "");
    return r;
}

/* Lookup only (replay runs with vk_lock held; images were made before). */
static TexImage *tex_find(uint64_t tex) {
    TexImage *r = 0;
    pthread_mutex_lock(&tex_lock);
    for (int i = 0; i < ntex && !r; i++)
        if (texs[i].tex == tex) r = &texs[i];
    pthread_mutex_unlock(&tex_lock);
    return r;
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

/* ---- recording ---- */
enum { OP_TARGETS, OP_CLEAR, OP_COPY, OP_CALL };
typedef struct {
    uint32_t type;
    union {
        struct { uint64_t color[8]; uint32_t n; } targets;
        struct { uint32_t index, mask; float rgba[4]; } clear;
        struct { uint64_t src, dst; int32_t sr[6], dr[6]; } copy;
        struct { uint64_t handle; } call;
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

typedef struct { Seg *cur; } Rec;  /* per command buffer, kept in its object */
static Seg *seg_new(void) {
    Seg *s = calloc(1, sizeof *s);
    s->magic = SEG_MAGIC;
    return s;
}
static void seg_push(Seg *s, const Op *op) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 16;
        s->ops = realloc(s->ops, s->cap * sizeof *s->ops);
    }
    s->ops[s->n++] = *op;
}

/* Handle = (id << 13) | ring slot, so a stale handle is recognised. */
static uint64_t seg_publish(Seg *s) {
    pthread_mutex_lock(&seg_lock);
    s->id = seg_next++;
    unsigned slot = (unsigned)(s->id % RING);
    Seg *old = ring[slot];
    ring[slot] = s;
    pthread_mutex_unlock(&seg_lock);
    if (old) { free(old->ops); free(old); }
    return (s->id << 13) | slot;
}
static Seg *seg_get(uint64_t h) {
    Seg *s = ring[h & (RING - 1)];
    return s && s->id == h >> 13 ? s : 0;
}

/* ---- the NVN entry points (called from nvn.c with the command buffer's Rec) ---- */
static uint64_t draws, dispatches, presents, submits;
void nvnvk_count_draw(void) { __atomic_add_fetch(&draws, 1, __ATOMIC_RELAXED); }
void nvnvk_count_dispatch(void) { __atomic_add_fetch(&dispatches, 1, __ATOMIC_RELAXED); }

void nvnvk_begin(void *rec) { Rec *r = rec; if (!r->cur) r->cur = seg_new(); }
uint64_t nvnvk_end(void *rec) {
    Rec *r = rec;
    Seg *s = r->cur ? r->cur : seg_new();
    r->cur = 0;
    return seg_publish(s);
}
static Seg *cur(void *rec) { Rec *r = rec; if (!r->cur) r->cur = seg_new(); return r->cur; }

void nvnvk_targets(void *rec, uint32_t n, const uint64_t *colors) {
    Op op = {.type = OP_TARGETS};
    op.targets.n = n > 8 ? 8 : n;
    for (uint32_t i = 0; i < op.targets.n; i++) op.targets.color[i] = colors ? colors[i] : 0;
    seg_push(cur(rec), &op);
}
void nvnvk_clear(void *rec, uint32_t index, const float *rgba, uint32_t mask) {
    Op op = {.type = OP_CLEAR};
    op.clear.index = index;
    op.clear.mask = mask;
    memcpy(op.clear.rgba, rgba, 16);
    seg_push(cur(rec), &op);
}
void nvnvk_copy(void *rec, uint64_t src, const int32_t *sr, uint64_t dst, const int32_t *dr) {
    Op op = {.type = OP_COPY};
    op.copy.src = src;
    op.copy.dst = dst;
    memcpy(op.copy.sr, sr, 24);
    memcpy(op.copy.dr, dr, 24);
    seg_push(cur(rec), &op);
}
void nvnvk_call(void *rec, uint64_t handle) {
    Op op = {.type = OP_CALL};
    op.call.handle = handle;
    seg_push(cur(rec), &op);
}

/* ---- replay ---- */
typedef struct { TexImage *color[8]; uint32_t n; } State;

static void replay(CpuState *c, VkCommandBuffer cb, Seg *s, State *st, int depth) {
    for (uint32_t i = 0; i < s->n; i++) {
        Op *op = &s->ops[i];
        switch (op->type) {
        case OP_TARGETS:
            st->n = op->targets.n;
            for (uint32_t k = 0; k < st->n; k++) st->color[k] = op->targets.color[k] ? tex_find(op->targets.color[k]) : 0;
            break;
        case OP_CLEAR: {
            if (op->clear.index >= st->n || !st->color[op->clear.index] || (op->clear.mask & 0xf) != 0xf) break;
            TexImage *t = st->color[op->clear.index];
            if (t->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !(features(t->vkfmt) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) break;
            VkClearColorValue v;
            memcpy(v.float32, op->clear.rgba, 16);
            VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearColorImage(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &all);
            vk_barrier(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
            break;
        }
        case OP_COPY: {
            TexImage *a = tex_find(op->copy.src), *b = tex_find(op->copy.dst);
            if (!a || !b || a == b) break;
            const int32_t *sr = op->copy.sr, *dr = op->copy.dr;  /* x, y, z, w, h, d */
            if (sr[3] <= 0 || sr[4] <= 0 || dr[3] <= 0 || dr[4] <= 0) break;
            if (sr[0] < 0 || sr[1] < 0 || dr[0] < 0 || dr[1] < 0 || sr[0] + sr[3] > (int32_t)a->w || sr[1] + sr[4] > (int32_t)a->h ||
                dr[0] + dr[3] > (int32_t)b->w || dr[1] + dr[4] > (int32_t)b->h || a->aspect != b->aspect)
                break;
            if (a->vkfmt == b->vkfmt && sr[3] == dr[3] && sr[4] == dr[4]) {
                /* Same format and size: a plain copy (works for every format, compressed included;
                 * offsets and sizes of compressed formats are block-aligned in valid NVN copies). */
                VkImageCopy cp = {.srcSubresource = {a->aspect, 0, 0, 1}, .srcOffset = {sr[0], sr[1], 0},
                                  .dstSubresource = {b->aspect, 0, 0, 1}, .dstOffset = {dr[0], dr[1], 0},
                                  .extent = {(uint32_t)sr[3], (uint32_t)sr[4], 1}};
                vkCmdCopyImage(cb, a->img, VK_IMAGE_LAYOUT_GENERAL, b->img, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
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
            vk_barrier(cb, b->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, b->aspect);
            break;
        }
        case OP_CALL: {
            Seg *t = seg_get(op->call.handle);
            if (t && depth < 8) replay(c, cb, t, st, depth + 1);
            break;
        }
        }
    }
}

void nvnvk_submit(CpuState *c, uint32_t n, const uint64_t *handles) {
    if (!vk_init()) return;
    __atomic_add_fetch(&submits, 1, __ATOMIC_RELAXED);
    /* Images are made before the command buffer opens (tex_image submits work of its own). */
    for (uint32_t i = 0; i < n; i++) {
        Seg *s = seg_get(handles[i]);
        for (uint32_t k = 0; s && k < s->n; k++) {
            Op *op = &s->ops[k];
            if (op->type == OP_TARGETS) for (uint32_t j = 0; j < op->targets.n; j++) tex_image(c, op->targets.color[j], 0);
            if (op->type == OP_COPY) { tex_image(c, op->copy.src, 1); tex_image(c, op->copy.dst, 0); }
        }
    }
    vk_lock();
    VkCommandBuffer cb = vk_begin();
    State st = {0};
    static int stale;
    for (uint32_t i = 0; i < n; i++) {
        Seg *s = seg_get(handles[i]);
        if (!s) { if (stale++ < 5) rt_log("nvn-vk: submitted handle 0x%llx is no longer recorded", (unsigned long long)handles[i]); continue; }
        replay(c, cb, s, &st, 0);
    }
    vk_submit_wait(cb, VK_NULL_HANDLE, VK_NULL_HANDLE);
    vk_unlock();
}

void nvnvk_present(CpuState *c, uint64_t tex) {
    if (!vk_init()) return;
    TexImage *t = tex_image(c, tex, 0);
    vk_lock();
    vk_present_image(t ? t->img : VK_NULL_HANDLE, t ? t->w : 1, t ? t->h : 1, VK_IMAGE_LAYOUT_GENERAL);
    vk_unlock();
    if (++presents % 120 == 1)
        rt_log("nvn-vk: present %llu (texture 0x%llx); %llu submits, %llu draws, %llu dispatches not executed yet",
               (unsigned long long)presents, (unsigned long long)tex, (unsigned long long)submits, (unsigned long long)draws,
               (unsigned long long)dispatches);
}

void nvnvk_set_tex_info(TexInfo (*f)(CpuState *c, uint64_t tex)) { tex_info = f; }
