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

// ---------------------------------------------------------------- texture leases (MKW_TEX_LEASE)
// A draw binding's first lookup of a slot in a submission (vk_texture_by_id_locked: the slot's entry, its freshness
// check, the entry's in-use stamp) takes the texture lock; on the chunk threads of MKW_REPLAY_PAR that lock was the
// queue (census rc1: 0.3-1.5 us a draw waiting for it). Most of those lookups change nothing: the entry is a render
// target or other storage never uploaded (nothing to check), or its untracked storage is inside its hash interval
// (MKW_TEX_HASH: the check only counts). Such a lookup gives the slot a lease: the next k submissions bind it without the
// lock (vk_texture_leased, from vk_exec_bind.c's descriptor memo), as long as
//   - the slot was not registered again (the lease is cleared) and its address's entries did not change (agen: an
//     entry created, dropped, released or taken back), so the slot resolves to the same entry;
//   - nothing made the entry's next check do work (lgen, tex_lease_drop: an upload, WriteTexels, D-094's take-back hash,
//     D-078's exact set);
//   - for untracked storage, the hash was not due by count (the k checks are counted at the grant, so the next locked
//     check comes at the same binding or earlier) nor by time (hash_t + MKW_TEX_HASH_MS);
//   - the entry stays in use: seen_until covers the lease, and every path that destroys or evicts an entry treats a
//     covered entry as looked up in this submission (destroy_idle waits for the submission, the evictions skip it).
// So a leased binding gets what the locked lookup would have given: the same image and view (the memo, validated as
// before), and a check that would have done nothing. MKW_TEX_BIND_CHECK=N proves it for N presented frames: every leased
// binding takes the locked lookup too, which must upload nothing, and the descriptor is resolved again and compared.
static void lease_cfg(void) {   // tex_lock held
    if (tex_lease_mode >= 0) return;
    const char *e = cfg_get("MKW_TEX_LEASE"), *c = cfg_get("MKW_TEX_BIND_CHECK");
#ifdef __PROSPERO__
    int on = !e || !*e || atoi(e) != 0;
#else
    int on = e && atoi(e) != 0;
#endif
    int chk = c && atoi(c) > 0;
    if (on || chk) {
        uint64_t *a = calloc(1 << 20, sizeof *a), *b = calloc(1 << 20, sizeof *b);
        if (!a || !b) rt_fatal("vk: out of memory for texture leases");
        __atomic_store_n(&slease_x, b, __ATOMIC_RELEASE);
        __atomic_store_n(&slease, a, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&tex_lease_mode, chk ? 2 : on ? 1 : 0, __ATOMIC_RELEASE);
    rt_log("vk: texture leases %s (MKW_TEX_LEASE%s)", chk ? "checked: every leased binding is looked up as well" : on ? "on: "
           "a slot whose lookup would change nothing binds without the texture lock for a few submissions" : "off",
           chk ? ", MKW_TEX_BIND_CHECK" : "");
}

static void lease_grant(int id, const TexSlot *s, Tex *e) {   // tex_lock held, after the slot's check in this submit
    uint32_t k = tex_lease_k;
    if (!k || !slease || vk_guard_on() || vk_tex_stale_cmp_on()) return;   // (MKW_TEX_STALE_CMP: every check runs)
    uint32_t until = submit_epoch + k, ai = (uint32_t)(sinfo[id] & 0xffff);
    if (!until) return;   // wrapped: no lease across the wrap
    __atomic_store_n(&slease[id], 0, __ATOMIC_RELEASE);   // readers that see 0 or a torn pair find no lease
    __atomic_store_n(&slease_x[id], (uint64_t)__atomic_load_n(&lgen[ai], __ATOMIC_RELAXED) << 32 | tex_lease_tms, __ATOMIC_RELEASE);
    __atomic_store_n(&slease[id], (uint64_t)until << 32 | s->cgen, __ATOMIC_RELEASE);
    if (!e->seen_until || (int32_t)(e->seen_until - until) < 0) e->seen_until = until;
}

// Unlocked: slot id may be bound in submit ep without its lookup (above).
int vk_texture_leased(int id, uint32_t ep) {
    uint64_t *L = __atomic_load_n(&slease, __ATOMIC_ACQUIRE), *X = __atomic_load_n(&slease_x, __ATOMIC_ACQUIRE);
    if (!L || !X || id < 0 || id >= (1 << 20)) return 0;
    uint64_t a = __atomic_load_n(&L[id], __ATOMIC_ACQUIRE);
    if (!a || (int32_t)((uint32_t)(a >> 32) - ep) < 0) return 0;
    uint64_t x = __atomic_load_n(&X[id], __ATOMIC_ACQUIRE);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&L[id], __ATOMIC_ACQUIRE) != a) return 0;
    const uint64_t *S = __atomic_load_n(&sinfo, __ATOMIC_ACQUIRE);
    if (!S) return 0;
    uint64_t si = __atomic_load_n(&S[id], __ATOMIC_ACQUIRE);
    uint32_t ai = (uint32_t)(si & 0xffff);
    if ((uint32_t)a != __atomic_load_n(&agen[ai], __ATOMIC_ACQUIRE)) return 0;
    if ((uint32_t)(x >> 32) != __atomic_load_n(&lgen[ai], __ATOMIC_ACQUIRE)) return 0;
    uint32_t tms = (uint32_t)x;
    return !tms || (int32_t)(tms - (uint32_t)(plat_now_ns() / 1000000u)) > 0;
}

