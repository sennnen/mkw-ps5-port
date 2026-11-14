// The game clock the shared runtime reads (host.h frame_step_*), for Mario Kart World: counted from presents, and
// for the A/B blocks from the phase MKW_SEQ_UNTIL waits for. totk-pc-recomp's resolution.c and frame_rate.c (patch
// sites and fixed addresses of TotK) have no MKW counterpart.
//
// Frame rate (MKW_FPS, Screen tab): the game picks its present interval each frame in its frame object's per-frame
// virtual (1.0.0: main+0x3a9e28, column main+0x329fc70 slot 28; 1.8.0: main+0x69cbb0, column main+0x367a9e0 slot 28;
// version.c) from the time it measured for the frame, and its game clock (1.0.0: [main+0x33e6ae8]) advances by that
// interval: a frame at interval 1 is 1/60 s of game time. Its wait for the GPU
// counts only through the GPU timestamps (vk_exec_xfer.c MKW_REPORT_GPU_END): with the submit's time instead, a
// machine near 30 fps stayed at interval 1 and the race ran at half speed (Adrià 09/11/2026: "como si estuviera en
// modo 60 yendo a 30"). [obj+0x210] = 1 or 2 is the game's own fixed
// interval, which skips that choice; 30 and 60 write it before each call, auto leaves the game's value.
//
// Host frame step (MKW_FRAME_STEP, ours on the facts of nxnative 7d8dcdf and mkw-neo, MIT, and of Eglantine-mkw60,
// GPL, facts only; ../../../docs/REFERENCES.md): at 60 with frames that take longer than a vsync, a fixed interval of
// 1 counts every frame as 1/60 s and the game runs in slow motion (0.72x at 43 fps). With the switch the mode word
// stays the game's own (0) and the interval the game steps by follows real time, 1 or 2 vsyncs a frame, while the
// present holds every frame one vsync (frame_step_hold): the frame rate the machine reaches, at full game speed.
// The game's own choice (main+0x3a9ec8..0x3a9f64, mode 0) is that controller already: acc [obj+0x218] += the measured
// time [obj+0x128] - the interval; clamped to +-4 vsyncs (main+0x2973aec = 1/15 s); interval = acc / vsync + 1 within
// 1..2. Only its measure is wrong for a host that is late: the CPU time to the end of calc, or the last GPU timestamp.
//   1 (host): the host's own debt (real time between calls - the steps handed out) picks the step, and acc is
//             written so that the game's code stores exactly it;
//   game:     acc takes the whole frame's time [obj+0xe8] in place of the measure (what Eglantine's patch of the load
//             at main+0x3a9f0c does) and the game's controller does the rest, with its own clamp.
// Both write only acc, before the game's function; the mode word, the measure and the code are the game's.
// A mode the game fixes itself (1 or 2) stays as it is, held as the game says.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "hacks.h"
#include "host.h"
#include "platform/platform.h"
#include "version.h"

// ours (1.0.0 only; version.h has no row field for it): the tick frequency the frame object's code reads (s64)
#define TICK_HZ_100 0x33dcff0ull
#define FRAME_FIXED 0x210                         // frame object: fixed interval, 0 = the game picks
#define FRAME_INTERVAL 0x214                      // u32: the interval of this frame, vsyncs
#define FRAME_ACC 0x218                           // s64: accumulated lateness, ticks
#define FRAME_FIRST 0x224                         // u8: the next interval is 1 (cleared by the choice)
#define FRAME_MEASURED 0x128                      // s64: the time the choice reads, ticks
#define FRAME_WHOLE 0xe8                          // s64: the whole previous frame, end to end, ticks
#define FRAME_VBLANKS 0x88                        // u32: vblanks the game itself waits for per frame (main+0x25ec5f0)
#define FRAME_HOST 0xfa0                          // patch page offset of host_frame_update (patches.c)
#define SPEED_WINDOW_NS 5000000000ull

static _Atomic uint64_t ticks;   // 60 Hz ticks since the first present

