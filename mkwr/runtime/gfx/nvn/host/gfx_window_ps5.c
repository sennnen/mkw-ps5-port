// The PS5 back end of the window (gfx_wsys.h): no window, the TV itself, through VK_KHR_display on the console's
// video output (RADV linked into the title), as the earlier PS5 runtime presented (D-047). The display's first mode
// is taken (the console's output resolution and rate); the game renders at its own size and gfx_present.c scales.
// Focus never changes, nothing minimises, and the settings of size and fullscreen have nothing to change. Ours
// (D-054).
//
// MKW_PS5_REFRESH=60 (default) | 120 | vrr | first: which of the display's modes to take. RADV's VideoOut swapchain
// (PS5_Mesa wsi_common_videoout.c, 47e9eb61ee7) lists a 119.88 Hz mode before each 59.94 Hz one only when the title's
// /app0/sce_sys/param.json has attribute3 bit 0x40, sceVideoOutIsOutputSupported(15) answers > 0, the configure of
// mode 15 returns 0 and the vblank then measures <= 12.5 ms; it configures the output when the modes are first listed,
// so with such a mode listed the output IS at 119.88 Hz whichever mode is taken. 60 takes the mode nearest 60 Hz,
// 120 and vrr the fastest, first the first listed. vrr also makes the present pace by the game's content clock
// (game.c frame_step_pace_content, docs/OUTPUT_MODES.md). MKW_PS5_FLIP_RATE=0|1|2 (sceVideoOutSetFlipRate: a flip
// shows for at least rate + 1 vblanks): default 1 on a 119.88 Hz output (a frame of the game's 60 Hz steps never shows
// for one 8.3 ms vblank), 0 otherwise and under vrr. Ours (D-089).
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cfg.h"
#include "gfx.h"
#include "gfx_wsys.h"
#include "host.h"
#include "vk.h"
#include "platform/platform.h"

static VkDisplayModeKHR g_mode;
static VkExtent2D g_extent;
static double g_hz;
static int g_open;
static double g_out_hz;          // the output's refresh: 119.88 when RADV listed that mode (it configured it), else 59.94
static int g_flip_rate = -1;     // the sceVideoOutSetFlipRate rate asked for, -1 none
static char g_out_note[96];      // for the present thread's minute line (vk_backend.c)
static int g_vrr;                // MKW_PS5_REFRESH=vrr

// PS5_Mesa wsi_common_videoout.c (aa44fa40bc5, in our 0f86253f674): weak, so an archive without it links and says so
int wsi_videoout_set_flip_rate(int rate) __attribute__((weak));

void gfx_window_apply_settings(void) {}
void gfx_window_request_close(void) { gfx_window_closed(); }