int vk_texture_lease_mode(void) { return __atomic_load_n(&tex_lease_mode, __ATOMIC_ACQUIRE); }

// MKW_TEX_BIND_CHECK: the locked lookup of a leased binding; 1 when it uploaded (a lease that should not have been).
int vk_texture_lease_verify(int id) {
    lock();
    uint64_t u0 = n_uploads + n_reuploads;
    const VkTexImage *r = vk_texture_by_id_locked(id, NULL, NULL);
    int bad = n_uploads + n_reuploads != u0;
    if (bad) {
        static int nlog;
        if (nlog++ < 16) {
            const TexSlot *s = &tslots[id];
            rt_log("vk: texture bind check: slot %d (%#llx fmt %#x %ux%u) uploaded at a binding that skipped its check "
                   "(a lease, or MKW_TEX_PRECHECK) (epoch %u)", id,
                   (unsigned long long)(uintptr_t)s->t.mem, s->t.d.format, s->t.d.width, s->t.d.height, submit_epoch);
        }
    }
    (void)r;
    unlock();
    return bad;
}

// ---------------------------------------------------------------- pre-check (MKW_TEX_PRECHECK, D-109)
// st3 (D-108): the replay's long recordings were chunk threads asleep on tex_lock while another chunk held it over a
// texture's freshness check (XXH3 of the storage, an upload, ps5_mem_cold_begin's mprotect: ~0.35 ms a hold). A slot's
// check runs once per submission (cepoch, schk): whoever binds it first pays it under the lock, the others wait. Here
// the replay thread checks every slot the submission binds (OP_BIND_TEX, OP_BIND_IMG handles) before its chunks start,
// one lock per slot (the game's vk_texture_register gets in between). The chunks' first bindings then find the slot
// checked in this submission (vk_texture_checked) and keep their descriptor memo without the lock; what they still lock
// for (memo misses, the feedback scan) is a lookup with no check left in it. Same function, same order of effects, only
// earlier: the storage is read closer to the submit, the registrations seen are the ones applied by then (a slot
// registered again later is checked again where it is bound: its schk no longer matches). Slots bound only through
// handles the shaders read from memory (bindless) are checked where they are bound, as before.
// MKW_TEX_PRECHECK=0 (default, st4): off; 1: on; 2: on, and every binding that skips its check because of it also takes the
// locked lookup, which must upload nothing (vk_texture_lease_verify's line), a proof for one run.
static int precheck_mode = -1;
int vk_texture_precheck_mode(void) {
    if (precheck_mode < 0) {
        // Default 0 (st4): 1 055 slots a submission in 2.8 ms, serial on the replay thread before the chunks: the work moved
        // onto the critical path (45-52 fps against st3's 57). Kept for its verify mode and a later per-entry design.
        precheck_mode = rt_knob("TEX_PRECHECK", "0");
        if (precheck_mode)
            rt_log("vk: texture slots checked by the replay thread before a submission's chunks start (MKW_TEX_PRECHECK=%d%s)",
                   precheck_mode, precheck_mode == 2 ? ": skipped checks verified" : "");
    }
    return precheck_mode;
}
static uint32_t *pc_seen;   // per slot id: the submit_epoch it was pre-checked in (the replay thread only)
static uint64_t pc_subs, pc_slots, pc_ns;
static void pc_walk(const op_hdr *h, int depth, int *ids, int *n, int cap) {
    for (;;) {
        if (h->size < sizeof *h || (h->size & 7) || h->op >= OP_COUNT_) return;   // (the recording validates it)
        const void *a = nvn_op_payload(h);
        if (h->op == OP_END) return;
        if (h->op == OP_JUMP) {
            h = (const op_hdr *)(uintptr_t)((const p_jump *)a)->target;
            continue;
        }
        if (h->op == OP_CALL && depth < 16) pc_walk(nvn_op_first(((const p_jump *)a)->target), depth + 1, ids, n, cap);
        if (h->op == OP_BIND_TEX || h->op == OP_BIND_IMG) {
            const p_bind_handles *b = a;
            for (int i = 0; i < b->n && i < 32; i++) {
                uint64_t hv = b->h[i];
                int id = (int)(hv & 0xfffff);
                if (!hv || id >= ntslots || pc_seen[id] == submit_epoch || *n == cap) continue;
                pc_seen[id] = submit_epoch;
                ids[(*n)++] = id;
            }
        }
        h = nvn_op_next(h);
    }
}
// D-117 (MKW_TEX_PREPASS): the slots a submission binds whose entry is still to be made or never uploaded: what the
// one chunk that meets them first spent 10-100 ms on while the other chunk threads waited (sl3, ac1-ac3). Walked under
// one lock on the replay thread; vk_exec_par.c hands them to every recording thread before the chunks.
int vk_texture_new_slots(const uint64_t *handles, int n, int *ids, int cap) {
    if (n <= 0 || !ntslots) return 0;
    static int *all;
    enum { ALL = 16384 };
    lock();
    if (!pc_seen) pc_seen = calloc(1 << 20, sizeof *pc_seen);
    if (!all) all = malloc(sizeof *all * ALL);
    int k = 0, m = 0;
    if (pc_seen && all)
        for (int i = 0; i < n; i++)
            if (handles[i]) pc_walk(nvn_op_first(handles[i]), 0, all, &k, ALL);
    for (int i = 0; i < k && m < cap; i++) {
        int id = all[i];
        if (id >= ntslots || !tslots[id].used) continue;
        const TexSlot *s = &tslots[id];
        uint32_t g = agen[sinfo[id] & 0xffff];
        const Tex *e = s->ce && s->cgen == g ? s->ce : NULL;
        if (!e) {   // not resolved since its registration (the game registers slots all the time): what slot_resolve finds
            TexKey key;
            make_key(&s->t, &key);
            e = nvn_hm_get(&by_key, &key);
            if (!e) {   // no image of this descriptor: made, unless a live one at the address is followed
                const Tex *p = nvn_hm_get(&by_addr, &key.addr);
                while (p && p->released) p = p->next_at;
                if (!p && s->t.mem) ids[m++] = id;
                continue;
            }
            if (e->released) {   // taken back: its storage may hold another texture's data now (D-094)
                if (e->pub.mirrored && !e->pub.gpu_owned) ids[m++] = id;
                continue;
            }
        }
        if (!e->uploaded && e->pub.mirrored && !e->pub.gpu_owned) ids[m++] = id;
    }
    unlock();
    return m;
}

