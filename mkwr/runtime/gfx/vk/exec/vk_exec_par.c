// MKW_REPLAY_PAR (default 0; "ab": in the B blocks): one submission's replay recorded on several threads. The game
// sends a race frame as one NVN command buffer of 2,500-3,100 draws, and one thread records it in 16-23 ms
//. Here a light walk follows the replay state through the submission's ops
// without recording (0.5 ms a race frame, walk1) and cuts them into chunks of MKW_REPLAY_PAR_DRAWS draws and
// dispatches, keeping a copy of the state (VkExec) at each cut. The chunks are recorded at once, each on a thread with
// its copy into a command buffer of its own (vk_exec_chunk_begin starts it as a split does: nothing bound), the
// replay thread taking chunks too. The replay thread sends the chunks to the queue in order as they are ready
// (vk_sync_split_with; the part before them goes with the first ones), between the chunks it records and then while it
// waits: one send at the end left the GPU idle for the whole recording, while the serial replay sends a part every
// 64 draws (pab1/pab1i: recording 20.6 -> 12.7 ms a frame, the frame +5.5 ms).
// - Texture uploads were already per submission (one check per submission against its start's snapshot of written
//   pages, make_fresh_snap): all of them before the first chunk is what the serial replay does for its first part.
// - What a draw reads of earlier ops' effects stays in order: the replay state (the walk's copies), the inline uniform
//   updates (the walk lists them; vk_exec_draw_upd_seed), the GPU-written ranges (note_written, per command buffer).
// - Conditional rendering is a CPU-side decision at record time (vk_exec_xfer.c): the walk decides each condition in op
//   order, with the submission's own earlier reports as pending, and the chunks use its decisions (a race frame has one).
// - Kept serial: samples-passed counters (queries and their completion order; none in a race, walk1), and every
//   diagnosis that times ops or passes or dumps a frame.
// - The uniform snapshot drops (vk_usnap_drop, ~0.5 per submission, walk1) are made where a chunk records them: a later
//   chunk recorded first would bind the copy instead of the GPU's bytes (img-rev: whole frames black). Drops carry
//   their replay position (vk_usnap.c), and the join records again, in order, each chunk that bound a copy at a
//   position after a drop (fix_order). Dropping the recently written regions ahead instead made the draws before the
//   write read guest memory: black as well (img-rev2).
// MKW_REPLAY_WALK=1 (diagnosis): the walk alone, timed, without chunks.
#include <immintrin.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include "vk_exec.h"
#include "vk_rec_census.h"
#include "platform/platform.h"

#define MAX_CHUNKS VK_SPLIT_EXTRA
#define MAX_THREADS 16
#define DIMG_MAX 128

typedef struct {
    int hi, depth;   // handle and OP_CALL depth
    const op_hdr *h;
    const op_hdr *ret[VK_EXEC_CALL_DEPTH];
} Pos;

typedef struct {
    Pos pos;              // first op
    VkExec *ex;           // replay state at that op (the chunk's own copy, changed by its recording)
    VkExec *ex0;          // the same, kept for a second recording
    uint64_t op0;         // ops of the submission before it (its replay positions follow, vk_exec_op_pos)
    int upd0, cond0;      // inline uniform updates and conditions of the submission before it
    int dimg0;            // depth images bound before it (P.dimg; -1: more than DIMG_MAX)
    VkCommandBuffer cb;
    uint64_t drops;       // uniform snapshot drops it made
    VkCompletionList done; // its completion callbacks, added in chunk order once every chunk is recorded
    VkExecFrame counters;  // its MKW_TRACE=gfx frame counters, summed into vk_exec_frame_all at the join
    VkUsnapLog ulog;       // the uniform snapshot regions it bound from the copy and those it dropped
    uint64_t t0, t1, cpu;  // MKW_REPLAY_CENSUS: when its recording began and ended, its thread's CPU time meanwhile
    uint64_t lw, cw;       // MKW_SLOW_REC_MS: its thread's lock and condition waits meanwhile (plat_waited_ns)
    PlatWaitTop top;       // and its longest lock wait
    uint64_t tr, tc, ta, tv, ti, th, tf, tu;   // and its texture resolves, storage checks, alpha decisions, images, first
                                            // layouts, hashes, staging fills, upload recordings (vk_tex_work_ns)
    int thread, draws;
    int d0;                // the submission's draws before it (the walk's count: MKW_REPLAY_PAR_COST)
} Chunk;

typedef struct { VkCommandBuffer cb; uint64_t fence; } CbSlot;
typedef struct {
    VkCommandPool pool;   // one per thread: a pool is used by one thread at a time
    CbSlot *slot;
    int nslot, cslot;
} ThreadCbs;

// A submission left serial: a samples-passed report, reset or a conditional render (ops that must stay in order), under
// two chunks, counting on at the start.
enum { WHY_REPORT, WHY_RESET, WHY_COND, WHY_QUEUE, WHY_FEW, WHY_BUSY, WHY_N };

