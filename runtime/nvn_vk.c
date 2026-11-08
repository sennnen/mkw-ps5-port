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

#include "vk.h"

/* ---- textures -> Vulkan images ---- */
typedef struct { uint64_t tex; VkImage img; VkDeviceMemory mem; uint32_t w, h, layers, format; } TexImage;
static TexImage *texs;
static int ntex, captex;
static pthread_mutex_t tex_lock = PTHREAD_MUTEX_INITIALIZER;

/* Size and format of an NVN texture, read by the caller through the SDK's getters. */
typedef struct { uint32_t w, h, layers, format; } TexInfo;
static TexInfo (*tex_info)(CpuState *c, uint64_t tex);

static TexImage *tex_image(CpuState *c, uint64_t tex) {
    if (!tex) return 0;
    pthread_mutex_lock(&tex_lock);
    for (int i = 0; i < ntex; i++)
        if (texs[i].tex == tex) { pthread_mutex_unlock(&tex_lock); return &texs[i]; }
    pthread_mutex_unlock(&tex_lock);
    TexInfo ti = tex_info(c, tex);
    if (!ti.w || !ti.h || ti.w > 16384 || ti.h > 16384) return 0;
    if (!ti.layers) ti.layers = 1;
    TexImage t = {.tex = tex, .w = ti.w, .h = ti.h, .layers = ti.layers, .format = ti.format};
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                             .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {ti.w, ti.h, 1}, .mipLevels = 1,
                             .arrayLayers = ti.layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                             .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                             .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    if (vkCreateImage(vk.dev, &ici, NULL, &t.img)) return 0;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(vk.dev, t.img, &mr);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = vk_memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    if (mai.memoryTypeIndex == ~0u || vkAllocateMemory(vk.dev, &mai, NULL, &t.mem)) { vkDestroyImage(vk.dev, t.img, NULL); return 0; }
    vkBindImageMemory(vk.dev, t.img, t.mem, 0);
    /* To GENERAL, cleared to black (its guest contents are not uploaded yet). */
    vk_lock();
    VkCommandBuffer cb = vk_begin();
    vk_barrier(cb, t.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue z = {{0, 0, 0, 1}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    vkCmdClearColorImage(cb, t.img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &all);
    vk_submit_wait(cb, VK_NULL_HANDLE, VK_NULL_HANDLE);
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
    rt_log("nvn-vk: image for texture 0x%llx: %ux%u, %u layers, NVN format %u", (unsigned long long)tex, t.w, t.h, t.layers, t.format);
    return r;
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
            for (uint32_t k = 0; k < st->n; k++) st->color[k] = tex_image(c, op->targets.color[k]);
            break;
        case OP_CLEAR: {
            if (op->clear.index >= st->n || !st->color[op->clear.index] || (op->clear.mask & 0xf) != 0xf) break;
            TexImage *t = st->color[op->clear.index];
            VkClearColorValue v;
            memcpy(v.float32, op->clear.rgba, 16);
            VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
            vkCmdClearColorImage(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &all);
            vk_barrier(cb, t->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
            break;
        }
        case OP_COPY: {
            TexImage *a = tex_image(c, op->copy.src), *b = tex_image(c, op->copy.dst);
            if (!a || !b || a == b) break;
            const int32_t *sr = op->copy.sr, *dr = op->copy.dr;  /* x, y, z, w, h, d */
            if (sr[3] <= 0 || sr[4] <= 0 || dr[3] <= 0 || dr[4] <= 0) break;
            VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .srcOffsets = {{sr[0], sr[1], 0}, {sr[0] + sr[3], sr[1] + sr[4], 1}},
                              .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .dstOffsets = {{dr[0], dr[1], 0}, {dr[0] + dr[3], dr[1] + dr[4], 1}}};
            if (bl.srcOffsets[1].x > (int32_t)a->w || bl.srcOffsets[1].y > (int32_t)a->h ||
                bl.dstOffsets[1].x > (int32_t)b->w || bl.dstOffsets[1].y > (int32_t)b->h) break;
            vkCmdBlitImage(cb, a->img, VK_IMAGE_LAYOUT_GENERAL, b->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
            vk_barrier(cb, b->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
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
            if (op->type == OP_TARGETS) for (uint32_t j = 0; j < op->targets.n; j++) tex_image(c, op->targets.color[j]);
            if (op->type == OP_COPY) { tex_image(c, op->copy.src); tex_image(c, op->copy.dst); }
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
    TexImage *t = tex_image(c, tex);
    vk_lock();
    vk_present_image(t ? t->img : VK_NULL_HANDLE, t ? t->w : 1, t ? t->h : 1, VK_IMAGE_LAYOUT_GENERAL);
    vk_unlock();
    if (++presents % 120 == 1)
        rt_log("nvn-vk: present %llu (texture 0x%llx); %llu submits, %llu draws, %llu dispatches not executed yet",
               (unsigned long long)presents, (unsigned long long)tex, (unsigned long long)submits, (unsigned long long)draws,
               (unsigned long long)dispatches);
}

void nvnvk_set_tex_info(TexInfo (*f)(CpuState *c, uint64_t tex)) { tex_info = f; }