static uint64_t premade_used, premade_unused;   // D-122
// One of them, as its first binding would: the entry made and its storage checked (uploaded), once per submission.
void vk_texture_prepare_slot(int id) {
    tex_t t;
    int warm = 0;
    lock();
    if (id >= 0 && id < ntslots && tslots[id].used &&
        (!tslots[id].ce || tslots[id].cgen != agen[sinfo[id] & 0xffff]))
        t = tslots[id].t, warm = 1;
    unlock();
    Tex *pre = NULL;
    if (warm) {
        vk_tex_alpha_warm(&t);   // the BC1 decision's reads, without the lock
        // D-122: the entry and its image made here too, without the lock (entry_of adopts it under it), when no entry
        // of this descriptor exists yet: the image's memory and creation ran one thread at a time under tex_lock
        TexKey k;
        make_key(&t, &k);
        lock();
        int need = t.mem && !nvn_hm_get(&by_key, &k) && tex_alias >= 0;
        unlock();
        if (need && (pre = create_tex_dry(&t, &k, tex_alias))) tex_premade = pre;
    }
    lock();
    if (id >= 0 && id < ntslots && tslots[id].used) vk_texture_by_id_locked(id, NULL, NULL);
    Tex *left = tex_premade;
    tex_premade = NULL;
    unlock();
    if (left) {   // another thread made it meanwhile, or the slot resolved elsewhere: never used, freed after the batch
        vk_defer_image(left->pub.image, left->alloc);
        free(left);
        premade_unused++;
    } else if (pre) {
        premade_used++;
    }
    uint64_t pu = premade_used;
    if (pre && pu && !(pu & (pu - 1)) && pu >= 64)
        rt_log("vk: %llu texture entries made without the texture lock and taken, %llu made and not needed (MKW_TEX_PREPASS)",
               (unsigned long long)pu, (unsigned long long)premade_unused);
}

void vk_texture_precheck(const uint64_t *handles, int n) {
    if (vk_texture_precheck_mode() <= 0 || n <= 0) return;
    uint64_t t0 = kern_now_ns();
    static int *ids;
    enum { CAP = 16384 };
    lock();
    if (!pc_seen && ntslots) pc_seen = calloc(1 << 20, sizeof *pc_seen);
    if (!ids) ids = malloc(sizeof *ids * CAP);
    int k = 0;
    if (pc_seen && ids)
        for (int i = 0; i < n; i++)
            if (handles[i]) pc_walk(nvn_op_first(handles[i]), 0, ids, &k, CAP);
    unlock();
    for (int i = 0; i < k; i++) {   // one lock each: the game's registrations and the chunks' lookups get in between
        lock();
        if (ids[i] < ntslots && tslots[ids[i]].used) vk_texture_by_id_locked(ids[i], NULL, NULL);
        unlock();
    }
    pc_subs++, pc_slots += (uint64_t)k, pc_ns += kern_now_ns() - t0;
    if (pc_subs >= 3600) {
        rt_log("vk: texture pre-check: %.0f slots a submission, %.3f ms (MKW_TEX_PRECHECK)", (double)pc_slots / (double)pc_subs,
               (double)pc_ns / (double)pc_subs / 1e6);
        pc_subs = pc_slots = pc_ns = 0;
    }
}