// The display's mode, from the first physical device (there is one GPU).
// Why RADV listed no 119.88 Hz mode (its own reasons go to stderr, which the log does not get): the attribute3 its WSI
// reads from /app0/sce_sys/param.json, and VideoOut's answer for mode 15 on RADV's handle (read-only: nothing is
// configured here).
int sceVideoOutIsOutputSupported(int32_t handle, uint32_t mode, const void *a, const void *b, const void *c);
int sceVideoOutConfigureOutput(int32_t handle, uint32_t mode, const void *a, const void *b, const void *c);
int sceVideoOutGetVblankStatus(int32_t handle, void *status);
#ifdef MKW_RADV_VIDEOOUT_HANDLE
int wsi_videoout_handle(void);
#endif
static void why_no_120(void) {
    char buf[4096];
    long a3 = -1;
    FILE *f = fopen("/app0/sce_sys/param.json", "rb");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    const char *at = n ? strstr(buf, "\"attribute3\"") : NULL;
    if (at && (at = strchr(at, ':'))) a3 = strtol(at + 1, NULL, 0);
    int h = -1, sup = -999;
#ifdef MKW_RADV_VIDEOOUT_HANDLE
    h = wsi_videoout_handle();
    if (h >= 0) sup = sceVideoOutIsOutputSupported(h, 15, NULL, NULL, NULL);
#endif
#ifdef MKW_RADV_VIDEOOUT_HANDLE
    // MKW_PS5_120_TRY=1: what RADV does, done here to see its answers: configure mode 15, count vblanks over 300 ms,
    // restore mode 1 (RADV restores it too when the rate stays at 60)
    if (sup > 0 && cfg_get("MKW_PS5_120_TRY") && atoi(cfg_get("MKW_PS5_120_TRY")) > 0) {
        uint64_t st[64] = {0}, st2[64] = {0};
        int cfg = sceVideoOutConfigureOutput(h, 15, NULL, NULL, NULL);
        char rates[512];
        int at = 0, r1 = 0, r2 = 0;
        uint64_t tc = plat_now_ns();
        for (int i = 0; i < 12; i++) {   // 12 windows of 250 ms: the rate as the TV settles
            r1 = sceVideoOutGetVblankStatus(h, st);
            uint64_t t0 = plat_now_ns();
            plat_sleep_ns(250000000ull);
            r2 = sceVideoOutGetVblankStatus(h, st2);
            double hz = (double)(st2[0] - st[0]) * 1e9 / (double)(plat_now_ns() - t0);
            at += snprintf(rates + at, sizeof rates - at, " %.0f@%.2fs", hz, (t0 - tc) / 1e9);
        }
        int back = sceVideoOutConfigureOutput(h, 1, NULL, NULL, NULL);
        rt_log("gfx: 120 Hz try: configure mode 15 returned %d; vblank rate after it (Hz@s):%s (status %d %d); mode 1 "
               "restored (%d)", cfg, rates, r1, r2, back);
    }
#endif
    rt_log("gfx: 120 Hz check: /app0/sce_sys/param.json %s, attribute3 0x%lx (the WSI needs 0x40); VideoOut handle %d "
           "says mode 15 (119.88 Hz) %s (%d)", f ? "read" : "not readable", a3, h,
           sup > 0 ? "supported: RADV's configure or its vblank timing refused it" : sup == 0 ?
           "not supported on the console's present output (Settings: 120 Hz Output, the TV's port and mode)" :
           "not asked", sup);
}

// MKW_PS5_WSI_STDERR=<file>: RADV's stderr into that file while the display is opened, its wsi/ lines then copied into
// the log (the 120 Hz decision's own reasons)
static void wsi_stderr_log(const char *path) {
    fflush(stderr);
    rt_log("gfx: reading RADV's stderr back");
    FILE *f = fopen(path, "rb");
    if (!f) { rt_log("gfx: MKW_PS5_WSI_STDERR: %s not readable", path); return; }
    char line[512];
    int n = 0;
    while (fgets(line, sizeof line, f) && n < 40) {
        line[strcspn(line, "\n")] = 0;
        if (*line) rt_log("gfx: RADV said: %s", line), n++;
    }
    fclose(f);
    if (!n) rt_log("gfx: RADV said nothing on stderr while the display was opened");
}

// D-126: with a 119.88 Hz output, VRR or not. RADV has configured the output and nothing has flipped yet: a VRR display
// then idles at the bottom of its range (48 Hz measured on the user's TV), a fixed one runs at 119.88. 300 ms of the
// vblank count on RADV's handle; under 90 Hz is VRR. No handle (a RADV without wsi_videoout_handle): not VRR.
static int idle_rate_says_vrr(void) {
#ifdef MKW_RADV_VIDEOOUT_HANDLE
    int h = wsi_videoout_handle();
    uint64_t a[64] = {0}, b[64] = {0};
    if (h < 0 || sceVideoOutGetVblankStatus(h, a) != 0) return 0;
    uint64_t t0 = plat_now_ns();
    plat_sleep_ns(300000000ull);
    if (sceVideoOutGetVblankStatus(h, b) != 0) return 0;
    double hz = (double)(b[0] - a[0]) * 1e9 / (double)(plat_now_ns() - t0);
    int vrr = hz > 30 && hz < 90;
    rt_log("gfx: before the first flip the output refreshes at %.1f Hz: %s (MKW_PS5_REFRESH=auto)", hz,
           vrr ? "VRR (it idles at the bottom of its range)" : "fixed 119.88 Hz");
    return vrr;
#else
    return 0;
#endif
}

