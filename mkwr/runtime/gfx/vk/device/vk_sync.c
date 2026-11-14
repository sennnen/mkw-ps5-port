// Submission, fences and the completion thread of the Vulkan back end.
// One timeline semaphore (VkCtx.timeline) orders everything: each submission records its command handles into a
// primary command buffer (vk_exec_record) and signals the next timeline value, which is the NVN fence value
// the front end hands to syncs. The completion thread waits on the timeline and, in submit order, runs the CPU side
// effects queued for each value (event writes, counter reports, sync state), then frees the memory and texture objects whose users
// completed. A value counts as done only after its side effects ran, so a guest woken by fence_wait sees them.
//
// The submission shape (one timeline value per submission, signalled at ALL_COMMANDS, vkWaitSemaphores for waits, a
// failed wait treated as a lost device) follows LAS Recomp runtime/nvn/vulkan/exec.c:39-110, 355-397
// (https://github.com/peiikai/LASRecomp @ da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai).
// Side effects written after GPU completion, as MacNativeGames does: games/totk/third_party/d2r_gfx/gfx/nvn/hle_nvn.c:7-9
// (https://github.com/ly05010419/MacNativeGames @ b75be8cfa704df3701e86130c8ced268e79d6b11, MIT, Copyright (c) 2026
// jhaizhou; origin d2r-mobile).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gfx.h"
#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include "vk_sync_ts.h"
#include "platform/platform.h"

#define WEAK __attribute__((weak))

typedef struct { uint64_t fence; void (*fn)(void *); void *arg; } Pending;
typedef struct { VkCommandBuffer cb; uint64_t fence; } CmdSlot;   // reusable once the timeline reached fence

static PlatMutex start_lock = PLAT_MUTEX_INIT;
static int started;
static PlatThread *completion_thread;

// Submissions: one at a time, so timeline values are signalled in the order they are handed out.
static PlatMutex sub_lock = PLAT_MUTEX_INIT;
static VkCommandPool cmd_pool;
static CmdSlot *slots;
static int nslots;
static int cur_slot;          // the slot vk_sync_submit records into now (an index: take_slot may move slots)
static uint64_t cur_fence;    // the value of the submission being recorded
// Every vkQueueSubmit2 here (a part of a submission or its last one) also signals the next value of part_sem: what is
// released or idle while a submission is recorded waits for the parts already sent, not for the whole submission
// (vk_mem_note_submit, vk_mem_defer_idle). With the chunked recording the first part goes early, and tying those to the
// value still being recorded kept them alive through it: ht1 died loading the race, staging out of memory with 852 to
// 5 250 objects waiting for a value no wait could reach.
static VkSemaphore part_sem;
static uint64_t part_val;     // newest part value submitted
// MKW_WB_ORDER (vk_mem_wback.c): a part writing bytes of an earlier submission whose write-back is still to come is
// handed to the queue once that value is done (done advances after its write-backs ran). The replay thread waits, not
// the GPU: a GPU wait on a value the CPU signals later made RADV defer the queue's work and a sparse unmap after it
// failed ("Failed to replace a PRT VA region (-22)", device lost at the title, tdiff1).
static uint64_t wb_waits, wb_skips, wb_ns;   // sub_lock: parts that waited since the last log, waits already
                                             // satisfied, time waited

static void wb_wait(uint64_t fence) {   // sub_lock held, before the queue lock
    uint64_t need = vk_mem_wb_need_take(fence);
    if (!need) return;
    if (need <= vk_sync_fence_done()) {
        wb_skips++;
        return;
    }
    uint64_t t0 = kern_now_ns();
    // Submitted already (values reach the queue in order); the cap is against a lock the completion thread's write-backs
    // would need being held here.
    if (!vk_sync_fence_wait(need, 500000000ull))
        rt_log("vk: MKW_WB_ORDER: the write-back of %llu did not come in 500 ms; part of %llu sent without it",
               (unsigned long long)need, (unsigned long long)fence);
    wb_ns += kern_now_ns() - t0;
    wb_waits++;
}

// Shared with the completion thread (st_lock).
static PlatMutex st_lock = PLAT_MUTEX_INIT;
static PlatCond cv_work = PLAT_COND_INIT;   // a submission, a callback or stop
static PlatCond cv_done = PLAT_COND_INIT;   // done advanced
static uint64_t issued, done;     // newest submitted value; newest value whose side effects ran
static uint64_t issued_part;      // the part value of issued's last part (MKW_GPU_GUARD)
static uint64_t queued;           // newest value with a part on the GPU queue (MKW_EARLY_READ: what may be running)
static uint64_t reserved;         // asynchronous replay: newest value handed out before its submission (>= issued)
static int stop;
static Pending *queue;            // side effects in the order they were added
static int qhead, qn, qcap;

// MKW_SUBMIT_THREAD (default 1; "ab" in the B blocks only): a part's vkQueueSubmit2 (vk_sync_split_with) is not made
// on the replay thread, the race frame's critical path, but by the thread "vk submit": in the race ~1,700 parts every
// 1,200 submissions spent ~40 ms a second there, a quarter of the replay thread's time in the kernel (kfp1, kfp2). The
// part takes its place in queue order on the replay thread (sparse order, under the queue lock) and waits in parts[];
// whoever takes the queue lock next submits the waiting parts first (vk_queue_lock), so every other queue operation
// (upload batches, sparse binds, the present, the submission's last part) still comes after them.
typedef struct {
    VkCommandBufferSubmitInfo cbi[3 + VK_SPLIT_EXTRA];   // prologue, part, extras, tail (vk_sync_split_with)
    VkSemaphoreSubmitInfo wait, sig[3];
    VkSubmitInfo2 si;
    uint64_t fence, order;   // order: the sparse order value it signals (0 none), for MKW_QUEUE_SPLIT=2
} PendPart;
#define PEND_CAP 32
// MKW_QUEUE_SPLIT (gfx_present.c, D-111): one producer at a time (the order lock: g_ql) appends at pend_tail, one
// consumer at a time (the sending lock: g_vkq when split, g_ql otherwise) sends from pend_hd; both counters only grow, so
// the producer's slot never races the consumer's (tail - hd < PEND_CAP).
static PendPart parts[PEND_CAP];
static uint64_t pend_tail, pend_hd;
#define PEND_N() (__atomic_load_n(&pend_tail, __ATOMIC_ACQUIRE) - __atomic_load_n(&pend_hd, __ATOMIC_ACQUIRE))
static PlatMutex pend_mx = PLAT_MUTEX_INIT;
static PlatCond pend_cv = PLAT_COND_INIT;
static PlatThread *submit_thread;
static int submit_on = -1;
static _Thread_local int in_flush, is_submitter;
static uint64_t pend_by_thread, pend_by_other, pend_ns;   // sending lock: parts sent by each, time in vkQueueSubmit2
static int submit_on_cfg(void) {
    if (submit_on < 0) submit_on = rt_knob("SUBMIT_THREAD", "1");
    return RT_KNOB_ON(submit_on);
}
static int split_on(void) { return vk_queue_split() && submit_on_cfg(); }   // the ring needs the submit thread

// MKW_QUEUE_SPLIT=2: what goes to the queue goes in queue order: a later part never before an earlier value, the sparse
// order values (every graphics-queue submission signals the next one) strictly rising. Sending lock held.
static uint64_t ck_fence, ck_order, ck_bad;
void vk_queue_check_order(uint64_t fence, uint64_t order_signal, const char *what) {
    if (vk_queue_split() != 2) return;
    int bad = (fence && fence < ck_fence) || (order_signal && order_signal <= ck_order);
    if (bad && ck_bad++ < 16)
        rt_log("vk: queue order check: %s of value %llu signals order %llu after value %llu and order %llu were sent",
               what, (unsigned long long)fence, (unsigned long long)order_signal, (unsigned long long)ck_fence,
               (unsigned long long)ck_order);
    if (fence && fence > ck_fence) ck_fence = fence;
    if (order_signal && order_signal > ck_order) ck_order = order_signal;
    static uint64_t n;
    if (++n % 60000 == 0) rt_log("vk: queue order check: %llu sends, %llu out of order (MKW_QUEUE_SPLIT=2)",
                                 (unsigned long long)n, (unsigned long long)ck_bad);
}