static struct {
    int mode, walk_diag, threads, chunk_draws, first_draws, reverse, warm, depth_off;
    int sender;                      // MKW_REPLAY_PAR_SENDER: the replay thread records no chunk, it only sends them
    int order[MAX_CHUNKS], norder;   // MKW_REPLAY_PAR_ORDER=a,b,c...: the first chunks taken in that order
    int cut, cut_op;                 // MKW_REPLAY_PAR_CUT, MKW_REPLAY_PAR_CUT_OP
    int oplog[2];                    // MKW_REPLAY_PAR_OPLOG
    uint64_t subs;
    // the plan of the submission being recorded
    Chunk ch[MAX_CHUNKS];
    VkExec *exbuf[MAX_CHUNKS], *exbuf0[MAX_CHUNKS];
    uint64_t plan_ops;
    int nch, plan_draws;
    const void **upd;
    int nupd, cupd;
    VkCondPlanned *cond;  // the conditions' decisions, in op order (vk_exec_cond_plan)
    int ncond, ccond;
    VkCondPlan cplan;
    VkExec end;
    VkImage dimg[DIMG_MAX];   // the depth images the walk bound, in order of first binding (vk_exec_chunk_begin)
    int ndimg, dimg_over;
    VkImage wdimg;            // the walk's current depth image
    uint32_t wdlayers;        // its layers
    VkImage dc_img;           // a layered depth image whose clears have begun and not reached every layer: no cut
    uint32_t dc_left;
    // the job
    const uint64_t *handles;
    int n;
    uint64_t fence;
    uint64_t next;        // the job's generation in the high half, the next chunk to take in the low one
    // MKW_TEX_PREPASS (D-117): the job's new texture slots, prepared by every recording thread before it takes chunks
    int newids[4096], nnew, prepass;
    uint64_t new_next;    // as next: generation, next slot
    uint64_t pp_subs, pp_slots, pp_walk_ns, pp_ns, pp_max_ns;
    int pp_burst, pp_left;   // MKW_TEX_PREPASS=1: entries made that start a burst; submissions left in it
    int burst_draws, bd_left;   // D-122 MKW_REPLAY_PAR_BURST_DRAWS: chunk size in a burst; submissions left in it
    uint64_t bd_created, n_burst_subs;
    uint64_t pp_created;     // vk_tex_created at the previous parallel submission
    int ready[MAX_CHUNKS]; // chunk recorded (its thread is done with it)
    int sent;             // chunks sent to the queue, in order
    VkExec *ex;           // the replay thread's state: its command buffer takes the first send's part before the chunks
    uint32_t gen;
    PlatMutex lock;
    PlatCond work, finished;
    ThreadCbs tcb[MAX_THREADS + 1];   // 0: the replay thread
    // since the last perf line
    uint64_t t_job, first_ns;   // when the chunks were handed out; summed: until the first send (the GPU starts there)
    uint64_t n_par, n_serial[WHY_N], n_chunks, n_draws, walk_ns, rec_ns, max_rec_ns, drops_early, w_subs, w_frames0, n_cond, n_again;
    uint64_t n_inpass;    // chunks cut inside a pass (at twice their draws without a target change)
    int inpass;           // MKW_REPLAY_PAR_INPASS (default 1): those cuts made
    int inpass_x;         // MKW_REPLAY_PAR_INPASS_X (default 2): a cut inside a pass at that many times the chunk's draws
    int samedepth;        // MKW_REPLAY_PAR_SAMEDEPTH (D-084): a target change keeping a one-layer depth image may cut
    // MKW_REPLAY_CENSUS (D-084), since the last census line: chunk recordings, their wall and CPU time and draws, the
    // delay from the job's start to each chunk's start, the replay thread's waits for chunks in send_ready, the span
    // from the job's start to its last chunk's end, and the same span had each chunk run alone at its own speed
    // (the critical chunk: the longest).
    uint64_t cs_n, cs_wall, cs_cpu, cs_draws, cs_pick, cs_wait, cs_span, cs_maxch, cs_jobs, cs_rt_chunks;
    uint64_t cs_maxdraws, cs_maxk, cs_maxdraws_cur, cs_maxk_cur;   // the longest chunk's draws and index, summed
    // MKW_REPLAY_PAR_COST (D-084): the walk weighs each draw by what the draws at that place of the submission cost the
    // last times (est, by buckets of COST_BD draws, 1 = the submission's mean), so chunks are cut by expected time.
    int cost_on, walk_draws;
    float est[64];
} P;
#define COST_NB 64
#define COST_BD 64


static void dimg_note(VkImage img) {
    for (int i = 0; i < P.ndimg; i++)
        if (P.dimg[i] == img) return;
    if (P.ndimg == DIMG_MAX) P.dimg_over = 1;
    else P.dimg[P.ndimg++] = img;
}

static int is_draw(uint32_t op) {
    return op == OP_DRAW || op == OP_DRAW_IDX || op == OP_DRAW_IDX_IND || op == OP_DISPATCH || op == OP_DISPATCH_IND ||
           op == OP_DRAW_MESH;
}

// Moves p to the next op that is not BEGIN, END, JUMP or CALL; 0 past the submission's last op.
static int settle(Pos *p, const uint64_t *handles, int n) {
    for (;;) {
        const op_hdr *h = p->h;
        if (h->size < sizeof *h || (h->size & 7) || h->op >= OP_COUNT_)
            rt_fatal("vk: corrupt command record at %p: op %u size %u", (const void *)h, h->op, h->size);
        const p_jump *j = nvn_op_payload(h);
        switch (h->op) {
        case OP_BEGIN: p->h = nvn_op_next(h); break;
        case OP_JUMP: p->h = (const op_hdr *)(uintptr_t)j->target; break;
        case OP_CALL:
            if (p->depth >= VK_EXEC_CALL_DEPTH) rt_fatal("vk: command buffer calls nested deeper than %d", VK_EXEC_CALL_DEPTH);
            p->ret[p->depth++] = nvn_op_next(h);
            p->h = nvn_op_first(j->target);
            break;
        case OP_END:
            if (p->depth) { p->h = p->ret[--p->depth]; break; }
            if (++p->hi >= n) return 0;
            p->h = nvn_op_first(handles[p->hi]);
            break;
        default: return 1;
        }
    }
}

static void chunk_add(const Pos *p, const VkExec *st) {
    Chunk *c = &P.ch[P.nch];
    if (!P.exbuf[P.nch] && !(P.exbuf[P.nch] = malloc(sizeof(VkExec)))) rt_fatal("vk: out of memory (replay chunks)");
    if (!P.exbuf0[P.nch] && !(P.exbuf0[P.nch] = malloc(sizeof(VkExec)))) rt_fatal("vk: out of memory (replay chunks)");
    c->ex0 = P.exbuf0[P.nch], c->op0 = P.plan_ops;
    c->pos = *p, c->ex = P.exbuf[P.nch], c->upd0 = P.nupd, c->cond0 = P.ncond, c->cb = VK_NULL_HANDLE, c->drops = 0;
    c->dimg0 = P.dimg_over || (P.depth_off && P.nch) ? -1 : P.ndimg;
    c->d0 = P.walk_draws;
    c->done.n = 0, c->ulog.nhit = c->ulog.nhpos = 0;
    memset(&c->counters, 0, sizeof c->counters);
    *c->ex = *st;
    P.nch++;
}

// Draws of chunk k: the first ones grow from MKW_REPLAY_PAR_FIRST (64, doubling) up to C, so the GPU starts about as
// early as with the serial replay's 64-draw parts. With C draws from the first chunk the GPU waited for the whole
// first chunk, ~3-4 ms with every thread recording (pab2/pab2i: fence wait +3.5 ms, GPU busy +0.8).
static int chunk_size(int k, int C) {
    if (P.first_draws <= 0) return C;
    int s = P.first_draws << (k < 16 ? k : 16);
    return s < C ? s : C;
}

