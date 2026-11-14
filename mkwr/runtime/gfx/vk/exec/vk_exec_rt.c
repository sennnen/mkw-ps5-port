// Render targets of the op-stream replay (vk_exec_internal.h): OP_SET_RT resolved to images and views for the command
// buffer, the views released with its submission, and which targets recent frames rendered (one-shot draws wait for
// their pipeline, vk_exec_draw.c prepare_draw).
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_exec.h"
#include "platform/platform.h"

#include "vk_exec_internal.h"

typedef struct {
    VkImage image;
    VkFormat format;
    VkImageViewType type;
    VkImageAspectFlags aspect;
    uint32_t level, base, layers;
    VkImageView view;
} ViewEnt;

// ---- render targets

static uint32_t level_extent(uint32_t v, uint32_t level) {
    v >>= level;
    return v ? v : 1;
}

// A view format other than the texture's is used when both map directly and have the same texel size (the image is
// created MUTABLE_FORMAT for colour formats). blocks: t is a BC texture with block_views, and the view an uncompressed
// format whose texel is one of its blocks.
static int view_format(const tex_t *t, const view_t *v, int blocks, VkFormat *out) {
    TexVkFormat a, b;
    int bw, bh, vbw, vbh;
    if (!tex_vk_format(t->d.format, &a) || a.vk != a.ideal || !tex_vk_format(v->format, &b) || b.vk != b.ideal ||
        b.depth || b.stencil)
        return 0;
    int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh), vbpb = nvn_fmt_bpb(v->format, &vbw, &vbh);
    if (!bpb || bpb != vbpb || (!blocks && (bw != 1 || bh != 1)) || vbw != 1 || vbh != 1) return 0;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, b.vk, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return 0;
    *out = b.vk;
    return 1;
}