// MKW has no save-load point: the A/B blocks (MKW_AB, perf.c rt_ab) count from the phase MKW_SEQ_UNTIL waits for
// (the race's start in tools/run/race.sh), so both halves measure the same scene.
int64_t frame_step_world_us(void) { return seqwatch_since_us(); }

uint64_t frame_step_ticks(void) { return atomic_load_explicit(&ticks, memory_order_relaxed); }

// Game speed, for tools/run/summary.py: game seconds per real second over each window, and how often the interval
// changed. Below 1 the game runs in slow motion.
static struct { uint64_t t0; uint32_t clock0; unsigned frames, changes; int interval; } sp;
static void frame_step_log(void);

static void speed_note(int interval) {
    uint64_t now = kern_now_ns(), at = rt_main_addr(rt_version()->game_clock);
    if (!at) return;
    uint32_t clock = *(const volatile uint32_t *)(uintptr_t)at;
    if (!sp.t0) {
        sp.t0 = now, sp.clock0 = clock, sp.interval = interval;
        return;
    }
    sp.frames++;
    if (interval != sp.interval) sp.changes++, sp.interval = interval;
    if (now - sp.t0 < SPEED_WINDOW_NS) return;
    double real = (double)(now - sp.t0) / 1e9;
    rt_log("game: speed %.2fx over %.1f s (%u frames, %u interval changes, MKW_FPS %s)",
           (double)(clock - sp.clock0) / 60.0 / real, real, sp.frames, sp.changes, cfg_value("MKW_FPS"));
    plat_sched_stats(sp.frames, real);   // the window's scheduling system calls a frame (PS5, D-086)
    sp.t0 = now, sp.clock0 = clock, sp.frames = sp.changes = 0;
    frame_step_log();
}

void frame_step_present(uint64_t display_ns, int interval) {
    (void)display_ns;
    atomic_fetch_add_explicit(&ticks, interval > 0 ? (uint64_t)interval : 1, memory_order_relaxed);
    speed_note(interval);
}

// ---- MKW_FRAME_STEP (the header comment): 0 off, 1 the host's step, 2 ("game") the game's controller on the whole
// frame's time. Only with MKW_FPS=60. MKW_FRAME_STEP_DEBT: the vsyncs of real time the host's step may owe (default
// 6, 0.1 s): what a longer stall adds is dropped, not replayed at double speed. MKW_FRAME_STEP_VBLANKS=1: a vblank
// wait of 2 or more in the frame object ([obj+0x88]; the game then waits for the second vblank itself, the wait
// Eglantine's third patch at main+0x25ec5f8 skips) is written back to 1 while the step is on; without it, logged.
enum { FS_OFF, FS_HOST, FS_GAME };
static struct {
    int mode, vblanks_fix;
    unsigned seen;         // cfg_version of mode
    double cap, debt;      // vsyncs
    uint64_t prev;         // kern_now_ns of the previous frame's call
    int step;              // the interval the previous frame stepped by
    int primed;            // the step written for the call in progress, 0 none
    unsigned at[3], odd;   // this window's frames at 1 and 2 vsyncs, and frames whose interval was not the step
    double dropped;        // this window's debt over the cap, vsyncs
} fs = {.seen = ~0u};
static _Atomic int fs_hold;   // 1: the present holds each frame one vsync whatever interval the game set