static int display_mode(VkInstance inst, VkPhysicalDevice *pd_out) {
    const char *wsi_err = cfg_get("MKW_PS5_WSI_STDERR");
    if (wsi_err && *wsi_err) {   // fd 2 onto the file (freopen hung the payload libc)
        rt_log("gfx: RADV's stderr to %s while the display is opened (MKW_PS5_WSI_STDERR)", wsi_err);
        int fd = open(wsi_err, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || dup2(fd, 2) < 0) { rt_log("gfx: MKW_PS5_WSI_STDERR: cannot open %s", wsi_err); wsi_err = NULL; }
        if (fd > 2) close(fd);
    }
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) return 0;
    uint32_t nd = 1;
    VkDisplayPropertiesKHR disp;
    if (vkGetPhysicalDeviceDisplayPropertiesKHR(pd, &nd, &disp) < 0 || !nd) {
        rt_log("gfx: no display");
        return 0;
    }
    VkDisplayModePropertiesKHR modes[16];
    uint32_t nm = 16;
    vkGetDisplayModePropertiesKHR(pd, disp.display, &nm, modes);
    if (wsi_err && *wsi_err) wsi_stderr_log(wsi_err);
    if (!nm) {
        rt_log("gfx: the display has no modes");
        return 0;
    }
    for (uint32_t i = 0; i < nm; i++)
        rt_log("gfx: display mode %u: %ux%u at %.2f Hz", i, modes[i].parameters.visibleRegion.width,
               modes[i].parameters.visibleRegion.height, modes[i].parameters.refreshRate / 1000.0);
    const char *want = cfg_get("MKW_PS5_REFRESH");
    if (!want || !*want) want = "auto";
    uint32_t pick = 0, fast = 0;
    for (uint32_t i = 1; i < nm; i++)
        if (modes[i].parameters.refreshRate > modes[fast].parameters.refreshRate) fast = i;
    if (!strcmp(want, "auto"))   // D-126: what the output turned out to be, measured
        want = modes[fast].parameters.refreshRate < 100000 ? "60" : idle_rate_says_vrr() ? "vrr" : "120";
    int vrr = !strcmp(want, "vrr");
    g_vrr = vrr;
    if (!strcmp(want, "60")) {
        for (uint32_t i = 1; i < nm; i++) {
            long d = labs((long)modes[i].parameters.refreshRate - 60000), b = labs((long)modes[pick].parameters.refreshRate - 60000);
            if (d < b) pick = i;
        }
    } else if (!strcmp(want, "120") || vrr) {
        pick = fast;
    } else if (strcmp(want, "first"))
        rt_log("gfx: MKW_PS5_REFRESH must be 60, 120, vrr or first, not '%s': the first mode is taken", want);
    g_mode = modes[pick].displayMode;
    g_extent = modes[pick].parameters.visibleRegion;
    g_hz = modes[pick].parameters.refreshRate / 1000.0;
    g_out_hz = modes[fast].parameters.refreshRate / 1000.0;
    int high = g_out_hz > 100;
    rt_log("gfx: display mode %u taken (MKW_PS5_REFRESH=%s)", pick, want);
    rt_log("gfx: display %s %ux%u, using %ux%u at %.2f Hz", disp.displayName ? disp.displayName : "?",
           disp.physicalResolution.width, disp.physicalResolution.height, g_extent.width, g_extent.height, g_hz);
    // The output's rate and how frames are paced on it: one line that says which of docs/OUTPUT_MODES.md's cases ran.
    // D-126: VRR too is paced by the 60 Hz grid: content pacing held the game at 30 fps on a VRR TV (vr1: a two-step
    // frame held 33 ms made the next late, so it took two steps again); MKW_PRESENT_PACE=content still turns it on
    int content = frame_step_pace_content(0);
    const char *fr = cfg_get("MKW_PS5_FLIP_RATE");
    g_flip_rate = fr && *fr ? atoi(fr) : high && !vrr ? 1 : 0;
    if (g_flip_rate < 0 || g_flip_rate > 2) g_flip_rate = 0;
    if (high)
        rt_log("gfx: output 119.88 Hz (RADV took VideoOut mode 15: param.json attribute3 0x40 and the TV takes 120 Hz)%s",
               g_hz < 100 ? "; the 59.94 Hz mode taken still flips on the 119.88 Hz output" : "");
    else {
        rt_log("gfx: output 59.94 Hz (no 119.88 Hz mode listed: param.json attribute3 without 0x40, or the console's "
               "output or the TV does not take 120 Hz)%s", !strcmp(want, "120") || vrr ? ": MKW_PS5_REFRESH="
               "120/vrr cannot take one" : "");
        if (!strcmp(want, "120") || vrr) why_no_120();
    }
    rt_log("gfx: output mode %s: %.2f Hz output, flip rate %d (each frame shown >= %d vblanks = %.1f ms), present paced "
           "by %s", vrr ? "VRR" : high ? "120 Hz FIFO" : "60 Hz FIFO", g_out_hz, g_flip_rate, g_flip_rate + 1,
           (g_flip_rate + 1) * 1000.0 / g_out_hz, content ? "the game's content clock (each frame held for its steps)" :
           "the 60 Hz grid (an early frame waits for its slot, a late one goes at once)");
    if (vrr)
        rt_log("gfx: VRR is the system's (Screen and Video > VRR); whether it applies to this title shows only on the "
               "TV's own refresh readout (UNVERIFIED)");
    snprintf(g_out_note, sizeof g_out_note, "output %.2f Hz %s, flip rate %d, pace %s", g_out_hz,
             vrr ? "VRR" : "FIFO", g_flip_rate, content ? "content" : "grid");
    *pd_out = pd;
    return 1;
}

