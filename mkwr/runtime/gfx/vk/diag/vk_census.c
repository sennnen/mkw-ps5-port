// MKW_REPLAY_CENSUS=1 (a measurement, default 0; ours, PS5 port, D-083): what the replay asks of Vulkan and of the
// PS5's RADV, per frame on average, a line every 5 s. Every vkCmd* the runtime makes goes through the recorder's rc_*
// and rec_* wrappers (vk_rec.h), which count the call on the calling thread (the replay thread, MKW_REPLAY_PAR's chunk
// threads, the present thread, uploads); the queue submits, the command buffers begun, the driver's timeline queries
// outside the completion thread and the fence waits are counted where vk_sync.c makes them. Counters are per thread
// (no shared cache line in the hot path) and summed at the line. With the PS5's RADV the line adds where its submits
// went (radv_ps5_submit_times: cache flush of the words, sceAgcDriverSubmitDcb, the kick thread's suspend points).
// Off: one load and branch per call.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "vk.h"
#include "platform/platform.h"

int vk_census_on;

#define CN_THREADS 64
static uint64_t *cn_tab[CN_THREADS];
static volatile int32_t cn_nthreads;
static _Thread_local uint64_t *cn_mine;
static uint64_t cn_prev[VK_CN_N];
static uint64_t cn_t0, cn_frames;

void vk_census_init(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *e = cfg_get("MKW_REPLAY_CENSUS");
    vk_census_on = e && atoi(e) > 0;
    if (vk_census_on) rt_log("vk: replay census on: Vulkan calls, submits and waits per frame every 5 s (MKW_REPLAY_CENSUS)");
}

uint64_t *vk_census_tl(void) {
    if (cn_mine) return cn_mine;
    uint64_t *a = calloc(VK_CN_N, sizeof *a);
    if (!a) rt_fatal("vk: out of memory (census)");
    int i = __atomic_fetch_add(&cn_nthreads, 1, __ATOMIC_ACQ_REL);
    if (i < CN_THREADS) __atomic_store_n(&cn_tab[i], a, __ATOMIC_RELEASE);
    // (a 65th thread counts into an array nobody reads: the census then undercounts, which the line does not hide)
    return cn_mine = a;
}

// The names of the vkCmd* keys follow vk_rec_int.h's R_ enum (rec_op_name); the rest are ours.
const char *rec_op_name(uint32_t op);
void vk_exec_par_census(double nf);   // vk_exec_par.c
static const char *cn_name(int k) {
    switch (k) {
    case VK_CN_QSUBMIT: return "vkQueueSubmit2";
    case VK_CN_CB_BEGIN: return "command buffers begun";
    case VK_CN_SEMVAL: return "timeline queries";
    case VK_CN_PART: return "parts sent";
    case VK_CN_FWAIT: return "fence waits that waited";
    default: return k < VK_CN_CMDS ? rec_op_name((uint32_t)k) : "?";
    }
}

#ifdef __PROSPERO__
void radv_ps5_submit_times(uint64_t times[3]) __attribute__((weak));
#endif

static void cn_sum(uint64_t sum[VK_CN_N]) {
    memset(sum, 0, sizeof(uint64_t) * VK_CN_N);
    int nt = __atomic_load_n(&cn_nthreads, __ATOMIC_ACQUIRE);
    for (int t = 0; t < nt && t < CN_THREADS; t++) {
        const uint64_t *a = __atomic_load_n(&cn_tab[t], __ATOMIC_ACQUIRE);
        if (!a) continue;
        for (int k = 0; k < VK_CN_N; k++) sum[k] += __atomic_load_n(&a[k], __ATOMIC_RELAXED);
    }
}

// The replay thread at each present.
void vk_census_frame(void) {
    if (!vk_census_on) return;
    cn_frames++;
    uint64_t now = kern_now_ns();
    if (!cn_t0) {   // the window starts here: what came before (boot, loading) is left out
        cn_t0 = now;
        cn_frames = 0;
        cn_sum(cn_prev);
#ifdef __PROSPERO__
        uint64_t t[3];
        if (radv_ps5_submit_times) radv_ps5_submit_times(t);
#endif
        return;
    }
    if (now - cn_t0 < 5000000000ull || !cn_frames) return;
    uint64_t sum[VK_CN_N];
    cn_sum(sum);
    uint64_t d[VK_CN_N];
    for (int k = 0; k < VK_CN_N; k++) d[k] = sum[k] - cn_prev[k], cn_prev[k] = sum[k];
    double nf = (double)cn_frames, s = (now - cn_t0) / 1e9;
    // the vkCmd* calls, most first
    int ord[VK_CN_CMDS], n = 0;
    uint64_t all = 0;
    for (int k = 1; k < VK_CN_CMDS; k++)
        if (d[k]) ord[n++] = k, all += d[k];
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && d[ord[j]] > d[ord[j - 1]]; j--) { int x = ord[j]; ord[j] = ord[j - 1], ord[j - 1] = x; }
    // klog cuts lines at 300 characters: eight calls a line
    rt_log("vk: census per frame over %.0f frames (%.1f fps): vkCmd* %.0f", nf, nf / s, all / nf);
    for (int i = 0; i < n && i < 48; i += 8) {
        char buf[300];
        int o = 0;
        for (int j = i; j < n && j < i + 8; j++)
            o += snprintf(buf + o, sizeof buf - (size_t)o, "%s %s %.1f", j > i ? "," : "", cn_name(ord[j]), d[ord[j]] / nf);
        rt_log("vk: census cmds:%s", buf);
    }
    char drv[300] = "";
#ifdef __PROSPERO__
    if (radv_ps5_submit_times) {
        uint64_t t[3];
        radv_ps5_submit_times(t);
        snprintf(drv, sizeof drv, ": RADV per frame (its own 10 s line resets the same sums): word flush %.3f ms, sceAgcDriverSubmitDcb %.3f ms, kick thread's "
                 "suspend points %.3f ms", t[0] / 1e6 / nf, t[1] / 1e6 / nf, t[2] / 1e6 / nf);
    }
#endif
    rt_log("vk: census per frame: %s %.1f (%.3f ms in the call), %s %.1f, %s %.1f, %s %.1f, %s %.1f (%.3f ms)",
           cn_name(VK_CN_QSUBMIT), d[VK_CN_QSUBMIT] / nf, d[VK_CN_QSUBMIT_NS] / 1e6 / nf, cn_name(VK_CN_PART),
           d[VK_CN_PART] / nf, cn_name(VK_CN_CB_BEGIN), d[VK_CN_CB_BEGIN] / nf, cn_name(VK_CN_SEMVAL),
           d[VK_CN_SEMVAL] / nf, cn_name(VK_CN_FWAIT), d[VK_CN_FWAIT] / nf, d[VK_CN_FWAIT_NS] / 1e6 / nf);
    if (*drv) rt_log("vk: census%s", drv);
    rt_log("vk: census per frame: completion callbacks %.1f (%.3f ms, before the waiters are released); timestamp query "
           "reads %.1f (%.3f ms in vkGetQueryPoolResults, %.3f ms in vkResetQueryPool)", d[VK_CN_CB] / nf,
           d[VK_CN_CB_NS] / 1e6 / nf, d[VK_CN_QRES] / nf, d[VK_CN_QRES_NS] / 1e6 / nf, d[VK_CN_QRESET_NS] / 1e6 / nf);
    vk_exec_par_census(nf);
    cn_t0 = now, cn_frames = 0;
}