static void fw_mark_queued(uint64_t v);
// What the submission side is doing, for the line a fence wait that reaches its limit logs (stall_log, #138): since
// when a vkQueueSubmit2 has been running, and the completion thread waiting for the GPU or running a callback (which
// fn); 0 when not.
static int64_t qsub_since, comp_gpu_since, comp_cb_since;
static void (*comp_cb_fn)(void *);

static VkResult queue_submit(VkQueue q, const VkSubmitInfo2 *si) {
    __atomic_store_n(&qsub_since, (int64_t)kern_now_ns(), __ATOMIC_RELAXED);
    VkResult r = vkQueueSubmit2(q, 1, si, VK_NULL_HANDLE);
    __atomic_store_n(&qsub_since, 0, __ATOMIC_RELAXED);
    return r;
}

static void part_sent(uint64_t fence, VkResult r) {   // sending lock held
    vk_tl_queue_submit(fence);
    fw_mark_queued(fence);
    __atomic_store_n(&queued, fence, __ATOMIC_RELEASE);
    if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
    if (r != VK_SUCCESS) rt_fatal("vk: vkQueueSubmit2 of a part of value %llu failed (%d)", (unsigned long long)fence, (int)r);
}

// The sending lock held (vk_queue_lock, the submit thread): the waiting parts go to the queue, in order, before what the
// caller submits.
void vk_sync_parts_flush(void) {
    if (!PEND_N() || in_flush) return;
    in_flush = 1;
    VkQueue q = vk_ctx()->gfx_queue;
    for (uint64_t hd = __atomic_load_n(&pend_hd, __ATOMIC_RELAXED); hd != __atomic_load_n(&pend_tail, __ATOMIC_ACQUIRE); hd++) {
        PendPart *p = &parts[hd % PEND_CAP];
        vk_queue_check_order(p->fence, p->order, "a part");
        uint64_t t0 = kern_now_ns();
        VkResult r = queue_submit(q, &p->si);
        pend_ns += kern_now_ns() - t0;
        VK_CENSUS(VK_CN_QSUBMIT), VK_CENSUS_ADD(VK_CN_QSUBMIT_NS, kern_now_ns() - t0);
        if (is_submitter) pend_by_thread++;
        else pend_by_other++;
        part_sent(p->fence, r);
        __atomic_store_n(&pend_hd, hd + 1, __ATOMIC_RELEASE);
    }
    in_flush = 0;
}

static void submit_main(void *arg) {
    (void)arg;
    is_submitter = 1;
    vk_replay_prio();
    plat_mutex_lock(&pend_mx);
    for (;;) {
        while (!PEND_N()) plat_cond_wait(&pend_cv, &pend_mx);
        plat_mutex_unlock(&pend_mx);
        if (split_on()) {   // MKW_QUEUE_SPLIT: the sending lock alone: the replay appends meanwhile
            vk_queue_send_lock();
            vk_sync_parts_flush();
            vk_queue_send_unlock();
        } else {
            vk_queue_lock();   // sends them
            vk_queue_unlock();
        }
        plat_mutex_lock(&pend_mx);
    }
}

// The order lock held, the part's order taken: parts[] gets it, or the queue now when the ring is full.
static void part_defer(const VkSubmitInfo2 *si, const VkCommandBufferSubmitInfo *cbi, int ncbi,
                       const VkSemaphoreSubmitInfo *sig, uint64_t fence, uint64_t order) {
    if (!submit_thread && !(submit_thread = plat_thread_new(submit_main, NULL, "vk submit")))
        rt_fatal("vk: cannot start the submit thread");
    if (PEND_N() == PEND_CAP) {   // full: sent now (the order lock is before the sending lock)
        if (split_on()) vk_queue_send_lock(), vk_sync_parts_flush(), vk_queue_send_unlock();
        else vk_sync_parts_flush();
    }
    uint64_t tail = __atomic_load_n(&pend_tail, __ATOMIC_RELAXED);
    PendPart *p = &parts[tail % PEND_CAP];
    memcpy(p->cbi, cbi, sizeof *cbi * (size_t)ncbi);
    p->si = *si;
    p->si.pCommandBufferInfos = p->cbi;
    if (si->waitSemaphoreInfoCount) p->wait = *si->pWaitSemaphoreInfos, p->si.pWaitSemaphoreInfos = &p->wait;
    memcpy(p->sig, sig, sizeof *sig * si->signalSemaphoreInfoCount);
    p->si.pSignalSemaphoreInfos = p->sig;
    p->fence = fence, p->order = order;
    __atomic_store_n(&pend_tail, tail + 1, __ATOMIC_RELEASE);
    plat_mutex_lock(&pend_mx);
    plat_cond_signal(&pend_cv);
    plat_mutex_unlock(&pend_mx);
}

// Weak stand-in for vk_exec.c's replay: only empty recordings ({OP_BEGIN, OP_END}) can be submitted.
WEAK int vk_exec_record(VkCommandBuffer cb, const uint64_t *handles, int n, uint64_t fence) {
    (void)cb, (void)fence;
    for (int i = 0; i < n; i++) {
        const op_hdr *h = handles[i] ? nvn_op_first(handles[i]) : NULL;
        if (!h || h->op != OP_BEGIN || h->size < sizeof *h || nvn_op_next(h)->op != OP_END)
            rt_fatal("vk: op replay is not linked");
    }
    return 0;
}

// MKW_TRACE_TL: the completion thread's side effects by callback, run between a value being reached and its waiters
// being released (tl-se1: 1.5 ms a frame on the race frame's critical path). Every 3000 values, the costliest.
static struct { void (*fn)(void *); uint64_t ns, n; } cb_cost[32];
static uint64_t cb_values;

static void cb_note(void (*fn)(void *), uint64_t ns) {   // st_lock not held; completion thread only
    int i = 0;
    while (i < 32 && cb_cost[i].fn && cb_cost[i].fn != fn) i++;
    if (i == 32) return;
    cb_cost[i].fn = fn, cb_cost[i].ns += ns, cb_cost[i].n++;
}

static void cb_log(uint64_t values) {
    cb_values += values;
    if (cb_values < 3000) return;
    char buf[1200];
    int k = 0;
    for (int i = 0; i < 32 && cb_cost[i].fn && k < (int)sizeof buf - 80; i++)
        k += snprintf(buf + k, sizeof buf - (size_t)k, "; build/mkw+%#llx %.3f ms (%llu)",
                      (unsigned long long)((uintptr_t)cb_cost[i].fn - plat_exe_base()),
                      cb_cost[i].ns / 1e6 / (double)cb_values, (unsigned long long)cb_cost[i].n);
    rt_log("vk: completion side effects per value over %llu values (MKW_TRACE_TL, tools/run/sym.py)%s",
           (unsigned long long)cb_values, buf);
    memset(cb_cost, 0, sizeof cb_cost), cb_values = 0;
}