// Content pacing (D-089, docs/OUTPUT_MODES.md; MKW_PS5_REFRESH=vrr turns it on, MKW_PRESENT_PACE=content anywhere): the
// present holds each frame for the steps the game advanced (1 or 2 vsyncs of 1/60 s) instead of one, so on a display
// that shows a flip when it comes (VRR) the time between two shown frames is the game time between them; and the step
// rounds the debt (2 from half a vsync, MKW_FRAME_STEP_AT) so the content clock stays within half a step of real
// time and an early frame waits for its slot rather than a late one going out up to a whole step off.
static _Atomic int fs_content = -1;   // -1 not set by the window back end: MKW_PRESENT_PACE decides
int frame_step_pace_content(int on) {   // MKW_PRESENT_PACE=grid|content, when set, wins
    const char *e = cfg_get("MKW_PRESENT_PACE");
    if (e && *e) on = !strcmp(e, "content");
    atomic_store_explicit(&fs_content, on, memory_order_relaxed);
    if (on) rt_log("game: present paced by the content clock (each frame held for the steps it advanced)");
    return on;
}
static int pace_content(void) {
    int v = atomic_load_explicit(&fs_content, memory_order_relaxed);
    if (v < 0) {
        const char *e = cfg_get("MKW_PRESENT_PACE");
        v = e && !strcmp(e, "content");
        int was = -1;
        if (atomic_compare_exchange_strong(&fs_content, &was, v) && v)
            rt_log("game: present paced by the content clock (MKW_PRESENT_PACE=content)");
    }
    return v;
}
int frame_step_hold(int interval) {
    if (!atomic_load_explicit(&fs_hold, memory_order_relaxed)) return interval;
    return pace_content() ? interval : 1;
}
int frame_step_on(void) { return atomic_load_explicit(&fs_hold, memory_order_relaxed); }

// The guest's tick frequency (1.0.0: main+0x33dcff0), 0 for a game version whose address is not known.
static int64_t guest_tick_hz(void) {
    return rt_version()->number == 100 ? *(const int64_t *)(uintptr_t)rt_main_addr(TICK_HZ_100) : 0;
}

static int frame_step_mode(void) {
    unsigned v = cfg_version();
    if (v == fs.seen) return fs.mode;
    const char *e = cfg_value("MKW_FRAME_STEP"), *cap = cfg_get("MKW_FRAME_STEP_DEBT"), *vb = cfg_get("MKW_FRAME_STEP_VBLANKS");
    int mode = !strcmp(e, "game") ? FS_GAME : strcmp(e, "0") && strcmp(e, "off") ? FS_HOST : FS_OFF;
    fs.cap = cap && *cap ? atof(cap) : 6.0;
    if (fs.cap < 1) fs.cap = 1;
    fs.vblanks_fix = vb && *vb && strcmp(vb, "0");
    if (mode != fs.mode && fs.seen != ~0u)
        rt_log("game: frame step %s (MKW_FRAME_STEP %s)", mode == FS_HOST ? "from the host" : mode == FS_GAME ?
               "from the game's controller on the whole frame's time" : "off", e);
    fs.seen = v;
    return fs.mode = mode;
}

// Before the game's function, mode word 0: what makes its choice store the step. Only the controller's own account
// (acc) is written; the measure stays what the game left there (other code may read it). Returns the step primed
// (FS_HOST), 0 when the game's own code decides (FS_GAME, the first-frame flag, an interval that is not 1 or 2).
static int frame_step_prime(uint8_t *f, int mode) {
    int64_t hz = guest_tick_hz();
    if (hz < 1000000 || hz > 10000000000ll) hz = 1000000000ll / RT_TICK_NS;   // not set yet: the runtime's
    int64_t vt = hz / 60, acc, measured, whole;
    memcpy(&acc, f + FRAME_ACC, 8), memcpy(&measured, f + FRAME_MEASURED, 8), memcpy(&whole, f + FRAME_WHOLE, 8);
    uint64_t now = kern_now_ns();
    double shown = fs.prev ? (double)(now - fs.prev) * 60.0 * turbo_speed() / 1e9 : 0;
    fs.prev = now;
    if (mode == FS_GAME) {   // acc + (measured - interval) becomes acc + (whole - interval): Eglantine's load
        if (whole > 0 && !f[FRAME_FIRST]) {
            acc += whole - measured;
            memcpy(f + FRAME_ACC, &acc, 8);
        }
        return 0;
    }
    if (fs.step) {
        fs.debt += shown - fs.step;
        if (fs.debt > fs.cap) fs.dropped += fs.debt - fs.cap, fs.debt = fs.cap;
        if (fs.debt < -1) fs.debt = -1;   // ahead: nothing slows the game down, at most one vsync is remembered
    }
    int32_t cur = *(const int32_t *)(f + FRAME_INTERVAL);
    if (f[FRAME_FIRST] || cur < 1 || cur > 2) {   // the game starts over at 1 (a new scene): so does the debt
        fs.debt = 0;
        return 0;
    }
    static double at = 0;   // the debt from which the step is 2: 1 vsync, half a vsync under content pacing
    if (at == 0) {
        const char *e = cfg_get("MKW_FRAME_STEP_AT");
        at = e && *e ? atof(e) : pace_content() ? 0.5 : 1.0;
        if (at < 0.1 || at > 1.0) at = 1.0;
        if (at != 1.0) rt_log("game: frame step: 2 steps from a debt of %.2f vsyncs (MKW_FRAME_STEP_AT)", at);
    }
    int step = 1 + (fs.debt >= at);
    // acc + (measured - cur vsyncs) = (step - 1) vsyncs and a half: the game's division gives step - 1, far from
    // both of its rounding edges (its float vsync is within a tick or two of vt) and inside its clamp of 4 vsyncs
    acc = (int64_t)(step - 1) * vt + vt / 2 - (measured - (int64_t)cur * vt);
    memcpy(f + FRAME_ACC, &acc, 8);
    return step;
}

