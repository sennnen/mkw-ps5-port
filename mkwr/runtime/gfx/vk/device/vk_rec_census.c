// MKW_REUSE_CENSUS=1 (a measurement, default 0; ours, PS5 port; docs/PERF_60.md section (m)): what of a race frame's
// replay repeats the frames before it, measured where reuse would act, on the serial replay and on MKW_REPLAY_PAR's
// chunk threads alike.
// - A "draw" here is a draw or dispatch op and what the replay does from the previous one to it. Per draw:
//   * its NVN run: the ops since the previous draw, the draw op included, hashed byte for byte ("strict") and
//     normalised ("loose": uniform block addresses, inline uniform data, indirect arguments read at record time, render
//     conditions' addresses, the state objects' undefined bits, the handle arrays' unused tail and the targets' view
//     padding left out; upstream's MKW_REUSE found these move every frame);
//   * the Vulkan state it is made with: the command buffer's bound state just after its draw command (pipeline, vertex
//     and index buffers, every dynamic state, the pass, push constants) and the descriptor contents bind_resources
//     made for its sets, "strict" as they are and "loose" with every uniform buffer's buffer and offset left out (the
//     game's blocks, c0, the support buffer, pushed constants: their copies move every submission), plus its draw
//     command;
//   * its command run: the Vulkan commands made since the previous draw (what a recorded command buffer would hold).
// - Every large submission (>= 500 draws: the race frame's big one) is kept; every 16th is compared with the two before
//   it, at the same place (the n-th draw against the n-th) and anywhere (as multisets: what a cache keyed by content
//   would find). Of the draws whose loose NVN run equals the same place's two frames before, how many have equal loose
//   Vulkan state (whether the game's commands predict ours), and for draws whose state differs, which part does.
// - The commands that set what the command buffer holds already (by slot, per command buffer: what a filter or
//   MKW_DYN_DIFF could leave out), per command and frame.
// - The driver's time per command: a chunk thread's command buffer is recorded through packets made and run at once
//   (vk_rec.c rec_local_begin), and one call in eight of each command is timed around the driver call.
// - prepare_draw's and bind_resources' stages (MKW_TRACE=draw's split, then only on the replay thread) summed over every
//   recording thread.
// Lines every 5 s ("rcn:"). The census costs the recording ~1 us a draw; compare shares, not the frame rate.
#define VK_REC_IMPL
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <x86intrin.h>

#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "vk_draw_internal.h"
#include "vk_rec_census.h"
#include "vk_rec_int.h"
#include "platform/platform.h"

int rcn_on;
const char *rec_op_name(uint32_t op);   // vk_rec.c

#define RC_THREADS 64
#define RC_CHUNKS VK_SPLIT_EXTRA
#define RC_BIG 500
#define RC_EVERY 16

static uint64_t mix(uint64_t h, uint64_t w) { return (h ^ w) * 0xBF58476D1CE4E5B9ull ^ ((h ^ w) >> 29); }
static uint64_t hbytes(uint64_t h, const void *v, size_t n) {
    const uint8_t *p = v;
    for (size_t i = 0; i < n; i += 8) {
        uint64_t w = 0;
        memcpy(&w, p + i, n - i < 8 ? n - i : 8);
        h = mix(h, w);
    }
    return h;
}
// A packet with its pointers into itself made relative, so equal packets hash equal wherever they lie.
static uint64_t hpacket(uint32_t op, const uint64_t *p, uint32_t words) {
    uint64_t h = op + 1, lo = (uint64_t)(uintptr_t)p, hi = lo + 8ull * words;
    for (uint32_t i = 0; i < words; i++) h = mix(h, p[i] >= lo && p[i] < hi ? p[i] - lo : p[i]);
    return h | 1;
}

// ---- bound state by slot (as vk_rec_reuse.c, per thread and command buffer)
enum {
    S_PIPE = 0,              // +bind point (0 graphics, 1 compute)
    S_VB = 2,                // +binding (17)
    S_IB = S_VB + 17,
    S_OP = S_IB + 1,         // +packet op: single-valued state (BeginRendering: the open pass; PushConstants)
    S_BOOL = S_OP + 64,      // +0/+1: the two commands rec_bool serves
    S_BEN = S_BOOL + 2,      // +target
    S_BEQ = S_BEN + 8,
    S_WM = S_BEQ + 8,
    S_STF = S_WM + 8,        // stencil compare mask, op, reference, write mask: +2 * which + back face
    S_PUSHD = S_STF + 8,     // +bind point * 4 + set: a push (its data)
    S_BINDD = S_PUSHD + 8,   // +bind point * 4 + set: a bound set (handle and the bind's offsets)
    S_N = S_BINDD + 8,
};
enum { C_PIPE, C_VB, C_IB, C_DYN, C_PASS, C_DESC, C_DRAW, C_N };
static const char *const c_name[C_N] = {"pipeline", "vertex buffers", "index buffer", "dynamic state", "pass",
                                        "descriptors", "draw command"};