// ---- GPU completion latency (ours, PS5 port). RADV's PS5 winsys waits for a submission by spinning 1.5 ms on its
// marker and then sleeping 1 ms at a time (radv_ps5_winsys.c radv_ps5_queue_wait_seq), so a submission that runs
// longer than 1.5 ms is seen done up to ~1 ms (plus the timer's lateness) after the GPU finished it; then the waiter
// sleeping on cv_done is woken through a futex (~22 us to signal, ~70 us to come back from a blocking wait here).
// With MKW_SUBMIT_CATCHUP=prev every submit (~8 a race frame) waits for the GPU of the one before it.
// - MKW_GPU_POLL_US (PS5 default 200, elsewhere 0 = vkWaitSemaphores as before): the completion thread polls the
//   timeline itself (vkGetSemaphoreCounterValue: no system call), spinning while any thread waits in fence_wait and for
//   the first 100 us of each submission, sleeping MKW_GPU_POLL_US between polls otherwise. A GPU that makes no
//   progress for 5 s is handed to vkWaitSemaphores again, which reports a lost device.
// - MKW_GPU_SPIN_US (PS5 default 2000, elsewhere 0): a fence_wait spins on the done value this long before it sleeps
//   on cv_done (the order is unchanged: done moves only after the value's side effects ran).
static int gpu_poll_us = -1, gpu_spin_us = -1;
static volatile int fw_waiters;   // threads in fence_wait_impl whose value is not done yet
static volatile uint64_t fw_n, fw_ns, fw_spun, fw_slept, cp_polls, cp_sleeps;   // counts for gpu_wait_log
// Where a fence wait's time went (D-084): when each value's recording began (vk_sync_submit took sub_lock), when its
// last part went to the queue and when the completion thread saw it done, in a ring by value; a wait's span is cut at
// those moments: the replay busy with earlier items, recording this one, GPU + completion latency, waking the waiter.
#define FW_RING 1024
static struct { volatile uint64_t v, ns; } fw_at[3][FW_RING];   // 0 recording began, 1 queued, 2 done
static volatile uint64_t fw_part[4];                               // ns summed over the waits since the last line
static void fw_mark(int k, uint64_t v, uint64_t ns) {
    __atomic_store_n(&fw_at[k][v % FW_RING].ns, ns, __ATOMIC_RELAXED);
    __atomic_store_n(&fw_at[k][v % FW_RING].v, v, __ATOMIC_RELEASE);
}
static void fw_mark_queued(uint64_t v) { fw_mark(1, v, kern_now_ns()); }   // a part of value v went to the queue
static uint64_t fw_when(int k, uint64_t v, uint64_t lo, uint64_t hi) {   // clamped into [lo, hi]; unknown: lo
    uint64_t ns = __atomic_load_n(&fw_at[k][v % FW_RING].ns, __ATOMIC_RELAXED);
    if (__atomic_load_n(&fw_at[k][v % FW_RING].v, __ATOMIC_ACQUIRE) != v || ns < lo) return lo;
    return ns > hi ? hi : ns;
}

static void gpu_wait_cfg(void) {
    static int claimed;
    if (__atomic_load_n(&gpu_poll_us, __ATOMIC_ACQUIRE) >= 0) return;
    if (__atomic_exchange_n(&claimed, 1, __ATOMIC_ACQ_REL)) {   // another thread reads the settings
        while (__atomic_load_n(&gpu_poll_us, __ATOMIC_ACQUIRE) < 0) plat_pause();
        return;
    }
    const char *p = cfg_get("MKW_GPU_POLL_US"), *s = cfg_get("MKW_GPU_SPIN_US");
#ifdef __PROSPERO__
    int dp = 200, ds = 2000;
#else
    int dp = 0, ds = 0;
#endif
    int sp = s && *s ? atoi(s) : ds;
    gpu_spin_us = sp < 0 ? 0 : sp;
    int pp = p && *p ? atoi(p) : dp;
    __atomic_store_n(&gpu_poll_us, pp < 0 ? 0 : pp, __ATOMIC_RELEASE);
    rt_log("vk: GPU completion: %s; fence waits spin %d us before they sleep (MKW_GPU_POLL_US, MKW_GPU_SPIN_US)",
           gpu_poll_us ? "the completion thread polls the timeline" : "vkWaitSemaphores", gpu_spin_us);
    if (gpu_poll_us) rt_log("vk: GPU completion: polls every %d us while no thread waits", gpu_poll_us);
}