const char *gfx_window_output_note(void) { return g_out_note; }

// ---- The display's own clock (D-095, docs/OUTPUT_MODES.md "Vblank lock"). A thread reads VideoOut's vblank and flip
// status once a vblank (two system calls), and every 32nd vblank polls from just before the predicted vblank until the
// count moves (~6 calls), so the vblank times come from the console, not from our 60.000 Hz grid. It gives:
//  - the grid (count, time, period) that MKW_PRESENT_PACE=vblank places the presents on (nvn_api_obj.c pace_vblank);
//  - what the screen showed: for each flip, the vblanks it stayed on screen, against the steps its frame advanced (a
//    "display:" line every 60 s, next to frametime: and present:).
// VideoOut's handle is RADV's: the first handle 0..63 that sceVideoOutGetFlipStatus answers 0 for (read-only calls; the
// process opens one), or, built with MKW_RADV_VIDEOOUT_HANDLE against a RADV with
// tools/ps5/patches/ps5_mesa-videoout-handle.patch, RADV's wsi_videoout_handle().
// The vblank status's first word is the vblank count (the PS4 layout; checked here: it must move at the output's rate,
// or the thread stops and says so). The flip status's fourth word is the argument of the flip on screen (what RADV
// itself reads); RADV numbers its flips 1, 2, ... in present order, so flip n is our n-th successful present.
int sceVideoOutGetVblankStatus(int32_t handle, void *status);
int sceVideoOutGetFlipStatus(int32_t handle, void *status);
#ifdef MKW_RADV_VIDEOOUT_HANDLE   // a RADV with tools/ps5/patches/ps5_mesa-videoout-handle.patch (the title's link
int wsi_videoout_handle(void);    // refuses an unresolved weak symbol, so this is a define, not a weak reference)
#endif

static PlatMutex vb_lock = PLAT_MUTEX_INIT;
static struct { int64_t c; uint64_t t, p; int ok; } vb_grid;   // a vblank (count, time) and the period, under vb_lock
static int vb_handle = -1;
static void vblank_start(void);
static _Atomic uint32_t flip_n;                // our successful presents (= RADV's flip arguments)
static _Atomic uint8_t flip_steps[256];        // the content steps of present n % 256 (0 unknown)
static _Atomic int64_t pace_slip;              // vblanks the presents slipped past their targets, in all
static _Atomic int32_t pace_slack_us = 6000;
static _Atomic uint64_t vb_alive;              // kern_now_ns at the vblank thread's last loop (0: not running)   // MKW_PACE_SLACK_MS (auto: vk_backend.c adapts it)

void gfx_flip_record(int steps) {
    uint32_t n = atomic_fetch_add_explicit(&flip_n, 1, memory_order_relaxed) + 1;
    atomic_store_explicit(&flip_steps[n & 255], (uint8_t)(steps > 0 && steps < 255 ? steps : 0), memory_order_relaxed);
    if (n == 2) vblank_start();   // RADV has registered its buffers and flipped: the handle answers
}

// 1 with the display's grid: *c a vblank's count, *t its time (kern_now_ns clock), *p the period, all in ns.
int gfx_vblank_grid(int64_t *c, uint64_t *t, uint64_t *p) {
    plat_mutex_lock(&vb_lock);
    int ok = vb_grid.ok;
    *c = vb_grid.c, *t = vb_grid.t, *p = vb_grid.p;
    plat_mutex_unlock(&vb_lock);
    return ok;
}