enum { H_NS, H_NL, H_VS, H_VL, H_SEG, H_N };
typedef struct { uint64_t h[H_N], c[C_N]; } Seg;
typedef struct { Seg *s; int n, cap; } List;

typedef struct {
    uint64_t slot[S_N];
    int bp, seg_bp;
    void *bool_fn[2];
    uint64_t ds[2][2], dl[2][2];                  // descriptor contents of sets 0/1 per bind point, strict and loose
    uint64_t ns, nl, seg, drawpk, uniq;           // the draw being gathered
    List *cur;
    uint64_t tot[64], red[64], loc[64], dtk[64], dn[64];   // per command: packets, repeats, local packets, timed ticks, timed
    const uint64_t *pd, *pdn, *br, *td;           // this thread's MKW_TRACE=draw stage sums (vk_draw_internal.h)
} Tl;
static Tl *tl_tab[RC_THREADS];
static volatile int32_t tl_n;
static _Thread_local Tl *T_;
static List serial, chunks[RC_CHUNKS];
static int sub_nch;

static Tl *tl(void) {
    if (T_) return T_;
    Tl *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("vk: out of memory (MKW_REUSE_CENSUS)");
    t->cur = &serial;
    t->pd = pd_tsc, t->pdn = &pd_n, t->br = br_tsc, t->td = td_stat;
    int i = __atomic_fetch_add(&tl_n, 1, __ATOMIC_ACQ_REL);
    if (i < RC_THREADS) __atomic_store_n(&tl_tab[i], t, __ATOMIC_RELEASE);
    return T_ = t;
}

static uint64_t t0_tsc, t0_ns, log_ns;

void rcn_init(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *e = cfg_get("MKW_REUSE_CENSUS");
    rcn_on = e && atoi(e) > 0;
    if (!rcn_on) return;
    t0_tsc = __rdtsc(), t0_ns = kern_now_ns(), log_ns = t0_ns;
    rt_log("vk: reuse census on (MKW_REUSE_CENSUS): repeats of the NVN ops and of the Vulkan state per draw against the "
           "frames before, commands that repeat the bound value, the driver's time per command (chunk threads recorded "
           "through local packets), prepare_draw's stages on every recording thread; lines every 5 s");
}

// ---- the recorder's side

static int set_slot(Tl *t, int s, uint64_t h) {   // 1: it held that already
    int same = t->slot[s] == h;
    t->slot[s] = h;
    return same;
}

void rcn_cb_begin(void) {
    Tl *t = tl();
    memset(t->slot, 0, sizeof t->slot);
    memset(t->ds, 0, sizeof t->ds), memset(t->dl, 0, sizeof t->dl);
    t->bp = 0;
}

void rcn_fallback(void) {   // a call made without a packet (a chained structure): the pass and pushes are unknown now
    Tl *t = tl();
    t->slot[S_OP + R_BeginRendering] = ++t->uniq << 1;
    for (int i = 0; i < 8; i++) t->slot[S_PUSHD + i] = ++t->uniq << 1;
}

void rcn_driver_time(uint32_t op, uint64_t ticks) {
    Tl *t = tl();
    t->dtk[op & 63] += ticks, t->dn[op & 63]++;
}