// The light walk: follows the replay state from ex0 through the submission into P.end without recording, cutting
// chunks of about chunk_size draws and dispatches (at most MAX_CHUNKS). 0 when an op that must stay in order shows up.
// A chunk is cut where the render target changes once it has its draws, as the serial replay splits only between
// passes (maybe_split): a cut inside a pass ends it and loads its targets again, with a full barrier between (pab3:
// GPU busy +2.7 ms a frame with 10 chunks); at twice its draws without a change, it is cut anyway. Not where only the
// layer of the depth image changes: the layered depth clears (vk_exec.c dc_layered, GPU -2.8 ms a frame, rt-z5) clear
// every layer of the shadow map at once only within the chunk that bound it first.
static int plan(const VkExec *ex0, const uint64_t *handles, int n, int C) {
    VkExec *w = &P.end;
    *w = *ex0;
    P.nch = P.nupd = P.ncond = P.cplan.n = 0;
    P.plan_ops = 0;
    P.ndimg = P.dimg_over = 0, P.wdimg = P.dc_img = VK_NULL_HANDLE, P.wdlayers = P.dc_left = 0;
    Pos p = {0, 0, nvn_op_first(handles[0]), {0}};
    P.walk_draws = 0;
    chunk_add(&p, w);
    int draws = 0;
    float in_chunk = 0;   // draws since the last cut, weighed by est with MKW_REPLAY_PAR_COST
    while (settle(&p, handles, n)) {
        const op_hdr *h = p.h;
        const void *a = nvn_op_payload(h);
        Pos at = p;   // the op itself: a cut before it starts the next chunk there
        p.h = nvn_op_next(h);
        if (P.cut_op && P.plan_ops == (uint64_t)P.cut_op && P.nch < MAX_CHUNKS) in_chunk = 0, chunk_add(&at, w);
        if (P.oplog[1] && draws >= P.oplog[0] && draws <= P.oplog[1])
            rt_log("vk: par oplog: submission %llu after draw %d: op %llu %s", (unsigned long long)P.subs, draws,
                   (unsigned long long)P.plan_ops, nvn_op_name(h->op));
        switch (h->op) {
        case OP_SET_RT:
            if (memcmp(&w->rt, a, sizeof w->rt)) {
                const p_set_rt *r = a;
                const VkTexImage *di = r->depth ? vk_texture_get(r->depth) : NULL;
                VkImage dimg = di ? di->image : VK_NULL_HANDLE;
                if (!P.cut && !P.cut_op && in_chunk >= chunk_size(P.nch - 1, C) && P.nch < MAX_CHUNKS &&
                    (P.depth_off || ((!dimg || dimg != P.wdimg || (P.samedepth && P.wdlayers < 2)) && !P.dc_img)))
                    in_chunk = 0, chunk_add(&at, w);
                P.wdimg = dimg, P.wdlayers = di ? di->layers : 0;
                if (dimg) dimg_note(dimg);
                w->rt = *(const p_set_rt *)a, w->rt_resolved = 0;
                // The targets' images, made now as the pass would make them (vk_texture_get): a chunk recorded before
                // the one rendering a target samples it, and a target the game registers anew each frame had no image
                // yet: the title's shadow map bound as a 32x32 stand-in, Mario lit wrong (dp01/dp10, MKW_DUMP).
                for (int i = 0; i < w->rt.n && i < 8; i++)
                    if (w->rt.color[i]) vk_texture_get(w->rt.color[i]);
            }
            break;
        case OP_CLEAR_DS:
            // The game clears its shadow map layer by layer, a pass between (e1: 2 of 3 layers still cleared one at a
            // time with cuts only kept off where the depth image stays): no cut until each layer had its clear.
            if (P.wdimg && P.wdlayers >= 2 && !P.depth_off) {
                if (P.dc_img != P.wdimg) P.dc_img = P.wdimg, P.dc_left = P.wdlayers;
                if (!--P.dc_left) P.dc_img = VK_NULL_HANDLE;
            }
            if (!vk_exec_state_op(w, h->op, a) && !vk_exec_bind_state(w, h->op, a)) vk_exec_xfer_state(w, h->op, a);
            break;
        case OP_REPORT_COUNTER:
            if (((const p_report_counter *)a)->type == NVN_COUNTER_TYPE_SAMPLES_PASSED) return P.n_serial[WHY_REPORT]++, 0;
            vk_exec_cond_plan(&P.cplan, h->op, a);
            break;
        case OP_QUEUE: return P.n_serial[WHY_QUEUE]++, 0;   // the queues' states swap there (vk_exec.c queue_switch)
        case OP_RESET_COUNTER:
            if (((const p_reset_counter *)a)->type == NVN_COUNTER_TYPE_SAMPLES_PASSED) return P.n_serial[WHY_RESET]++, 0;
            break;
        case OP_RENDER_COND: {
            if (P.ncond == P.ccond) {
                P.ccond = P.ccond ? P.ccond * 2 : 64;
                if (!(P.cond = realloc(P.cond, sizeof *P.cond * (size_t)P.ccond))) rt_fatal("vk: out of memory (replay chunks)");
            }
            int on = vk_exec_cond_plan(&P.cplan, h->op, a);
            P.cond[P.ncond++] = (VkCondPlanned){a, on};
            w->render_cond = *(const p_render_cond *)a, w->has_render_cond = 1, w->render_disabled = !on;
            P.n_cond++;
            break;
        }
        case OP_UPDATE_UB:
            if (P.nupd == P.cupd) {
                P.cupd = P.cupd ? P.cupd * 2 : 1024;
                if (!(P.upd = realloc(P.upd, sizeof *P.upd * (size_t)P.cupd))) rt_fatal("vk: out of memory (replay chunks)");
            }
            P.upd[P.nupd++] = a;
            break;
        default:
            if (is_draw(h->op)) {
                float wgt = P.cost_on ? P.est[draws / COST_BD < COST_NB ? draws / COST_BD : COST_NB - 1] : 1.0f;
                P.walk_draws = ++draws;
                if (P.cut_op ? 0 : P.cut ? draws == P.cut
                             : (in_chunk += wgt) >= P.inpass_x * chunk_size(P.nch - 1, C) && P.inpass && P.nch < MAX_CHUNKS && !P.dc_img)
                    P.plan_ops++, in_chunk = 0, chunk_add(&p, w), P.plan_ops--, P.n_inpass += !P.cut;
            } else if (!vk_exec_state_op(w, h->op, a) && !vk_exec_bind_state(w, h->op, a)) {
                vk_exec_xfer_state(w, h->op, a);
            }
        }
        P.plan_ops++;
    }
    P.plan_draws = draws;
    return 1;
}

// A begun command buffer of thread t's pool for the submission of value fence.
static VkCommandBuffer chunk_cb(int t, uint64_t fence) {
    VkCtx *c = vk_ctx();
    ThreadCbs *tc = &P.tcb[t];
    if (!tc->pool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      .queueFamilyIndex = c->gfx_family};
        if (vkCreateCommandPool(c->device, &pi, NULL, &tc->pool) != VK_SUCCESS) rt_fatal("vk: replay chunk command pool");
    }
    // MKW_SLOT_DONE (default 0; ours, PS5 port): the value our completion thread has finished (never ahead of the
    // GPU's: a slot is at most reused later) instead of asking the driver at every chunk; on the PS5's RADV the query
    // is taken to be a system call per pending submit (UNVERIFIED), ~22 us each with kstuff. vk_sync.c claim_slot too.
    static int slot_done = -1;
    if (slot_done < 0) slot_done = cfg_get("MKW_SLOT_DONE") && atoi(cfg_get("MKW_SLOT_DONE")) > 0;
    uint64_t gpu = 0;
    if (slot_done) gpu = vk_sync_fence_done();
    else vkGetSemaphoreCounterValue(c->device, c->timeline, &gpu), VK_CENSUS(VK_CN_SEMVAL);
    CbSlot *s = NULL;
    for (int i = 0; i < tc->nslot && !s; i++)
        if (tc->slot[i].fence <= gpu) s = &tc->slot[i];
    if (!s) {
        if (tc->nslot == tc->cslot) {
            tc->cslot = tc->cslot ? tc->cslot * 2 : 16;
            if (!(tc->slot = realloc(tc->slot, sizeof *tc->slot * (size_t)tc->cslot))) rt_fatal("vk: out of memory (replay chunks)");
        }
        s = &tc->slot[tc->nslot++];
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = tc->pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (vkAllocateCommandBuffers(c->device, &ai, &s->cb) != VK_SUCCESS) rt_fatal("vk: replay chunk command buffer");
    }
    s->fence = fence;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(s->cb, &bi);
    VK_CENSUS(VK_CN_CB_BEGIN);
    if (vk_guard_on()) vk_guard_cb_begin(s->cb);
    return s->cb;
}