// ---------------------------------------------------------------- descriptor slots
void vk_texture_register(int id, const tex_t *t, const view_t *v) {
    if (id < 0 || id >= (1 << 20)) rt_fatal("vk: texture slot %d out of range", id);
    lock();
    tex_unlock_mod++;   // tslots may move, the slot changes (MKW_TEX_HASH_UNLOCK)
    if (id >= ntslots) {
        int n = ntslots ? ntslots : 1024;
        while (n <= id) n *= 2;
        TexSlot *s = realloc(tslots, sizeof *s * (size_t)n);
        if (!s) rt_fatal("vk: out of memory for texture slots");
        memset(s + ntslots, 0, sizeof *s * (size_t)(n - ntslots));
        tslots = s, ntslots = n;
    }
    if (!sinfo) {
        uint64_t *p = calloc(1 << 20, sizeof *p);
        if (!p) rt_fatal("vk: out of memory for texture slot tokens");
        __atomic_store_n(&sinfo, p, __ATOMIC_RELEASE);
        uint64_t *c = calloc(1 << 20, sizeof *c);
        if (!c) rt_fatal("vk: out of memory for texture slot checks");
        __atomic_store_n(&schk, c, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&schk[id], 0, __ATOMIC_RELEASE);
    lease_cfg();
    if (slease) __atomic_store_n(&slease[id], 0, __ATOMIC_RELEASE);   // MKW_TEX_LEASE: the slot names something else
    TexSlot *s = &tslots[id];
    s->t = *t;
    s->used = 1;
    s->ce = NULL;
    slots_gen++;
    if (!++reg_serial) reg_serial = 1;
    __atomic_store_n(&sinfo[id], (uint64_t)reg_serial << 16 | agen_idx((uintptr_t)t->mem), __ATOMIC_RELEASE);
    s->has_view = v != NULL;
    if (v) s->v = *v;
    else memset(&s->v, 0, sizeof s->v);
    unlock();
}

// MKW_SLOT_FOLLOW (ours, PS5, D-059 follow-up; "like" by default, "any" restores upstream): which live texture a
// finalized slot may follow. MKW's transient pool gives one address to R11G11B10F, RGBA8 and RG16F targets in turn
// (0x8000f00200: 640x360 R11G11B10F blur targets, the 640x360 RGBA8 movie / capture targets, 2560x1440 targets). The
// menus' backdrop blur renders R11G11B10F there and finalizes the texture before the UI samples its slot; the slot
// then followed the live RGBA8 texture at that address, whose image holds R11G11B10F bit patterns (alias_copy, or the
// pool memory both are bound into) or stale texels: purple / teal / yellow backdrops. The console reads the bytes
// through the slot's own descriptor, so a live texture of another format or size is never what the slot means: its
// own finalized entry still holds what the game rendered through that descriptor.
static int follow_like_only(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = cfg_get("MKW_SLOT_FOLLOW");
        v = !(e && !strcmp(e, "any"));
        rt_log("vk: a finalized texture slot follows %s (MKW_SLOT_FOLLOW)",
               v ? "a live texture of its own format and size, else its own image" : "any live texture at its storage");
    }
    return v;
}

// p can stand in for a slot descriptor k of Vulkan format vk: the same level-0 geometry and the same format or its
// sRGB / UNORM twin (the cup movies: rendered into RGBA8, sampled through an RGBA8_SRGB descriptor).
static int follow_like(const Tex *p, const TexKey *k, VkFormat vk) {
    const nvn_texdesc *a = &p->key.d, *b = &k->d;
    if (a->target != b->target || a->width != b->width || a->height != b->height || a->depth != b->depth) return 0;
    return p->f.vk == vk || (vk_srgb_twin(vk) != VK_FORMAT_UNDEFINED && p->f.vk == vk_srgb_twin(vk));
}

// The entry slot s resolves to, and the view and has_view a caller gets with it (the slot's, with the descriptor's
// swizzle when the entry is another descriptor at the same storage). NULL when the slot names no texture.
static Tex *slot_resolve(TexSlot *s, view_t *view, int *has_view) {
    *view = s->v;
    *has_view = s->has_view;
    TexKey k;
    make_key(&s->t, &k);
    Tex *e = nvn_hm_get(&by_key, &k);
    if (!e || e->released) {   // MNG hle_nvn.c: a finalized slot follows the live texture at its storage
        // Prefer the live entry that differs from the slot descriptor only in its swizzle: transient render targets
        // share storage, and the newest one at the address is usually another size. The map screen samples its
        // 2250x1080 map target through an (R,G,B,1) descriptor and followed a 960x60 target at the same address.
        Tex *own = e, *any = NULL, *like = NULL;
        e = NULL;
        TexVkFormat sf;
        int strict = follow_like_only() && tex_vk_format(s->t.d.format, &sf);
        for (Tex *p = nvn_hm_get(&by_addr, &k.addr); p; p = p->next_at) {
            if (p->released) continue;
            if (!any) any = p;
            if (same_but_swizzle(&p->key, &k)) { e = p; break; }
            if (strict && !like && follow_like(p, &k, sf.vk)) like = p;
        }
        // A live texture of another format or size is followed only when the slot has no image of its own left.
        if (!e) e = !strict ? (any ? any : own) : like ? like : own ? own : any;
    }
    if (!e) e = s->t.mem ? entry_of(&s->t) : NULL;
    // A followed texture is another descriptor at the same storage: its image holds the content, but sampling takes the
    // slot descriptor's swizzle. The UI renders text into RGBA8 and samples it through a (A,A,A,A) descriptor; with the
    // render target's RGBA swizzle the text blur saw R = 1 everywhere and drew solid boxes behind tips and labels.
    if (e && !(s->has_view && s->v.set_swizzle)) {
        const nvn_texdesc *d = &s->t.d;
        uint8_t sw[4] = {(uint8_t)d->swizzle_r, (uint8_t)d->swizzle_g, (uint8_t)d->swizzle_b, (uint8_t)d->swizzle_a};
        if (!(sw[0] | sw[1] | sw[2] | sw[3]))   // descriptors built without nvnTextureBuilderSetDefaults
            sw[0] = NVN_TEXTURE_SWIZZLE_R, sw[1] = NVN_TEXTURE_SWIZZLE_G, sw[2] = NVN_TEXTURE_SWIZZLE_B,
            sw[3] = NVN_TEXTURE_SWIZZLE_A;
        if (memcmp(sw, e->pub.swz, 4)) {
            if (!s->has_view) memset(view, 0, sizeof *view);
            memcpy(view->swz, sw, 4);
            view->set_swizzle = 1;
            *has_view = 1;
        }
    }
    // ...and the slot descriptor's sRGB-ness: the cup movies are converted into an RGBA8 target and composited through
    // an RGBA8_SRGB descriptor of that storage, whose sampling decodes to linear; through the target's UNORM format the
    // movie came out with the sRGB curve applied twice (grey, live23 01/11/2026). Only the twin, which the image lists.
    if (e && !(*has_view && view->set_format)) {
        TexVkFormat f;
        if (tex_vk_format(s->t.d.format, &f) && f.vk != e->pub.format && f.vk == vk_srgb_twin(e->pub.format)) {
            if (!*has_view) memset(view, 0, sizeof *view);
            view->format = (uint16_t)s->t.d.format;
            view->set_format = 1;
            *has_view = 1;
        }
    }
    return e;
}