// Vblanks per 60 Hz step on this output: 1 at 59.94 Hz, 2 at 119.88 Hz; 0 under VRR (no vblank grid to lock to).
int gfx_vblank_vps(void) { return g_vrr ? 0 : g_out_hz > 100 ? 2 : 1; }

// For the present thread's minute line: seconds since the vblank thread last looped (-1 when it never ran).
double gfx_vblank_stalled_s(void) {
    uint64_t a = atomic_load_explicit(&vb_alive, memory_order_relaxed);
    return a ? (kern_now_ns() - a) / 1e9 : -1;
}

int64_t gfx_pace_slack_ns(void) { return (int64_t)atomic_load_explicit(&pace_slack_us, memory_order_relaxed) * 1000; }
void gfx_pace_slack_set_ns(int64_t ns) { atomic_store_explicit(&pace_slack_us, (int32_t)(ns / 1000), memory_order_relaxed); }
int64_t gfx_pace_slip(int64_t add) { return atomic_fetch_add_explicit(&pace_slip, add, memory_order_relaxed) + add; }

static int vb_count(int64_t *c) {
    uint64_t st[64] = {0};   // the PS4 layout is 40 bytes; room for a larger one
    if (sceVideoOutGetVblankStatus(vb_handle, st) != 0) return 0;
    *c = (int64_t)st[0];
    return 1;
}

static int64_t flip_shown(void) {
    uint64_t st[64] = {0};
    if (sceVideoOutGetFlipStatus(vb_handle, st) != 0) return -1;
    return (int64_t)st[3];
}

// Polls from now until the count passes `after` (at most 40 ms, more than two vblanks at 59.94 Hz: dv0/dv1's 4 ms
// was shorter than one, so the clock never started): the time it was first seen moved, 0 when it did not.
static uint64_t vb_poll(int64_t after, int64_t *c, unsigned *calls) {
    uint64_t end = kern_now_ns() + 40000000;
    for (;;) {
        uint64_t t = kern_now_ns();
        (*calls)++;
        if (!vb_count(c)) return 0;
        if (*c > after) return t;
        if (t > end) return 0;
        plat_wait_ns(80000);
    }
}

// D-127: what VideoOut says the output is (PS4 layout of SceVideoOutResolutionStatus: full w/h, pane w/h, u64 refresh
// rate code, float screen inches, u16 flags; UNVERIFIED on the PS5, so the raw words are logged too). Read-only.
int sceVideoOutGetResolutionStatus(int32_t handle, void *status);
int sceVideoOutGetOutputStatus(int32_t handle, void *status);
// D-131: the output is in HDR now: sceVideoOutGetOutputStatus word 0 the dynamic range (2 HDR), word 1 flags (bit 0
// HDR); with the TV attached and its HDR on: 2, 1; with the HDMI cable out: 2, 2 (the layout AnyPS5 notes, seen here).
// 0 when unknown (no handle yet).
int gfx_window_hdr_output(void) {
#ifdef MKW_RADV_VIDEOOUT_HANDLE
    int h = vb_handle >= 0 ? vb_handle : wsi_videoout_handle();
    uint32_t o[32] = {0};
    if (h < 0 || sceVideoOutGetOutputStatus(h, o) != 0) return 0;
    return o[0] == 2 && (o[1] & 1);
#else
    return 0;
#endif
}

static void output_status_log(void) {
    {   // D-130: dynamic range (1 SDR, 2 HDR per AnyPS5's notes on SharpProspero; layout UNVERIFIED: raw words)
        uint32_t o[32] = {0};
        int ro = sceVideoOutGetOutputStatus(vb_handle, o);
        static uint32_t last[12];
        static int said;
        if (!said || memcmp(last, o, sizeof last)) {
            said = 1, memcpy(last, o, sizeof last);
            rt_log("display: VideoOut output status (%d): %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", ro,
                   o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[8], o[9], o[10], o[11]);
        }
    }
    uint32_t w[32] = {0};
    int r = sceVideoOutGetResolutionStatus(vb_handle, w);
    uint64_t rate;
    memcpy(&rate, &w[4], 8);
    const char *name = rate == 3 ? "59.94 Hz" : rate == 13 ? "119.88 Hz" : rate == 2 ? "50 Hz" : rate == 1 ? "23.98 Hz" :
                       rate == 35 ? "89.91 Hz" : "unknown code";
    rt_log("display: VideoOut says (%d) %ux%u (pane %ux%u), refresh code %llu (%s, PS4 codes), flags 0x%x; words %08x %08x "
           "%08x %08x %08x %08x %08x %08x %08x %08x", r, w[0], w[1], w[2], w[3], (unsigned long long)rate, name,
           w[7] & 0xffff, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9]);
}