static void chunk_record(int k, int t, int again) {
    Chunk *c = &P.ch[k];
    int slow = vk_slow_rec_ms() > 0;
    if (vk_census_on || slow) c->t0 = kern_now_ns(), c->cpu = plat_self_cpu_ns(), c->thread = t;
    else if (P.cost_on) c->t0 = kern_now_ns();
    PlatWaitTop top0 = plat_wait_top;
    if (slow) c->lw = plat_waited_ns[0], c->cw = plat_waited_ns[1], plat_wait_top = (PlatWaitTop){0}, c->tr = vk_tex_work_ns[0], c->tc = vk_tex_work_ns[1], c->ta = vk_tex_work_ns[2],
                 c->tv = vk_tex_work_ns[3], c->ti = vk_tex_work_ns[4], c->th = vk_tex_work_ns[5], c->tf = vk_tex_work_ns[6],
                 c->tu = vk_tex_work_ns[7];
    VkExec *ex = c->ex;
    if (again) *ex = *c->ex0, memset(&c->counters, 0, sizeof c->counters);   // the first recording is not submitted
    else *c->ex0 = *ex;
    ex->cb = c->cb = chunk_cb(t, P.fence);
    if (rcn_on) rec_local_begin(c->cb), rcn_chunk_begin(k);   // MKW_REUSE_CENSUS: through local packets
    ex->fence = P.fence;
    vk_mem_recording(P.fence);
    vk_completion_defer(&c->done);
    vk_exec_frame_cur = &c->counters;
    c->ulog.nhit = c->ulog.nhpos = 0;
    vk_usnap_log(&c->ulog);
    vk_exec_xfer_again(again);
    vk_exec_chunk_begin(ex, P.dimg, c->dimg0);
    vk_exec_op_pos_set(c->op0);
    vk_exec_draw_upd_seed(ex, P.upd, c->upd0);
    vk_exec_cond_use(P.cond + c->cond0, P.ncond - c->cond0);
    uint64_t d0 = vk_usnap_thread_drops();
    uint64_t ops = k == P.nch - 1 ? UINT64_MAX : P.ch[k + 1].op0 - c->op0;   // up to the next chunk's first op
    Pos p = c->pos;
    int nd = 0;
    while (ops-- && settle(&p, P.handles, P.n)) {
        const op_hdr *h = p.h;
        p.h = nvn_op_next(h);
        nd += vk_exec_op(ex, h);
    }
    c->draws = nd;
    vk_exec_chunk_end(ex);
    // Ended here, on the thread whose pool it comes from (mkw-recomp PR #141): the replay thread that submits it must not
    // touch it, as this thread may then be recording its next chunk from the same pool (vk_sync_split_with).
    if (rcn_on) rec_local_end(), rcn_chunk_end();
    vkEndCommandBuffer(c->cb);
    vk_exec_cond_use(NULL, 0);
    vk_completion_defer(NULL);
    vk_exec_frame_cur = &vk_exec_frame_all;
    vk_usnap_log(NULL);
    vk_exec_xfer_again(0);
    vk_mem_recording(t == 0 ? P.fence : 0);   // the replay thread goes on recording the submission
    c->drops = vk_usnap_thread_drops() - d0;
    if (vk_census_on || slow) c->t1 = kern_now_ns(), c->cpu = plat_self_cpu_ns() - c->cpu;
    else if (P.cost_on) c->t1 = kern_now_ns();
    if (slow) {
        c->lw = plat_waited_ns[0] - c->lw, c->cw = plat_waited_ns[1] - c->cw, c->top = plat_wait_top;
        c->tr = vk_tex_work_ns[0] - c->tr, c->tc = vk_tex_work_ns[1] - c->tc, c->ta = vk_tex_work_ns[2] - c->ta;
        c->tv = vk_tex_work_ns[3] - c->tv, c->ti = vk_tex_work_ns[4] - c->ti, c->th = vk_tex_work_ns[5] - c->th;
        c->tf = vk_tex_work_ns[6] - c->tf, c->tu = vk_tex_work_ns[7] - c->tu;
        if (top0.ns > plat_wait_top.ns) plat_wait_top = top0;   // the thread's own longest, for its recording's line
    }
}

// MKW_SLOW_REC_MS: this recording's parallel submissions, for vk_sync.c's slow-recording line (replay thread only).
static char slow_buf[4096];
static int slow_len;
static uint64_t slow_t0;   // when the recording began
void vk_exec_par_slow_reset(void) { slow_len = 0, slow_buf[0] = 0, slow_t0 = kern_now_ns(); }
const char *vk_exec_par_slow(void) { return slow_len ? slow_buf : " | no parallel submission"; }
static void slow_add(uint64_t t0, uint64_t tp, uint64_t t1, uint64_t t2) {
    int k = slow_len, cap = (int)sizeof slow_buf;
    if (k >= cap - 64) return;
    k += snprintf(slow_buf + k, (size_t)(cap - k), " | par %d draws, %d new texture slots: walk %.1f, pre-checks %.1f, chunks "
                  "%.1f ms, ended %.1f ms into the recording; chunk (thread, draws: start+wall cpu lock cond, tex resolve check "
                  "alpha ms, longest lock wait lock@caller)", P.plan_draws, P.nnew, (tp - t0) / 1e6, (t1 - tp) / 1e6,
                  (t2 - t1) / 1e6, (t2 - slow_t0) / 1e6);
    for (int i = 0; i < P.nch && k < cap - 96; i++) {
        const Chunk *c = &P.ch[i];
        k += snprintf(slow_buf + k, (size_t)(cap - k),  " | %d(t%d,%d: %.1f+%.1f %.1f %.1f %.1f tex %.1f %.1f %.1f img %.1f %.1f up %.1f %.1f %.1f", i,
                      c->thread, c->draws, c->t0 > t1 ? (c->t0 - t1) / 1e6 : 0.0, (c->t1 - c->t0) / 1e6, c->cpu / 1e6,
                      c->lw / 1e6, c->cw / 1e6, c->tr / 1e6, c->tc / 1e6, c->ta / 1e6, c->tv / 1e6, c->ti / 1e6,
                      c->th / 1e6, c->tf / 1e6, c->tu / 1e6);
        if (c->top.ns >= 500000 && k < cap - 64)
            k += snprintf(slow_buf + k, (size_t)(cap - k), " %.1f exe+%#lx@exe+%#lx", c->top.ns / 1e6,
                          (unsigned long)(c->top.lk - plat_exe_base()), (unsigned long)(c->top.ra - plat_exe_base()));
        k += snprintf(slow_buf + k, (size_t)(cap - k), ")");
    }
    slow_len = k < cap ? k : cap - 1;
}