void rcn_packet(uint32_t op, const uint64_t *p, uint32_t words) {
    Tl *t = tl();
    op &= 63;
    t->tot[op]++;
    if (rec_tl_now) t->loc[op]++;
    uint64_t h = hpacket(op, p, words);
    t->seg = mix(t->seg, h);
    int same = 1, state = 1;
    switch (op) {
    case R_BindPipeline: {
        const A_BindPipeline *a = (const void *)p;
        t->bp = a->bp == VK_PIPELINE_BIND_POINT_COMPUTE;
        same = set_slot(t, S_PIPE + t->bp, h);
        break;
    }
    case R_BindVertexBuffers2: {
        const A_BindVertexBuffers2 *a = (const void *)p;
        for (uint32_t i = 0; i < a->n && a->first + i < 17; i++) {
            uint64_t v = mix(mix(op, (uint64_t)(uintptr_t)a->b[i]), a->o[i]);
            v = mix(mix(v, a->sz ? a->sz[i] : ~0ull), a->st ? a->st[i] : ~0ull) | 1;
            same &= set_slot(t, S_VB + (int)(a->first + i), v);
        }
        break;
    }
    case R_BindIndexBuffer: same = set_slot(t, S_IB, h); break;
    case R_Bool: {
        const A_Bool *a = (const void *)p;
        int k = t->bool_fn[0] == (void *)a->fn ? 0 : t->bool_fn[1] == (void *)a->fn ? 1 : -1;
        if (k < 0) k = !t->bool_fn[0] ? 0 : 1, t->bool_fn[k] = (void *)a->fn;
        same = set_slot(t, S_BOOL + k, h);
        break;
    }
    case R_BlendEnable: case R_BlendEquation: case R_WriteMask: {
        const A_Targets *a = (const void *)p;
        size_t el = op == R_BlendEquation ? sizeof(VkColorBlendEquationEXT) : 4;
        int base = op == R_BlendEnable ? S_BEN : op == R_BlendEquation ? S_BEQ : S_WM;
        for (uint32_t i = 0; i < a->n && a->first + i < 8; i++)
            same &= set_slot(t, base + (int)(a->first + i), hbytes(op, (const uint8_t *)a->v + el * i, el) | 1);
        break;
    }
    case R_SetStencilCompareMask: case R_SetStencilOp: case R_SetStencilReference: case R_SetStencilWriteMask: {
        VkStencilFaceFlags f = *(const VkStencilFaceFlags *)p;   // the first field of each
        int w = op == R_SetStencilCompareMask ? 0 : op == R_SetStencilOp ? 1 : op == R_SetStencilReference ? 2 : 3;
        if (f & VK_STENCIL_FACE_FRONT_BIT) same &= set_slot(t, S_STF + 2 * w, h);
        if (f & VK_STENCIL_FACE_BACK_BIT) same &= set_slot(t, S_STF + 2 * w + 1, h);
        break;
    }
    case R_PushTpl: {
        const A_PushTpl *a = (const void *)p;
        same = set_slot(t, S_PUSHD + t->bp * 4 + (int)(a->set & 3), h);
        break;
    }
    case R_Push: {
        const A_Push *a = (const void *)p;
        same = set_slot(t, S_PUSHD + (a->bp == VK_PIPELINE_BIND_POINT_COMPUTE) * 4 + (int)(a->set & 3), h);
        break;
    }
    case R_BindDescriptorSets: {
        const A_BindDescriptorSets *a = (const void *)p;
        int b = a->bp == VK_PIPELINE_BIND_POINT_COMPUTE;
        uint64_t off = hbytes(0, a->d, sizeof *a->d * a->nd);
        for (uint32_t i = 0; i < a->n && a->first + i < 4; i++)
            same &= set_slot(t, S_BINDD + b * 4 + (int)(a->first + i), mix(mix((uint64_t)(uintptr_t)a->s[i], off), a->first + i) | 1);
        break;
    }
    case R_EndRendering: t->slot[S_OP + R_BeginRendering] = 0, state = 0; break;
    case R_Draw: case R_DrawIndexed: case R_DrawIndexedIndirect: case R_DrawIndexedIndirectCount: case R_DrawIndirect:
    case R_DrawIndirectCount: case R_DrawMesh:
        t->drawpk = mix(t->drawpk, h), t->seg_bp = 0, state = 0;
        break;
    case R_Dispatch: case R_DispatchIndirect: t->drawpk = mix(t->drawpk, h), t->seg_bp = 1, state = 0; break;
    case R_BeginRendering: case R_PushConstants: case R_SetBlendConstants: case R_SetCullMode: case R_SetDepthBias:
    case R_SetDepthBiasEnable: case R_SetDepthCompareOp: case R_SetDepthTestEnable: case R_SetDepthWriteEnable:
    case R_SetFrontFace: case R_SetPrimitiveRestartEnable: case R_SetPrimitiveTopology: case R_SetRasterizerDiscardEnable:
    case R_SetScissorWithCount: case R_SetStencilTestEnable: case R_SetViewportWithCount: case R_VertexInput:
    case R_PolygonMode:
        same = set_slot(t, S_OP + (int)op, h);
        break;
    default: state = 0; break;   // barriers, copies, clears, queries, markers: no bound state
    }
    if (state && same) t->red[op]++;
}

// ---- the replay's side