// Every 5 s: how the fence waits went (any thread; racy reads of the counters are fine).
static void gpu_wait_log(void) {
    static uint64_t t_last;
    uint64_t now = kern_now_ns(), t = __atomic_load_n(&t_last, __ATOMIC_RELAXED);
    if (now - t < 5000000000ull || !__atomic_compare_exchange_n(&t_last, &t, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    if (!t) return;
    uint64_t n = __atomic_exchange_n(&fw_n, 0, __ATOMIC_RELAXED), ns = __atomic_exchange_n(&fw_ns, 0, __ATOMIC_RELAXED);
    uint64_t sp = __atomic_exchange_n(&fw_spun, 0, __ATOMIC_RELAXED), sl = __atomic_exchange_n(&fw_slept, 0, __ATOMIC_RELAXED);
    uint64_t po = __atomic_exchange_n(&cp_polls, 0, __ATOMIC_RELAXED), sz = __atomic_exchange_n(&cp_sleeps, 0, __ATOMIC_RELAXED);
    uint64_t pt[4];
    for (int i = 0; i < 4; i++) pt[i] = __atomic_exchange_n(&fw_part[i], 0, __ATOMIC_RELAXED);
    double s = (now - t) / 1e9, dn = n ? (double)n * 1e6 : 1.0;
    rt_log("vk: GPU fence waits a second: %.0f that had to wait, %.2f ms each on average (%.1f ms a second); %.0f ended "
           "while spinning, %.0f slept; completion thread: %.0f polls, %.0f sleeps a second",
           n / s, n ? ns / 1e6 / n : 0.0, ns / 1e6 / s, sp / s, sl / s, po / s, sz / s);
    rt_log("vk: GPU fence waits, ms of a wait: replay busy with earlier items %.2f, recording its submission %.2f, "
           "queued to seen done %.2f, waking %.2f", pt[0] / dn, pt[1] / dn, pt[2] / dn, pt[3] / dn);
}

// The completion thread's wait for want (st_lock not held): the newest value reached (may be below want after 100 ms).
static uint64_t gpu_poll_wait(VkCtx *c, uint64_t want) {
    static uint64_t progress_ns, last_v;
    static int last_ok = 1;   // the previous call reached its value: a stall is counted from this call on
    uint64_t v = 0, t0 = kern_now_ns();
    if (last_ok) progress_ns = t0;
    for (;;) {
        VkResult r = vkGetSemaphoreCounterValue(c->device, c->timeline, &v);
        if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
        if (r != VK_SUCCESS) rt_fatal("vk: vkGetSemaphoreCounterValue failed (%d; device lost?)", (int)r);
        __atomic_fetch_add(&cp_polls, 1, __ATOMIC_RELAXED);
        uint64_t now = kern_now_ns();
        if (v != last_v) last_v = v, progress_ns = now;
        if (v >= want || __atomic_load_n(&stop, __ATOMIC_RELAXED) || now - t0 > 100000000ull) {
            last_ok = v >= want;
            return v;
        }
        if (now - progress_ns > 5000000000ull) {   // no progress for 5 s: RADV's own wait tells a lost device
            VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                      .pSemaphores = &c->timeline, .pValues = &want};
            r = vkWaitSemaphores(c->device, &wi, 100000000ull);
            if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
            if (r != VK_SUCCESS && r != VK_TIMEOUT) rt_fatal("vk: vkWaitSemaphores failed (%d; device lost?)", (int)r);
            progress_ns = kern_now_ns();
            continue;
        }
        if (__atomic_load_n(&fw_waiters, __ATOMIC_RELAXED) > 0 || now - t0 < 100000u) {
            for (int i = 0; i < 32; i++) plat_pause();
            continue;
        }
        __atomic_fetch_add(&cp_sleeps, 1, __ATOMIC_RELAXED);
        plat_wait_ns((uint64_t)gpu_poll_us * 1000u);
    }
}

// MKW_CB_LATE (ours, D-084; PS5 default 1, elsewhere 0): callbacks of functions marked late (vk_completion_mark_late)
// run after the value's waiters are released. The completion thread ran every callback of a value first, then set done
// and woke its waiters, as their side effects are what the game reads after its wait; on the PS5 that took ~1 ms a
// frame (run m1's timeline: reached to released 0.9-1.1 ms), mostly the timestamp reports' GPU-time move (counter_cb,
// ~23 us each: a query read and a host reset). The game reads those reports two frames later (D-082's meter: a ring of
// three) and they hold the submit's CPU time meanwhile (MKW_REPORT_AT_SUBMIT); the others marked late only free.
#define LATE_FNS 8
static void (*late_fn[LATE_FNS])(void *);
static volatile int32_t n_late_fn;
static int cb_late_on = -1;
void vk_completion_mark_late(void (*fn)(void *)) {
    for (int i = 0; i < __atomic_load_n(&n_late_fn, __ATOMIC_ACQUIRE); i++)
        if (late_fn[i] == fn) return;
    static PlatMutex ml = PLAT_MUTEX_INIT;
    plat_mutex_lock(&ml);
    int n = n_late_fn, have = 0;
    for (int i = 0; i < n; i++) have |= late_fn[i] == fn;
    if (!have && n < LATE_FNS) late_fn[n] = fn, __atomic_store_n(&n_late_fn, n + 1, __ATOMIC_RELEASE);
    plat_mutex_unlock(&ml);
}
static int is_late(void (*fn)(void *)) {
    if (cb_late_on < 0) {
        const char *e = cfg_get("MKW_CB_LATE");
#ifdef __PROSPERO__
        cb_late_on = !e || !*e || atoi(e) > 0;
#else
        cb_late_on = e && atoi(e) > 0;
#endif
        if (cb_late_on) rt_log("vk: frees and timestamp moves run after the fence's waiters are released (MKW_CB_LATE)");
    }
    if (!cb_late_on) return 0;
    int n = __atomic_load_n(&n_late_fn, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++)
        if (late_fn[i] == fn) return 1;
    return 0;
}

static void run_cb(const Pending *p) {   // st_lock not held
    if (vk_tl_on() > 0) {
        uint64_t t0 = kern_now_ns();
        p->fn(p->arg);
        cb_note(p->fn, kern_now_ns() - t0);
    } else if (vk_census_on) {
        uint64_t t0 = kern_now_ns();
        p->fn(p->arg);
        VK_CENSUS(VK_CN_CB), VK_CENSUS_ADD(VK_CN_CB_NS, kern_now_ns() - t0);
    } else {
        p->fn(p->arg);
    }
}

#define HANG_NS 5000000000ull   // no frame's submission takes seconds; a load's uploads are many short ones
static void completion_main(void *arg) {
    VkCtx *c = arg;
    vk_replay_prio();
    Pending *late = NULL;   // callbacks run after the release (MKW_CB_LATE)
    int nlate = 0, clate = 0;
    plat_mutex_lock(&st_lock);
    for (;;) {
        while (!stop && done == issued && !(qn && queue[qhead].fence <= done))
            plat_cond_wait(&cv_work, &st_lock);
        if (stop) break;
        uint64_t reached = done;
        if (issued > done) {
            uint64_t want = done + 1;
            plat_mutex_unlock(&st_lock);
            gpu_wait_cfg();
            __atomic_store_n(&comp_gpu_since, (int64_t)kern_now_ns(), __ATOMIC_RELAXED);
            if (gpu_poll_us > 0) {
                reached = gpu_poll_wait(c, want);
            } else {
                VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                          .pSemaphores = &c->timeline, .pValues = &want};
                VkResult r = vkWaitSemaphores(c->device, &wi, 100000000ull);   // 100 ms: stop is checked between waits
                if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
                if (r != VK_SUCCESS && r != VK_TIMEOUT) rt_fatal("vk: vkWaitSemaphores failed (%d; device lost?)", (int)r);
                vkGetSemaphoreCounterValue(c->device, c->timeline, &reached);
            }
            __atomic_store_n(&comp_gpu_since, 0, __ATOMIC_RELAXED);
            // A hang the driver never reports as a lost device (NVIDIA 620.70.06 on Linux, Xid 109 "CTX SWITCH
            // TIMEOUT", six times on 13/11/2026: this wait timed out for ever and the log named nothing; #13, #206):
            // after HANG_NS without the timeline moving, the breadcrumbs say what the GPU had started and not finished.
            static uint64_t stuck_since;   // this thread only
            static int hang_logged;
            if (reached >= want) stuck_since = 0;
            else if (!stuck_since) stuck_since = kern_now_ns();
            else if (!hang_logged && kern_now_ns() - stuck_since >= HANG_NS) {
                rt_log("vk: the GPU has not finished submission %llu in %d s and the driver reports no device loss",
                       (unsigned long long)want, (int)(HANG_NS / 1000000000ull));
                vk_crumbs_report_hang();
                hang_logged = 1;
            }
            plat_mutex_lock(&st_lock);
            if (reached > issued) reached = issued;
            if (reached > done) vk_tl_reached(done, reached, 0);
        }
        while (qn && queue[qhead].fence <= reached) {
            Pending p = queue[qhead++];
            qn--;
            if (is_late(p.fn)) {   // after the release below (MKW_CB_LATE), in order
                if (nlate == clate) {
                    clate = clate ? clate * 2 : 64;
                    if (!(late = realloc(late, sizeof *late * (size_t)clate))) rt_fatal("vk: out of memory (late callbacks)");
                }
                late[nlate++] = p;
                continue;
            }
            plat_mutex_unlock(&st_lock);
            __atomic_store_n(&comp_cb_fn, p.fn, __ATOMIC_RELAXED);
            __atomic_store_n(&comp_cb_since, (int64_t)kern_now_ns(), __ATOMIC_RELAXED);
            run_cb(&p);
            __atomic_store_n(&comp_cb_since, 0, __ATOMIC_RELAXED);
            plat_mutex_lock(&st_lock);
        }
        if (reached > done) {
            // Waiters are released first: freeing what the completed work used is not a side effect the guest sees,
            // and the game's main thread waits on these fences (nvnSyncWait 40% of it in the cup movie, live33).
            uint64_t was = done;
            uint64_t dn = kern_now_ns();
            for (uint64_t v = reached - was > FW_RING ? reached - FW_RING + 1 : was + 1; v <= reached; v++) fw_mark(2, v, dn);
            __atomic_store_n(&done, reached, __ATOMIC_RELEASE);
            plat_cond_broadcast(&cv_done);
            plat_mutex_unlock(&st_lock);
            vk_tl_reached(was, reached, 1);
            if (vk_tl_on() > 0) cb_log(reached - was);
            vk_mem_collect();
            plat_mutex_lock(&st_lock);
        }
        if (nlate) {
            plat_mutex_unlock(&st_lock);
            for (int i = 0; i < nlate; i++) run_cb(&late[i]);
            nlate = 0;
            plat_mutex_lock(&st_lock);
        }
    }
    plat_mutex_unlock(&st_lock);
    return;
}

void vk_sync_start(void) {
    if (__atomic_load_n(&started, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&start_lock);
    if (!started) {
        if (!vk_init()) rt_fatal("vk: no usable Vulkan device (see the vk: lines above; MKW_GPU=null runs without a GPU)");
        vk_census_init();
        VkCtx *c = vk_ctx();
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      .queueFamilyIndex = c->gfx_family};
        if (vkCreateCommandPool(c->device, &pi, NULL, &cmd_pool) != VK_SUCCESS) rt_fatal("vk: submission command pool");
        vk_ts_start(c);
        uint64_t now = 0;
        vkGetSemaphoreCounterValue(c->device, c->timeline, &now);
        if (issued > now) {   // a new device after vk_shutdown: values keep increasing for the front end
            VkSemaphoreSignalInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = c->timeline,
                                        .value = issued};
            if (vkSignalSemaphore(c->device, &si) != VK_SUCCESS) rt_fatal("vk: timeline restart at %llu", (unsigned long long)issued);
            now = issued;
        }
        plat_mutex_lock(&st_lock);
        issued = done = now;
        if (reserved < now) reserved = now;
        stop = 0;
        plat_mutex_unlock(&st_lock);
        if (!part_sem) {
            VkSemaphoreTypeCreateInfo ti = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = part_val};
            VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ti};
            if (vkCreateSemaphore(c->device, &si, NULL, &part_sem) != VK_SUCCESS) rt_fatal("vk: part semaphore");
        }
        vk_mem_note_submit(part_val);
        completion_thread = plat_thread_new(completion_main, c, "vk completion");
        if (!completion_thread) rt_fatal("vk: cannot start the completion thread");
        __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
        vk_astc_mode();   // decides MKW_ASTC and builds the ASTC decoder now, not at the first ASTC upload
    }
    plat_mutex_unlock(&start_lock);
}

// The index of a command buffer the GPU no longer uses, claimed for value `fence`. Called with sub_lock held; may move
// slots[].
static int claim_slot(VkCtx *c, uint64_t fence) {
    // MKW_SLOT_DONE (default 0; PS5 port, vk_exec_par.c chunk_cb): done instead of a query of the driver per claim.
    static int slot_done = -1;
    if (slot_done < 0) {
        slot_done = cfg_get("MKW_SLOT_DONE") && atoi(cfg_get("MKW_SLOT_DONE")) > 0;
        if (slot_done) rt_log("vk: command buffers reused by the completion thread's value, not the driver's (MKW_SLOT_DONE)");
    }
    uint64_t gpu = 0;
    if (slot_done) gpu = __atomic_load_n(&done, __ATOMIC_ACQUIRE);
    else vkGetSemaphoreCounterValue(c->device, c->timeline, &gpu), VK_CENSUS(VK_CN_SEMVAL);
    for (int i = 0; i < nslots; i++)
        if (slots[i].fence <= gpu) {
            slots[i].fence = fence;
            return i;
        }
    CmdSlot *n = realloc(slots, sizeof *n * (size_t)(nslots + 1));
    if (!n) rt_fatal("vk: out of memory (command buffers)");
    slots = n;
    CmdSlot *s = &slots[nslots];
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmd_pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vkAllocateCommandBuffers(c->device, &ai, &s->cb) != VK_SUCCESS) rt_fatal("vk: command buffer allocation");
    s->fence = fence;
    return nslots++;
}