static void resolve_target(const tex_t *t, const view_t *v, int has_v, int depth_slot, VkExecTarget *o) {
    memset(o, 0, sizeof *o);
    o->tex = t;
    if (!t) return;
    const VkTexImage *img = vk_texture_get(t);
    VkImageUsageFlags need = depth_slot ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    int is3d = img && img->type == VK_IMAGE_TYPE_3D && !depth_slot;   // slices drawn through 2D views (2D_ARRAY_COMPATIBLE)
    if (!img || !(img->usage & need) || (img->type != VK_IMAGE_TYPE_2D && !is3d)) {
        // Each (format, target, size, reason) once, up to 32: run106 left a 3072x3072 shadow map and some depth targets
        // out, and the once-per-kind warning named only the first case.
        static struct { int32_t fmt, tgt; uint32_t w, h; int why; } seen[32];
        static int nseen;
        int why = !img ? 0 : !(img->usage & need) ? 1 : 2, k = 0;
        while (k < nseen && !(seen[k].fmt == t->d.format && seen[k].tgt == t->d.target && seen[k].w == t->d.width &&
                              seen[k].h == t->d.height && seen[k].why == why)) k++;
        if (k == nseen && nseen < 32) {
            seen[nseen++] = (typeof(seen[0])){t->d.format, t->d.target, t->d.width, t->d.height, why};
            static const char *const whys[] = {"no image", "image without the attachment usage", "image type"};
            rt_log("vk: render target format %#x target %d (%ux%u, %s) left out: %s (usage %#x, type %d)", t->d.format,
                   t->d.target, t->d.width, t->d.height, depth_slot ? "depth" : "colour", whys[why],
                   img ? (unsigned)img->usage : 0, img ? (int)img->type : -1);
        }
        return;
    }
    uint32_t level = has_v && v->set_levels ? v->base_level : 0;
    if (!vk_tex_level(img, level, &level)) {   // a level the image left out (MKW_SPARSE_SKIP)
        static int said;
        if (said < 8) {
            said++;
            rt_log("vk: sparse: render target at level %u of a %ux%u x%u image (format %#x) whose level was left out",
                   has_v && v->set_levels ? v->base_level : 0, t->d.width, t->d.height, img->layers, t->d.format);
        }
        vk_sparse_dropped(VK_SKIPPED_TARGET);
        return;
    }
    if (img->drop) {   // vk_tex_image.c tex_drop
        if (level < img->drop) {
            exec_warn_once(W_LEVEL, "render target level %u of a texture with %u top levels left out: left out", level,
                           img->drop);
            return;
        }
        level -= img->drop;
    }
    if (level >= img->levels) {
        exec_warn_once(W_LEVEL, "render target level %u of a %u-level texture: left out", level, img->levels);
        return;
    }
    // A 3D level's depth planes take the place of layers (Vulkan views them as the array layers of a 2D array view).
    uint32_t nlay = is3d ? level_extent(img->depth, level) : img->layers;
    uint32_t base = 0, layers = nlay;
    if (has_v && v->set_layers) {
        base = v->min_layer;
        layers = v->nlayers ? v->nlayers : (base < nlay ? nlay - base : 0);
    }
    if (base >= nlay || !layers) {
        exec_warn_once(W_LAYER, "render target layer %u of a %u-layer texture: left out", base, nlay);
        return;
    }
    if (base + layers > nlay) layers = nlay - base;
    VkFormat fmt = img->format;
    int32_t nvn_fmt = t->d.format;
    int blocks = !depth_slot && img->block_views;
    if (blocks) {   // a BC texture takes draws only through an uncompressed view of its blocks
        if (!has_v || !v->set_format || !view_format(t, v, 1, &fmt)) {
            exec_warn_once(W_BLOCK_VIEW, "render target format %#x (%ux%u) through view format %#x: no block view, left out",
                      t->d.format, t->d.width, t->d.height, has_v && v->set_format ? v->format : 0);
            return;
        }
        nvn_fmt = v->format;
        if (layers > 1) {   // an uncompressed view of a BC image has one layer (no maintenance6 here)
            exec_warn_once(W_BLOCK_LAYERS, "render target format %#x: block view of %u layers, first layer only", t->d.format,
                      layers);
            layers = 1;
        }
    } else if (!depth_slot && has_v && v->set_format && v->format != t->d.format) {
        if (view_format(t, v, 0, &fmt)) nvn_fmt = v->format;
        else exec_warn_once(W_VIEW_FORMAT, "render target view format %#x of a format %#x texture: texture format used",
                       v->format, t->d.format);
    }
    o->image = img->image;
    o->img = img;
    o->format = fmt;
    o->view_type = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    o->aspect = depth_slot ? img->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                           : VK_IMAGE_ASPECT_COLOR_BIT;
    o->level = level, o->base_layer = base, o->layers = layers;
    o->is3d = (uint8_t)is3d;
    o->blocks = (uint8_t)blocks;
    o->width = level_extent(img->width, level), o->height = level_extent(img->height, level);
    if (blocks) o->width = (o->width + 3) / 4, o->height = (o->height + 3) / 4;   // the view's extent: 4x4 blocks
    o->samples = img->samples ? img->samples : 1;
    o->nvn_format = nvn_fmt;
    if (!o->aspect) o->image = VK_NULL_HANDLE;
}

/* The size of a pass without attachments: the far corner of viewport 0, else of the scissor, 1..16384, as
   MacNativeGames and nxnative size it. TotK draws a fragment shader that only writes a storage buffer into a 1x1
   viewport; a pass sized by the viewport's width alone puts an offset viewport outside the scissor, and the cave rock
   loses its ambient light. */
void vk_exec_noatt_dims(const VkExec *ex, uint32_t *w, uint32_t *h) {
    double x1 = 0, y1 = 0;
    if (ex->has_vp) {
        x1 = ceil(fmax(ex->vp[0][0], ex->vp[0][0] + ex->vp[0][2]));
        y1 = ceil(fmax(ex->vp[0][1], ex->vp[0][1] + ex->vp[0][3]));
    }
    if ((x1 < 1 || y1 < 1) && ex->has_scissor) x1 = (double)ex->scissor.x + ex->scissor.w, y1 = (double)ex->scissor.y + ex->scissor.h;
    *w = x1 < 1 ? 1 : x1 > 16384 ? 16384 : (uint32_t)x1;
    *h = y1 < 1 ? 1 : y1 > 16384 ? 16384 : (uint32_t)y1;
}

