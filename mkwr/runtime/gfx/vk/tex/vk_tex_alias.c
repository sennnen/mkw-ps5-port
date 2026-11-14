#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_exec.h"
#include "vk_tex_internal.h"
#include "platform/platform.h"

// ---------------------------------------------------------------- aliases (MKW_TEX_ALIAS)
// Bytes per block and block size of the image's VkFormat (ASTC decodes to RGBA8, RGB expands to RGBA); 0 when the
// VkFormat substitutes another one of unknown size.
static int img_block(const Tex *e, int *bw, int *bh) {
    if (e->f.astc_bc7) { *bw = *bh = 4; return e->f.astc_bc7 == 2 ? 8 : 16; }   // re-encoded as BC7 or BC1 (vk_astc_bc7)
    if (e->f.astc_bw) { *bw = *bh = 1; return 4; }
    int b = nvn_fmt_bpb(e->t.d.format, bw, bh);
    if (e->f.expand_rgb) { *bw = *bh = 1; return b / 3 * 4; }
    return e->f.vk == e->f.ideal ? b : 0;
}

// The new entry e can take src's content texel for texel: colour, one sample, the same shape and storage layout, and
// image formats of one block size.
static int alias_compatible(const Tex *e, const Tex *src) {
    const VkTexImage *p = &e->pub, *q = &src->pub;
    if (e->f.depth || e->f.stencil || src->f.depth || src->f.stencil || p->samples > 1 || q->samples > 1) return 0;
    if (p->type != q->type || p->width != q->width || p->height != q->height || p->depth != q->depth ||
        p->lskip != q->lskip)
        return 0;
    if (e->t.L.size != src->t.L.size || nvn_tex_is_linear(&e->t.d) != nvn_tex_is_linear(&src->t.d)) return 0;
    // (ours, PS5 backdrop work; MKW_TEX_ALIAS_HDR=1 restores upstream) Not between a packed float format and any
    // other: MKW's transient pool hands one address to R11G11B10F and RGBA8 targets of one size in turn, and an RGBA8
    // image that took the R11G11B10F texels shows purple, teal and yellow noise wherever the game's own write into it
    // does not land. The game never reads such bytes across the two formats (the console would show the same noise),
    // so the new image starts empty instead.
    static int hdr_raw = -1;
    if (hdr_raw < 0) {
        const char *v = cfg_get("MKW_TEX_ALIAS_HDR");
        hdr_raw = v && *v && atoi(v);
        rt_log("vk: texture aliases between a packed float format and another: %s (MKW_TEX_ALIAS_HDR)",
               hdr_raw ? "raw texels copied" : "the new image starts empty");
    }
    int ep = e->f.vk == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || e->f.vk == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    int sp = src->f.vk == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || src->f.vk == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    if (!hdr_raw && (ep || sp) && e->f.vk != src->f.vk) return 0;
    int ew, eh, sw, sh, eb = img_block(e, &ew, &eh), sb = img_block(src, &sw, &sh);
    return eb && eb == sb && ew == sw && eh == sh;
}

// src holds content the storage bytes do not: the GPU wrote it and, for a mirrored texture, it was not written back
// and the CPU has not rewritten the storage since (the new entry's upload then reads the newer bytes).
static int alias_has_gpu_content(const Tex *src) {
    if (!src->pub.gpu_owned) return 0;
    if (!src->pub.mirrored) return 1;
    uint32_t now;
    return src->gpu_dirty && !storage_rewritten(src, src->gpu_gen, &now);
}