// After the game's function: the interval it stored is what the game stepped by.
static void frame_step_done(const uint8_t *f, int mode) {
    uint32_t iv = *(const uint32_t *)(f + FRAME_INTERVAL);
    if (fs.primed && iv != (uint32_t)fs.primed && fs.odd++ < 8)
        rt_log("game: frame step: the game stored interval %u, the host's step was %d (mode word %u, vblank wait %u)",
               iv, fs.primed, *(const uint32_t *)(f + FRAME_FIXED), *(const uint32_t *)(f + FRAME_VBLANKS));
    fs.step = iv >= 1 && iv <= 2 ? (int)iv : 1;
    fs.at[fs.step]++;
    if (mode == FS_GAME) {   // the game's own account, for the log
        int64_t hz = guest_tick_hz();
        fs.debt = hz > 0 ? (double)*(const int64_t *)(f + FRAME_ACC) * 60.0 / (double)hz : 0;
    }
}

// The window's line next to "game: speed" (speed_note calls it): how the frames split between 1 and 2 vsyncs.
static void frame_step_log(void) {
    if (!fs.at[1] && !fs.at[2]) return;
    rt_log("game: frame step %s: %u frames at 1 vsync, %u at 2 (%.1f fps of game time), debt %.2f vsyncs, %.1f dropped, "
           "%u not the host's step", fs.mode == FS_GAME ? "game" : "host", fs.at[1], fs.at[2],
           60.0 * (fs.at[1] + fs.at[2]) / (fs.at[1] + 2.0 * fs.at[2]), fs.debt, fs.dropped, fs.odd);
    fs.at[1] = fs.at[2] = fs.odd = 0, fs.dropped = 0;
}

// The frame step for this call: 1 when the present holds one vsync (the game's mode word is its own 0).
static int frame_step_begin(uint8_t *f, int mode) {
    static int said;
    uint32_t own = *(const uint32_t *)(f + FRAME_FIXED), *vb = (uint32_t *)(uintptr_t)(f + FRAME_VBLANKS);
    if (!said++)
        rt_log("game: frame step on (MKW_FRAME_STEP, %s): the game's mode word is %u, its interval %u, its vblank wait "
               "%u, tick frequency %lld; debt cap %.1f vsyncs", mode == FS_GAME ? "game" : "host", own,
               *(const uint32_t *)(f + FRAME_INTERVAL), *vb, (long long)guest_tick_hz(), fs.cap);
    fs.primed = 0;
    if (own) {   // the game fixed its interval: its own 30 fps mode is held as it says
        fs.prev = 0, fs.step = 0, fs.debt = 0;
        return 0;
    }
    if (*vb >= 2) {
        static int warned;
        if (warned++ < 4)
            rt_log("game: frame step: the game waits %u vblanks a frame itself ([obj+0x88])%s", *vb, fs.vblanks_fix ?
                   ": written back to 1 (MKW_FRAME_STEP_VBLANKS)" : "; MKW_FRAME_STEP_VBLANKS=1 writes it back to 1");
        if (fs.vblanks_fix) *vb = 1;
    }
    fs.primed = frame_step_prime(f, mode);
    return 1;
}