static void send_ready(int wait);

// MKW_REPLAY_PAR_COST: each chunk's time a draw, against the submission's mean, into the buckets its draws cover (half
// the old estimate kept). Only the big submissions (the race's one of ~2 000 draws) teach it.
static void cost_learn(void) {
    uint64_t wall = 0;
    for (int k = 0; k < P.nch; k++) wall += P.ch[k].t1 - P.ch[k].t0;
    if (!wall || !P.plan_draws) return;
    double mean = (double)wall / P.plan_draws;
    for (int k = 0; k < P.nch; k++) {
        int d0 = P.ch[k].d0, d1 = k + 1 < P.nch ? P.ch[k + 1].d0 : P.plan_draws;
        if (d1 <= d0) continue;
        double r = (double)(P.ch[k].t1 - P.ch[k].t0) / (d1 - d0) / mean;
        if (r < 0.1) r = 0.1;
        if (r > 10) r = 10;
        for (int b = d0 / COST_BD; b <= (d1 - 1) / COST_BD && b < COST_NB; b++) {
            int lo = b * COST_BD > d0 ? b * COST_BD : d0, hi = (b + 1) * COST_BD < d1 ? (b + 1) * COST_BD : d1;
            float f = (float)(hi - lo) / COST_BD * 0.5f;   // the share of the bucket this chunk covers, halved
            P.est[b] = P.est[b] * (1 - f) + (float)r * f;
        }
    }
}

// A thread late from the previous job takes nothing of the next one: its generation no longer matches.
static void take_chunks(int t, uint32_t gen) {
    if (P.nnew) {   // MKW_TEX_PREPASS: the new texture slots first, shared by every thread of the job
        uint64_t p0 = kern_now_ns();
        int did = 0;
        vk_mem_recording(P.fence);   // what a slot's preparation frees waits for this submission too
        for (;;) {
            uint64_t v = __atomic_fetch_add(&P.new_next, 1, __ATOMIC_ACQ_REL);
            int i = (int)(uint32_t)v;
            if ((uint32_t)(v >> 32) != gen || i >= P.nnew) break;
            vk_texture_prepare_slot(P.newids[i]), did = 1;
        }
        vk_mem_recording(t == 0 ? P.fence : 0);
        if (did) {
            uint64_t d = kern_now_ns() - p0;
            __atomic_fetch_add(&P.pp_ns, d, __ATOMIC_RELAXED);
            if (d > P.pp_max_ns) P.pp_max_ns = d;
        }
    }
    for (;;) {
        uint64_t v = __atomic_fetch_add(&P.next, 1, __ATOMIC_ACQ_REL);
        int k = (int)(uint32_t)v;
        if ((uint32_t)(v >> 32) != gen || k >= P.nch) return;
        k = P.reverse ? P.nch - 1 - k : k < P.norder && P.order[k] < P.nch ? P.order[k] : k;
        chunk_record(k, t, 0);
        plat_mutex_lock(&P.lock);   // the replay thread may wait for this chunk to send it (send_ready)
        __atomic_store_n(&P.ready[k], 1, __ATOMIC_RELEASE);
        plat_cond_broadcast(&P.finished);
        plat_mutex_unlock(&P.lock);
        if (!t) send_ready(0);
    }
}

static void worker_main(void *arg) {
    int t = (int)(intptr_t)arg;
    uint32_t seen = 0;
    vk_replay_prio();
    for (;;) {
        plat_mutex_lock(&P.lock);
        while (P.gen == seen) plat_cond_wait(&P.work, &P.lock);
        seen = P.gen;
        plat_mutex_unlock(&P.lock);
        take_chunks(t, seen);
    }
}