// Resolves ex->rt to this command buffer's images and derives the pass parameters and the pipeline's target formats.
void resolve_rt(VkExec *ex) {
    if (ex->rt_resolved) return;
    ex->rt_resolved = 1;
    const p_set_rt *r = &ex->rt;
    int n = r->n < 0 ? 0 : r->n > 8 ? 8 : r->n;
    uint32_t w = UINT32_MAX, h = UINT32_MAX, layers = UINT32_MAX, samples = 0;
    for (int i = 0; i < 8; i++) {
        VkExecTarget *t = &ex->color[i];
        resolve_target(i < n ? r->color[i] : NULL, &r->cview[i], i < n && r->has_cview[i], 0, t);
        ex->pass_color[i] = t->image ? t->format : VK_FORMAT_UNDEFINED;
        ex->pipe.color_fmt[i] = t->image ? t->nvn_format : 0;
        if (!t->image) continue;
        if (t->width < w) w = t->width;
        if (t->height < h) h = t->height;
        if (t->layers < layers) layers = t->layers;
        if (!samples) samples = t->samples;
    }
    VkExecTarget *d = &ex->depth;
    resolve_target(r->depth, &r->dview, r->has_dview, 1, d);
    ex->pass_depth = d->image && (d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? d->format : VK_FORMAT_UNDEFINED;
    ex->pass_stencil = d->image && (d->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? d->format : VK_FORMAT_UNDEFINED;
    ex->pipe.depth_fmt = d->image ? d->nvn_format : 0;
    if (d->image) {
        if (d->width < w) w = d->width;
        if (d->height < h) h = d->height;
        if (d->layers < layers) layers = d->layers;
        if (!samples) samples = d->samples;
    }
    ex->pass_noatt = w == UINT32_MAX;
    if (ex->pass_noatt) {
        vk_exec_noatt_dims(ex, &w, &h);
        layers = 1;
        static int logged;
        if (logged < 8 && ex->has_vp && (ex->vp[0][0] != 0 || ex->vp[0][1] != 0 || ex->vp[0][2] != w || ex->vp[0][3] != h))
            logged++, rt_log("vk_exec: pass without attachments %ux%u for viewport %g,%g %gx%g", w, h, ex->vp[0][0],
                             ex->vp[0][1], ex->vp[0][2], ex->vp[0][3]);
    }
    ex->pass_w = w, ex->pass_h = h, ex->pass_layers = layers;
    ex->pass_ncolor = (uint32_t)n;
    ex->pass_samples = samples ? samples : 1;
    ex->pipe.samples = (uint8_t)ex->pass_samples;
}

// The attachment view of a target. A registered texture's view lives as long as its image (vk_exec_target_view); any
// other image's view is made for this command buffer and freed at its fence.
VkImageView view_of(VkExec *ex, const VkExecTarget *t) {
    if (t->img && t->img->image == t->image)
        return vk_exec_target_view(t->img, t->format, t->view_type, t->aspect, t->level, t->base_layer, t->layers, t->blocks);
    ViewEnt *v = ex->views;
    for (int i = 0; i < ex->nviews; i++)
        if (v[i].image == t->image && v[i].format == t->format && v[i].type == t->view_type && v[i].aspect == t->aspect &&
            v[i].level == t->level && v[i].base == t->base_layer && v[i].layers == t->layers)
            return v[i].view;
    VkImageViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->image,
                                .viewType = t->view_type, .format = t->format,
                                .subresourceRange = {t->aspect, t->level, 1, t->base_layer, t->layers}};
    VkImageViewUsageCreateInfo use = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
                                      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    if (t->blocks) ci.pNext = &use;   // not the BC image's sampling and transfer usages
    VkImageView view;
    if (vkCreateImageView(vk_ctx()->device, &ci, NULL, &view) != VK_SUCCESS)
        rt_fatal("vk: render target view (format %d, %ux%u) could not be created", (int)t->format, t->width, t->height);
    if (ex->nviews == ex->cap_views) {
        ex->cap_views = ex->cap_views ? ex->cap_views * 2 : 16;
        ex->views = realloc(ex->views, sizeof(ViewEnt) * (size_t)ex->cap_views);
        if (!ex->views) rt_fatal("vk: out of memory");
        v = ex->views;
    }
    v[ex->nviews++] = (ViewEnt){t->image, t->format, t->view_type, t->aspect, t->level, t->base_layer, t->layers, view};
    return view;
}

typedef struct { int n; VkImageView v[]; } ViewList;

static void free_views(void *arg) {   // completion thread, once the submission that used them is done
    ViewList *l = arg;
    VkDevice dev = vk_ctx()->device;
    for (int i = 0; i < l->n; i++) vkDestroyImageView(dev, l->v[i], NULL);
    free(l);
}

// The views made for the command buffer just recorded go at its fence.
void views_release(VkExec *ex) {
    if (!ex->nviews) return;
    ViewList *l = malloc(sizeof *l + sizeof(VkImageView) * (size_t)ex->nviews);
    if (!l) rt_fatal("vk: out of memory");
    l->n = ex->nviews;
    for (int i = 0; i < ex->nviews; i++) l->v[i] = ((ViewEnt *)ex->views)[i].view;
    vk_completion_add(ex->fence, free_views, l);
    ex->nviews = 0;
}

// ---- target history
// The presented frame (gfx_counters.frames + 1; 0: never) each target subresource was last rendered into, and the one
// before. prepare_draw lets a draw into a target not rendered in the last RECENT_FRAMES (a one-shot draw: a volume or LUT
// generated once) wait for its shaders and pipeline instead of skipping it. Per subresource, not per image: a volume
// may be generated a few slices per frame. Direct-mapped: a slot another subresource took reads as not rendered, so a
// collision makes a draw wait rather than skip.
// "Recent" is within RECENT_FRAMES, not only the frame before: a pass that renders one layer per frame in turn (free
// roam's 128x128 pass with two colour targets, 12 layers each: every layer once in 12 frames) was taken for a one-shot
// draw and the frame waited 35-97 ms for a pipeline when its layer came up (13/11/2026, RTX 5070 Ti: 4 such waits in
// 20 minutes after the load), though skipping it only leaves that layer 12 frames behind. Volumes and LUTs drawn once,
// and what a load draws after a long gap, are further back and still wait.
#define RECENT_FRAMES 16
typedef struct { VkImage image; uint32_t level, layer; uint64_t last, prev; } TargetFrames;
static TargetFrames tfr[4096];   // 1024 until the never-rendered rule below: a collision now makes a draw wait
static PlatMutex tfr_lock = PLAT_MUTEX_INIT;   // chunks end passes on several threads (MKW_REPLAY_PAR)

static TargetFrames *tfr_slot(const VkExecTarget *t) {
    uint64_t h = ((uint64_t)(uintptr_t)t->image ^ (uint64_t)t->level << 56 ^ (uint64_t)t->base_layer << 40) *
                 0x9E3779B97F4A7C15ull;
    return &tfr[h >> 52];
}

static int tfr_match(const TargetFrames *e, const VkExecTarget *t) {
    return e->image == t->image && e->level == t->level && e->layer == t->base_layer;
}

void tfr_note(const VkExecTarget *t, uint64_t stamp) {
    TargetFrames *e = tfr_slot(t);
    plat_mutex_lock(&tfr_lock);
    if (!tfr_match(e, t)) *e = (TargetFrames){t->image, t->level, t->base_layer, 0, 0};
    if (e->last != stamp) e->prev = e->last, e->last = stamp;
    plat_mutex_unlock(&tfr_lock);
}

int tfr_recent(const VkExecTarget *t, uint64_t stamp) {
    plat_mutex_lock_shared(&tfr_lock);
    TargetFrames e = *tfr_slot(t);
    plat_mutex_unlock_shared(&tfr_lock);
    uint64_t before = e.last == stamp ? e.prev : e.last;   // the last frame before this one that rendered it
    return tfr_match(&e, t) && before && before < stamp && stamp - before <= RECENT_FRAMES;
}

// MKW_PIPE_SKIP_FRESH (ours, PS5 backdrop work; default 1, 0 restores upstream): with MKW_PIPE_SKIP=any or fullscreen a
// pass counts as per-frame when any of its targets was rendered in the previous frame, and a draw whose pipeline is
// still building is then skipped until next frame. A one-shot pass that borrows a per-frame target (the frame's depth
// buffer, another colour target) is skipped the same way and never comes back: its colour target keeps what it was
// created with, and with MKW_TEX_ALIAS that is another descriptor's raw texels. So a colour target no pass has ever
// rendered (no record here) makes the pass one-shot whatever its other targets say: the draw waits for its pipeline.
// The first 16 cases are logged.
static int fresh_rule(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("MKW_PIPE_SKIP_FRESH");
        on = !(e && *e && !atoi(e));
    }
    return on;
}