// MKW_FRAME_TRACE=1 (diagnosis, juego/velocidad): one line per frame with what the game's interval choice reads. The
// frame object keeps [+0xf0] the tick its last frame ended, [+0x128] the measured time (the CPU up to after its update,
// raised by main+0x13e174 to the GPU timestamp of the frame's last counter report minus [+0xf0], read with
// nvnDeviceGetTimestampInNanoseconds), [+0xe8] the whole CPU frame, [+0x214] the interval and [+0x218] the accumulated
// lateness. Times in ms.
static void frame_trace(uint64_t obj, uint64_t t0) {
    static int on = -1;
    static uint64_t prev;
    if (on < 0) on = rt_knob("FRAME_TRACE", "0");
    if (!on) return;
    uint64_t now = kern_now_ns(), ts = nvn_timestamp_last;
    const uint8_t *f = (const uint8_t *)(uintptr_t)obj;
    uint64_t end = *(const uint64_t *)(f + 0xf0);
    double tk = RT_TICK_NS / 1e6;
    rt_log("frame: period %.2f call %.2f meas %.2f cpu %.2f ts %.2f iv %u acc %.2f mode %u vblanks %u debt %.2f",
           (now - prev) / 1e6,
           (now - t0) / 1e6, (double)*(const int64_t *)(f + 0x128) * tk, (double)*(const int64_t *)(f + 0xe8) * tk,
           ts ? ((double)ts - (double)end) * tk : 0.0,
           *(const uint32_t *)(f + 0x214), (double)*(const int64_t *)(f + 0x218) * tk, *(const uint32_t *)(f + FRAME_FIXED),
           *(const uint32_t *)(f + FRAME_VBLANKS), fs.debt);
    prev = now;
}

// ---- The game's GPU meter and resolution controller (MKW_DYNRES_LOG, default 1: a "dynres:" line every 5 s)
// Read on our main.img (MKW 1.0.0) with tools/analisis/disasm.py, 2026-11-12:
// - The meter, *[*GOT main+0x32f83b8]: once a frame (main+0x773c, from the scene loops main+0x18fc80, 0x1cd220,
//   0xe32ba0, when bit 4 of their flags byte is set) it reads two timestamp reports of a query set (+0x58/+0x60/+0x68,
//   a ring of three; reports at [set+0x28] and [set+0x40], both written when [set+0xc0] == 3) with
//   nvnDeviceGetTimestampInNanoseconds (proc slot main+0x3304430) and stores in entry [meter+0x50] (of [meter+0x4c],
//   entries at +8, 0x20 bytes): f32 GPU us (end - begin times 0.001) and f32 percent of 16666.67 us (main+0x297410c, a
//   60 Hz frame in every mode), and a history (averages of 3 and 5, slopes). Its readers: the controller below,
//   main+0x4a13c0 (percent - 20 ...: a detail level) and main+0x25ea98c (the largest percent).
// - The controller, *[*GOT main+0x32f83b0] + 0x58 (main+0x36390, called by main+0x4520 once a frame): [+8] instances
//   (0x588 bytes at [+0x10]), each reading meter entry i: [+0] the percent, [+0x28] a scale, moved by
//   (target [ctl+0x24] - percent) x 0.01 x a gain ([+0x30..+0x3c]) and held within [[+0x2c], 1.0] (0.999 written at
//   +0x2c in one state), a state at [+0x74]/[+0x78]; its listeners ([+0x18], virtual slots 0x18/0x20) take it.
//   [ctl+0x1c] bit 0 off: the scale is not moved. That the scale is the 3D resolution is UNVERIFIED (the listeners'
//   types are not followed); the GPU profile's full-size passes shrinking with it would say so.
#define GOT_GPU_METER 0x70032f83b8ull
#define GOT_RENDER_SYS 0x70032f83b0ull