static CmdSlot *take_slot(VkCtx *c, uint64_t fence) {
    cur_slot = claim_slot(c, fence);
    return &slots[cur_slot];
}

// The copies the replay's first accesses to VRAM mirrors queued (vk_memory.c), in a command buffer of their own that is
// submitted right before the part that needs them and timed like a part; VK_NULL_HANDLE when there are none. After the
// part was recorded, sub_lock held; may move slots[].
// First brings the shadow storage up to date with the CPU's writes, which needs no command buffer.
static uint64_t fe_waits, fe_ns;   // sub_lock: MKW_FENCE_EARLY's waits before a shadow copy, since the last log

static VkCommandBuffer prologue(VkCtx *c, uint64_t fence) {
    // MKW_FENCE_EARLY: the game was told a fence was done once recorded and may now rewrite what that GPU work still
    // reads; the copy into shadow storage that would carry those writes waits for it. As wb_wait, under sub_lock: the
    // completion thread does not take it.
    // MKW_FENCE_EARLY_GUARD: 1 this wait before every part (fe1: 7.7 ms each, ~0.6 a frame); 0 none (a measurement:
    // fe3 found 20 copies over bytes a running submission read); unset or 2 the precise one, only the copies that change
    // such bytes wait (vk_mem_race.c race_wait), which also covers the shadow thread's copies.
    static int guard = -1;
    if (guard < 0) guard = cfg_get("MKW_FENCE_EARLY_GUARD") ? atoi(cfg_get("MKW_FENCE_EARLY_GUARD")) : 2;
    uint64_t rel = __atomic_load_n(&mem_early_rel, __ATOMIC_ACQUIRE);
    if (mem_fence_early && guard == 1 && rel > vk_sync_fence_done()) {
        uint64_t t0 = kern_now_ns();
        vk_sync_fence_wait(rel, 2000000000ull);
        fe_waits++, fe_ns += kern_now_ns() - t0;
    }
    vk_mem_shadow_sync(fence);   // shadow storage: the CPU's writes go in before the part is submitted
    if (!vk_mem_mirror_pending()) return VK_NULL_HANDLE;
    int i = claim_slot(c, fence);   // before reading slots: the claim may move it
    VkCommandBuffer cb = slots[i].cb;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    VK_CENSUS(VK_CN_CB_BEGIN);
    if (vk_guard_on()) vk_guard_cb_begin(cb);
    int pair = vk_ts_open(cb);
    vk_mem_mirror_prologue(cb);
    vk_ts_close(cb, pair, fence);
    vkEndCommandBuffer(cb);
    return cb;
}

// MKW_TRACE=perf: where a submission's time goes, summed per log line (every 1200 submissions): waiting for sub_lock
// (another thread's submission), the walk and recording, the uploads, the shadow sync and the queue submit.
// The split's last stretch is told apart: vkQueueSubmit2 itself, claiming the next buffer and beginning it.
enum { SS_LOCK, SS_RECORD, SS_RECORD_CPU, SS_WALK, SS_UPLOAD, SS_PROLOGUE, SS_QUEUE, SS_SPLIT_END, SS_SPLIT_PRO, SS_SPLIT_Q,
       SS_SPLIT_SUBMIT2, SS_SPLIT_CLAIM, SS_SPLIT_BEGIN, SS_N };

// The recording's CPU time on its thread: against its wall time, how long the thread was off the CPU meanwhile.
static uint64_t thread_cpu_ns(void) { return plat_self_cpu_ns(); }
static uint64_t ss_ns[SS_N], ss_subs, ss_t0;   // sub_lock, except ss_ns[SS_LOCK]'s add (atomic)
static uint64_t ss_splits;                      // sub_lock: parts submitted since the last line

static void ss_log(void) {
    static const char *const name[SS_N] = {"waiting for another thread's submission", "recording", "of it on the CPU",
                                           "of it in vk_exec_record", "uploads", "shadow sync and prologue", "queue submit",
                                           "splits: recorder drain and end", "splits: uploads, shadow sync, prologue",
                                           "splits: queue submit and next buffer", "of it vkQueueSubmit2",
                                           "of it claiming the next buffer", "of it beginning it"};
    uint64_t now = kern_now_ns(), span = ss_t0 ? now - ss_t0 : 0;
    ss_t0 = now;
    if (span) {
        char buf[1024];
        int k = 0;
        for (int i = 0; i < SS_N; i++)
            k += snprintf(buf + k, sizeof buf - (size_t)k, "%s%s %.1f", i ? ", " : "", name[i],
                          __atomic_load_n(&ss_ns[i], __ATOMIC_RELAXED) * 1e3 / (double)span);
        rt_log("perf: submit time in ms per s of wall clock over %llu submissions and %llu parts: %s",
               (unsigned long long)ss_subs, (unsigned long long)ss_splits, buf);
        vk_queue_lock();
        if (pend_by_thread || pend_by_other)
            rt_log("perf: parts sent by the submit thread %llu, by others taking the queue lock %llu, vkQueueSubmit2 "
                   "%.1f ms per s (MKW_SUBMIT_THREAD)", (unsigned long long)pend_by_thread,
                   (unsigned long long)pend_by_other, pend_ns * 1e3 / (double)span);
        pend_by_thread = pend_by_other = pend_ns = 0;
        vk_queue_unlock();
        if (plat_lock_report(0, buf, sizeof buf)) rt_log("perf: lock waits since the last line (MKW_LOCK_PROF):%s", buf);
        if (plat_lock_report(1, buf, sizeof buf))
            rt_log("perf: lock holds a thread slept on since the last line (MKW_LOCK_PROF):%s", buf);
    }
    for (int i = 0; i < SS_N; i++) __atomic_store_n(&ss_ns[i], 0, __ATOMIC_RELAXED);
    ss_subs = ss_splits = 0;
}

VkCommandBuffer vk_sync_split(void) { return vk_sync_split_with(NULL, 0); }