// ---- pass shapes (ours, PS5 port, D-072; MKW_PIPE_SKIP_SHAPE, default 1, 0 the fresh rule as it was)
// The fresh rule above made the main scene pass wait for every new pipeline: in run sh1 its colour target (2560x1440)
// had no record in any frame ("seen 0/0" in frames 873 to 1907, with the depth buffer of the previous frame): another
// image each frame, or a record another subresource keeps taking (the table is direct-mapped). Each new pipeline then
// stopped the replay for its compile, 5-35 ms a draw and 1.4 s for the largest, where upstream skips the draw until
// the pipeline is ready. A pass is told from a one-shot one by its shape instead: the formats, extents, levels and
// layers of its colour targets and its depth image. A pass of the same shape ended in the previous frame: it is drawn
// every frame, whatever images it uses, and its draws are skipped like any per-frame draw. The menu backdrop's
// capture (a colour target of its own size with the frame's depth buffer, the case the fresh rule was made for) has no
// such pass the frame before and still waits.
typedef struct { uint64_t key, last, prev; } PassShape;
static PassShape pshape[1024];   // direct-mapped, tfr_lock: a slot another shape took reads as not seen (the draw waits)

static uint64_t pass_shape_key(const VkExec *ex) {
    if (!ex->depth.image) return 0;   // no depth image to tie the pass to: no shape
    uint64_t h = (uint64_t)(uintptr_t)ex->depth.image * 0x9E3779B97F4A7C15ull;
    h ^= ((uint64_t)ex->depth.level << 32 | ex->depth.base_layer) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    for (int i = 0; i < 8; i++) {
        const VkExecTarget *t = &ex->color[i];
        if (!t->image) continue;
        uint64_t v = (uint64_t)(uint32_t)t->format << 40 ^ (uint64_t)t->width << 20 ^ t->height;
        uint64_t w = (uint64_t)i << 48 ^ (uint64_t)t->level << 32 ^ t->base_layer;
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h ^= w + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    }
    return h ? h : 1;
}