void vk_texture_lock(void) { lock_at("vk_texture_lock", __builtin_return_address(0)); }
void vk_texture_unlock(void) { unlock(); }
int vk_texture_shared_lock(void) {
    if (!__atomic_load_n(&tex_ready, __ATOMIC_ACQUIRE)) return 0;
    if (__atomic_load_n(&tex_lock.owner, __ATOMIC_RELAXED) == plat_thread_id() && tex_lock.depth) return 0;
    plat_mutex_lock_shared(&tex_lock.m);
    return 1;
}
void vk_texture_shared_unlock(void) { plat_mutex_unlock_shared(&tex_lock.m); }
// The locked lookup's answer when it would change nothing: the slot's entry resolved at the current generation and its
// check made in this submission (vk_texture_by_id_locked's s->cepoch), no MKW_GPU_GUARD notes, no MKW_REG_LATE check.
const VkTexImage *vk_texture_by_id_peek(int id, view_t *view, int *has_view) {
    if (id < 0 || id >= ntslots || !tslots[id].used || vk_guard_on() || vk_tex_reg_limit) return NULL;
    const TexSlot *s = &tslots[id];
    if (!s->ce || s->cgen != agen[sinfo[id] & 0xffff] || s->cepoch != submit_epoch || s->ce->seen != submit_epoch)
        return NULL;
    if (view) *view = has_view ? s->cview : s->v;
    if (has_view) *has_view = view ? s->chas_view : s->has_view;
    return &s->ce->pub;
}
uint32_t vk_texture_slots_gen(void) { return slots_gen; }

uint64_t vk_texture_slot_token(int id) {
    const uint64_t *si = __atomic_load_n(&sinfo, __ATOMIC_ACQUIRE);
    if (!si || id < 0 || id >= (1 << 20)) return 0;
    uint64_t v = __atomic_load_n(&si[id], __ATOMIC_ACQUIRE);
    return v ? (v >> 16) << 32 | __atomic_load_n(&agen[v & 0xffff], __ATOMIC_ACQUIRE) : 0;
}
uint32_t vk_sampler_gen(void) { return __atomic_load_n(&samp_gen, __ATOMIC_RELAXED); }

const VkTexImage *vk_texture_by_id(int id, view_t *view, int *has_view) {
    lock();
    const VkTexImage *r = vk_texture_by_id_locked(id, view, has_view);
    unlock();
    return r;
}

// The NVN format and address the game registered in slot id (the dump compares them with the image the slot resolves
// to: a slot may resolve to an image another texture at that address made, in its own format). 0 if not registered.
uint32_t vk_texture_slot_format(int id, uint64_t *addr) {
    lock();
    uint32_t f = id >= 0 && id < ntslots && tslots[id].used ? tslots[id].t.d.format : 0;
    if (addr) *addr = f ? (uint64_t)(uintptr_t)tslots[id].t.mem : 0;
    unlock();
    return f;
}

// A sampled slot that resolves to no image (the draw binds a zero stand-in): the first 32 slot ids, with why. run106's
// final composite read four such slots and came out black.
static void unresolved_note(int id, const TexSlot *s) {
    static int seen[32], n;
    for (int i = 0; i < n; i++) if (seen[i] == id) return;
    if (n == 32) return;
    seen[n++] = id;
    if (!s) { rt_log("vk: texture slot %d sampled but never registered: zero stand-in", id); return; }
    const nvn_texdesc *d = &s->t.d;
    rt_log("vk: texture slot %d (addr %#llx fmt %#x target %d %ux%ux%u levels %d flags %#x) has no image: zero stand-in",
           id, (unsigned long long)(uintptr_t)s->t.mem, d->format, d->target, d->width, d->height, d->depth, d->levels, d->flags);
}

// MKW_REG_LATE=1 (a measurement, with MKW_REG_QUEUED off): the replay resolving a slot that the game registered again
// after the submission being recorded was made. Registrations apply at once on the game's thread while the replay
// records a few submits behind: such a lookup gets what the game put there for a later frame (vk_backend.c reg_queued;
// Hookshot's "MKW shadows in bands for a frame"; candados-lectura, the kart's shadow). One line a frame with the count
// and the first slots.
uint32_t vk_tex_reg_limit;   // replay thread: the last registration made before the submission being recorded; 0 none

uint32_t vk_texture_reg_serial(void) { return __atomic_load_n(&reg_serial, __ATOMIC_RELAXED); }

static void late_note(int id, const TexSlot *s) {
    static struct { uint64_t frame; uint32_t n; int k; char first[160]; } L;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != L.frame) {
        if (L.n) rt_log("tex: f%llu %u slot lookups saw a registration made after their submission:%s",
                        (unsigned long long)L.frame, L.n, L.first);
        L.frame = f, L.n = 0, L.k = 0, L.first[0] = 0;
    }
    if (++L.n <= 4 && L.k < (int)sizeof L.first - 40)
        L.k += snprintf(L.first + L.k, sizeof L.first - (size_t)L.k, " %d=%ux%ux%u/%#x", id, s->t.d.width, s->t.d.height,
                        s->t.d.depth, s->t.d.format);
}