VkCommandBuffer vk_sync_split_with(const VkCommandBuffer *extra, int nextra) {
    VkCtx *c = vk_ctx();
    VkCommandBuffer cb = slots[cur_slot].cb;
    int ss = (rt_trace & RT_TRACE_PERF) != 0;
    uint64_t q0 = ss ? kern_now_ns() : 0, q1;
    rec_end();   // every command of the part is in cb
    // From mkw-recomp PR #141 (MIT, adriadam10/mkw-recomp, merged by hand; D-084): the extra command buffers
    // (MKW_REPLAY_PAR's chunks) come from the pools of the threads that recorded them, and those threads ended them:
    // this thread must not record into them or end them, because their thread may already be recording its next chunk
    // from the same pool, and a VkCommandPool is used by one thread at a time (Vulkan's external synchronization).
    // Upstream saw "THREADING ERROR: VkCommandPool is simultaneously used" in vkCmdWriteTimestamp and
    // vkEndCommandBuffer, and AMD's Windows driver crash after ~3 minutes of race. The part's GPU time still spans the
    // chunks after it: its end timestamp goes into a command buffer of this thread's own pool, submitted after them.
    VkCommandBuffer tail = VK_NULL_HANDLE;
    if (nextra && vk_ts_pending()) {
        int ti = claim_slot(c, cur_fence);   // first, on its own: it may move slots (cb was read before)
        tail = slots[ti].cb;
        VkCommandBufferBeginInfo tbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(tail, &tbi);
        VK_CENSUS(VK_CN_CB_BEGIN);
        if (vk_guard_on()) vk_guard_cb_begin(tail);
        vk_ts_end(tail, cur_fence);
        vkEndCommandBuffer(tail);
    } else {
        vk_ts_end(cb, cur_fence);   // with chunks but untimed, this only forgets the part's (unused) pair
    }
    vkEndCommandBuffer(cb);
    if (ss) q1 = kern_now_ns(), ss_ns[SS_SPLIT_END] += q1 - q0, q0 = q1;
    vk_sparse_lock();   // before the queue lock (vk_sparse.c: the lock order)
    int full = !split_on() || vk_sparse_binds_pending();   // MKW_QUEUE_SPLIT: binds are a queue call, the rest is order
    if (full) vk_queue_lock();
    else vk_queue_order_lock();
    vk_sparse_order(cur_fence, 2);   // its sparse binds first: the uploads may copy into the levels they bind
    if (full) vk_queue_unlock();
    else vk_queue_order_unlock();
    vk_sparse_unlock();
    vk_tex_upjobs_wait();   // D-124: first texture uploads queued to the workers, into the batch first
    vk_upload_flush(0);   // the uploads this part asked for precede it in queue order
    VkCommandBuffer pro = prologue(c, cur_fence);
    if (ss) q1 = kern_now_ns(), ss_ns[SS_SPLIT_PRO] += q1 - q0, q0 = q1;
    VkCommandBufferSubmitInfo cbi[3 + VK_SPLIT_EXTRA] = {
        {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = pro},
        {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb}};
    if (nextra > VK_SPLIT_EXTRA) rt_fatal("vk: %d command buffers after a part (at most %d)", nextra, VK_SPLIT_EXTRA);
    for (int i = 0; i < nextra; i++)
        cbi[2 + i] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = extra[i]};
    if (tail) cbi[2 + nextra] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = tail};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                        .commandBufferInfoCount = (pro ? 2u : 1u) + (uint32_t)nextra + (tail ? 1u : 0u),
                        .pCommandBufferInfos = pro ? cbi : cbi + 1};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = part_sem,
                                     .value = part_val + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    wb_wait(cur_fence);
    vk_sparse_lock();   // before the queue lock (vk_sparse.c: the lock order)
    full = !split_on() || vk_sparse_binds_pending();
    if (full) vk_queue_lock();
    else vk_queue_order_lock();
    VkSparseOrder so = vk_sparse_order(cur_fence, 1);   // sparse binds made for it, behind every earlier submission
    vk_sparse_unlock();
    VkSemaphoreSubmitInfo bw = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = so.wsem, .value = so.wait,
                                .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                          os = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = so.ssem, .value = so.signal,
                                .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    if (so.wsem && (so.wait || so.wsem != so.ssem)) si.waitSemaphoreInfoCount = 1, si.pWaitSemaphoreInfos = &bw;
    if (so.ssem) sig[1] = os;
    si.signalSemaphoreInfoCount = so.ssem ? 2 : 1, si.pSignalSemaphoreInfos = sig;
    uint64_t k0 = ss ? kern_now_ns() : 0;
    if (submit_on_cfg()) {
        part_defer(&si, pro ? cbi : cbi + 1, (int)si.commandBufferInfoCount, sig, cur_fence, so.ssem ? so.signal : 0);
    } else {
        uint64_t cn0 = vk_census_on ? kern_now_ns() : 0;
        VkResult r = queue_submit(c->gfx_queue, &si);
        if (cn0) VK_CENSUS(VK_CN_QSUBMIT), VK_CENSUS_ADD(VK_CN_QSUBMIT_NS, kern_now_ns() - cn0);
        part_sent(cur_fence, r);
    }
    if (ss) ss_ns[SS_SPLIT_SUBMIT2] += kern_now_ns() - k0, ss_splits++;
    VK_CENSUS(VK_CN_PART);
    if (full) vk_queue_unlock();
    else vk_queue_order_unlock();
    vk_mem_note_submit(++part_val);   // objects destroyed from here on may be in use by the part just submitted
    if (ss) k0 = kern_now_ns();
    CmdSlot *s = take_slot(c, cur_fence);   // the submitted part keeps its slot until the value is reached
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (ss) q1 = kern_now_ns(), ss_ns[SS_SPLIT_CLAIM] += q1 - k0, k0 = q1;
    vkBeginCommandBuffer(s->cb, &bi);
    VK_CENSUS(VK_CN_CB_BEGIN);
    if (ss) ss_ns[SS_SPLIT_BEGIN] += kern_now_ns() - k0;
    if (vk_guard_on()) vk_guard_cb_begin(s->cb);
    vk_ts_begin(s->cb);
    rec_begin(s->cb);
    if (ss) ss_ns[SS_SPLIT_Q] += kern_now_ns() - q0;
    return s->cb;
}

// Asynchronous replay (vk_backend.c): the value the next queued submission or present will signal. Values are handed
// out in queue order and the replay thread submits them in that order, so each vk_sync_submit gets exactly its value.
uint64_t vk_sync_reserve(void) {
    vk_sync_start();
    plat_mutex_lock(&st_lock);
    if (reserved < issued) reserved = issued;
    uint64_t v = ++reserved;
    plat_mutex_unlock(&st_lock);
    return v;
}

int vk_slow_rec_ms(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = cfg_get("MKW_SLOW_REC_MS");
        v = e && atoi(e) > 0 ? atoi(e) : 0;
        if (v) {
            plat_wait_track = 1;
            rt_log("vk: recordings of %d ms or more are logged with their chunks (MKW_SLOW_REC_MS)", v);
        }
    }
    return v;
}