static void setup(void) {
#ifdef __PROSPERO__   // D-134: on by default on the PS5 (every 60 fps measurement since D-084 ran with it)
    P.mode = rt_knob("REPLAY_PAR", "1");
#else
    P.mode = rt_knob("REPLAY_PAR", "0");
#endif
    const char *e = cfg_get("MKW_REPLAY_WALK");
    P.walk_diag = e && atoi(e) > 0;
    // MKW_REPLAY_PAR_DRAWS (384; PS5 256, D-084): run p3 (with 5 threads) against p0: 42.0/46.1/48.3 against
    // 39.1/42.3/45.7 fps in the race windows, the longest chunk 9.9 against 10.4-10.8 ms.
    e = cfg_get("MKW_REPLAY_PAR_DRAWS");
#ifdef __PROSPERO__
    P.chunk_draws = e && atoi(e) > 0 ? atoi(e) : 256;
#else
    P.chunk_draws = e && atoi(e) > 0 ? atoi(e) : 384;
#endif
    // MKW_REPLAY_PAR_WARM (120): submissions replayed serially first, so the lazily set up switches and caches settle.
    // mkw --replay sets 0: a capture holds 12-16 submissions, and with 120 none was ever recorded in chunks.
    e = cfg_get("MKW_REPLAY_PAR_WARM");
    P.warm = e ? atoi(e) : 120;
    e = cfg_get("MKW_REPLAY_PAR_FIRST");   // the first chunk's draws, doubling up to MKW_REPLAY_PAR_DRAWS; 0: all equal
    P.first_draws = e ? atoi(e) : 64;
    // MKW_REPLAY_PAR_INPASS=0 (a measurement): no cut inside a pass, only where the target changes. Those cuts store
    // and load the pass's targets again behind a full barrier (pab3); with them the GPU went +1.6-1.9 ms a frame on the
    // 660M (cut2) and +3 on the GTX 1050 Ti (wpar1).
    P.inpass = rt_knob("REPLAY_PAR_INPASS", "1") != 0;
    // MKW_REPLAY_PAR_COST=1 (D-084, default 0 until a console A/B): cuts by expected time (cost_learn), not by draws.
    // Run q0b: the longest chunk (221 draws, ~29 us a draw) took twice the average one (195 draws, 14.8 us a draw).
    P.cost_on = cfg_get("MKW_REPLAY_PAR_COST") && atoi(cfg_get("MKW_REPLAY_PAR_COST")) > 0;
    for (int b = 0; b < COST_NB; b++) P.est[b] = 1.0f;
    if (P.cost_on) rt_log("vk: replay chunks cut by the expected time of their draws (MKW_REPLAY_PAR_COST)");
    // MKW_REPLAY_PAR_INPASS_X (D-084; PS5 default 1, elsewhere 2): a cut inside a pass at that many times the chunk's
    // draws. Run p0: with the target-change cuts the longest chunk still held 640-680 draws of one pass (10.4-10.8 ms
    // of a 10.5-11 ms span; the others ~4 ms); the PS5's GPU is busy ~5 ms of a 24 ms frame, so the pass that a cut
    // ends and begins again (its targets stored and loaded) costs less there than the chunk's length.
    e = cfg_get("MKW_REPLAY_PAR_INPASS_X");
#ifdef __PROSPERO__
    P.inpass_x = e && atoi(e) > 0 ? atoi(e) : 1;
#else
    P.inpass_x = e && atoi(e) > 0 ? atoi(e) : 2;
#endif
    // MKW_REPLAY_PAR_SAMEDEPTH (ours, D-084; PS5 default 1, elsewhere 0): a chunk may also end where the colour targets
    // change and the depth image stays, when that image has one layer. The rule against cutting while the depth image
    // stays is for the layered shadow map (its layers cleared at once within one chunk, dc_layered), but it held for
    // the race's main depth buffer too, which most of the scene's passes share: chunks then grew to the in-pass cut at
    // twice their draws (~700), and the longest chunk set the submission's recording time (run n0: 11-12 ms of a 12-14
    // ms span, chunks 4.3-4.9 ms on average). A cut there costs what a target change already costs: the pass ends.
    e = cfg_get("MKW_REPLAY_PAR_SAMEDEPTH");
#ifdef __PROSPERO__
    P.samedepth = !e || !*e || atoi(e) > 0;
#else
    P.samedepth = e && atoi(e) > 0;
#endif
    e = cfg_get("MKW_REPLAY_PAR_THREADS");   // threads besides the replay thread
    uint32_t cpus = plat_cpu_count();
    P.threads = e ? atoi(e) : cpus >= 8 ? 3 : cpus >= 4 ? 2 : 1;
#ifdef __PROSPERO__
    if (!e) P.threads = 5;   // D-084 (run p3, with MKW_REPLAY_PAR_DRAWS 256); pf2's 6 threads gained nothing at 384 draws
#endif
    if (P.threads < 0) P.threads = 0;   // 0: the chunks in order on the replay thread (a check of the chunking alone)
    // MKW_REPLAY_PAR_DEPTH=0 (a measurement): as before 07/11/2026, chunks after the first clear depth layer by layer
    // and are cut between the layers of one depth image.
    e = cfg_get("MKW_REPLAY_PAR_DEPTH");
    P.depth_off = e && !atoi(e);
    // MKW_REPLAY_PAR_ORDER=reverse (diagnosis): chunks taken last first; with no threads, out of order without any
    // concurrency: whether a fault comes from the order chunks are recorded in or from threads racing.
    e = cfg_get("MKW_REPLAY_PAR_ORDER");
    P.reverse = e && !strcmp(e, "reverse");
    // MKW_REPLAY_PAR_CUT=X (diagnosis): two chunks, cut after the submission's X-th draw. With ORDER=1,0 and no threads
    // a fault from the recording order shows for X between the op that changes some state and the one reading it:
    // two searches over X find both.
    // MKW_REPLAY_PAR_OPLOG=from,to (diagnosis): the walk logs every op after draw `from` up to draw `to`.
    e = cfg_get("MKW_REPLAY_PAR_OPLOG");
    if (e) P.oplog[0] = atoi(e), P.oplog[1] = strchr(e, ',') ? atoi(strchr(e, ',') + 1) : P.oplog[0];
    e = cfg_get("MKW_REPLAY_PAR_CUT");
    P.cut = e ? atoi(e) : 0;
    // MKW_REPLAY_PAR_CUT_OP=X (diagnosis): as CUT, cut before the submission's X-th op (OPLOG numbers them): the op that
    // changes some state and the one that reads it, not just their draws.
    e = cfg_get("MKW_REPLAY_PAR_CUT_OP");
    P.cut_op = e ? atoi(e) : 0;
    e = cfg_get("MKW_REPLAY_PAR_ORDER");
    // MKW_REPLAY_PAR_ORDER=1,0,2 (diagnosis): the first chunks of each submission taken in that order, the rest in
    // order; with no threads it tells which pair of chunks a fault from the recording order lies in.
    for (const char *s = e; s && !P.reverse && *s && P.norder < MAX_CHUNKS; s += strcspn(s, ","), s += *s == ',')
        P.order[P.norder++] = atoi(s);
    if (P.threads > MAX_THREADS) P.threads = MAX_THREADS;
    // MKW_REPLAY_PAR_SENDER=1 (default 0; ours, PS5 port; needs chunk threads): the replay thread takes no chunk and
    // sends each one to the queue the moment it is recorded. Recording one itself, it sent the chunks ready meanwhile
    // only once its own was done, and a send is slow on the PS5 (queue lock, the submit thread's wake, the next
    // buffer: system calls of ~22 us with kstuff). Meant for MKW_REPLAY_PAR_THREADS of 4 or more.
    // 2: every submission (q1, D-117: the preparation before the chunks delayed every chunk, race 1% low 34-39 against
    // 52-56 without it). 1 (D-118): only after a burst, MKW_TEX_PREPASS_BURST (24) or more texture entries made since the
    // previous parallel submission, and for the 20 submissions after it (~4 frames): b1/b1b against b0/b0b, the race
    // intro's slow frames 11 and 18 against 12 and 11, laps no better. 0 (default): off.
    P.prepass = rt_knob("TEX_PREPASS", "0");
    // MKW_REPLAY_PAR_BURST_DRAWS (ours, D-122; default 0 = off): after a burst of new texture entries (MKW_TEX_PREPASS_BURST,
    // 24, since the previous parallel submission), the next 20 submissions are cut in chunks of this many draws instead
    // of MKW_REPLAY_PAR_DRAWS: their first-use texture work (creation, first uploads: ~60% of a slow chunk, tma1) is in
    // the draws that bind the new textures, which 256-draw chunks left to two or three threads while the others waited.
    e = cfg_get("MKW_REPLAY_PAR_BURST_DRAWS");
    P.burst_draws = e ? atoi(e) : 0;   // default 0: bda/bdb at 96 against 0 the same within the spread (D-122)
    e = cfg_get("MKW_TEX_PREPASS_BURST");
    P.pp_burst = e && atoi(e) > 0 ? atoi(e) : 24;
    e = cfg_get("MKW_REPLAY_PAR_SENDER");
    P.sender = e && atoi(e) > 0 && P.threads > 0;
    if (P.walk_diag) rt_log("vk: light walk of each submission before its replay (MKW_REPLAY_WALK, a measurement)");
    if (!P.mode) return;
    plat_cond_init(&P.work), plat_cond_init(&P.finished);
    for (int t = 1; t <= P.threads; t++)
        if (!plat_thread_spawn(worker_main, (void *)(intptr_t)t, "vk chunks", 0)) rt_fatal("vk: cannot start a replay chunk thread");
    rt_log("vk: replay in chunks of %d draws on %d threads besides the replay thread%s%s (MKW_REPLAY_PAR)", P.chunk_draws,
           P.threads, P.sender ? ", which only sends them (MKW_REPLAY_PAR_SENDER)" : "", P.mode == 2 ? ", in the B blocks" : "");
}