static void vblank_main(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_HIGHEST);
    unsigned calls = 0;
    int64_t c0, c1, c;
    // Bootstrap: two moves of the count, polled, give a first period; then it must agree with the output's rate.
    if (!vb_count(&c0)) { rt_log("display: sceVideoOutGetVblankStatus refused handle %d: no vblank clock", vb_handle); return; }
    int64_t cfirst = c0;
    c1 = -1;
    uint64_t t0 = vb_poll(c0, &c0, &calls), t1 = t0 ? vb_poll(c0, &c1, &calls) : 0;
    if (!t0 || !t1 || c1 != c0 + 1) {
        rt_log("display: the vblank count did not move once a vblank (handle %d: %lld, then %s %lld, then %s %lld): no "
               "vblank clock", vb_handle, (long long)cfirst, t0 ? "moved to" : "not moved in 40 ms:", (long long)c0,
               t1 ? "moved to" : "not moved in 40 ms:", (long long)c1);
        return;
    }
    uint64_t nominal = (uint64_t)(1e9 / g_out_hz);
    if (t1 - t0 < nominal / 2 || t1 - t0 > nominal * 2) {
        rt_log("display: one vblank measured %.3f ms, not the output's %.3f: no vblank clock", (t1 - t0) / 1e6, nominal / 1e6);
        return;
    }
    rt_log("display: vblank clock on VideoOut handle %d (%s), count %lld", vb_handle,
#ifdef MKW_RADV_VIDEOOUT_HANDLE
           "from RADV",
#else
           "found by probing",
#endif
           (long long)c1);
    int64_t cref = c1, clast = c1;
    uint64_t tref = t1, p = nominal;
    // the offset of the grid: the smallest residual of recent precise observations (a poll only ever sees a move late)
    // dv2-dv4: resid[0] was set with nres 1 but ires 0, so the first precise observation went to resid[0] and nres
    // became 2 with resid[1] never written: stack garbage entered the minimum, and a large negative one wrapped the
    // wake-up time ~2^63 ns ahead: the thread slept for good after its first vblank (no display: line), and the grid it
    // had published carried that garbage in its time, so dv4's lock and its misses were on a meaningless phase.
    int64_t resid[16] = {0};
    int nres = 1, ires = 1;
    // what the screen showed: the flip on screen, since which vblank; per-minute counts
    int64_t cur = flip_shown(), since = c1;
    int seen_ok = 1;
    uint64_t lt0 = t1, nvb = 0, gaps = 0, hist[5] = {0}, held = 0, shorter = 0, even = 0, unknown = 0, skipped = 0, nfr = 0;
    unsigned lcalls = 0;
    for (uint64_t k = 0;; k++) {
        int precise = k % 32 == 0;
        int64_t off = nres ? INT64_MAX : 0;
        for (int i = 0; i < (nres < 16 ? nres : 16); i++) off = resid[i] < off ? resid[i] : off;
        uint64_t next = tref + (uint64_t)((clast + 1 - cref) * (int64_t)p) + (uint64_t)off;
        uint64_t now = kern_now_ns(), wake = precise ? next - 600000 : next + 1000000;
        atomic_store_explicit(&vb_alive, now, memory_order_relaxed);
        if (wake > now) plat_wait_ns(wake - now < 50000000 ? wake - now : 50000000);   // never more than 3 vblanks
        uint64_t t = 0;
        if (precise) t = vb_poll(clast, &c, &calls);
        else if (calls++, !vb_count(&c)) break;
        if (c <= clast) {   // not moved yet (a late timer): poll for it
            t = vb_poll(clast, &c, &calls);
            if (!t) { rt_log("display: the vblank count stopped at %lld: no vblank clock", (long long)clast); break; }
            precise = 0;   // seen late: no use for the offset
        }
        if (c != clast + 1) gaps++, seen_ok = 0;
        nvb += (uint64_t)(c - clast);
        clast = c;
        if (precise && t) {
            if (t - tref > 2000000000ull && c > cref) p = (t - tref) / (uint64_t)(c - cref);   // the period over the baseline
            if (t - tref > 60000000000ull) {   // a new baseline once a minute (the offset is kept relative to it)
                int64_t o2 = INT64_MAX;
                for (int i = 0; i < (nres < 16 ? nres : 16); i++) o2 = resid[i] < o2 ? resid[i] : o2;
                tref = tref + (uint64_t)((c - cref) * (int64_t)p) + (uint64_t)o2, cref = c, nres = 0, ires = 0;
            }
            resid[ires++ % 16] = (int64_t)t - (int64_t)(tref + (uint64_t)((c - cref) * (int64_t)p));
            if (nres < 16) nres++;
            int64_t o3 = INT64_MAX;
            for (int i = 0; i < nres; i++) o3 = resid[i] < o3 ? resid[i] : o3;
            if (o3 < -(int64_t)p || o3 > (int64_t)p) {   // more than a vblank off the baseline: start it again here
                rt_log("display: vblank grid offset %.3f ms out of range: baseline restarted", o3 / 1e6);
                tref = t, cref = c, o3 = 0, nres = 1, ires = 1, resid[0] = 0;
            }
            plat_mutex_lock(&vb_lock);
            vb_grid.c = cref, vb_grid.t = tref + (uint64_t)o3, vb_grid.p = p, vb_grid.ok = 1;
            plat_mutex_unlock(&vb_lock);
        }
        // the flip on screen at this vblank
        int64_t a = (calls++, flip_shown());
        if (a >= 0 && a != cur) {
            if (cur > 0 && seen_ok) {
                int64_t d = c - since;   // vblanks the previous flip stayed
                hist[d < 1 ? 0 : d > 4 ? 4 : d]++;
                int vps = g_out_hz > 100 ? 2 : 1, st = (uint32_t)cur <= atomic_load_explicit(&flip_n, memory_order_relaxed)
                    ? atomic_load_explicit(&flip_steps[cur & 255], memory_order_relaxed) : 0;
                if (!st) unknown++;
                else if (d == (int64_t)st * vps) even++;
                else if (d > (int64_t)st * vps) held++;
                else shorter++;
                nfr++;
            }
            if (cur > 0 && a > cur + 1) skipped += (uint64_t)(a - cur - 1);
            cur = a, since = c, seen_ok = 1;
        }
        uint64_t tn = kern_now_ns();
        static uint64_t rs_t;   // D-127: the console's own report of the output, every 10 s (MKW_DISPLAY_LOG)
        if (tn - rs_t >= 10000000000ull) {
            rs_t = tn;
            output_status_log();
        }
        if (tn - lt0 >= 60000000000ull) {
            double f = nfr ? 100.0 / (double)nfr : 0;
            rt_log("display: %llu frames shown over %llu vblanks in %.1f s (vblank %.4f ms, %s): on screen 1 vblank %.1f%%, "
                   "2 %.1f%%, 3 %.1f%%, 4+ %.1f%%; against their steps: even %.1f%%, held longer %.1f%%, shorter %.1f%%, "
                   "step unknown %.1f%%; not seen on screen %llu, vblanks missed by this thread %llu, %.0f status calls/s",
                   (unsigned long long)nfr, (unsigned long long)nvb, (tn - lt0) / 1e9, p / 1e6, g_out_note,
                   hist[1] * f, hist[2] * f, hist[3] * f, hist[4] * f, even * f, held * f, shorter * f, unknown * f,
                   (unsigned long long)skipped, (unsigned long long)gaps, (calls - lcalls) * 1e9 / (double)(tn - lt0));
            lt0 = tn, nvb = gaps = held = shorter = even = unknown = skipped = nfr = 0, lcalls = calls;
            memset(hist, 0, sizeof hist);
        }
    }
    plat_mutex_lock(&vb_lock);
    vb_grid.ok = 0;
    plat_mutex_unlock(&vb_lock);
}