// Maxwell reads the same bytes through both descriptors: src's content goes into the new image e at the replay's
// current position, before any later command of the submission uses e. Through a buffer, since bound images share
// their memory and image copies may not overlap; e leaves UNDEFINED between the two halves, so its first transition
// cannot clobber src's bytes before they are read. 0 when no replay is recording (e is then not initialised yet).
static int alias_copy(Tex *e, const Tex *src) {
    int reopen;
    VkCommandBuffer cb = vk_exec_inline_begin(&reopen);
    if (!cb) return 0;
    if (e->pub.drop != src->pub.drop) {   // vk_tex_image.c tex_drop: the levels do not line up; not copied
        static volatile int32_t n_drop;
        if (plat_inc32(&n_drop) <= 8)
            rt_log("vk: alias copy %#llx: levels dropped %u and %u differ: not copied", (unsigned long long)e->pub.addr,
                   e->pub.drop, src->pub.drop);
        vk_exec_inline_end(reopen);
        return 1;
    }
    int bw, bh, bpb = img_block(e, &bw, &bh);
    uint32_t levels = e->pub.levels < src->pub.levels ? e->pub.levels : src->pub.levels;
    uint32_t layers = e->pub.layers < src->pub.layers ? e->pub.layers : src->pub.layers, n = levels * layers, k = 0;
    VkBufferImageCopy *rg = calloc(n, sizeof *rg);
    if (!rg) rt_fatal("vk: out of memory for an alias copy");
    VkDeviceSize total = 0;
    for (uint32_t lv = 0; lv < levels; lv++)
        for (uint32_t ly = 0; ly < layers; ly++, k++) {
            uint32_t w = mip(e->pub.width, lv), h = mip(e->pub.height, lv), z = mip(e->pub.depth, lv);
            rg[k] = (VkBufferImageCopy){.bufferOffset = total, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, ly, 1},
                                        .imageExtent = {w, h, z}};
            total += ((VkDeviceSize)(w + bw - 1) / bw * ((h + bh - 1) / bh) * z * bpb + 15) & ~15ull;
        }
    VkBuffer buf = vk_exec_inline_buffer(total);
    if (!buf) {
        free(rg);
        vk_exec_inline_end(reopen);
        return 0;
    }
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(cb, src->pub.image, VK_IMAGE_LAYOUT_GENERAL, buf, n, rg);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = e->pub.image,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb,
                           .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
    vkCmdCopyBufferToImage(cb, buf, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    vk_exec_inline_end(reopen);
    free(rg);
    return 1;
}

// The entries at a storage address, chained by next_at (ui/glyphs/glyphs.c re-uploads all of them). Texture lock held.
Tex *entries_at(uint64_t addr) { return nvn_hm_get(&by_addr, &addr); }

_Thread_local Tex *tex_premade;   // vk_tex_internal.h (D-122)