uint64_t vk_sync_submit(const uint64_t *handles, int n) {
    vk_sync_start();
    VkCtx *c = vk_ctx();
    int ss = (rt_trace & RT_TRACE_PERF) != 0;
    uint64_t q0 = ss ? kern_now_ns() : 0, q1;
    plat_mutex_lock(&sub_lock);
    uint64_t c0 = 0;
    if (ss) q1 = kern_now_ns(), __atomic_fetch_add(&ss_ns[SS_LOCK], q1 - q0, __ATOMIC_RELAXED), q0 = q1, c0 = thread_cpu_ns();
    vk_mem_dirty_submit();   // MKW_TRACE=perf: what a mirror would upload before this submit
    uint64_t fence = __atomic_load_n(&issued, __ATOMIC_ACQUIRE) + 1;
    cur_fence = fence;
    fw_mark(0, fence, kern_now_ns());
    vk_mem_recording(fence);
    CmdSlot *s = take_slot(c, fence);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    uint64_t t0 = perf_begin();
    perf_rec_mark(1);
    int slow_ms = vk_slow_rec_ms();   // MKW_SLOW_REC_MS
    uint64_t sw0 = 0, sc0 = 0, sl0 = 0, sv0 = 0;
    if (slow_ms) sw0 = kern_now_ns(), sc0 = plat_self_cpu_ns(), sl0 = plat_waited_ns[0], sv0 = plat_waited_ns[1], vk_exec_par_slow_reset(),
                 plat_wait_top = (PlatWaitTop){0};
    vkBeginCommandBuffer(s->cb, &bi);
    VK_CENSUS(VK_CN_CB_BEGIN);
    if (vk_guard_on()) vk_guard_cb_begin(s->cb);
    vk_ts_begin(s->cb);
    rec_begin(s->cb);
    int recorded = vk_exec_record(s->cb, handles, n, fence);
    if (ss) ss_ns[SS_WALK] += kern_now_ns() - q0;
    s = &slots[cur_slot];   // the last part (vk_sync_split)
    rec_end();
    if (recorded) vk_ts_end(s->cb, fence);
    else vk_ts_drop();
    vkEndCommandBuffer(s->cb);
    perf_rec_mark(0);
    if (slow_ms && kern_now_ns() - sw0 >= (uint64_t)slow_ms * 1000000u) {
        PlatWaitTop tw = plat_wait_top;
        rt_log("vk: slow recording, fence %llu, %d handles: %.1f ms, replay thread CPU %.1f ms, lock waits %.1f ms "
               "(longest %.1f exe+%#lx@exe+%#lx), condition waits %.1f ms", (unsigned long long)fence, n,
               (kern_now_ns() - sw0) / 1e6, (plat_self_cpu_ns() - sc0) / 1e6, (plat_waited_ns[0] - sl0) / 1e6, tw.ns / 1e6,
               (unsigned long)(tw.lk ? tw.lk - plat_exe_base() : 0), (unsigned long)(tw.ra ? tw.ra - plat_exe_base() : 0),
               (plat_waited_ns[1] - sv0) / 1e6);
        // rt_log cuts a line at ~300 characters: the chunks in pieces, each "slow recording <fence> |..."
        const char *b = vk_exec_par_slow();
        for (size_t at = 0, len = strlen(b); at < len;) {
            size_t take = len - at > 220 ? 220 : len - at;
            while (take < len - at && take > 40 && b[at + take] != '|') take--;   // whole entries where possible
            if (take <= 40) take = len - at > 220 ? 220 : len - at;
            rt_log("vk: slow recording %llu %.*s", (unsigned long long)fence, (int)take, b + at);
            at += take;
        }
    }
    perf_replay(t0);
    if (ss) q1 = kern_now_ns(), ss_ns[SS_RECORD] += q1 - q0, q0 = q1, ss_ns[SS_RECORD_CPU] += thread_cpu_ns() - c0;
    // After the recording: the uploads it asked for (and every earlier one) precede it in queue order, behind the
    // sparse binds it made (the uploads may copy into the levels they bind).
    vk_sparse_lock();   // before the queue lock (vk_sparse.c: the lock order)
    int full = !split_on() || vk_sparse_binds_pending();   // MKW_QUEUE_SPLIT: binds are a queue call, the rest is order
    if (full) vk_queue_lock();
    else vk_queue_order_lock();
    vk_sparse_order(fence, 2);
    if (full) vk_queue_unlock();
    else vk_queue_order_unlock();
    vk_sparse_unlock();
    vk_tex_upjobs_wait();   // D-124
    vk_upload_flush(0);
    if (ss) q1 = kern_now_ns(), ss_ns[SS_UPLOAD] += q1 - q0, q0 = q1;
    VkCommandBuffer pro = prologue(c, fence);
    if (ss) q1 = kern_now_ns(), ss_ns[SS_PROLOGUE] += q1 - q0, q0 = q1;
    s = &slots[cur_slot];
    VkCommandBufferSubmitInfo cbi[2] = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = pro},
                                        {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->cb}};
    VkSemaphoreSubmitInfo sig[3] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = c->timeline,
                                     .value = fence, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = part_sem,
                                     .value = part_val + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                        .commandBufferInfoCount = (pro ? 1u : 0u) + (recorded ? 1u : 0u),
                        .pCommandBufferInfos = pro ? cbi : cbi + 1, .signalSemaphoreInfoCount = 3,
                        .pSignalSemaphoreInfos = sig};
    wb_wait(fence);
    vk_sparse_lock();   // before the queue lock (vk_sparse.c: the lock order)
    int split = split_on();
    full = !split || vk_sparse_binds_pending();
    if (full) vk_queue_lock();
    else vk_queue_order_lock();
    VkSparseOrder so = vk_sparse_order(fence, 1);   // sparse binds made for it, behind every earlier submission
    vk_sparse_unlock();
    VkSemaphoreSubmitInfo bw = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = so.wsem, .value = so.wait,
                                .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    sig[2] = (VkSemaphoreSubmitInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = so.ssem,
                                     .value = so.signal, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    if (!so.ssem) si.signalSemaphoreInfoCount = 2;
    if (so.wsem && (so.wait || so.wsem != so.ssem)) si.waitSemaphoreInfoCount = 1, si.pWaitSemaphoreInfos = &bw;
    if (split) {   // MKW_QUEUE_SPLIT: the last part goes through the ring too; the submit thread sends it
        part_defer(&si, pro ? cbi : cbi + 1, (int)si.commandBufferInfoCount, sig, fence, so.ssem ? so.signal : 0);
        if (full) vk_queue_unlock();
        else vk_queue_order_unlock();
    } else {
        uint64_t cn0 = vk_census_on ? kern_now_ns() : 0;
        VkResult r = queue_submit(c->gfx_queue, &si);
        if (cn0) VK_CENSUS(VK_CN_QSUBMIT), VK_CENSUS_ADD(VK_CN_QSUBMIT_NS, kern_now_ns() - cn0);
        vk_queue_unlock();
        fw_mark(1, fence, kern_now_ns());
        vk_tl_queue_submit(fence);
        __atomic_store_n(&queued, fence, __ATOMIC_RELEASE);
        if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
        if (r != VK_SUCCESS) rt_fatal("vk: vkQueueSubmit2 of value %llu failed (%d)", (unsigned long long)fence, (int)r);
    }
    s->fence = recorded ? fence : 0;
    vk_mem_note_submit(++part_val);
    vk_mem_recording(0);
    plat_mutex_lock(&st_lock);
    issued_part = part_val;
    __atomic_store_n(&issued, fence, __ATOMIC_RELEASE);
    plat_cond_broadcast(&cv_work);
    plat_mutex_unlock(&st_lock);
    static unsigned subs;
    if (++subs % 4096 == 0) {
        rec_stats_log();
        if (wb_waits || wb_skips)
            rt_log("vk: %llu parts waited %.1f ms in all for an earlier write-back, %llu found it done (MKW_WB_ORDER)",
                   (unsigned long long)wb_waits, (double)wb_ns / 1e6, (unsigned long long)wb_skips);
        wb_waits = wb_skips = wb_ns = 0;
        if (mem_fence_early)
            rt_log("vk: %llu parts waited %.1f ms in all for the GPU of a fence released early before their shadow copy "
                   "(MKW_FENCE_EARLY)", (unsigned long long)fe_waits, (double)fe_ns / 1e6);
        fe_waits = fe_ns = 0;
    }
    if (ss) {
        ss_ns[SS_QUEUE] += kern_now_ns() - q0;
        if (++ss_subs >= 1200) ss_log();
    }
    plat_mutex_unlock(&sub_lock);
    return fence;
}

static _Thread_local VkCompletionList *defer_to;

void vk_completion_defer(VkCompletionList *l) { defer_to = l; }

void vk_completion_add(uint64_t fence, void (*fn)(void *), void *arg) {
    if (defer_to) {
        VkCompletionList *l = defer_to;
        if (l->n == l->cap) {
            l->cap = l->cap ? l->cap * 2 : 64;
            if (!(l->e = realloc(l->e, sizeof *l->e * (size_t)l->cap))) rt_fatal("vk: out of memory (completion list)");
        }
        l->e[l->n++] = (VkCompletionEnt){fence, fn, arg};
        return;
    }
    plat_mutex_lock(&st_lock);
    if (qhead + qn == qcap) {
        if (qhead) {
            memmove(queue, queue + qhead, sizeof *queue * (size_t)qn);
            qhead = 0;
        } else {
            int cap = qcap ? qcap * 2 : 256;
            Pending *q = realloc(queue, sizeof *q * (size_t)cap);
            if (!q) rt_fatal("vk: out of memory (completion queue)");
            queue = q, qcap = cap;
        }
    }
    queue[qhead + qn++] = (Pending){fence, fn, arg};
    // The completion thread sleeps only while nothing is issued beyond done: a callback for a later value (the replay's,
    // for the submission it records: counter reports, freed resources) becomes due through the submit, which wakes it.
    if (fence <= done) plat_cond_broadcast(&cv_work);
    plat_mutex_unlock(&st_lock);
}

static int fence_wait_impl(uint64_t value, uint64_t timeout_ns);

int vk_sync_fence_wait(uint64_t value, uint64_t timeout_ns) {
    uint64_t p0 = perf_begin();
    int64_t w0 = vk_tl_on() > 0 && vk_sync_fence_done() < value ? (int64_t)plat_now_ns() : 0;
    int ok = fence_wait_impl(value, timeout_ns);
    if (w0) vk_tl_wait(value, w0, (int64_t)plat_now_ns());
    perf_end(PERF_FENCE, p0);
    perf_gpu_wait(p0);
    return ok;
}