// A chunk that bound a uniform snapshot copy at a position after a GPU write into that region (made by an earlier
// chunk that recorded later) has to bind guest memory there: the chunk records again, now that every drop position
// is known. Its first command buffer is ended and left unsubmitted; its callbacks stay queued (they free what it used).
static int wrong_hits(const Chunk *c) {
    for (int i = 0; i < c->ulog.nhit; i++)
        if (vk_usnap_drop_at(c->ulog.hit[i]) <= (uint64_t)(uint32_t)c->ulog.hpos[i]) return 1;
    return 0;
}

// Chunks from the next unsent one while they are ready, then sent together; wait: until every chunk is sent. A chunk's
// wrong_hits is known once the chunks up to it are recorded: a drop is kept at its lowest position (vk_usnap_drop),
// and later chunks only drop at positions after its own.
static void send_ready(int wait) {
    while (P.sent < P.nch) {
        int from = P.sent;
        for (int k = from; k < P.nch; k++) {
            if (!__atomic_load_n(&P.ready[k], __ATOMIC_ACQUIRE)) {
                if (!wait || k > from) break;
                if (P.sender)   // nothing else to do: a short spin spares the sleep and its wake-up
                    for (uint64_t end = plat_now_ns() + 200000; !__atomic_load_n(&P.ready[k], __ATOMIC_ACQUIRE) && plat_now_ns() < end;)
                        _mm_pause();
                uint64_t w0 = vk_census_on ? kern_now_ns() : 0;
                plat_mutex_lock(&P.lock);
                while (!__atomic_load_n(&P.ready[k], __ATOMIC_ACQUIRE)) plat_cond_wait(&P.finished, &P.lock);
                plat_mutex_unlock(&P.lock);
                if (w0) P.cs_wait += kern_now_ns() - w0;
            }
            Chunk *c = &P.ch[k];
            // the first recording was ended by its thread (chunk_record); the second is on this thread's pool
            if (vk_usnap_regions() && wrong_hits(c)) chunk_record(k, 0, 1), P.n_again++;
            vk_exec_frame_add(&c->counters);
            for (int i = 0; i < c->done.n; i++) vk_completion_add(c->done.e[i].fence, c->done.e[i].fn, c->done.e[i].arg);
            if (c->drops && k < P.nch - 1) P.drops_early += c->drops;
            P.sent = k + 1;
        }
        if (P.sent == from) return;
        VkCommandBuffer cbs[MAX_CHUNKS];
        for (int k = from; k < P.sent; k++) cbs[k - from] = P.ch[k].cb;
        if (!from) vk_exec_pass_end(P.ex), P.first_ns += kern_now_ns() - P.t_job;   // the part before ends outside a pass
        P.ex->cb = vk_sync_split_with(cbs, P.sent - from);
        if (!wait) return;
    }
}

int vk_exec_par(VkExec *ex, const uint64_t *handles, int n, int diag) {
    if (!P.subs++) setup();
    if (P.walk_diag && !P.mode) {   // the walk alone
        uint64_t t0 = kern_now_ns();
        plan(ex, handles, n, 256);
        P.n_draws += (uint64_t)P.plan_draws;
        uint64_t d = kern_now_ns() - t0;
        P.walk_ns += d, P.w_subs++;
        if (d > P.max_rec_ns) P.max_rec_ns = d;
        return 0;
    }
    // A frame dump (MKW_DUMP) records its copies into the command buffer being recorded: with chunk threads that is
    // several at once, so it stays serial; with none (MKW_REPLAY_PAR_THREADS=0) the chunks may be dumped, in their order
    // (diag, which a dump also sets, still keeps them serial: the next step for the title's order fault).
    if (!P.mode || !RT_KNOB_ON(P.mode) || diag || (vk_dump_armed && P.threads) || P.subs <= (uint64_t)P.warm) return 0;
    if (vk_exec_oq_busy()) return P.n_serial[WHY_BUSY]++, 0;
    uint64_t t0 = kern_now_ns();
    uint64_t made0 = __atomic_load_n(&vk_tex_created, __ATOMIC_RELAXED);   // D-122: a burst of new textures
    if (P.burst_draws > 0 && made0 - P.bd_created >= (uint64_t)P.pp_burst) P.bd_left = 20;
    P.bd_created = made0;
    int C = P.burst_draws > 0 && P.bd_left > 0 ? P.burst_draws : P.chunk_draws;
    if (P.bd_left > 0) P.bd_left--, P.n_burst_subs++;
    if (!plan(ex, handles, n, C)) return 0;
    if (P.nch < 2) return P.n_serial[WHY_FEW]++, 0;
    uint64_t tp = kern_now_ns();   // MKW_SLOW_REC_MS: the walk ends, the pre-check starts
    vk_texture_precheck(handles, n);
    P.nnew = 0;
    uint64_t made = __atomic_load_n(&vk_tex_created, __ATOMIC_RELAXED);
    if (made - P.pp_created >= (uint64_t)P.pp_burst) P.pp_left = 20;   // D-118: a burst of new textures
    P.pp_created = made;
    if (P.prepass && P.threads && (P.prepass == 2 || P.pp_left > 0)) {   // MKW_TEX_PREPASS (D-117, D-118)
        if (P.pp_left > 0) P.pp_left--;
        uint64_t w0 = kern_now_ns();
        P.nnew = vk_texture_new_slots(handles, n, P.newids, (int)(sizeof P.newids / sizeof P.newids[0]));
        P.pp_walk_ns += kern_now_ns() - w0, P.pp_slots += (uint64_t)P.nnew, P.pp_subs++;
    }   // MKW_TEX_PRECHECK (D-109): the chunks' first bindings find their slots checked
    uint64_t t1 = kern_now_ns();
    P.handles = handles, P.n = n, P.fence = ex->fence, P.ex = ex, P.sent = 0, P.t_job = t1;
    for (int k = 0; k < P.nch; k++) __atomic_store_n(&P.ready[k], 0, __ATOMIC_RELEASE);
    plat_mutex_lock(&P.lock);
    uint32_t gen = ++P.gen;
    __atomic_store_n(&P.new_next, (uint64_t)gen << 32, __ATOMIC_RELEASE);
    __atomic_store_n(&P.next, (uint64_t)gen << 32, __ATOMIC_RELEASE);
    plat_cond_broadcast(&P.work);
    plat_mutex_unlock(&P.lock);
    if (!P.sender) take_chunks(0, gen);
    send_ready(1);
    if (rcn_on) rcn_par(P.nch);
    uint64_t t2 = kern_now_ns();
    if (vk_slow_rec_ms()) slow_add(t0, tp, t1, t2);
    if (P.cost_on && P.plan_draws >= 512) cost_learn();
    if (vk_census_on) {
        uint64_t end = t1, maxch = 0;
        for (int k = 0; k < P.nch; k++) {
            const Chunk *c = &P.ch[k];
            P.cs_n++, P.cs_wall += c->t1 - c->t0, P.cs_cpu += c->cpu, P.cs_draws += (uint64_t)c->draws;
            P.cs_pick += c->t0 > t1 ? c->t0 - t1 : 0, P.cs_rt_chunks += c->thread == 0;
            if (c->t1 > end) end = c->t1;
            if (c->t1 - c->t0 > maxch) maxch = c->t1 - c->t0, P.cs_maxdraws_cur = (uint64_t)c->draws, P.cs_maxk_cur = (uint64_t)k;
        }
        P.cs_span += end - t1, P.cs_maxch += maxch, P.cs_jobs++;
        P.cs_maxdraws += P.cs_maxdraws_cur, P.cs_maxk += P.cs_maxk_cur;
    }
    // The rest of the submission continues from the state after its last op, in the command buffer of the last send.
    VkExec keep = *ex;
    *ex = P.end;
    ex->cb = keep.cb, ex->fence = keep.fence, ex->recorded = keep.recorded;
    ex->views = keep.views, ex->nviews = keep.nviews, ex->cap_views = keep.cap_views;
    ex->in_pass = 0, ex->rt_resolved = 0, ex->dirty = VK_EXEC_DIRTY_ALL, ex->barrier_at = ex->last_dispatch = ex->clear_run_at = -1;
    ex->nfbl = 0, ex->fbl_mask = 0, ex->fb_dirty = 0, ex->fb_fs = NULL;
    vk_exec_draw_new_cb();
    P.n_par++, P.n_chunks += (uint64_t)P.nch, P.n_draws += (uint64_t)P.plan_draws, P.walk_ns += t1 - t0, P.rec_ns += t2 - t1;
    if (t2 - t1 > P.max_rec_ns) P.max_rec_ns = t2 - t1;
    return 1;
}