static int pass_shape_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("MKW_PIPE_SKIP_SHAPE");
        on = !(e && *e && !atoi(e));
    }
    return on;
}

// A pass ended (vk_exec_pass_end, after its targets' tfr_note).
void pass_shape_note(const VkExec *ex, uint64_t stamp) {
    uint64_t k = pass_shape_key(ex);
    if (!k || !pass_shape_on()) return;
    PassShape *e = &pshape[(k * 0x9E3779B97F4A7C15ull) >> 54];
    plat_mutex_lock(&tfr_lock);
    if (e->key != k) *e = (PassShape){k, 0, 0};
    if (e->last != stamp) e->prev = e->last, e->last = stamp;
    plat_mutex_unlock(&tfr_lock);
}

static int pass_shape_recent(const VkExec *ex, uint64_t stamp) {
    uint64_t k = pass_shape_key(ex);
    if (!k || !pass_shape_on()) return 0;
    plat_mutex_lock_shared(&tfr_lock);
    PassShape e = pshape[(k * 0x9E3779B97F4A7C15ull) >> 54];
    plat_mutex_unlock_shared(&tfr_lock);
    return e.key == k && (e.last == stamp ? e.prev : e.last) == stamp - 1;
}

// An image is gone (vk_exec_view.c vk_exec_image_gone): a new image may get its handle, and must not inherit its record.
void vk_exec_targets_forget(VkImage image) {
    plat_mutex_lock(&tfr_lock);
    for (size_t i = 0; i < sizeof tfr / sizeof tfr[0]; i++)
        if (tfr[i].image == image) tfr[i] = (TargetFrames){0};
    plat_mutex_unlock(&tfr_lock);
}