Tex *entry_of(const tex_t *t) {
    TexKey k;
    make_key(t, &k);
    Tex *e = nvn_hm_get(&by_key, &k);
    if (!e && tex_premade && !memcmp(&tex_premade->key, &k, sizeof k)) {   // D-122: made without the lock
        e = tex_premade, tex_premade = NULL;
        perf_count(PERF_CNT_TEX_NEW);
        __atomic_add_fetch(&vk_tex_created, 1, __ATOMIC_RELAXED);
        lost_note_create(&k);
        goto made;
    }
    if (!e) {
        if (tex_alias < 0) {
            tex_alias = cfg_bool("MKW_TEX_ALIAS");
            rt_log("vk: texture aliases: %s", tex_alias ? "a new image takes the live image's content" : "a new image starts empty");
        }
        if (!(e = create_tex(t, &k, tex_alias))) return NULL;
        perf_count(PERF_CNT_TEX_NEW);
        __atomic_add_fetch(&vk_tex_created, 1, __ATOMIC_RELAXED);   // D-118: MKW_TEX_PREPASS's bursts
        // released entries of another descriptor at this address are replaced by the new one; a live one holding
        // GPU-written content is the alias source, preferring the one that differs only in swizzle (same_but_swizzle)
        // D-094: with no live entry there, a released one whose own image alone holds what the GPU rendered (the
        // newest such) is the source instead and goes after the copy: the console's memory keeps those bytes, and the
        // game initializes a texture of another descriptor over them (a view of the same render target).
        lost_note_create(&k);
    made:;
        int alias = 0;
        Tex *src = NULL, *rsrc = NULL;
        for (Tex *p = nvn_hm_get(&by_addr, &k.addr), *nx; p; p = nx) {
            nx = p->next_at;
            if (p->released) {
                if (tex_alias && tex_unique_gpu(p) && alias_compatible(e, p) && alias_has_gpu_content(p) &&
                    (!rsrc || p->seen > rsrc->seen)) {
                    if (rsrc) destroy_idle(rsrc);
                    rsrc = p;
                } else {
                    destroy_idle(p);
                }
                continue;
            }
            alias = 1;
            if (tex_alias && (!src || (same_but_swizzle(&p->key, &k) && !same_but_swizzle(&src->key, &k))) &&
                alias_compatible(e, p) && alias_has_gpu_content(p))
                src = p;
        }
        if (!alias && rsrc) {
            static uint64_t n_rel;
            src = rsrc, alias = 1;
            uint64_t nr = ++n_rel;
            if (!(nr & (nr - 1)))
                rt_log("vk: %llu new textures took the content of a released one at their address (last %#llx %ux%u fmt "
                       "%#x from fmt %#x; D-094)", (unsigned long long)nr, (unsigned long long)k.addr, k.d.width,
                       k.d.height, k.d.format, rsrc->key.d.format);
        }
        if (alias) perf_count(PERF_CNT_TEX_ALIAS);
        if (tex_alias) {
            if (src && alias_copy(e, src)) {
                n_alias_copied++;
                if (e->pub.mirrored) {   // the content is src's GPU render, newer than the storage bytes
                    vk_mem_changed(e->pub.addr, e->t.L.size, 0, &e->wgen);
                    e->uploaded = 1;
                    e->pub.gpu_owned = 1;
                }
            } else {
                init_image(e, vk_upload_begin());
                vk_upload_end();
                if (alias) {
                    if (e->pub.mirrored) n_alias_upload++;
                    else n_alias_uninit++;
                }
            }
        }
        if (rsrc) {   // after the copy recorded in this submission: freed once it is done
            rsrc->seen = submit_epoch;
            destroy_idle(rsrc);
        }
        e->next_at = nvn_hm_get(&by_addr, &k.addr);
        nvn_hm_put(&by_addr, &k.addr, e);
        nvn_hm_put(&by_key, &k, e);
        tex_gen_bump(k.addr);
    }
    if (e->released) {
        e->released = 0, nreleased--, rel_unlink(e), tex_gen_bump(k.addr);
        // D-094: while released its storage may have been given to another texture's data (streaming): the next
        // check hashes it whatever the interval and its backoff say (MKW_TEX_HASH)
        if (!e->pub.gpu_owned) e->hash_now = 1, tex_lease_drop(k.addr);
    }
    e->t = *t;
    return e;
}

// vk_dump: upload bookkeeping of an image vk_texture_get / vk_texture_by_id returned. pages_written: whether its
// storage pages were written since the last check (1, 0, -1 not tracked); the query leaves that check's state alone.
void vk_texture_debug(const VkTexImage *img, uint32_t *uploads, int *last_change, int *pages_written) {
    lock();
    const Tex *e = (const Tex *)img;   // pub is the first member
    uint32_t now;
    *uploads = e->n_up;
    *last_change = e->last_ch;
    *pages_written = e->pub.mirrored && e->uploaded ? vk_mem_changed(e->pub.addr, e->t.L.size, e->wgen, &now) : 0;
    unlock();
}