static int guest_rd(uint64_t a, uint64_t n) {   // a readable guest object (heap, alias or module data)
    RtMemoryInfo mi;
    if (!a || (a & 3) || mem_query(a, &mi) || (mi.state != 5 && mi.state != 4) || !(mi.perm & 1)) return 0;
    return a + n <= mi.base + mi.size;
}

static void dynres_note(void) {
    static int on = -1;
    static uint64_t t0, n, meter_p, rs_p, last_check;
    static double sum_us, max_us, sum_scale, min_scale = 9, max_scale;
    static uint32_t idx_changes, last_idx = ~0u;
    // the GOT addresses below are 1.0.0's (upstream-merge 2026-11-14: off for another game version)
    if (on < 0) on = rt_knob("DYNRES_LOG", "1") && rt_version()->number == 100;
    if (!on) return;
    uint64_t now = kern_now_ns();
    if (now - last_check > 1000000000ull) {   // the objects, checked once a second
        last_check = now;
        uint64_t mv = guest_rd(GOT_GPU_METER, 8) ? *(const uint64_t *)(uintptr_t)GOT_GPU_METER : 0;
        uint64_t rv = guest_rd(GOT_RENDER_SYS, 8) ? *(const uint64_t *)(uintptr_t)GOT_RENDER_SYS : 0;
        meter_p = mv && guest_rd(mv, 8) ? *(const uint64_t *)(uintptr_t)mv : 0;
        rs_p = rv && guest_rd(rv, 8) ? *(const uint64_t *)(uintptr_t)rv : 0;
        if (meter_p && !guest_rd(meter_p, 0x70)) meter_p = 0;
        if (rs_p && !guest_rd(rs_p + 0x58, 0x30)) rs_p = 0;
    }
    if (!t0) t0 = now;
    const uint8_t *m = (const uint8_t *)(uintptr_t)meter_p, *ctl = rs_p ? (const uint8_t *)(uintptr_t)(rs_p + 0x58) : NULL;
    uint64_t inst = ctl ? *(const uint64_t *)(ctl + 0x10) : 0;
    int ninst = ctl ? *(const int32_t *)(ctl + 8) : 0;
    if (ninst <= 0 || ninst > 8 || !guest_rd(inst, 0x588)) inst = 0;
    if (m) {
        uint32_t idx = *(const uint32_t *)(m + 0x50);
        idx_changes += idx != last_idx, last_idx = idx;
        float us = *(const float *)(m + 8 + 0x20 * (idx < 2 ? idx : 0));
        sum_us += us, max_us = us > max_us ? us : max_us;
    }
    if (inst) {
        float sc = *(const float *)(uintptr_t)(inst + 0x28);
        sum_scale += sc, min_scale = sc < min_scale ? sc : min_scale, max_scale = sc > max_scale ? sc : max_scale;
    }
    n++;
    if (now - t0 < 5000000000ull) return;
    if (!m && !ctl) rt_log("dynres: the game's GPU meter and resolution controller are not found");
    else {
        const uint8_t *i0 = (const uint8_t *)(uintptr_t)inst;
        rt_log("dynres: scale %.3f (%.3f-%.3f, floor %.3f), GPU ms a frame %.2f (max %.2f; last %.0f%% of 16.7 ms), target "
               "%.0f%%; controller %s (flags %#x %#x, mask %#x, %d instances, state %d/%d), meter %s (%u entries, "
               "index moved %u times) over %llu frames",
               inst ? sum_scale / (double)n : 0.0, inst ? min_scale : 0.0, inst ? max_scale : 0.0,
               i0 ? *(const float *)(i0 + 0x2c) : 0.0f, m ? sum_us / 1e3 / (double)n : 0.0, max_us / 1e3,
               i0 ? *(const float *)i0 : (m ? *(const float *)(m + 0xc) : 0.0f), ctl ? *(const float *)(ctl + 0x24) : 0.0f,
               ctl && (ctl[0x1c] & 1) ? "on" : ctl ? "off" : "not found", ctl ? ctl[0x1c] : 0, ctl ? ctl[0x1d] : 0,
               ctl ? *(const uint32_t *)(ctl + 0x20) : 0, ninst, i0 ? *(const int32_t *)(i0 + 0x74) : -1,
               i0 ? *(const int32_t *)(i0 + 0x78) : -1, m && (m[0x48] & 1) ? "active" : m ? "idle" : "not found",
               m ? *(const uint32_t *)(m + 0x4c) : 0, idx_changes, (unsigned long long)n);
    }
    t0 = now, n = 0, sum_us = max_us = sum_scale = max_scale = 0, min_scale = 9, idx_changes = 0;
}