void rcn_desc(const VkPipeInfo *info, uint32_t s, const VkDescSlot *d, uint32_t n, uint32_t i0, uint32_t i1) {
    if (!rcn_on) return;
    Tl *t = tl();
    int b = info->bind_point == VK_PIPELINE_BIND_POINT_COMPUTE;
    uint64_t hs = mix((uint64_t)(uintptr_t)info->layout, s), hl = hs;
    for (uint32_t i = i0, at = 0; i < i1 && at < n; i++) {
        uint32_t cnt = info->bindings[i].count ? info->bindings[i].count : 1;
        int ubo = info->bindings[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                  info->bindings[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        for (uint32_t k = 0; k < cnt && at < n; k++, at++) {
            for (int j = 0; j < 3; j++) hs = mix(hs, d[at].w[j]);
            hl = mix(mix(mix(hl, ubo ? 0 : d[at].w[0]), ubo ? 0 : d[at].w[1]), d[at].w[2]);
        }
    }
    t->ds[b][s & 1] = hs, t->dl[b][s & 1] = hl;
}

static uint64_t view_h(uint64_t h, const view_t *v) {   // the fields a view sets (its padding is the game's stack)
    uint64_t f = (uint64_t)v->set_levels | (uint64_t)v->set_layers << 1 | (uint64_t)v->set_format << 2 |
                 (uint64_t)v->set_target << 3 | (uint64_t)v->set_swizzle << 4 | (uint64_t)v->set_dsmode << 5;
    h = mix(h, f);
    if (v->set_levels) h = mix(h, (uint64_t)v->base_level << 8 | v->nlevels);
    if (v->set_layers) h = mix(h, (uint64_t)v->min_layer << 16 | v->nlayers);
    if (v->set_format) h = mix(h, v->format);
    if (v->set_target) h = mix(h, v->target);
    if (v->set_swizzle) h = mix(h, (uint64_t)v->swz[0] | (uint64_t)v->swz[1] << 8 | (uint64_t)v->swz[2] << 16 | (uint64_t)v->swz[3] << 24);
    if (v->set_dsmode) h = mix(h, v->dsmode);
    return h;
}
static uint64_t tex_h(uint64_t h, const tex_t *x) {   // a texture by its storage and description
    if (!x) return mix(h, 0);
    nvn_texdesc d = x->d;
    d.swizzle_pad = 0;
    return hbytes(mix(h, (uint64_t)(uintptr_t)x->mem), &d, sizeof d);
}

// The loose hash of one op: what it asks for, without the bytes that move every frame and are data, not commands.
static uint64_t op_loose(uint64_t h, uint32_t op, const void *a, size_t bytes) {
    h = mix(h, op);
    switch (op) {
    case OP_JUMP: case OP_CALL: case OP_BEGIN: case OP_END: return h;   // command memory addresses
    case OP_BIND_UBO: {
        const p_bind_buf *b = a;
        return mix(mix(mix(h, (uint64_t)(uint32_t)b->stage), (uint64_t)(uint32_t)b->index), b->size);
    }
    case OP_UPDATE_UB: return mix(h, ((const p_update_ub *)a)->size);
    case OP_RENDER_COND: return mix(h, (uint64_t)(uint32_t)((const p_render_cond *)a)->mode);
    case OP_BIND_PROGRAM: {
        const p_bind_program *b = a;
        return mix(mix(h, b->prog ? b->prog->serial : 0), (uint64_t)(uint32_t)b->stages);
    }
    case OP_BIND_TEX: case OP_BIND_SAMP: case OP_BIND_IMG: {
        const p_bind_handles *b = a;
        h = mix(mix(mix(h, (uint64_t)(uint32_t)b->stage), (uint64_t)(uint32_t)b->first), (uint64_t)(uint32_t)b->n);
        for (int i = 0; i < b->n && i < 32; i++) h = mix(h, b->h[i]);
        return h;
    }
    case OP_DRAW_IDX_IND: {   // the arguments read at record time are data
        const p_draw_idx_ind *d = a;
        h = mix(mix(h, (uint64_t)(uint32_t)d->prim << 32 | (uint32_t)d->itype), d->ibuf);
        return mix(mix(mix(h, d->ind), d->count), (uint64_t)(uint32_t)d->max << 32 | (uint32_t)d->stride);
    }
    case OP_SET_RT: {
        const p_set_rt *r = a;
        h = mix(h, (uint64_t)(uint32_t)r->n);
        for (int i = 0; i < 8; i++) {
            h = tex_h(h, r->color[i]);
            h = r->has_cview[i] ? view_h(mix(h, 1), &r->cview[i]) : mix(h, 0);
        }
        h = tex_h(h, r->depth);
        return r->has_dview ? view_h(mix(h, 1), &r->dview) : mix(h, 0);
    }
    case OP_BIND_STATE: {   // the state objects' defined fields
        const p_bind_state *b = a;
        uint64_t v = 0;
        switch (b->kind) {
        case 0: { blend_st x, y = {0}; memcpy(&x, b->bytes, sizeof x);
                  y.target = x.target, y.src_rgb = x.src_rgb, y.dst_rgb = x.dst_rgb, y.src_a = x.src_a, y.dst_a = x.dst_a;
                  y.eq_rgb = x.eq_rgb, y.eq_a = x.eq_a; memcpy(&v, &y, sizeof y); break; }
        case 1: { color_st x, y = {0}; memcpy(&x, b->bytes, sizeof x);
                  y.blend_en = x.blend_en, y.logic_op = x.logic_op, y.alpha_func = x.alpha_func; memcpy(&v, &y, sizeof y); break; }
        case 4: { poly_st x, y = {0}; memcpy(&x, b->bytes, sizeof x);
                  y.cull = x.cull, y.front = x.front, y.mode = x.mode, y.offset_en = x.offset_en; memcpy(&v, &y, sizeof y); break; }
        case 5: { ds_st x, y = {0}; memcpy(&x, b->bytes, sizeof x);
                  y.dt = x.dt, y.dw = x.dw, y.df = x.df, y.st = x.st, y.sf_f = x.sf_f, y.sf_b = x.sf_b, y.fail_f = x.fail_f;
                  y.zfail_f = x.zfail_f, y.zpass_f = x.zpass_f, y.fail_b = x.fail_b, y.zfail_b = x.zfail_b, y.zpass_b = x.zpass_b;
                  memcpy(&v, &y, sizeof y); break; }
        default: return hbytes(mix(h, (uint64_t)(uint32_t)b->kind), b->bytes, sizeof b->bytes);
        }
        return mix(mix(h, (uint64_t)(uint32_t)b->kind), v);
    }
    default: return hbytes(h, a, bytes);
    }
}

void rcn_op(const void *hdr) {
    const op_hdr *o = hdr;
    Tl *t = tl();
    size_t bytes = o->size > sizeof *o ? o->size - sizeof *o : 0;
    const void *a = o + 1;
    t->ns = hbytes(mix(t->ns, o->op), a, bytes);
    t->nl = op_loose(t->nl, o->op, a, bytes);
}

void rcn_op_end(int drew) {
    if (!drew) return;
    Tl *t = tl();
    Seg g;
    int b = t->seg_bp;
    g.c[C_PIPE] = t->slot[S_PIPE + b];
    g.c[C_VB] = b ? 0 : hbytes(0, &t->slot[S_VB], 17 * 8);
    g.c[C_IB] = b ? 0 : t->slot[S_IB];
    if (b) {
        g.c[C_DYN] = t->slot[S_OP + R_PushConstants];
    } else {
        uint64_t keep = t->slot[S_OP + R_BeginRendering];
        t->slot[S_OP + R_BeginRendering] = 0;
        g.c[C_DYN] = hbytes(0, &t->slot[S_OP], (S_PUSHD - S_OP) * 8);
        t->slot[S_OP + R_BeginRendering] = keep;
    }
    g.c[C_PASS] = b ? 0 : t->slot[S_OP + R_BeginRendering];
    g.c[C_DESC] = mix(t->dl[b][0], t->dl[b][1]);
    g.c[C_DRAW] = t->drawpk;
    uint64_t vl = 0;
    for (int c = 0; c < C_N; c++) vl = mix(vl, g.c[c]);
    g.h[H_NS] = t->ns | 1, g.h[H_NL] = t->nl | 1, g.h[H_VL] = vl | 1, g.h[H_SEG] = t->seg | 1;
    g.h[H_VS] = mix(mix(vl, t->ds[b][0]), t->ds[b][1]) | 1;
    t->ns = t->nl = t->seg = t->drawpk = 0, t->seg_bp = 0;
    List *l = t->cur;
    if (l->n == l->cap) {
        l->cap = l->cap ? 2 * l->cap : 4096;
        if (!(l->s = realloc(l->s, sizeof *l->s * (size_t)l->cap))) rt_fatal("vk: out of memory (MKW_REUSE_CENSUS)");
    }
    l->s[l->n++] = g;
}

static void acc_reset(Tl *t) { t->ns = t->nl = t->seg = t->drawpk = 0, t->seg_bp = 0; }

void rcn_sub_begin(void) {
    Tl *t = tl();
    serial.n = 0, sub_nch = 0, t->cur = &serial;
    acc_reset(t);
}

void rcn_par(int nch) { sub_nch = nch < RC_CHUNKS ? nch : RC_CHUNKS; }

void rcn_chunk_begin(int k) {
    Tl *t = tl();
    if (k >= RC_CHUNKS) k = RC_CHUNKS - 1;   // (MAX_CHUNKS is RC_CHUNKS: never)
    t->cur = &chunks[k], t->cur->n = 0;
    acc_reset(t);
}

void rcn_chunk_end(void) {
    Tl *t = tl();
    t->cur = &serial;
    acc_reset(t);
}

// ---- comparison of large submissions

static List big[3];
static int big_n;   // large submissions kept so far
static struct {
    uint64_t subs, cmp, draws, same[H_N][3], any[H_N][3], pred_n, pred_eq, why_pred[C_N], ndiff[2], why[2][C_N];
} W;
static uint64_t *srt[3];
static int srt_cap;

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static void sorted(int k, const List *l, int t) {
    for (int i = 0; i < l->n; i++) srt[k][i] = l->s[i].h[t];
    qsort(srt[k], (size_t)l->n, 8, cmp_u64);
}
static uint64_t merge_count(const uint64_t *a, int n, const uint64_t *b, int m) {   // each partner used once
    uint64_t k = 0;
    for (int i = 0, j = 0; i < n && j < m;) {
        if (a[i] < b[j]) i++;
        else if (a[i] > b[j]) j++;
        else i++, j++, k++;
    }
    return k;
}

static void compare(const List *a, const List *b1, const List *b2) {
    int n = a->n, need = n > b1->n ? n : b1->n;
    if (b2->n > need) need = b2->n;
    if (need > srt_cap) {
        srt_cap = need * 2;
        for (int k = 0; k < 3; k++)
            if (!(srt[k] = realloc(srt[k], 8 * (size_t)srt_cap))) rt_fatal("vk: out of memory (MKW_REUSE_CENSUS)");
    }
    W.cmp++, W.draws += (uint64_t)n;
    const List *ref[2] = {b1, b2};
    for (int t = 0; t < H_N; t++) {
        for (int i = 0; i < n; i++) {
            int e1 = i < b1->n && a->s[i].h[t] == b1->s[i].h[t], e2 = i < b2->n && a->s[i].h[t] == b2->s[i].h[t];
            W.same[t][0] += (uint64_t)e1, W.same[t][1] += (uint64_t)e2, W.same[t][2] += (uint64_t)(e1 | e2);
        }
        sorted(0, a, t), sorted(1, b1, t), sorted(2, b2, t);
        W.any[t][0] += merge_count(srt[0], n, srt[1], b1->n);
        W.any[t][1] += merge_count(srt[0], n, srt[2], b2->n);
        for (int i = 0; i < n; i++)   // in either (not used once: duplicates may count twice)
            W.any[t][2] += bsearch(&srt[0][i], srt[1], (size_t)b1->n, 8, cmp_u64) ||
                           bsearch(&srt[0][i], srt[2], (size_t)b2->n, 8, cmp_u64);
    }
    for (int i = 0; i < n && i < b2->n; i++) {
        const Seg *x = &a->s[i], *y = &b2->s[i];
        if (x->h[H_NL] != y->h[H_NL]) continue;
        W.pred_n++;
        if (x->h[H_VL] == y->h[H_VL]) { W.pred_eq++; continue; }
        for (int c = 0; c < C_N; c++) W.why_pred[c] += x->c[c] != y->c[c];
    }
    for (int r = 0; r < 2; r++)
        for (int i = 0; i < n && i < ref[r]->n; i++) {
            const Seg *x = &a->s[i], *y = &ref[r]->s[i];
            if (x->h[H_VL] == y->h[H_VL]) continue;
            W.ndiff[r]++;
            for (int c = 0; c < C_N; c++) W.why[r][c] += x->c[c] != y->c[c];
        }
}

static void put_big(void) {
    int total = 0;
    if (sub_nch)
        for (int k = 0; k < sub_nch; k++) total += chunks[k].n;
    else
        total = serial.n;
    if (total < RC_BIG) return;
    List *d = &big[big_n % 3];
    if (total > d->cap && !(d->s = realloc(d->s, sizeof *d->s * (size_t)(d->cap = total * 2))))
        rt_fatal("vk: out of memory (MKW_REUSE_CENSUS)");
    d->n = 0;
    if (sub_nch)
        for (int k = 0; k < sub_nch; k++) memcpy(d->s + d->n, chunks[k].s, sizeof *d->s * (size_t)chunks[k].n), d->n += chunks[k].n;
    else
        memcpy(d->s, serial.s, sizeof *d->s * (size_t)serial.n), d->n = serial.n;
    big_n++, W.subs++;
    if (big_n >= 3 && big_n % RC_EVERY == 0) compare(d, &big[(big_n - 2) % 3], &big[(big_n - 3) % 3]);
}

static double pct(uint64_t a, uint64_t b) { return b ? 100.0 * (double)a / (double)b : 0.0; }

// The per-command sums over every thread since the last line.
static uint64_t prev_tot[64], prev_red[64], prev_loc[64], prev_dtk[64], prev_dn[64], prev_pd[PD_N], prev_pdn, prev_br[BR_N], prev_td[7];

static void log_window(double secs) {
    double f = W.subs ? (double)W.subs : 1;
    uint64_t c = W.draws ? W.draws : 1;
    rt_log("rcn: %llu large submissions in %.1f s (%.1f a second), %llu compared, %.0f draws each; NVN op runs equal at the "
           "same place as 1 / 2 before / either: strict %.1f / %.1f / %.1f %%, loose %.1f / %.1f / %.1f %%",
           (unsigned long long)W.subs, secs, (double)W.subs / secs, (unsigned long long)W.cmp, (double)W.draws / (W.cmp ? W.cmp : 1),
           pct(W.same[H_NS][0], c), pct(W.same[H_NS][1], c), pct(W.same[H_NS][2], c), pct(W.same[H_NL][0], c),
           pct(W.same[H_NL][1], c), pct(W.same[H_NL][2], c));
    rt_log("rcn: anywhere in 1 / 2 before / either: NVN runs strict %.1f / %.1f / %.1f %%, loose %.1f / %.1f / %.1f %%; "
           "Vulkan command runs %.1f / %.1f / %.1f %%", pct(W.any[H_NS][0], c), pct(W.any[H_NS][1], c), pct(W.any[H_NS][2], c),
           pct(W.any[H_NL][0], c), pct(W.any[H_NL][1], c), pct(W.any[H_NL][2], c), pct(W.any[H_SEG][0], c),
           pct(W.any[H_SEG][1], c), pct(W.any[H_SEG][2], c));
    rt_log("rcn: Vulkan state a draw is made with, same place 1 / 2 before / either: strict %.1f / %.1f / %.1f %%, loose "
           "%.1f / %.1f / %.1f %%; anywhere: strict %.1f / %.1f / %.1f %%, loose %.1f / %.1f / %.1f %%",
           pct(W.same[H_VS][0], c), pct(W.same[H_VS][1], c), pct(W.same[H_VS][2], c), pct(W.same[H_VL][0], c),
           pct(W.same[H_VL][1], c), pct(W.same[H_VL][2], c), pct(W.any[H_VS][0], c), pct(W.any[H_VS][1], c),
           pct(W.any[H_VS][2], c), pct(W.any[H_VL][0], c), pct(W.any[H_VL][1], c), pct(W.any[H_VL][2], c));
    char buf[300];
    int o = snprintf(buf, sizeof buf, "rcn: NVN run (loose) equal to the same place 2 before: %.1f %% of draws, of them Vulkan "
                     "state (loose) equal %.1f %%; the others differ in:", pct(W.pred_n, c), pct(W.pred_eq, W.pred_n));
    for (int k = 0; k < C_N; k++) o += snprintf(buf + o, sizeof buf - (size_t)o, " %s %.1f", c_name[k], pct(W.why_pred[k], W.pred_n - W.pred_eq));
    rt_log("%s", buf);
    for (int r = 0; r < 2; r++) {
        o = snprintf(buf, sizeof buf, "rcn: Vulkan state (loose) differing from the same place %d before: %.1f %% of draws, in:",
                     r + 1, pct(W.ndiff[r], c));
        for (int k = 0; k < C_N; k++) o += snprintf(buf + o, sizeof buf - (size_t)o, " %s %.1f", c_name[k], pct(W.why[r][k], W.ndiff[r]));
        rt_log("%s", buf);
    }
    // per command: packets, repeats of the bound value, the driver's time
    uint64_t tot[64] = {0}, red[64] = {0}, loc[64] = {0}, dtk[64] = {0}, dn[64] = {0}, pd[PD_N] = {0}, pdn = 0, br[BR_N] = {0}, td[7] = {0};
    int nt = __atomic_load_n(&tl_n, __ATOMIC_ACQUIRE);
    for (int i = 0; i < nt && i < RC_THREADS; i++) {
        const Tl *t = __atomic_load_n(&tl_tab[i], __ATOMIC_ACQUIRE);
        if (!t) continue;
        for (int k = 0; k < 64; k++)
            tot[k] += __atomic_load_n(&t->tot[k], __ATOMIC_RELAXED), red[k] += __atomic_load_n(&t->red[k], __ATOMIC_RELAXED),
            loc[k] += __atomic_load_n(&t->loc[k], __ATOMIC_RELAXED), dtk[k] += __atomic_load_n(&t->dtk[k], __ATOMIC_RELAXED),
            dn[k] += __atomic_load_n(&t->dn[k], __ATOMIC_RELAXED);
        for (int k = 0; k < PD_N; k++) pd[k] += __atomic_load_n(&t->pd[k], __ATOMIC_RELAXED);
        for (int k = 0; k < BR_N; k++) br[k] += __atomic_load_n(&t->br[k], __ATOMIC_RELAXED);
        for (int k = 0; k < 7; k++) td[k] += __atomic_load_n(&t->td[k], __ATOMIC_RELAXED);
        pdn += __atomic_load_n(t->pdn, __ATOMIC_RELAXED);
    }
#define DELTA(x, px, n) for (int k = 0; k < (n); k++) { uint64_t v_ = (x)[k]; (x)[k] -= (px)[k], (px)[k] = v_; }
    DELTA(tot, prev_tot, 64) DELTA(red, prev_red, 64) DELTA(loc, prev_loc, 64) DELTA(dtk, prev_dtk, 64) DELTA(dn, prev_dn, 64)
    DELTA(pd, prev_pd, PD_N) DELTA(br, prev_br, BR_N) DELTA(td, prev_td, 7)
#undef DELTA
    { uint64_t v = pdn; pdn -= prev_pdn, prev_pdn = v; }
    double ns_tick = (double)(kern_now_ns() - t0_ns) / (double)(__rdtsc() - t0_tsc);
    int ord[64], n = 0;
    uint64_t all = 0, allred = 0;
    double drv_ns = 0;
    uint64_t drv_calls = 0;
    for (int k = 1; k < 64; k++) {
        if (red[k]) ord[n++] = k;
        all += tot[k], allred += red[k];
        if (dn[k]) drv_ns += (double)dtk[k] / (double)dn[k] * ns_tick * (double)loc[k], drv_calls += loc[k];
    }
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && red[ord[j]] > red[ord[j - 1]]; j--) { int x = ord[j]; ord[j] = ord[j - 1], ord[j - 1] = x; }
    rt_log("rcn: per frame %.0f commands, %.0f of them set the value bound already (%.1f %%), by command (repeats/all):",
           (double)all / f, (double)allred / f, pct(allred, all));
    for (int i = 0; i < n; i += 7) {
        o = snprintf(buf, sizeof buf, "rcn:  ");
        for (int j = i; j < n && j < i + 7; j++)
            o += snprintf(buf + o, sizeof buf - (size_t)o, "%s %s %.0f/%.0f", j > i ? "," : "", rec_op_name((uint32_t)ord[j]),
                          (double)red[ord[j]] / f, (double)tot[ord[j]] / f);
        rt_log("%s", buf);
    }
    n = 0;
    for (int k = 1; k < 64; k++)
        if (dn[k]) ord[n++] = k;
    for (int i = 1; i < n; i++)   // by the time a frame spends in them
        for (int j = i; j > 0 && (double)dtk[ord[j]] / dn[ord[j]] * loc[ord[j]] > (double)dtk[ord[j - 1]] / dn[ord[j - 1]] * loc[ord[j - 1]]; j--) {
            int x = ord[j]; ord[j] = ord[j - 1], ord[j - 1] = x;
        }
    rt_log("rcn: the driver on the chunk threads per frame: %.2f ms over %.0f calls (%.0f ns a call); ns a call (calls a "
           "frame) by command:", drv_ns / 1e6 / f, (double)drv_calls / f, drv_calls ? drv_ns / (double)drv_calls : 0.0);
    for (int i = 0; i < n; i += 7) {
        o = snprintf(buf, sizeof buf, "rcn:  ");
        for (int j = i; j < n && j < i + 7; j++)
            o += snprintf(buf + o, sizeof buf - (size_t)o, "%s %s %.0f (%.0f)", j > i ? "," : "", rec_op_name((uint32_t)ord[j]),
                          (double)dtk[ord[j]] / (double)dn[ord[j]] * ns_tick, (double)loc[ord[j]] / f);
        rt_log("%s", buf);
    }
    if (pdn) {
        static const char *const pn[PD_N] = {"pass and scissor", "shaders", "feedback", "pipeline", "pipeline bind and state",
                                             "resources", "vertex buffers"};
        static const char *const bn[BR_N] = {"signature", "c0 and support", "uniform blocks", "storage buffers", "textures",
                                             "null check", "sets and pushes"};
        double u = ns_tick / 1e3 / (double)pdn, s = 0;
        o = snprintf(buf, sizeof buf, "rcn: prepare_draw on every recording thread, %.0f draws a frame, us a draw:", (double)pdn / f);
        for (int k = 0; k < PD_N; k++) o += snprintf(buf + o, sizeof buf - (size_t)o, "%s %s %.2f", k ? "," : "", pn[k], pd[k] * u), s += pd[k] * u;
        snprintf(buf + o, sizeof buf - (size_t)o, "; all %.2f", s);
        rt_log("%s", buf);
        o = snprintf(buf, sizeof buf, "rcn: bind_resources, us a draw:");
        for (int k = 0; k < BR_N; k++) o += snprintf(buf + o, sizeof buf - (size_t)o, "%s %s %.2f", k ? "," : "", bn[k], br[k] * u);
        rt_log("%s", buf);
        rt_log("rcn: textures a draw: memo hits %.2f (first in the submission %.2f), misses %.2f (%.2f us each), not "
               "memoised %.2f; texture lock %.3f us a draw", td[0] / (double)pdn, td[1] / (double)pdn, td[2] / (double)pdn,
               td[2] ? (double)td[4] / (double)td[2] * ns_tick / 1e3 : 0.0, td[3] / (double)pdn, (double)td[6] * u);
    }
    memset(&W, 0, sizeof W);
}

void rcn_sub_end(void) {
    if (!rcn_on) return;
    put_big();
    uint64_t now = kern_now_ns();
    if (now - log_ns >= 5000000000ull && W.subs) log_window((now - log_ns) / 1e9), log_ns = now;
}