const VkTexImage *vk_texture_by_id_locked(int id, view_t *view, int *has_view) {
    int again = 0;
restart:
    if (id < 0 || id >= ntslots || !tslots[id].used) { unresolved_note(id, NULL); return NULL; }
    TexSlot *s = &tslots[id];
    if (vk_tex_reg_limit && (int32_t)((uint32_t)(sinfo[id] >> 16) - vk_tex_reg_limit) > 0) late_note(id, s);
    uint32_t g = agen[sinfo[id] & 0xffff];
    if (!s->ce || s->cgen != g) {   // resolved again: an entry at its address was created, dropped or released, or the
        view_t v;                   // slot registered (s->ce cleared); an empty result is not kept: image creation may
        int hv;                     // succeed later
        uint64_t w0 = plat_wait_track ? plat_now_ns() : 0;   // MKW_SLOW_REC_MS
        s->ce = slot_resolve(s, &v, &hv);   // entry_of may create an entry and bump g: g read before it
        if (w0) vk_tex_work_ns[0] += plat_now_ns() - w0;
        s->cview = v, s->chas_view = (uint8_t)hv;
        s->cgen = g;
        s->cepoch = 0;
    }
    Tex *e = s->ce;
    // Bindings of one submit share one check, answered from the submit's write-watch snapshot (guest writes during a
    // replay race the GPU read on hardware too). After one check an entry is either uploaded or never uploads (not
    // mirrored, GPU-owned or no CPU layout), so a slot that checked its entry in this submit has nothing left to do.
    if (e && s->cepoch != submit_epoch) {
        if ((!e->uploaded && !e->upjob) || e->checked != submit_epoch) {   // D-124: a queued first upload counts as made
            tex_hash_may_unlock = !again;
            tex_lease_want = tex_lease_mode > 0, tex_lease_k = 0;   // MKW_TEX_LEASE: whether the check could be skipped
            uint64_t w1 = plat_wait_track ? plat_now_ns() : 0;   // MKW_SLOW_REC_MS
            int redo = make_fresh_snap(e);
            if (w1) vk_tex_work_ns[1] += plat_now_ns() - w1;
            tex_lease_want = 0;
            tex_hash_may_unlock = 0;
            if (redo) { again = 1; goto restart; }   // e or the slot may have changed while the lock was dropped
            e->checked = submit_epoch;
            if (e->uploaded || !e->pub.mirrored || e->pub.gpu_owned) lease_grant(id, s, e);
            tex_lease_k = 0;
        }
        s->cepoch = submit_epoch;
        __atomic_store_n(&schk[id], (uint64_t)submit_epoch << 32 | s->cgen, __ATOMIC_RELEASE);
    }
    if (view) *view = has_view ? s->cview : s->v;
    if (has_view) *has_view = view ? s->chas_view : s->has_view;
    if (e) e->seen = submit_epoch;
    if (!e) unresolved_note(id, s);
    else if (vk_guard_on()) {
        vk_guard_note(&e->use);
        if (vk_guard_test() == GUARD_TEST_FREE) vk_guard_test_free(e->use);
    }
    return e ? &e->pub : NULL;
}

// Whether slot id had its freshness check in submit epoch ep (vk_texture_epoch) on an entry still current, so that
// vk_texture_by_id_locked would only repeat it: the chunks of MKW_REPLAY_PAR skip the texture lock for the first binding
// of a slot another chunk already checked (each thread's descriptor memo is its own). Unlocked; a registration since
// clears it, and an entry created, dropped or released at the slot's address moves its agen.
int vk_texture_checked(int id, uint32_t ep) {
    uint64_t *c = __atomic_load_n(&schk, __ATOMIC_ACQUIRE);
    if (!c || id < 0 || id >= (1 << 20)) return 0;
    uint64_t v = __atomic_load_n(&c[id], __ATOMIC_ACQUIRE);
    if (!v || (uint32_t)(v >> 32) != ep) return 0;
    uint64_t si = __atomic_load_n(&sinfo[id], __ATOMIC_ACQUIRE);
    return (uint32_t)v == __atomic_load_n(&agen[si & 0xffff], __ATOMIC_ACQUIRE);
}

// vk_dump: the swizzle selectors of the descriptor registered in slot id; 0 when the slot is empty.
int vk_texture_slot_swz(int id, uint8_t swz[4]) {
    lock();
    int ok = id >= 0 && id < ntslots && tslots[id].used;
    if (ok) {
        const nvn_texdesc *d = &tslots[id].t.d;
        swz[0] = (uint8_t)d->swizzle_r, swz[1] = (uint8_t)d->swizzle_g, swz[2] = (uint8_t)d->swizzle_b;
        swz[3] = (uint8_t)d->swizzle_a;
    }
    unlock();
    return ok;
}

uint32_t vk_texture_epoch(void) { return __atomic_load_n(&submit_epoch, __ATOMIC_RELAXED); }