// The game thread, once per frame: MKW_FPS into the fixed interval, then the game's own function. saved: the game's
// value before the first forced frame, put back when the setting returns to auto.
static void host_frame_update(Cpu *c) {
    static int saved = -1;
    uint32_t *fixed = (uint32_t *)(uintptr_t)(c->x[0] + FRAME_FIXED);
    const char *fps = cfg_value("MKW_FPS");
    int want = !strcmp(fps, "30") ? 2 : !strcmp(fps, "60") ? 1 : 0;
    int fstep = want == 1 ? frame_step_mode() : FS_OFF, stepping = 0;
    if (fstep) {   // the game's own mode word, and the interval from real time
        if (saved >= 0) {
            *fixed = (uint32_t)saved;
            saved = -1;
            rt_log("game: present interval from the frame step (MKW_FPS 60, MKW_FRAME_STEP)");
        }
        stepping = frame_step_begin((uint8_t *)(uintptr_t)c->x[0], fstep);
        atomic_store_explicit(&fs_hold, stepping, memory_order_relaxed);
    } else if (atomic_load_explicit(&fs_hold, memory_order_relaxed)) {
        atomic_store_explicit(&fs_hold, 0, memory_order_relaxed);
        fs.prev = 0, fs.step = 0, fs.debt = 0;
    }
    if (fstep) {
        // nothing forced: the mode word is the game's
    } else if (want) {
        if (saved < 0) {
            saved = (int)*fixed;
            rt_log("game: present interval fixed at %d (MKW_FPS %s; the game's value was %d)", want, fps, saved);
        }
        *fixed = (uint32_t)want;
    } else if (saved >= 0) {
        *fixed = (uint32_t)saved;
        saved = -1;
        rt_log("game: present interval chosen by the game again (MKW_FPS auto)");
    }
    uint64_t obj = c->x[0], t0 = kern_now_ns();
    rt_call(c, rt_main_addr(rt_version()->frame_update), 1, obj);
    if (stepping) frame_step_done((const uint8_t *)(uintptr_t)obj, fstep);
    frame_trace(obj, t0);
    dynres_note();
    rt_patches_live();   // patches.c: the sets a live setting switches (MKW_MINIMAP_3D)
}

void frame_rate_host(uint64_t patch_page) { rt_register_host(patch_page + FRAME_HOST, host_frame_update); }

// After the loader relocated main: the vtable slot calls host_frame_update instead.
void frame_rate_init(uint64_t patch_page) {
    const RtVersion *v = rt_version();
    uint64_t at = rt_main_addr(v->frame_slot), fn = rt_main_addr(v->frame_update);
    if (!at || !fn) {
        rt_log("game: no frame update address for game version %s: MKW_FPS has no effect", v->display);
        return;
    }
    uint64_t *slot = (uint64_t *)(uintptr_t)at;
    if (*slot != fn) {
        rt_log("game: vtable slot %#llx holds %#llx, not the frame update: MKW_FPS has no effect",
               (unsigned long long)at, (unsigned long long)*slot);
        return;
    }
    *slot = patch_page + FRAME_HOST;
}