// After the swapchain exists (RADV has opened VideoOut): find the handle and start the thread. MKW_DISPLAY_LOG=0 and
// MKW_PRESENT_PACE other than vblank: no thread when both are off.
static void vblank_start(void) {
    static int started;
    if (started++) return;
    const char *pp = cfg_get("MKW_PRESENT_PACE");
    if (!rt_knob("DISPLAY_LOG", "1") && !(pp && !strcmp(pp, "vblank"))) return;
#ifdef MKW_RADV_VIDEOOUT_HANDLE
    vb_handle = wsi_videoout_handle();
#else
    uint64_t st[64];
    for (int h = 0; h < 64 && vb_handle < 0; h++)
        if (sceVideoOutGetFlipStatus(h, st) == 0) vb_handle = h;
#endif
    if (vb_handle < 0) {   // RADV's handle was 1309671680 (0x4e100000) in dv0: probing small numbers finds nothing
        rt_log("display: no VideoOut handle 0..63 answered: no vblank clock (tools/ps5/patches/ps5_mesa-videoout-handle.patch "
               "and MKW_RADV_VIDEOOUT_HANDLE give RADV's)");
        return;
    }
    if (!plat_thread_spawn(vblank_main, NULL, "vblank", 0)) rt_log("display: cannot start the vblank thread");
}