void vk_exec_par_log(void) {
    uint64_t frames = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), nf = frames - P.w_frames0;
    if (!nf && P.n_par) nf = 1;   // mkw --replay's closing line: its presents may not count as frames
    P.w_frames0 = frames;
    if (P.walk_diag && !P.mode && P.w_subs && nf)
        rt_log("perf: light walk %.3f ms per frame (%llu frames, %llu submissions, max %.3f ms each; %.0f draws per frame)",
               (double)P.walk_ns / 1e6 / (double)nf, (unsigned long long)nf, (unsigned long long)P.w_subs,
               (double)P.max_rec_ns / 1e6, (double)P.n_draws / (double)nf);
    else if (P.mode && nf)
        rt_log("perf: replay in chunks: %llu submissions (%.1f chunks, %.0f draws each), serial %llu (in-order op) %llu "
               "(under 2 chunks) %llu (counting on); in-order ops: report %llu reset %llu cond %llu queues %llu; per frame walk %.3f ms, chunks %.3f ms (max %.3f a submission); "
               "first send %.2f ms after the chunks start (a submission); "
               "uniform snapshot drops before the last chunk %llu, chunks recorded again for them %llu; conditions decided by the walk %llu; "
               "cuts inside a pass %.1f a submission (MKW_REPLAY_PAR_INPASS)", (unsigned long long)P.n_par,
               P.n_par ? (double)P.n_chunks / (double)P.n_par : 0, P.n_par ? (double)P.n_draws / (double)P.n_par : 0,
               (unsigned long long)(P.n_serial[WHY_REPORT] + P.n_serial[WHY_RESET] + P.n_serial[WHY_COND] +
                                    P.n_serial[WHY_QUEUE]),
               (unsigned long long)P.n_serial[WHY_FEW], (unsigned long long)P.n_serial[WHY_BUSY],
               (unsigned long long)P.n_serial[WHY_REPORT], (unsigned long long)P.n_serial[WHY_RESET],
               (unsigned long long)P.n_serial[WHY_COND], (unsigned long long)P.n_serial[WHY_QUEUE], (double)P.walk_ns / 1e6 / (double)nf,
               (double)P.rec_ns / 1e6 / (double)nf, (double)P.max_rec_ns / 1e6,
               P.n_par ? (double)P.first_ns / 1e6 / (double)P.n_par : 0, (unsigned long long)P.drops_early, (unsigned long long)P.n_again,
               (unsigned long long)P.n_cond, P.n_par ? (double)P.n_inpass / (double)P.n_par : 0);
    if (P.prepass && P.pp_subs && nf)
        rt_log("vk: texture prepass: %.2f new slots a submission (%llu submissions), walk %.3f ms, preparing %.3f ms of "
               "threads a submission (longest share %.1f ms) (MKW_TEX_PREPASS)", (double)P.pp_slots / (double)P.pp_subs,
               (unsigned long long)P.pp_subs, (double)P.pp_walk_ns / 1e6 / (double)P.pp_subs,
               (double)P.pp_ns / 1e6 / (double)P.pp_subs, (double)P.pp_max_ns / 1e6);
    P.pp_subs = P.pp_slots = P.pp_walk_ns = P.pp_ns = P.pp_max_ns = 0;
    P.walk_ns = P.rec_ns = P.max_rec_ns = P.first_ns = P.n_par = P.n_chunks = P.n_draws = P.drops_early = P.w_subs = P.n_cond = P.n_again = 0;
    P.n_inpass = 0;
    memset(P.n_serial, 0, sizeof P.n_serial);
}

// MKW_REPLAY_CENSUS (diag/vk_census.c): the chunks since the last line, per frame over nf frames.
void vk_exec_par_census(double nf) {
    if (!P.cs_jobs || nf <= 0) return;
    double n = (double)P.cs_n, j = (double)P.cs_jobs;
    rt_log("vk: census chunks: %.1f submissions a frame, %.1f chunks each (%.1f by the replay thread), %.0f draws a "
           "chunk; a chunk: %.2f ms wall, %.2f ms CPU (%.1f us a draw), starts %.2f ms after the job",
           j / nf, n / j, P.cs_rt_chunks / j, P.cs_draws / n, P.cs_wall / 1e6 / n, P.cs_cpu / 1e6 / n,
           P.cs_draws ? P.cs_cpu / 1e3 / (double)P.cs_draws : 0.0, P.cs_pick / 1e6 / n);
    rt_log("vk: census chunks: a submission: chunks from start to last end %.2f ms, its longest chunk %.2f ms (%.0f "
           "draws, chunk %.1f on average), the replay thread waiting for chunks %.2f ms", P.cs_span / 1e6 / j,
           P.cs_maxch / 1e6 / j, P.cs_maxdraws / j, P.cs_maxk / j, P.cs_wait / 1e6 / j);
    P.cs_n = P.cs_wall = P.cs_cpu = P.cs_draws = P.cs_pick = P.cs_wait = P.cs_span = P.cs_maxch = P.cs_jobs = 0;
    P.cs_rt_chunks = P.cs_maxdraws = P.cs_maxk = 0;
}