const VkTexImage *vk_texture_get(const tex_t *t) {
    if (!t || !t->mem) return NULL;
    lock();
    uint64_t w0 = plat_wait_track ? plat_now_ns() : 0;   // MKW_SLOW_REC_MS
    Tex *e = entry_of(t);
    uint64_t w1 = w0 ? plat_now_ns() : 0;
    if (e) make_fresh(e), e->seen = submit_epoch;
    if (w0) vk_tex_work_ns[0] += w1 - w0, vk_tex_work_ns[1] += plat_now_ns() - w1;
    if (e && vk_guard_on()) vk_guard_note(&e->use);
    unlock();
    return e ? &e->pub : NULL;
}

// Small render targets and pitch textures the CPU reads without NVN's invalidate (vk_texture_write_back_small);
// small_pending: one may be dirty.
int small_pending;

// Without creating an entry (entry_of would: a capture asked about every registered texture and made images for
// thousands nobody used).
int vk_texture_capture_state(const tex_t *t, uint32_t recent) {
    if (!t || !t->mem) return 0;
    TexKey k;
    make_key(t, &k);
    lock();
    Tex *e = nvn_hm_get(&by_key, &k);
    int r = 0;
    if (e && !e->released && e->pub.image) {
        if (e->pub.gpu_owned) r |= VK_TEXCAP_GPU;
        if (vk_sparse_is(e->pub.image)) r |= VK_TEXCAP_SPARSE;
        if (e->checked && (uint32_t)(submit_epoch - e->checked) <= recent) r |= VK_TEXCAP_RECENT;
    }
    unlock();
    return r;
}

// MKW_TEX_ALIAS_SYNC (ours, PS5 run 78; default off, "1" on): Maxwell reads one storage through every
// descriptor at its address, but an image that cannot be bound into its pool memory (RADV wants 64 KiB alignment; the
// menu blur's 640x360 R11G11B10F and RGBA8 targets sit at +0x200 and +0x400, D-059) has memory of its own, and the
// other descriptor's image went stale after the first alias copy (suspected for the purple and teal menu backdrops;
// with this on they stayed so, run 79).
// So a GPU write into such an entry is copied into every live, compatible entry at its address that has memory of its
// own, right after the write is recorded (the end of a render pass, a clear, a copy).
static int alias_sync_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("MKW_TEX_ALIAS_SYNC");
        on = e && *e && atoi(e);   // off by default: the backdrops kept their tint with it (run 79)
        rt_log("vk: texture aliases kept in step after GPU writes (MKW_TEX_ALIAS_SYNC): %s", on ? "on" : "off");
    }
    return on;
}
static uint64_t n_alias_synced;

static void alias_push(Tex *e) {   // texture lock held
    if (e->pub.mirrored || e->sparse || !alias_sync_on()) return;
    for (Tex *p = nvn_hm_get(&by_addr, &e->key.addr); p; p = p->next_at) {
        if (p == e || p->released || p->pub.mirrored || p->sparse || !p->pub.image) continue;
        if (e->bound_to && e->bound_to == p->bound_to) continue;   // the same pool memory already
        if (!alias_compatible(p, e)) continue;
        if (alias_copy(p, e)) {
            p->pub.gpu_owned = 1;
            if (!(++n_alias_synced & (n_alias_synced - 1)))
                rt_log("vk: texture aliases kept in step: %llu copies (last %#llx %ux%u fmt %#x -> fmt %#x)",
                       (unsigned long long)n_alias_synced, (unsigned long long)e->key.addr, e->pub.width, e->pub.height,
                       e->t.d.format, p->t.d.format);
        }
    }
}

// MKW_TEX_WRITTEN_MEMO (ours, D-084; default 1 on the PS5, 0 elsewhere): a render target ends ~137 passes a race frame
// and each end marks its targets GPU-written under tex_lock, which the chunk threads of MKW_REPLAY_PAR share (run m1:
// ~45 ms a second of waits from here). A repeat of the same texture in the same submission is a no-op for an entry that
// is not mirrored (make_fresh returns at once once gpu_owned, wr_fence holds the fence already, alias_push runs only
// with MKW_TEX_ALIAS_SYNC): a small memo per thread skips it, valid while the address's generation (agen: an entry
// created, destroyed, released or taken back there) is unchanged.
#define WM_N 8
typedef struct { TexKey k; uint64_t fence; uint32_t gen; } WrMemo;
static _Thread_local WrMemo wm[WM_N];
static _Thread_local unsigned wm_next;
static int written_memo_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("MKW_TEX_WRITTEN_MEMO");
#ifdef __PROSPERO__
        on = !e || !*e || atoi(e) > 0;