void vk_texture_new_submit(void) {
    lock();
    if (!++submit_epoch) submit_epoch = 1;
    static uint64_t log_at;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) / 60;
    if ((rt_trace & RT_TRACE_PERF) && f != log_at && tex_alias > 0) {
        log_at = f;
        rt_log("perf: frame %llu: texture aliases: content copied %llu, filled from storage %llu, left uninitialised %llu",
               (unsigned long long)f * 60, (unsigned long long)n_alias_copied, (unsigned long long)n_alias_upload,
               (unsigned long long)n_alias_uninit);
        n_alias_copied = n_alias_upload = n_alias_uninit = 0;
        rt_log("perf: frame %llu: texture re-uploads %llu (%.1f MiB, %.2f ms), after WriteTexels %llu (%.1f MiB, %.2f ms)",
               (unsigned long long)f * 60, (unsigned long long)ru_n, ru_bytes / 1048576.0, ru_ns / 1e6,
               (unsigned long long)ru_wt_n, ru_wt_bytes / 1048576.0, ru_wt_ns / 1e6);
        ru_n = ru_bytes = ru_ns = ru_wt_n = ru_wt_bytes = ru_wt_ns = 0;
        uint64_t ck, calls, untr;
        vk_mem_snap_stats(&ck, &calls, &untr);
        rt_log("perf: frame %llu: binding storage checks %llu (texture %llu), write-watch snapshot queries %llu, untracked %llu",
               (unsigned long long)f * 60, (unsigned long long)ck, (unsigned long long)n_checks, (unsigned long long)calls,
               (unsigned long long)untr);
        n_checks = 0;
    }
    unlock();
}