static int tfr_known(const VkExecTarget *t) {
    plat_mutex_lock_shared(&tfr_lock);
    TargetFrames e = *tfr_slot(t);
    plat_mutex_unlock_shared(&tfr_lock);
    return tfr_match(&e, t) && e.last != 0;
}

int vk_exec_targets_recent(VkExec *ex, int any) {
    resolve_rt(ex);
    uint64_t stamp = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1;
    int n = 0, recent = 0;
    const VkExecTarget *fresh = NULL;
    for (int i = 0; i < 9; i++) {
        const VkExecTarget *t = i < 8 ? &ex->color[i] : &ex->depth;
        if (!t->image) continue;
        n++;
        if (tfr_recent(t, stamp)) recent++;
        else if (!any) return 0;
        else if (i < 8 && !fresh && !tfr_known(t)) fresh = t;
    }
    if (any && recent > 0 && fresh && fresh_rule()) {
        if (pass_shape_recent(ex, stamp)) {   // D-072: a pass of this shape ended last frame: per-frame, skipped
            static volatile int32_t shaped;
            int32_t k = plat_inc32(&shaped);
            if (k <= 4 || !(k & (k - 1))) {
                plat_mutex_lock_shared(&tfr_lock);
                VkImage held = tfr_slot(fresh)->image;   // whose record sits where this target's would be
                plat_mutex_unlock_shared(&tfr_lock);
                rt_log("vk_exec: frame %llu: a pass with a colour target never rendered before (VkFormat %d %ux%u; its "
                       "place in the target table holds %s) has the shape of a pass of the previous frame: its draws "
                       "are skipped while their pipeline is built, %d so far (MKW_PIPE_SKIP_SHAPE)",
                       (unsigned long long)stamp, (int)fresh->format, fresh->width, fresh->height,
                       !held ? "nothing: a new image" : held == fresh->image ? "another level or layer of it"
                       : "another image: a collision", (int)k);
            }
            return 1;
        }
        static volatile int32_t said;
        if (plat_inc32(&said) <= 16)
            rt_log("vk_exec: frame %llu: a pass with a colour target never rendered before (VkFormat %d %ux%u level %u "
                   "layer %u) and %d target(s) of the previous frame: its draws wait for their pipeline (MKW_PIPE_SKIP_FRESH)",
                   (unsigned long long)stamp, (int)fresh->format, fresh->width, fresh->height, fresh->level,
                   fresh->base_layer, recent);
        return 0;
    }
    return any ? recent > 0 : n > 0;
}

// One line naming each target of the current pass: format, extent, layer and the two frames it was last rendered in
// (prepare_draw's pipeline wait log).
void vk_exec_targets_describe(VkExec *ex, char *buf, size_t cap) {
    resolve_rt(ex);
    size_t n = 0;
    buf[0] = 0;
    for (int i = 0; i < 9 && n < cap; i++) {
        const VkExecTarget *t = i < 8 ? &ex->color[i] : &ex->depth;
        if (!t->image) continue;
        const TargetFrames *e = tfr_slot(t);
        int m = tfr_match(e, t);
        int w = snprintf(buf + n, cap - n, "%s%c%d fmt %d %ux%u L%u seen %llu/%llu", n ? "; " : "", i < 8 ? 'c' : 'd',
                         i < 8 ? i : 0, (int)t->format, t->width, t->height, t->base_layer,
                         (unsigned long long)(m ? e->last : 0), (unsigned long long)(m ? e->prev : 0));
        if (w < 0) break;
        n += (size_t)w;
    }
    if (!n) snprintf(buf, cap, "no targets");
}

