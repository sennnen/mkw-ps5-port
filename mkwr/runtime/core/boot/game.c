// The game clock the shared runtime reads (host.h frame_step_*), for Mario Kart World: counted from presents, and
// for the A/B blocks from the phase MKW_SEQ_UNTIL waits for. totk-pc-recomp's resolution.c and frame_rate.c (patch
// sites and fixed addresses of TotK) have no MKW counterpart.
//
// Frame rate (MKW_FPS, Screen tab): the game picks its present interval each frame in main+0x3a9e28 (a virtual of its
// frame object, column main+0x329fc70 slot 28) from the time it measured for the frame, and its game clock
// ([main+0x33e6ae8]) advances by that interval: a frame at interval 1 is 1/60 s of game time. Its wait for the GPU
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

#define GUEST_FRAME_UPDATE 0x70003a9e28ull        // MKW 1.0.0 main: the frame object's per-frame virtual
#define GUEST_FRAME_UPDATE_SLOT 0x700329fd50ull   // its vtable slot (main's data segment, writable)
#define GUEST_GAME_CLOCK 0x70033e6ae8ull          // u32, += the present interval every frame
#define GUEST_TICK_HZ 0x70033dcff0ull             // s64, the tick frequency the frame object's code reads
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
    uint64_t now = kern_now_ns();
    uint32_t clock = *(const volatile uint32_t *)(uintptr_t)GUEST_GAME_CLOCK;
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

int frame_step_hold(int interval) { return atomic_load_explicit(&fs_hold, memory_order_relaxed) ? 1 : interval; }
int frame_step_on(void) { return atomic_load_explicit(&fs_hold, memory_order_relaxed); }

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
    int64_t hz = *(const int64_t *)(uintptr_t)GUEST_TICK_HZ;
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
    int step = 1 + (fs.debt >= 1.0);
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
        int64_t hz = *(const int64_t *)(uintptr_t)GUEST_TICK_HZ;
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
               *(const uint32_t *)(f + FRAME_INTERVAL), *vb, *(const long long *)(uintptr_t)GUEST_TICK_HZ, fs.cap);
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
    rt_call(c, GUEST_FRAME_UPDATE, 1, obj);
    if (stepping) frame_step_done((const uint8_t *)(uintptr_t)obj, fstep);
    frame_trace(obj, t0);
    rt_patches_live();   // patches.c: the sets a live setting switches (MKW_MINIMAP_3D)
}

void frame_rate_host(uint64_t patch_page) { rt_register_host(patch_page + FRAME_HOST, host_frame_update); }

// After the loader relocated main: the vtable slot calls host_frame_update instead.
void frame_rate_init(uint64_t patch_page) {
    uint64_t *slot = (uint64_t *)(uintptr_t)GUEST_FRAME_UPDATE_SLOT;
    if (*slot != GUEST_FRAME_UPDATE) {
        rt_log("game: vtable slot %#llx holds %#llx, not the frame update: MKW_FPS has no effect",
               (unsigned long long)GUEST_FRAME_UPDATE_SLOT, (unsigned long long)*slot);
        return;
    }
    *slot = patch_page + FRAME_HOST;
}