int gfx_window_monitor_size(int *w, int *h) {
    if (!g_extent.width) return 0;
    *w = (int)g_extent.width, *h = (int)g_extent.height;
    return 1;
}

// Before the display is known (patches.c asks early): the console's usual 1080 lines unless MKW_WINDOW_SIZE says.
int gfx_window_lines(void) {
    if (g_extent.height) return (int)g_extent.height;
    int w, h;
    gfx_cfg_window_size(&w, &h);
    return cfg_get("MKW_WINDOW_SIZE") ? h : 1080;
}

int gfx_window_vk_extensions(const char **out, int max) {
    int k = 0;
    if (k < max) out[k++] = "VK_KHR_surface";
    if (k < max) out[k++] = "VK_KHR_display";
    if (k < max) out[k++] = "VK_EXT_swapchain_colorspace";   // D-130: the HDR10 surface format (RADV has it)
    return k;
}

int gfx_window_vk_presentable(VkInstance inst, VkPhysicalDevice pd, uint32_t family) {
    (void)inst, (void)pd;
    return family == 0;   // the graphics queue family presents to the display (RADV on the PS5)
}

int wsys_open(void) {
    g_open = 1;
    return 1;
}

VkSurfaceKHR wsys_surface(VkInstance inst) {
    VkPhysicalDevice pd;
    if (!g_mode && !display_mode(inst, &pd)) return VK_NULL_HANDLE;
    VkDisplaySurfaceCreateInfoKHR si = {.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR,
                                        .displayMode = g_mode,
                                        .transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                        .alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
                                        .imageExtent = g_extent};
    VkSurfaceKHR s = VK_NULL_HANDLE;
    VkResult r = vkCreateDisplayPlaneSurfaceKHR(inst, &si, NULL, &s);
    if (r != VK_SUCCESS) {
        rt_log("gfx: vkCreateDisplayPlaneSurfaceKHR failed (%d)", (int)r);
        return VK_NULL_HANDLE;
    }
    gfx_window_set_refresh(g_out_hz > 0 ? g_out_hz : g_hz);
    const char *fr = cfg_get("MKW_PS5_FLIP_RATE");
    if (g_flip_rate > 0 || (fr && *fr)) {   // before the swapchain registers its buffers (RADV applies it there or at once); 0 is RADV's own default
        if (!wsi_videoout_set_flip_rate)
            rt_log("gfx: this RADV has no wsi_videoout_set_flip_rate: flip rate %d not set", g_flip_rate);
        else {
            int r = wsi_videoout_set_flip_rate(g_flip_rate);
            rt_log("gfx: flip rate %d (MKW_PS5_FLIP_RATE): %s %#x", g_flip_rate, r ? "VideoOut answered" : "taken,", (unsigned)r);
        }
    }
    gfx_window_focus_changed(1);
    return s;
}

void wsys_client_size(int *w, int *h) {
    *w = (int)g_extent.width, *h = (int)g_extent.height;
}

int wsys_minimized(void) { return !g_open; }
void wsys_resize(int w, int h) { (void)w, (void)h; }
void wsys_probe_focus(int in) { gfx_window_focus_changed(in); }
void wsys_probe_escape(void) {}
int wsys_probe_click(int where) { (void)where; return 0; }