// ---------------------------------------------------------------- samplers (LAS textures.c)
static VkCompareOp compare_op(uint32_t f) {
    switch (f) {
    case NVN_COMPARE_FUNC_NEVER: return VK_COMPARE_OP_NEVER;
    case NVN_COMPARE_FUNC_LESS: return VK_COMPARE_OP_LESS;
    case NVN_COMPARE_FUNC_EQUAL: return VK_COMPARE_OP_EQUAL;
    case NVN_COMPARE_FUNC_LEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case NVN_COMPARE_FUNC_GREATER: return VK_COMPARE_OP_GREATER;
    case NVN_COMPARE_FUNC_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
    case NVN_COMPARE_FUNC_GEQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static struct { int init, mirror_clamp_edge, minmax, border_no_format; } sf;

static void sampler_features(VkCtx *c) {
    if (sf.init) return;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .pNext = c->has_custom_border_color ? &cbf : NULL};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(c->phys, &f2);
    sf.mirror_clamp_edge = f12.samplerMirrorClampToEdge;
    sf.minmax = f12.samplerFilterMinmax;
    sf.border_no_format = c->has_custom_border_color && cbf.customBorderColors && cbf.customBorderColorWithoutFormat;
    sf.init = 1;
}

static VkSampler make_sampler(VkCtx *c, const samp_par *d) {
    sampler_features(c);
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->magf == NVN_MAG_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->minf;
    si.minFilter = mf == 1 || mf == 3 || mf == 5 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    const uint8_t wrap[3] = {d->ws, d->wt, d->wr};
    int border = 0;
    for (int i = 0; i < 3; i++) {
        switch (wrap[i]) {
        case NVN_WRAP_MODE_CLAMP: case NVN_WRAP_MODE_CLAMP_TO_EDGE: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE:
            modes[i] = sf.mirror_clamp_edge ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            break;
        case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: case NVN_WRAP_MODE_CLAMP_TO_BORDER:
            modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            border = 1;
            break;
        case NVN_WRAP_MODE_MIRRORED_REPEAT: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0], si.addressModeV = modes[1], si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= NVN_MIN_FILTER_LINEAR) si.maxLod = si.minLod + 0.25f;   // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    float lim = c->props.limits.maxSamplerLodBias;
    si.mipLodBias = fmaxf(-lim, fminf(lim, d->lod_bias));
    // MKW_ANISO=N (Graphics tab; "game" by default): at least N-times anisotropic
    // filtering on mipmapped samplers with linear filtering, on top of what the game asks.
    float aniso = d->aniso;
    static float aniso_min = -1;
    if (aniso_min < 0) aniso_min = (float)atof(cfg_value("MKW_ANISO"));   // "game": 0
    if (mf >= NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST && si.minFilter == VK_FILTER_LINEAR && aniso < aniso_min) aniso = aniso_min;
    if (aniso > 1) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = fminf(aniso, c->props.limits.maxSamplerAnisotropy);
    }
    if (d->cmp_mode) {
        si.compareEnable = VK_TRUE;
        si.compareOp = compare_op(d->cmp_func);
    }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    VkSamplerReductionModeCreateInfo rm = {.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO};
    const void **tail = &si.pNext;
    if (border) {
        const float *b = d->border;
        if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (b[0] == 1 && b[1] == 1 && b[2] == 1 && b[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (sf.border_no_format) {
            memcpy(cb.customBorderColor.float32, b, 16);
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            *tail = &cb;
            tail = &cb.pNext;
        } else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    if (d->reduction && sf.minmax && !si.compareEnable) {
        rm.reductionMode = d->reduction == NVN_SAMPLER_REDUCTION_MIN ? VK_SAMPLER_REDUCTION_MODE_MIN : VK_SAMPLER_REDUCTION_MODE_MAX;
        *tail = &rm;
    }
    VkSampler s;
    VkResult r = vkCreateSampler(c->device, &si, NULL, &s);
    if (r != VK_SUCCESS) rt_fatal("vk: vkCreateSampler failed (%d)", (int)r);
    return s;
}

void vk_sampler_register(int id, const samp_par *s) {
    if (id < 0 || id >= (1 << 12)) rt_fatal("vk: sampler slot %d out of range", id);
    lock();
    if (id >= nsslots) {
        int n = nsslots ? nsslots : 256;
        while (n <= id) n *= 2;
        SampSlot *p = realloc(sslots, sizeof *p * (size_t)n);
        if (!p) rt_fatal("vk: out of memory for sampler slots");
        memset(p + nsslots, 0, sizeof *p * (size_t)(n - nsslots));
        sslots = p, nsslots = n;
    }
    sslots[id].p = *s;
    sslots[id].s = sslots[id].sp = VK_NULL_HANDLE;
    sslots[id].used = 1;
    samp_gen++;
    unlock();
}

// Caller holds the lock.
static VkSampler sampler_for(VkCtx *c, const samp_par *s) {
    samp_par k;
    memset(&k, 0, sizeof k);
    k = *s;
    VkSampler v = (VkSampler)nvn_hm_get(&samplers, &k);
    if (!v) {
        v = make_sampler(c, &k);
        nvn_hm_put(&samplers, &k, (void *)v);
    }
    return v;
}

VkSampler vk_sampler_for(const samp_par *s) {
    VkCtx *c = vk_ctx();
    if (!c || !s) return VK_NULL_HANDLE;
    lock();
    VkSampler v = sampler_for(c, s);
    unlock();
    return v;
}

// Samplers live until shutdown, so a slot keeps the one its parameters map to until it is registered again.
VkSampler vk_sampler_by_id_locked(int id) {
    VkCtx *c = vk_ctx();
    if (!c) return VK_NULL_HANDLE;
    VkSampler v = VK_NULL_HANDLE;
    if (id >= 0 && id < nsslots && sslots[id].used) {
        SampSlot *s = &sslots[id];
        if (!s->s) s->s = sampler_for(c, &s->p);
        v = s->s;
    }
    return v;
}

VkSampler vk_sampler_point_by_id_locked(int id) {
    VkCtx *c = vk_ctx();
    if (!c || id < 0 || id >= nsslots || !sslots[id].used) return VK_NULL_HANDLE;
    SampSlot *s = &sslots[id];
    if (!s->sp) {
        samp_par k = s->p;
        k.magf = NVN_MAG_FILTER_NEAREST;
        k.minf = k.minf == NVN_MIN_FILTER_LINEAR ? NVN_MIN_FILTER_NEAREST :
                 k.minf > NVN_MIN_FILTER_LINEAR ? NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST : k.minf;
        k.aniso = 1;
        s->sp = sampler_for(c, &k);
    }
    return s->sp;
}

VkSampler vk_sampler_by_id(int id) {
    lock();
    VkSampler v = vk_sampler_by_id_locked(id);
    unlock();
    return v;
}

int vk_sampler_params(int id, samp_par *out) {
    lock();
    int ok = id >= 0 && id < nsslots && sslots[id].used;
    if (ok) *out = sslots[id].p;
    unlock();
    return ok;
}


// ---------------------------------------------------------------- D-132: long tex_lock holds by taker
uint64_t tex_hold_t0;
const char *tex_hold_fn;
const void *tex_hold_ra;
const char *tex_hold_phase;
uint64_t tex_hold_phase_ns;
static struct { const char *fn, *ph; const void *ra; uint64_t n, ns, max, ph_ns; } holds[32];
void tex_hold_note(uint64_t ns) {   // tex_lock held
    int i = 0;
    const char *ph = tex_hold_phase ? tex_hold_phase : "-";
    for (; i < 32 && holds[i].fn && (holds[i].fn != tex_hold_fn || holds[i].ra != tex_hold_ra || holds[i].ph != ph); i++) {}
    if (i == 32) return;
    holds[i].fn = tex_hold_fn, holds[i].ra = tex_hold_ra, holds[i].ph = ph;
    holds[i].n++, holds[i].ns += ns, holds[i].ph_ns += tex_hold_phase_ns;
    if (ns > holds[i].max) holds[i].max = ns;
}
void vk_tex_hold_log(void) {   // tex_lock held
    if (!holds[0].fn) return;
    char line[1536];
    int at = snprintf(line, sizeof line, "vk: tex_lock holds over 1 ms in 5 s (taker/longest part: count, ms, max ms, part ms):");
    for (int k = 0; k < 8; k++) {   // the eight largest totals
        int b = -1;
        for (int i = 0; i < 32 && holds[i].fn; i++)
            if (holds[i].n && (b < 0 || holds[i].ns > holds[b].ns)) b = i;
        if (b < 0) break;
        uintptr_t ra = (uintptr_t)holds[b].ra;
        at += snprintf(line + at, sizeof line - at, " %s%s%llx/%s: %llu, %.1f, %.1f, %.1f;", holds[b].fn,
                       ra ? "@exe+0x" : "", ra ? (unsigned long long)(ra - plat_exe_base()) : 0ull, holds[b].ph,
                       (unsigned long long)holds[b].n, holds[b].ns / 1e6, holds[b].max / 1e6, holds[b].ph_ns / 1e6);
        if (at >= (int)sizeof line - 80) break;
        holds[b].n = 0;
    }
    rt_log("%s", line);
    memset(holds, 0, sizeof holds);
    extern uint64_t ujh_refused[8];
    rt_log("vk: changed textures uploaded inline, not by a worker, in 5 s: context %llu, on a worker %llu, queued %llu, "
           "WriteTexels %llu, GPU-written %llu, small %llu, workers off %llu", (unsigned long long)ujh_refused[0],
           (unsigned long long)ujh_refused[1], (unsigned long long)ujh_refused[2], (unsigned long long)ujh_refused[3],
           (unsigned long long)ujh_refused[4], (unsigned long long)ujh_refused[5], (unsigned long long)ujh_refused[6]);
    memset(ujh_refused, 0, sizeof ujh_refused);
}