#else
        on = e && atoi(e) > 0;
#endif
    }
    return on;
}

void vk_texture_gpu_written(const tex_t *t) {
    if (!t || !t->mem) return;
    int memo = written_memo_on() && !alias_sync_on() && !tracing((uintptr_t)t->mem);
    uint64_t fence = memo ? vk_exec_recording_fence() : 0;
    uint32_t gi = agen_idx((uint64_t)(uintptr_t)t->mem);
    TexKey mk;
    if (memo && fence) {
        make_key(t, &mk);
        uint32_t g = __atomic_load_n(&agen[gi], __ATOMIC_ACQUIRE);
        for (int i = 0; i < WM_N; i++)
            if (wm[i].fence == fence && wm[i].gen == g && !memcmp(&wm[i].k, &mk, sizeof mk)) {
                vk_exec_frame_written(t);
                return;
            }
    }
    if (tracing((uintptr_t)t->mem)) {   // with the replay function that wrote it (copies, clears, render targets)
        // the caller as an offset in the executable (addr2line -f -e build/mkw)
        uintptr_t off = (uintptr_t)__builtin_return_address(0) - plat_exe_base();
        rt_log("vk: texture %#llx %ux%ux%u fmt %#x written on the GPU, caller build/mkw+%#llx", (unsigned long long)trace_addr,
               t->d.width, t->d.height, t->d.depth, t->d.format, (unsigned long long)off);
    }
    vk_exec_frame_written(t);
    lock();
    Tex *e = entry_of(t);
    if (e) {
        make_fresh(e);   // a partial render keeps what the storage held before
        e->pub.gpu_owned = 1;
        uint64_t f = vk_exec_recording_fence();
        if (f > e->wr_fence) e->wr_fence = f;
        if (e->pub.mirrored) {
            e->gpu_dirty = 1;
            storage_rewritten(e, 0, &e->gpu_gen);   // CPU writes up to here are older than this render
            e->gpu_seq = ++gpu_writes;
            e->gpu_fence = vk_exec_recording_fence();
            if (wb_at_fence(&e->t.d, e->t.L.size)) __atomic_store_n(&small_pending, 1, __ATOMIC_RELEASE);
            own_add(e);
        }
        alias_push(e);
        if (memo && fence && !e->pub.mirrored)
            wm[wm_next++ % WM_N] = (WrMemo){mk, fence, __atomic_load_n(&agen[gi], __ATOMIC_ACQUIRE)};
    }
    unlock();
}

void vk_texture_release(const tex_t *t) {
    if (!t || !t->mem) return;
    TexKey k;
    make_key(t, &k);
    lock();
    Tex *e = nvn_hm_get(&by_key, &k);
    if (e && !e->released) {
        e->released = 1;
        nreleased++;
        rel_append(e);
        tex_gen_bump(k.addr);
        sweep_released();
    }
    unlock();
}

void vk_texture_range_gone(uint64_t lo, uint64_t size, VmaAllocation alloc) {
    lock();
    Tex **list = malloc(sizeof *list * (size_t)(by_key.n + 1));
    int n = 0;
    for (uint32_t i = 0; i < by_key.cap; i++) {
        Tex *e = by_key.vals[i];
        if (e && ((e->key.addr >= lo && e->key.addr - lo < size) || (alloc && e->bound_to == alloc))) list[n++] = e;
    }
    for (int i = 0; i < n; i++) destroy_tex(list[i]);
    free(list);
    unlock();
}