// A wait that reached its limit (100 ms or more): where the value is (reserved by the replay, handed to the queue,
// reached by the GPU, released to waiters) and what the submission side was doing, to tell a GPU that has not finished
// from a submission held up (by the driver, a callback or the replay). The first 20, then one in 50.
static void stall_log(uint64_t value, uint64_t waited_ns, uint64_t res, uint64_t iss, uint64_t dn) {
    static unsigned n;
    unsigned k = __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED);
    if (k > 20 && k % 50) return;
    VkCtx *c = vk_ctx();
    uint64_t gpu = 0;
    vkGetSemaphoreCounterValue(c->device, c->timeline, &gpu);
    int64_t now = (int64_t)kern_now_ns();
    int64_t qs = __atomic_load_n(&qsub_since, __ATOMIC_RELAXED), gs = __atomic_load_n(&comp_gpu_since, __ATOMIC_RELAXED);
    int64_t cs = __atomic_load_n(&comp_cb_since, __ATOMIC_RELAXED);
    void (*fn)(void *) = __atomic_load_n(&comp_cb_fn, __ATOMIC_RELAXED);
    unsigned inflight;
    int building;
    vk_pipeline_async_busy(&inflight, &building);
    char sub[48] = "idle", comp[96] = "idle";
    if (qs) snprintf(sub, sizeof sub, "in vkQueueSubmit2 for %.1f ms", (double)(now - qs) / 1e6);
    if (cs)
        snprintf(comp, sizeof comp, "in the callback build/mkw+%#llx for %.1f ms",
                 (unsigned long long)((uintptr_t)fn - plat_exe_base()), (double)(now - cs) / 1e6);
    else if (gs)
        snprintf(comp, sizeof comp, "waiting for the GPU for %.1f ms", (double)(now - gs) / 1e6);
    rt_log("vk: fence wait %u for %llu gave up after %.1f ms: reserved %llu issued %llu queued %llu gpu %llu done %llu, "
           "parts waiting %d; submit %s; completion thread %s; pipelines %u queued or building, %d workers busy", k,
           (unsigned long long)value, (double)waited_ns / 1e6, (unsigned long long)res, (unsigned long long)iss,
           (unsigned long long)vk_sync_fence_queued(), (unsigned long long)gpu, (unsigned long long)dn,
           (int)PEND_N(), sub, comp, inflight, building);
}

static int fence_wait_impl(uint64_t value, uint64_t timeout_ns) {
    vk_sync_start();
    plat_mutex_lock(&st_lock);
    int ok;
    uint64_t stall_ns = 0, res = 0, iss = 0, dn = 0;   // for stall_log (ours: waited is taken below)
    if (value > issued && value > reserved) {
        ok = 0;   // never submitted nor queued: never reached (as in the null back end)
    } else {
        uint64_t t0 = kern_now_ns();
        gpu_wait_cfg();
        int waited = done < value;
        if (waited) {
            __atomic_fetch_add(&fw_waiters, 1, __ATOMIC_SEQ_CST);
            if (gpu_spin_us && timeout_ns) {   // spin on done first: the completion thread polls while we wait
                uint64_t lim = (uint64_t)gpu_spin_us * 1000u;
                if (lim > timeout_ns) lim = timeout_ns;
                plat_mutex_unlock(&st_lock);
                while (__atomic_load_n(&done, __ATOMIC_ACQUIRE) < value && kern_now_ns() - t0 < lim)
                    for (int i = 0; i < 16; i++) plat_pause();
                plat_mutex_lock(&st_lock);
            }
            __atomic_fetch_add(done >= value ? &fw_spun : &fw_slept, 1, __ATOMIC_RELAXED);
        }
        while (done < value) {
            if (timeout_ns < (1ull << 62)) {
                uint64_t el = kern_now_ns() - t0;
                if (el >= timeout_ns) break;
                plat_cond_wait_ns(&cv_done, &st_lock, timeout_ns - el);
            } else {
                plat_cond_wait(&cv_done, &st_lock);
            }
        }
        ok = done >= value;
        if (waited) {
            __atomic_fetch_sub(&fw_waiters, 1, __ATOMIC_SEQ_CST);
            uint64_t t1 = kern_now_ns();
            __atomic_fetch_add(&fw_n, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&fw_ns, t1 - t0, __ATOMIC_RELAXED);
            uint64_t rs = fw_when(0, value, t0, t1), is = fw_when(1, value, rs, t1), dd = fw_when(2, value, is, t1);
            __atomic_fetch_add(&fw_part[0], rs - t0, __ATOMIC_RELAXED);
            __atomic_fetch_add(&fw_part[1], is - rs, __ATOMIC_RELAXED);
            __atomic_fetch_add(&fw_part[2], dd - is, __ATOMIC_RELAXED);
            __atomic_fetch_add(&fw_part[3], t1 - dd, __ATOMIC_RELAXED);
            VK_CENSUS(VK_CN_FWAIT), VK_CENSUS_ADD(VK_CN_FWAIT_NS, t1 - t0);
        }
        if (!ok) stall_ns = kern_now_ns() - t0, res = reserved, iss = issued, dn = done;
    }
    plat_mutex_unlock(&st_lock);
    gpu_wait_log();
    if (!ok && stall_ns >= 100000000ull) stall_log(value, stall_ns, res, iss, dn);
    return ok;
}

uint64_t vk_sync_fence_done(void) { return __atomic_load_n(&done, __ATOMIC_ACQUIRE); }

uint64_t vk_sync_fence_queued(void) { return __atomic_load_n(&queued, __ATOMIC_ACQUIRE); }

uint64_t vk_sync_issued(void) { return __atomic_load_n(&issued, __ATOMIC_ACQUIRE); }

// MKW_FENCE_EARLY: value is recorded and its last part handed to the queue (issued moves under st_lock and broadcasts
// cv_work). A value the replay will never record (beyond what was handed out) is never reached.
int vk_sync_issued_wait(uint64_t value, uint64_t timeout_ns) {
    vk_sync_start();
    plat_mutex_lock(&st_lock);
    uint64_t t0 = kern_now_ns();
    while (issued < value && value <= reserved) {
        uint64_t el = kern_now_ns() - t0;
        if (el >= timeout_ns) break;
        plat_cond_wait_ns(&cv_work, &st_lock, timeout_ns - el);
    }
    int ok = issued >= value;
    plat_mutex_unlock(&st_lock);
    return ok;
}

uint64_t vk_sync_part_next(void) { return __atomic_load_n(&part_val, __ATOMIC_ACQUIRE) + 1; }

uint64_t vk_sync_issued_pair(uint64_t *part) {
    plat_mutex_lock(&st_lock);
    uint64_t f = issued;
    *part = issued_part;
    plat_mutex_unlock(&st_lock);
    return f;
}

uint64_t vk_sync_part_done(void) {
    VkCtx *c = vk_ctx();
    uint64_t v = 0;
    if (c && part_sem) vkGetSemaphoreCounterValue(c->device, part_sem, &v), VK_CENSUS(VK_CN_SEMVAL);
    return v;
}

void vk_sync_part_wait(uint64_t value) {
    VkCtx *c = vk_ctx();
    if (!c || !part_sem) return;
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                              .pSemaphores = &part_sem, .pValues = &value};
    if (vkWaitSemaphores(c->device, &wi, UINT64_MAX) != VK_SUCCESS) rt_fatal("vk: wait for part %llu failed", (unsigned long long)value);
}

void vk_sync_finish(void) {
    vk_sync_start();
    vk_sync_fence_wait(__atomic_load_n(&issued, __ATOMIC_ACQUIRE), UINT64_MAX);
    vk_upload_flush(1);
}

void vk_sync_shutdown(void) {
    plat_mutex_lock(&start_lock);
    if (started) {
        vk_sync_finish();
        plat_mutex_lock(&st_lock);
        stop = 1;
        plat_cond_broadcast(&cv_work);
        plat_mutex_unlock(&st_lock);
        plat_thread_join(completion_thread);
        completion_thread = NULL;
        plat_mutex_lock(&st_lock);
        qhead = qn = 0;   // callbacks of values never submitted
        plat_mutex_unlock(&st_lock);
        plat_mutex_lock(&sub_lock);
        VkCtx *c = vk_ctx();
        if (c && cmd_pool) vkDestroyCommandPool(c->device, cmd_pool, NULL);
        vk_ts_shutdown(c);
        if (c && part_sem) vkDestroySemaphore(c->device, part_sem, NULL);
        part_sem = VK_NULL_HANDLE;
        cmd_pool = VK_NULL_HANDLE;
        free(slots);
        slots = NULL;
        nslots = 0;
        plat_mutex_unlock(&sub_lock);
        __atomic_store_n(&started, 0, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&start_lock);
}
