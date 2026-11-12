// platform/ps5/SDL3/SDL.h on the console: gamepads over libScePad, the audio stream over libSceAudioOut. Ours (D-054).
//
// Gamepads: one per logged-in user, the user who started the title first (sceUserServiceGetInitialUser), the others
// in the order the system lists them. A gamepad's id is its slot + 1 + 4 x the times that slot was opened, so a pad
// that changed hands (one user signed out, another in) is a new gamepad to input.c. The pad library's prototypes,
// constants and the ScePadData layout are the public PS4/PS5 homebrew ones (D-044, docs/REFERENCES.md); the first reads
// of each pad are logged raw. The face buttons report their PlayStation labels, so the button icons and input.c's layout
// follow (Cross is south, as SDL maps a DualSense). After the users' four slots come the virtual pads (MKW_PAD_FAKE,
// SDL_AttachVirtualJoystick) and the DUALSHOCK 4s read over USB (MKW_PS5_DS4=usb, ps5_ds4.c); D-076.
//
// The DualSense's own features, each behind an MKW_PS5_* switch in game/env.txt (read once):
//   MKW_PS5_LIGHTBAR        light bar: "player" (default: blue, red, green, pink by slot), RRGGBB, "0"/"off" (system's)
//   MKW_PS5_VIBRATION_MODE  scePadSetVibrationMode at open: 2 (default, the two-motor rumble), 0 = not called
//   MKW_PS5_TRIGGER_ACCEL   1 (or a press point 2..255 of the trigger's 0..255, default 64): R2 is a second A button
//                           (accelerate) and L2 a second B (brake), as PS5 racers have it; the triggers then report no
//                           ZL/ZR (L1/R1 are still L/R: item and drift). Default 0: the Switch layout (L2/R2 = ZL/ZR)
//   MKW_PS5_TRIGGERS        adaptive triggers: "auto" (default: on with MKW_PS5_TRIGGER_ACCEL, else off), 1, 0, or
//                           "rpos,rstr,lpos,lstr" (UNVERIFIED parameter layout, see below)
//   MKW_PS5_TOUCH_MENU      a two-finger tap on the touchpad: "combo" (default: Minus+Plus for 150 ms, the combo that
//                           opens and closes the port's menu), "flag" (only ps5_pad_touch_menu() reports it), 0 off
//   MKW_PS5_GYRO_INVERT     letters of the gyro axes to negate ("x", "yz", ...; default none); the "gyro check" line
//                           says whether any needs it
//   MKW_PS5_ENTER_BUTTON    (ps5_sysevent.c) Circle confirms: Cross and Circle swap places as SDL's south/east buttons
//                           and labels, read once at the first pad open
//
// Audio: a thread pulls 256-frame grains from the stream's callback and hands them to one port of the system output
// (48 kHz, 16-bit stereo as the earlier runtime did, D-047; or 8 channels for the game's 5.1, D-066), paced by the clock
// and by sceAudioOutOutput; the switches (MKW_PS5_AUDIO_*) are at "---- audio" below.
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "SDL3/SDL.h"
#include "cfg.h"
#include "input/input.h"
#include "platform.h"
#include "ps5_ds4.h"
#include "ps5_int.h"
#include "ps5_system.h"
#include "vk_video.h"

int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t type, int32_t index, const void *param);
int scePadGetHandle(int32_t user_id, int32_t type, int32_t index);   // a handle this process already holds
int scePadClose(int32_t handle);
int scePadReadState(int32_t handle, void *data);
int scePadSetVibration(int32_t handle, const void *param);   // {u8 large motor, u8 small motor}
// 2: the two-motor rumble scePadSetVibration drives (the other mode is the DualSense's audio haptics). Name, arguments
// and value as PS5_VulkanTemplate (MIT, ps5/src/platform.c) has them, used on hardware by its sources (PS5_vkQuake,
// ProsperoLight); not by us yet.
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int scePadSetMotionSensorState(int32_t handle, bool enable);
// The light bar: {r, g, b, reserved}, as the PS4 homebrew headers (OpenOrbis OrbisPadColor) and PS5_VulkanTemplate
// have it; the call returns 0 on the console (D-058), the colour is UNVERIFIED by eye.
typedef struct { uint8_t r, g, b, reserved; } ScePadLightBarParam;
int scePadSetLightBar(int32_t handle, const ScePadLightBarParam *param);
// The adaptive triggers (DualSense only). No header for them on this Mac (nor in the PS5 template, the payload SDK or
// the framegen tree): the layout below is the one public reverse-engineered PS5 headers give (written from that
// description, not copied), UNVERIFIED; a wrong layout shows as a negative return in the "trigger effect" line. Per
// trigger a 4-byte mode, 4 bytes of padding and a 48-byte parameter union; positions 0..9 along the travel, feedback
// strength 1..8, vibration amplitude 1..8 and frequency 1..255 Hz.
enum { PAD_TE_OFF = 0, PAD_TE_FEEDBACK = 1, PAD_TE_WEAPON = 2, PAD_TE_VIBRATION = 3 };
enum { PAD_TE_MASK_L2 = 0x1, PAD_TE_MASK_R2 = 0x2 };   // command[0] is L2, command[1] R2
typedef struct {
    int32_t mode;
    uint8_t pad0[4];
    union {
        uint8_t raw[48];
        struct { uint8_t position, strength; } feedback;
        struct { uint8_t start, end, strength; } weapon;
        struct { uint8_t position, amplitude, frequency; } vibration;
    } u;
} ScePadTriggerEffectCommand;
typedef struct {
    uint8_t trigger_mask;
    uint8_t pad0[7];
    ScePadTriggerEffectCommand command[2];
} ScePadTriggerEffectParam;
_Static_assert(sizeof(ScePadTriggerEffectCommand) == 56 && sizeof(ScePadTriggerEffectParam) == 120, "trigger effect");
int scePadSetTriggerEffect(int32_t handle, const ScePadTriggerEffectParam *param);
int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int32_t *user_id);
int sceUserServiceGetLoginUserIdList(int32_t *list);
int sceUserServiceGetUserName(int32_t user_id, char *name, size_t size);   // UTF-8; verified on the console (D-044: "User1")
int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int sceAudioOutOutput(int32_t handle, const void *ptr);
int scePthreadSetprio(pthread_t thread, int prio);

static char err[128] = "";
static void set_err(const char *s) { snprintf(err, sizeof err, "%s", s); }
const char *SDL_GetError(void) { return err; }
void SDL_free(void *mem) { free(mem); }
void SDL_SetEventEnabled(Uint32 type, bool enabled) { (void)type, (void)enabled; }

static void user_service(void) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, (void (*)(void *))sceUserServiceInitialize, NULL);
}

// The logged-in users in player order: the user who started the title first (sceUserServiceGetInitialUser), the
// others in the order the system lists them. The pads' slots and ps5_user follow it. Returns the count (at most max).
static int login_order(int32_t *users, int max) {
    int32_t initial = -1, list[16];
    for (int i = 0; i < 16; i++) list[i] = -1;
    sceUserServiceGetInitialUser(&initial);
    sceUserServiceGetLoginUserIdList(list);
    int n = 0;
    if (initial != -1 && n < max) users[n++] = initial;
    for (int i = 0; i < 4 && n < max; i++)
        if (list[i] != -1 && list[i] != initial) users[n++] = list[i];
    return n;
}

// ps5_int.h: the PS5 user behind game player `player` (0 = the user who started the title).
int ps5_user(int player, int32_t *id, char *name, size_t cap) {
    int32_t users[8];
    user_service();
    int n = login_order(users, 8);
    if (name && cap) name[0] = 0;
    if (player < 0 || player >= n) return 0;
    if (id) *id = users[player];
    if (name && cap) {
        char buf[80] = "";
        int r = sceUserServiceGetUserName(users[player], buf, sizeof buf - 1);
        buf[sizeof buf - 1] = 0;
        if (r == 0) snprintf(name, cap, "%s", buf);
        char line[160];
        snprintf(line, sizeof line, "sdl: player %d is the PS5 user %#x, sceUserServiceGetUserName -> %#x \"%s\"", player + 1,
                 users[player], r, r == 0 ? buf : "");
        ps5_log(line);
    }
    return 1;
}

// A system notification (the toast in the corner the system draws itself, whatever the title shows), for the controller
// applet's join prompt (ours, D-076). sceKernelSendNotificationRequest as public PS5 payload samples call it: a 45-byte
// header of zeros, then the UTF-8 text (3075 bytes). UNVERIFIED that a title (not a payload) may send one: the result is
// logged. MKW_PS5_NOTIFY=0 turns it off.
int sceKernelSendNotificationRequest(int device, void *req, size_t size, int blocking);
void ps5_notify(const char *text) {
    const char *e = cfg_get("MKW_PS5_NOTIFY");
    if (e && !strcmp(e, "0")) return;
    static struct { char header[45]; char message[3075]; } req;
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", text);
    int r = sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
    static int logged;
    if (logged++ < 4) {
        char line[64];
        snprintf(line, sizeof line, "sdl: notification -> %#x", r);
        ps5_log(line);
    }
}

// ---- gamepads
// Slots 0..MAX_USERS-1 hold the logged-in users' pads (login order); the others the virtual pads (MKW_PAD_FAKE, ours,
// D-076: connected, no input of their own, input.c's script lines and MKW_PAD_FAKE_MIRROR press for them) and the
// DUALSHOCK 4s read over USB (MKW_PS5_DS4, ps5_ds4.c).
#define MAX_PADS 8
#define MAX_USERS 4
enum { KIND_USER, KIND_VIRTUAL, KIND_DS4_USB };
enum { BTN_L3 = 0x2, BTN_R3 = 0x4, BTN_OPTIONS = 0x8, BTN_UP = 0x10, BTN_RIGHT = 0x20, BTN_DOWN = 0x40,
       BTN_LEFT = 0x80, BTN_L2 = 0x100, BTN_R2 = 0x200, BTN_L1 = 0x400, BTN_R1 = 0x800, BTN_TRIANGLE = 0x1000,
       BTN_CIRCLE = 0x2000, BTN_CROSS = 0x4000, BTN_SQUARE = 0x8000, BTN_TOUCHPAD = 0x100000 };
#define BTN_INTERCEPTED 0x80000000u   // the system has the pad (home screen, a dialog): the sample is not ours
// ScePadData (120 bytes): buttons u32, sticks lx ly rx ry and triggers l2 r2 (u8 each), the orientation quaternion
// (x y z w), acceleration (G, x y z) and angular velocity (rad/s), the touch data {u8 count, 7 bytes, then two points
// {u16 x, u16 y, u8 id, 3 bytes}}, connected (u8, then padding), the timestamp (us). Checked on the console (raw reads,
// logs/klog: sticks 0x80, quaternion w = 1 at +24, a pad lying still reads y = +0.99 G at +32 and z = +0.14 G, small
// rates at +40, connected 1 at +76) and against PS5_VulkanTemplate (connected at 0x4c, timestamp at 0x50, 120 bytes);
// the touch points are the PS4 layout, UNVERIFIED here (the first touch is logged).
enum { PD_STICKS = 4, PD_TRIGGERS = 8, PD_ACCEL = 28, PD_GYRO = 40, PD_TOUCH_N = 52, PD_TOUCH = 60,
       PD_CONNECTED = 76, PD_TIME = 80, PD_SIZE = 120 };

struct SDL_Gamepad {
    int slot;
    SDL_JoystickID id;
};

static struct {
    int32_t user, handle;
    int kind, ds4;           // KIND_*; the DS4's index in ps5_ds4.c (KIND_DS4_USB)
    int diagnosed;           // MKW_PS5_DS4 pad diagnostics ran for this open
    SDL_JoystickID id;       // slot + 1 + MAX_PADS * opens: see the top
    unsigned opens;
    int reads, connected, seen_connected, intercepted;
    uint8_t d[512];          // the last ScePadData while connected
    uint32_t btn;            // what the game sees (BTN_*): none while the system has the pad, plus the switches' presses
    uint8_t stick[4], trig[2];
    uint8_t vib[2];          // the motors as last sent
    int vib_known;           // ... and they took it (after an open or a reconnect: not known)
    uint64_t rumble_until;   // ns; 0 none
    uint64_t trig_until;     // ns: the trigger vibration (SDL_RumbleGamepadTriggers) ends, back to the resistance; 0 none
    int trig_amp;            // the trigger vibration amplitude last sent (1..8), 0 the resistance
    int touch_n, touch_max, touch_click;   // fingers now; most during this contact; the touchpad clicked during it
    uint64_t touch_t0, menu_until;         // the contact began; the touch menu combo is reported until then
    uint64_t ts;                           // the last sample's timestamp (us)
    float acc0[3];                         // ... and its acceleration (the gyro check)
    int chk_have, chk_done;
    double chk_num[8], chk_den[8];
    SDL_Gamepad g[2];        // the gamepad of the current and of the previous open (opens & 1)
} pads[MAX_PADS];
static PlatMutex pad_lock = PLAT_MUTEX_INIT;
static int pads_ready;
static uint64_t scan_ns;
static volatile int32_t touch_menu_pending;   // ps5_pad_touch_menu
// Circle confirms on this console (ps5_enter_circle: the system's enter button setting or MKW_PS5_ENTER_BUTTON), read at
// the first pad open: Circle is then reported as SDL's south button (labelled CIRCLE, input.c's A) and Cross as east
// (labelled CROSS, B), so the glyphs follow. -1 not read yet.
static int enter_circle = -1;

static void logf_limited(int *count, int max, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void logf_limited(int *count, int max, const char *fmt, ...) {
    if (*count >= max) return;
    (*count)++;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    ps5_log(line);
}

// ---- the switches (read once, under pad_lock)
static int env_int(const char *name, int def, int lo, int hi) {
    const char *e = cfg_get(name);   // env.txt first, then mkw.ini
    if (!e || !*e) return def;
    char *end;
    long v = strtol(e, &end, 10);
    return *end || v < lo || v > hi ? def : (int)v;
}

// MKW_PS5_LIGHTBAR: 0xRRGGBB for slot s, -1 to leave it to the system (SDL_SetGamepadLED is ignored then too). The
// PlayStation player colours by default.
static int lightbar_rgb(int slot) {
    static const int player[MAX_PADS] = {0x0000ff, 0xff0000, 0x00ff00, 0xff00c0, 0x0000ff, 0xff0000, 0x00ff00, 0xff00c0};
    const char *e = cfg_get("MKW_PS5_LIGHTBAR");   // env.txt, then mkw.ini (the settings menu)
    if (!e || !*e || !strcmp(e, "player")) return player[slot];
    if (!strcmp(e, "0") || !strcmp(e, "off")) return -1;
    char *end;
    long v = strtol(e[0] == '#' ? e + 1 : e, &end, 16);
    return *end || v < 0 || v > 0xffffff ? player[slot] : (int)v;
}

static int vibration_mode(void) {
    static int m = -1;
    if (m < 0) m = env_int("MKW_PS5_VIBRATION_MODE", 2, 0, 255);
    return m;
}

// MKW_PS5_TRIGGER_ACCEL: the press point on the trigger's 0..255 travel, 0 off.
static int trigger_accel(void) {
    static int t = -1;
    if (t < 0) {
        t = env_int("MKW_PS5_TRIGGER_ACCEL", 0, 0, 255);
        if (t == 1) t = 64;
        char line[128];
        if (t) snprintf(line, sizeof line, "sdl: R2 accelerates (A) and L2 brakes (B) past %d of 255 (MKW_PS5_TRIGGER_ACCEL)", t);
        else snprintf(line, sizeof line, "sdl: L2/R2 are ZL/ZR (MKW_PS5_TRIGGER_ACCEL=1: R2 accelerates, L2 brakes)");
        ps5_log(line);
    }
    return t;
}

// MKW_PS5_TOUCH_MENU: 0 off, 1 combo, 2 flag.
static int touch_menu_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("MKW_PS5_TOUCH_MENU");
        m = !e || !*e || !strcmp(e, "combo") || !strcmp(e, "1") ? 1 : !strcmp(e, "flag") ? 2 : 0;
    }
    return m;
}

static int gyro_invert(void) {   // bit i: negate gyro axis i (MKW_PS5_GYRO_INVERT)
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("MKW_PS5_GYRO_INVERT");
        m = 0;
        for (; e && *e; e++) m |= *e == 'x' || *e == 'X' ? 1 : *e == 'y' || *e == 'Y' ? 2 : *e == 'z' || *e == 'Z' ? 4 : 0;
    }
    return m;
}

// ---- the DualSense's own features
static void lightbar_set(int s, int rgb) {
    if (rgb >= 0 && pads[s].kind == KIND_DS4_USB) ps5_ds4_usb_output(pads[s].ds4, pads[s].vib[0], pads[s].vib[1], rgb);
    if (rgb < 0 || pads[s].handle < 0) return;
    ScePadLightBarParam p = {(uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb, 0};
    int r = scePadSetLightBar(pads[s].handle, &p);
    static int logged;
    logf_limited(&logged, 8, "sdl: pad %d light bar %06x -> %#x", s, rgb, r);
}

// MKW_PS5_TRIGGERS (the layout is UNVERIFIED): a steady resistance on R2 from a fifth of its travel and a lighter one on
// L2; "rpos,rstr,lpos,lstr" sets both (position 0..9, strength 1..8; a strength of 0 leaves that trigger free). While
// it is on, SDL_RumbleGamepadTriggers (MKW_RUMBLE_TRIGGERS, the menu's trigger vibration) vibrates the triggers instead
// for its duration. "auto" (unset): on only when the triggers accelerate and brake (MKW_PS5_TRIGGER_ACCEL), since in
// the Switch layout R2 is hop and drift and a resistance there is not what the game asks for.
static int trig_on = -1, trig_cfg[4] = {2, 3, 2, 2};
static int triggers_enabled(void) {
    if (trig_on < 0) {
        const char *e = cfg_get("MKW_PS5_TRIGGERS");
        int v[4];
        if (!e || !*e || !strcmp(e, "auto")) trig_on = trigger_accel() > 0;
        else trig_on = strcmp(e, "0") != 0;
        if (trig_on && e && sscanf(e, "%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3]) == 4)
            for (int i = 0; i < 4; i++) trig_cfg[i] = v[i] < 0 ? 0 : v[i] > (i & 1 ? 8 : 9) ? (i & 1 ? 8 : 9) : v[i];
        char line[128];
        snprintf(line, sizeof line, "sdl: adaptive triggers %s (MKW_PS5_TRIGGERS=%s): R2 %d@%d, L2 %d@%d", trig_on ? "on" : "off",
                 e && *e ? e : "auto", trig_cfg[1], trig_cfg[0], trig_cfg[3], trig_cfg[2]);
        ps5_log(line);
    }
    return trig_on;
}

static void trig_command(ScePadTriggerEffectCommand *c, int pos, int str, int amp) {
    memset(c, 0, sizeof *c);
    if (amp) c->mode = PAD_TE_VIBRATION, c->u.vibration.position = 0, c->u.vibration.amplitude = (uint8_t)amp,
             c->u.vibration.frequency = 35;   // a low buzz (UNVERIFIED feel)
    else if (str) c->mode = PAD_TE_FEEDBACK, c->u.feedback.position = (uint8_t)pos, c->u.feedback.strength = (uint8_t)str;
    else c->mode = PAD_TE_OFF;
}

static void triggers_set(int s, int amp) {   // amp 0: the resistance; 1..8: vibrate both
    if (!triggers_enabled() || pads[s].handle < 0) return;
    ScePadTriggerEffectParam p;
    memset(&p, 0, sizeof p);
    p.trigger_mask = PAD_TE_MASK_L2 | PAD_TE_MASK_R2;
    trig_command(&p.command[0], trig_cfg[2], trig_cfg[3], amp);
    trig_command(&p.command[1], trig_cfg[0], trig_cfg[1], amp);
    int r = scePadSetTriggerEffect(pads[s].handle, &p);
    pads[s].trig_amp = amp;
    static int logged;
    logf_limited(&logged, 6, "sdl: pad %d trigger effect (vibration %d) -> %#x", s, amp, r);
}

// At open and again after a reconnect (a controller that comes back may have lost them; UNVERIFIED whether it does).
static void pad_features(int s, const char *why) {
    int32_t h = pads[s].handle;
    if (h < 0) {   // a DS4 on USB: only its light bar
        pads[s].vib_known = 0;
        lightbar_set(s, lightbar_rgb(s));
        return;
    }
    int vm = vibration_mode();
    int rv = vm ? scePadSetVibrationMode(h, vm) : 0;
    int rm = scePadSetMotionSensorState(h, true);
    static int logged;
    logf_limited(&logged, 8, "sdl: pad %d %s: vibration mode %d -> %#x, motion sensors -> %#x", s, why, vm, rv, rm);
    pads[s].vib_known = 0;
    pads[s].trig_until = 0, pads[s].trig_amp = 0;
    lightbar_set(s, lightbar_rgb(s));
    triggers_set(s, 0);
}

static void pad_open(int s, int32_t user) {
    static int32_t failed = -1;   // a user whose pad would not open, logged once
    int32_t h = scePadOpen(user, 0, 0, NULL), h2 = h < 0 ? scePadGetHandle(user, 0, 0) : h;
    if (h2 >= 0 || user != failed) {
        char line[128];
        snprintf(line, sizeof line, "sdl: pad of user %#x in slot %d: scePadOpen -> %#x%s", user, s, h,
                 h < 0 ? (h2 >= 0 ? ", the handle already held" : ", no handle (tried again every second)") : "");
        ps5_log(line);
    }
    if (h2 < 0) { failed = user; return; }
    if (user == failed) failed = -1;
    if (enter_circle < 0) {
        enter_circle = ps5_enter_circle() != 0;
        ps5_log(enter_circle ? "sdl: Circle confirms (system setting or MKW_PS5_ENTER_BUTTON): Cross and Circle swapped"
                             : "sdl: Cross confirms: Cross is A, Circle is B");
    }
    pads[s].user = user, pads[s].handle = h2, pads[s].reads = 0, pads[s].connected = pads[s].seen_connected = 0;
    pads[s].opens++, pads[s].kind = KIND_USER, pads[s].diagnosed = 0;
    pads[s].id = (SDL_JoystickID)(s + 1 + MAX_PADS * pads[s].opens);
    pads[s].intercepted = 0, pads[s].btn = 0, pads[s].touch_n = 0, pads[s].menu_until = 0, pads[s].rumble_until = 0;
    pads[s].chk_have = pads[s].chk_done = 0, pads[s].ts = 0;
    memset(pads[s].chk_num, 0, sizeof pads[s].chk_num), memset(pads[s].chk_den, 0, sizeof pads[s].chk_den);
    memset(pads[s].stick, 0x80, sizeof pads[s].stick), memset(pads[s].trig, 0, sizeof pads[s].trig);
    pad_features(s, "opened");
}

// A slot of its own for each DS4 ps5_ds4.c found on USB (after the users' slots and the virtual pads). pad_lock held.
static void scan_ds4(void) {
    int n = ps5_ds4_usb_count();
    for (int i = 0; i < n; i++) {
        int have = 0, s = MAX_USERS;
        for (int k = MAX_USERS; k < MAX_PADS; k++) have |= pads[k].kind == KIND_DS4_USB && pads[k].ds4 == i;
        if (have) continue;
        while (s < MAX_PADS && pads[s].kind) s++;
        if (s == MAX_PADS) return;
        pads[s].kind = KIND_DS4_USB, pads[s].ds4 = i, pads[s].handle = pads[s].user = -1, pads[s].opens++;
        pads[s].id = (SDL_JoystickID)(s + 1 + MAX_PADS * pads[s].opens);
        pads[s].connected = pads[s].seen_connected = 0, pads[s].reads = 0, pads[s].btn = 0;
        memset(pads[s].stick, 0x80, sizeof pads[s].stick), memset(pads[s].trig, 0, sizeof pads[s].trig);
        char line[96];
        snprintf(line, sizeof line, "sdl: DUALSHOCK 4 %d (USB, MKW_PS5_DS4) in slot %d", i, s);
        ps5_log(line);
    }
}

// MKW_PS5_DS4=pad: a user's pad that has not read connected in its first 120 reads (a DS4, or a pad that is off) is
// looked at once (ps5_ds4_pad_diagnose); a handle it opens that reads connected is taken instead. pad_lock held.
static void diagnose(int s) {
    if (pads[s].kind != KIND_USER || pads[s].handle < 0 || pads[s].diagnosed || pads[s].seen_connected || pads[s].reads < 120)
        return;
    pads[s].diagnosed = 1;
    int32_t h = ps5_ds4_pad_diagnose(pads[s].user, pads[s].handle);
    if (h < 0) return;
    char line[96];
    snprintf(line, sizeof line, "sdl: pad %d: the handle %#x from scePadOpenExt reads connected: taken", s, h);
    ps5_log(line);
    pads[s].handle = h;
    pad_features(s, "opened (scePadOpenExt)");
}

static void scan(void) {   // pad_lock held: each logged-in user's pad keeps its slot; the first user gets slot 0
    int32_t initial = -1;
    sceUserServiceGetInitialUser(&initial);
    int32_t users[MAX_USERS];
    int n = login_order(users, MAX_USERS);
    scan_ds4();
    for (int s = 0; s < MAX_USERS; s++) {
        diagnose(s);
        if (pads[s].handle < 0) continue;
        int found = 0;
        for (int k = 0; k < n; k++) found |= users[k] == pads[s].user;
        if (found) continue;
        char line[96];
        snprintf(line, sizeof line, "sdl: pad %d: user %#x signed out, scePadClose -> %#x", s, pads[s].user,
                 scePadClose(pads[s].handle));
        ps5_log(line);
        pads[s].handle = pads[s].user = -1, pads[s].connected = 0;
    }
    for (int k = 0; k < n; k++) {
        int have = 0;
        for (int s = 0; s < MAX_USERS; s++) have |= pads[s].handle >= 0 && pads[s].user == users[k];
        if (have) continue;
        int s = users[k] == initial ? 0 : 1;
        if (s == 0 && pads[0].handle >= 0) continue;
        while (s > 0 && s < MAX_USERS && pads[s].handle >= 0) s++;
        if (s < MAX_USERS) pad_open(s, users[k]);
    }
}

static void pads_init(void) {   // pad_lock held
    if (pads_ready) return;
    pads_ready = 1;
    for (int s = 0; s < MAX_PADS; s++) pads[s].user = pads[s].handle = -1, pads[s].kind = KIND_USER;
    user_service();
    char line[64];
    snprintf(line, sizeof line, "sdl: scePadInit -> %#x", scePadInit());
    ps5_log(line);
}

static int present(int s) { return pads[s].handle >= 0 || pads[s].kind != KIND_USER; }   // pad_lock held

// The lowest connected slot: input.c makes its gamepad player 1 (SDL_GetGamepads lists slots in order), the one whose
// Minus+Plus opens the menu.
static int first_connected(void) {
    for (int s = 0; s < MAX_PADS; s++)
        if (pads[s].handle >= 0 && pads[s].connected) return s;
    return -1;
}

// A two-finger tap: two fingers down at some point, all lifted within half a second of the first, no click.
static void touch_update(int s, uint32_t b, uint64_t now) {
    const uint8_t *d = pads[s].d;
    int n = d[PD_TOUCH_N] > 2 ? 2 : d[PD_TOUCH_N];
    if (n) {
        static int logged;
        uint16_t x, y;
        memcpy(&x, d + PD_TOUCH, 2), memcpy(&y, d + PD_TOUCH + 2, 2);
        logf_limited(&logged, 2, "sdl: pad %d touch: %d finger(s), first at %u,%u id %u (UNVERIFIED layout)", s, n, x, y,
                     d[PD_TOUCH + 4]);
        if (!pads[s].touch_n) pads[s].touch_t0 = now, pads[s].touch_max = 0, pads[s].touch_click = 0;
        if (n > pads[s].touch_max) pads[s].touch_max = n;
        if (b & BTN_TOUCHPAD) pads[s].touch_click = 1;
    } else if (pads[s].touch_n && pads[s].touch_max >= 2 && !pads[s].touch_click && now - pads[s].touch_t0 < 500000000ull) {
        int mode = touch_menu_mode();
        static int logged;
        if (mode) logf_limited(&logged, 4, "sdl: pad %d two-finger tap: the menu (MKW_PS5_TOUCH_MENU=%s)", s,
                               mode == 1 ? "combo" : "flag");
        if (mode == 1 && s == first_connected()) pads[s].menu_until = now + 150000000ull;
        if (mode == 2) plat_xchg32(&touch_menu_pending, 1);
    }
    pads[s].touch_n = n;
}

int ps5_pad_touch_menu(void) { return plat_xchg32(&touch_menu_pending, 0) != 0; }

// The gyro against the accelerometer: lying still or moved slowly, the measured "up" a turns in the pad's frame as
// da/dt = -w x a. Over samples near 1 G with some rotation, each of the 8 sign choices of w is scored by
// sum(da . p) / sum(p . p) with p the predicted change: 1.0 for the right one. Logged once, after enough rotation.
static void gyro_check(int s) {
    const uint8_t *d = pads[s].d;
    uint64_t ts;
    float a[3], w[3];
    memcpy(&ts, d + PD_TIME, 8), memcpy(a, d + PD_ACCEL, sizeof a), memcpy(w, d + PD_GYRO, sizeof w);
    if (pads[s].chk_done || ts == pads[s].ts) return;
    double dt = (double)(ts - pads[s].ts) / 1e6;
    int prev = pads[s].chk_have;
    float a0[3] = {pads[s].acc0[0], pads[s].acc0[1], pads[s].acc0[2]};
    pads[s].ts = ts, pads[s].chk_have = 1;
    memcpy(pads[s].acc0, a, sizeof a);
    if (!prev || !(dt > 0.0005 && dt < 0.05)) return;
    double n1 = sqrt((double)a[0] * a[0] + (double)a[1] * a[1] + (double)a[2] * a[2]);
    double n0 = sqrt((double)a0[0] * a0[0] + (double)a0[1] * a0[1] + (double)a0[2] * a0[2]);
    double wn = sqrt((double)w[0] * w[0] + (double)w[1] * w[1] + (double)w[2] * w[2]);
    if (fabs(n1 - 1) > 0.15 || fabs(n0 - 1) > 0.15 || wn < 0.5 || wn > 20) return;
    double m[3], da[3];
    for (int i = 0; i < 3; i++) m[i] = 0.5 * ((double)a[i] + a0[i]), da[i] = (double)a[i] - a0[i];
    for (int c = 0; c < 8; c++) {
        double v[3], p[3];
        for (int i = 0; i < 3; i++) v[i] = c >> i & 1 ? -(double)w[i] : (double)w[i];
        p[0] = -(v[1] * m[2] - v[2] * m[1]) * dt;
        p[1] = -(v[2] * m[0] - v[0] * m[2]) * dt;
        p[2] = -(v[0] * m[1] - v[1] * m[0]) * dt;
        pads[s].chk_num[c] += da[0] * p[0] + da[1] * p[1] + da[2] * p[2];
        pads[s].chk_den[c] += p[0] * p[0] + p[1] * p[1] + p[2] * p[2];
    }
    if (pads[s].chk_den[0] < 0.02) return;
    pads[s].chk_done = 1;
    int best = 0;
    for (int c = 1; c < 8; c++)
        if (pads[s].chk_num[c] / pads[s].chk_den[c] > pads[s].chk_num[best] / pads[s].chk_den[best]) best = c;
    char flip[4] = "", line[200];
    int k = 0;
    for (int i = 0; i < 3; i++)
        if (best >> i & 1) flip[k++] = (char)('x' + i);
    flip[k] = 0;
    snprintf(line, sizeof line, "sdl: pad %d gyro check: as read %.2f, best %s %.2f (1.00 = agrees with the accelerometer; "
             "%s%s)", s, pads[s].chk_num[0] / pads[s].chk_den[0], best ? flip : "as read",
             pads[s].chk_num[best] / pads[s].chk_den[best], best ? "MKW_PS5_GYRO_INVERT=" : "no inversion needed", flip);
    ps5_log(line);
}

// What the game sees of a fresh sample: nothing while the system has the pad; the triggers as A and B under
// MKW_PS5_TRIGGER_ACCEL (the face button the layout makes A, see input_pad_layout); the touch menu's Minus+Plus.
static void pad_derive(int s, uint64_t now) {
    const uint8_t *d = pads[s].d;
    uint32_t b;
    memcpy(&b, d, 4);
    int icpt = (b & BTN_INTERCEPTED) != 0;
    if (icpt != pads[s].intercepted) {
        static int logged;
        logf_limited(&logged, 8, icpt ? "sdl: pad %d is the system's (home screen or a dialog): neutral input"
                                      : "sdl: pad %d is back from the system", s);
        pads[s].intercepted = icpt;
    }
    if (icpt) {
        pads[s].btn = 0, pads[s].touch_n = 0, pads[s].menu_until = 0;
        memset(pads[s].stick, 0x80, sizeof pads[s].stick), memset(pads[s].trig, 0, sizeof pads[s].trig);
        return;
    }
    memcpy(pads[s].stick, d + PD_STICKS, 4);
    pads[s].trig[0] = d[PD_TRIGGERS], pads[s].trig[1] = d[PD_TRIGGERS + 1];
    touch_update(s, b, now);
    gyro_check(s);
    if (enter_circle == 1 && ((b & BTN_CROSS) != 0) != ((b & BTN_CIRCLE) != 0)) b ^= BTN_CROSS | BTN_CIRCLE;
    // From here BTN_CROSS is SDL's south button and BTN_CIRCLE east, whichever physical button they came from.
    int t = trigger_accel();
    if (t) {
        int nintendo = input_pad_layout() == 0;   // PAD_LAYOUT_NINTENDO: A is east, B south
        uint32_t a_btn = nintendo ? BTN_CIRCLE : BTN_CROSS, b_btn = nintendo ? BTN_CROSS : BTN_CIRCLE;
        if (pads[s].trig[1] >= t) b |= a_btn;
        if (pads[s].trig[0] >= t) b |= b_btn;
        pads[s].trig[0] = pads[s].trig[1] = 0;
        b &= ~(uint32_t)(BTN_L2 | BTN_R2);
    }
    if (pads[s].menu_until > now) b |= BTN_TOUCHPAD | BTN_OPTIONS;   // Minus and Plus
    else pads[s].menu_until = 0;
    pads[s].btn = b;
}

static void vib_send(int s, uint8_t large, uint8_t small) {
    if (pads[s].kind == KIND_DS4_USB) ps5_ds4_usb_output(pads[s].ds4, large, small, -1);
    if (pads[s].handle < 0) { pads[s].vib[0] = large, pads[s].vib[1] = small, pads[s].vib_known = pads[s].kind == KIND_DS4_USB; return; }
    if (pads[s].vib_known && pads[s].vib[0] == large && pads[s].vib[1] == small) return;   // a system call saved
    uint8_t v[2] = {large, small};
    int r = scePadSetVibration(pads[s].handle, v);
    pads[s].vib[0] = large, pads[s].vib[1] = small, pads[s].vib_known = r == 0;
    static int logged;
    if (large || small) logf_limited(&logged, 2, "sdl: pad %d vibration %u/%u -> %#x", s, large, small, r);
}

static void read_all(void) {   // pad_lock held
    uint64_t now = plat_now_ns();
    if (!scan_ns || now - scan_ns > 1000000000ull) scan_ns = now, scan();
    for (int s = 0; s < MAX_PADS; s++) {
        if (pads[s].kind == KIND_VIRTUAL || (pads[s].handle < 0 && pads[s].kind != KIND_DS4_USB)) continue;
        uint8_t d[512] = {0};
        int ds4 = pads[s].kind == KIND_DS4_USB;
        int r = ds4 ? 0 : scePadReadState(pads[s].handle, d);
        int conn = ds4 ? ps5_ds4_usb_read(pads[s].ds4, d) : r == 0 && d[PD_CONNECTED];
        if (pads[s].reads < 3) {
            char hex[3 * 80 + 96];
            int k = snprintf(hex, sizeof hex, "sdl: pad %d read %d -> %#x, connected %d:", s, pads[s].reads, r, conn);
            for (int i = 0; i < 80 && k < (int)sizeof hex - 4; i++) k += snprintf(hex + k, sizeof hex - (size_t)k, " %02x", d[i]);
            ps5_log(hex);
        }
        pads[s].reads++;
        if (conn != pads[s].connected && pads[s].seen_connected) {
            static int logged;
            logf_limited(&logged, 16, "sdl: pad %d %s (read -> %#x)", s, conn ? "reconnected" : "disconnected", r);
        }
        if (conn && !pads[s].connected && (pads[s].seen_connected || ds4)) pad_features(s, "reconnected");
        pads[s].connected = conn;
        pads[s].seen_connected |= conn;
        if (conn) {
            memcpy(pads[s].d, d, PD_SIZE);
            pad_derive(s, now);
        } else {
            pads[s].btn = 0, pads[s].touch_n = 0;
            memset(pads[s].stick, 0x80, sizeof pads[s].stick), memset(pads[s].trig, 0, sizeof pads[s].trig);
        }
        if (pads[s].rumble_until && now >= pads[s].rumble_until) {
            vib_send(s, 0, 0);
            pads[s].rumble_until = 0;
        }
        if (pads[s].trig_until && now >= pads[s].trig_until) {
            pads[s].trig_until = 0;
            if (pads[s].trig_amp) triggers_set(s, 0);
        }
    }
}

bool SDL_Init(SDL_InitFlags flags) { return SDL_InitSubSystem(flags); }

bool SDL_InitSubSystem(SDL_InitFlags flags) {
    if (flags & SDL_INIT_GAMEPAD) {
        plat_mutex_lock(&pad_lock);
        pads_init();
        read_all();
        plat_mutex_unlock(&pad_lock);
    }
    if (flags & SDL_INIT_AUDIO) user_service();
    return true;
}

void SDL_QuitSubSystem(SDL_InitFlags flags) { (void)flags; }

SDL_JoystickID *SDL_GetGamepads(int *count) {
    SDL_JoystickID *ids = calloc(MAX_PADS + 1, sizeof *ids);
    int n = 0;
    plat_mutex_lock(&pad_lock);
    pads_init();
    for (int s = 0; s < MAX_PADS; s++)
        if (present(s) && pads[s].connected && ids) ids[n++] = pads[s].id;
    plat_mutex_unlock(&pad_lock);
    if (count) *count = n;
    return ids;
}

SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID id) {
    if (!id) return NULL;
    int s = (int)((id - 1) % MAX_PADS);
    SDL_Gamepad *g = NULL;
    plat_mutex_lock(&pad_lock);
    if (present(s) && pads[s].id == id) g = &pads[s].g[pads[s].opens & 1], g->slot = s, g->id = id;
    plat_mutex_unlock(&pad_lock);
    return g;
}
void SDL_CloseGamepad(SDL_Gamepad *g) { (void)g; }

// pad_lock held: g is the gamepad its slot holds now (not one of a user who signed out).
static int live(SDL_Gamepad *g) { return g && present(g->slot) && pads[g->slot].id == g->id; }

bool SDL_GamepadConnected(SDL_Gamepad *g) {
    if (!g) return false;
    plat_mutex_lock(&pad_lock);
    int c = live(g) && pads[g->slot].connected;
    plat_mutex_unlock(&pad_lock);
    return c;
}

SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *g) { return g ? g->id : 0; }
const char *SDL_GetGamepadName(SDL_Gamepad *g) {
    int k = g ? pads[g->slot].kind : KIND_USER;
    return k == KIND_VIRTUAL ? "MKW virtual gamepad" : k == KIND_DS4_USB ? "DUALSHOCK 4 (USB)" : "DualSense Wireless Controller";
}

// MKW_PAD_FAKE / MKW_VIRTUAL_PADS (input.c): a pad in the first free slot after the users', connected from now on, with
// no input of its own (input.c's script lines for its player, or MKW_PAD_FAKE_MIRROR, press for it).
SDL_JoystickID SDL_AttachVirtualJoystick(const SDL_VirtualJoystickDesc *desc) {
    (void)desc;
    SDL_JoystickID id = 0;
    plat_mutex_lock(&pad_lock);
    pads_init();
    int s = MAX_USERS;
    while (s < MAX_PADS && pads[s].kind) s++;
    if (s < MAX_PADS) {
        pads[s].kind = KIND_VIRTUAL, pads[s].handle = pads[s].user = -1, pads[s].opens++;
        pads[s].id = id = (SDL_JoystickID)(s + 1 + MAX_PADS * pads[s].opens);
        pads[s].connected = pads[s].seen_connected = 1, pads[s].btn = 0;
        memset(pads[s].stick, 0x80, sizeof pads[s].stick), memset(pads[s].trig, 0, sizeof pads[s].trig);
        char line[64];
        snprintf(line, sizeof line, "sdl: virtual pad in slot %d", s);
        ps5_log(line);
    } else {
        set_err("no free pad slot for a virtual pad");
    }
    plat_mutex_unlock(&pad_lock);
    return id;
}
SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad *g) { return g ? 1 : 0; }

bool SDL_GetBooleanProperty(SDL_PropertiesID props, const char *name, bool def) {
    if (props && !strcmp(name, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN)) return true;
    return def;
}

SDL_GamepadButtonLabel SDL_GetGamepadButtonLabel(SDL_Gamepad *g, SDL_GamepadButton b) {
    (void)g;
    int swap = enter_circle == 1;   // set at the first pad open, before input.c can open a gamepad
    return b == SDL_GAMEPAD_BUTTON_SOUTH ? (swap ? SDL_GAMEPAD_BUTTON_LABEL_CIRCLE : SDL_GAMEPAD_BUTTON_LABEL_CROSS)
         : b == SDL_GAMEPAD_BUTTON_EAST ? (swap ? SDL_GAMEPAD_BUTTON_LABEL_CROSS : SDL_GAMEPAD_BUTTON_LABEL_CIRCLE)
         : b == SDL_GAMEPAD_BUTTON_WEST ? SDL_GAMEPAD_BUTTON_LABEL_SQUARE
         : b == SDL_GAMEPAD_BUTTON_NORTH ? SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE
         : SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
}

void SDL_UpdateGamepads(void) {
    plat_mutex_lock(&pad_lock);
    pads_init();
    read_all();
    plat_mutex_unlock(&pad_lock);
}

bool SDL_GetGamepadButton(SDL_Gamepad *g, SDL_GamepadButton b) {
    if (!g) return false;
    static const uint32_t bit[SDL_GAMEPAD_BUTTON_COUNT] = {
        [SDL_GAMEPAD_BUTTON_SOUTH] = BTN_CROSS, [SDL_GAMEPAD_BUTTON_EAST] = BTN_CIRCLE,
        [SDL_GAMEPAD_BUTTON_WEST] = BTN_SQUARE, [SDL_GAMEPAD_BUTTON_NORTH] = BTN_TRIANGLE,
        [SDL_GAMEPAD_BUTTON_BACK] = BTN_TOUCHPAD, [SDL_GAMEPAD_BUTTON_START] = BTN_OPTIONS,
        [SDL_GAMEPAD_BUTTON_LEFT_STICK] = BTN_L3, [SDL_GAMEPAD_BUTTON_RIGHT_STICK] = BTN_R3,
        [SDL_GAMEPAD_BUTTON_LEFT_SHOULDER] = BTN_L1, [SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER] = BTN_R1,
        [SDL_GAMEPAD_BUTTON_DPAD_UP] = BTN_UP, [SDL_GAMEPAD_BUTTON_DPAD_DOWN] = BTN_DOWN,
        [SDL_GAMEPAD_BUTTON_DPAD_LEFT] = BTN_LEFT, [SDL_GAMEPAD_BUTTON_DPAD_RIGHT] = BTN_RIGHT,
        [SDL_GAMEPAD_BUTTON_TOUCHPAD] = BTN_TOUCHPAD};
    if (b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT || !bit[b]) return false;
    plat_mutex_lock(&pad_lock);
    int on = live(g) && (pads[g->slot].btn & bit[b]) != 0;
    plat_mutex_unlock(&pad_lock);
    return on;
}

// Sticks 0..255 (centre ~128, down 255, as SDL's +y) to -32768..32767; triggers 0..255 to 0..32767.
Sint16 SDL_GetGamepadAxis(SDL_Gamepad *g, SDL_GamepadAxis a) {
    if (!g || a < 0 || a >= SDL_GAMEPAD_AXIS_COUNT) return 0;
    plat_mutex_lock(&pad_lock);
    int v = 0;
    if (live(g)) {
        const uint8_t *st = pads[g->slot].stick, *tr = pads[g->slot].trig;
        v = a <= SDL_GAMEPAD_AXIS_RIGHTY ? ((int)st[a] - 128) * 256 + (st[a] > 128 ? st[a] - 128 : 0)
                                         : (int)tr[a - SDL_GAMEPAD_AXIS_LEFT_TRIGGER] * 32767 / 255;
    }
    plat_mutex_unlock(&pad_lock);
    return (Sint16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

// The game's HD rumble arrives here as two motors (sdk/ov/ov_input.c splits each band by frequency, 160 Hz and below
// to the large motor, 320 Hz and up to the small one, then MKW_RUMBLE_CURVE and MKW_RUMBLE_STRENGTH); the DualSense
// renders them with its voice coils in the two-motor mode (MKW_PS5_VIBRATION_MODE). Sent only when they change.
bool SDL_RumbleGamepad(SDL_Gamepad *g, Uint16 low, Uint16 high, Uint32 ms) {
    if (!g) return false;
    plat_mutex_lock(&pad_lock);
    int ok = 0, s = g->slot;
    if (live(g)) {
        vib_send(s, (uint8_t)(low >> 8), (uint8_t)(high >> 8));
        ok = pads[s].vib_known;
        pads[s].rumble_until = (low || high) && ms ? plat_now_ns() + (uint64_t)ms * 1000000u : 0;
    }
    plat_mutex_unlock(&pad_lock);
    return ok;
}

// Only with the adaptive triggers on: both triggers vibrate with the stronger value (amplitude 1..8), sent only when
// it changes (a call per frame would cost a system call each); the resistance comes back when ms runs out or on 0.
bool SDL_RumbleGamepadTriggers(SDL_Gamepad *g, Uint16 l, Uint16 r, Uint32 ms) {
    if (!g) return false;
    plat_mutex_lock(&pad_lock);
    int s = g->slot, ok = 0;
    if (live(g) && triggers_enabled()) {
        unsigned v = l > r ? l : r;
        int amp = ms ? (int)((v * 8u + 65534u) / 65535u) : 0;
        if (amp != pads[s].trig_amp) triggers_set(s, amp);
        pads[s].trig_until = amp ? plat_now_ns() + (uint64_t)ms * 1000000u : 0;
        ok = 1;
    }
    plat_mutex_unlock(&pad_lock);
    return ok;
}

bool SDL_SetGamepadLED(SDL_Gamepad *g, Uint8 red, Uint8 green, Uint8 blue) {
    if (!g) return false;
    plat_mutex_lock(&pad_lock);
    int s = g->slot, ok = live(g) && lightbar_rgb(s) >= 0;
    if (ok) lightbar_set(s, red << 16 | green << 8 | blue);
    plat_mutex_unlock(&pad_lock);
    return ok;
}

bool SDL_GamepadHasSensor(SDL_Gamepad *g, SDL_SensorType t) { return g && (t == SDL_SENSOR_ACCEL || t == SDL_SENSOR_GYRO); }
bool SDL_SetGamepadSensorEnabled(SDL_Gamepad *g, SDL_SensorType t, bool on) { (void)on; return SDL_GamepadHasSensor(g, t); }
float SDL_GetGamepadSensorDataRate(SDL_Gamepad *g, SDL_SensorType t) { (void)g, (void)t; return 250.0f; }   // UNVERIFIED

// Acceleration in G at +28 and angular velocity in rad/s at +40, in the controller's frame, which is SDL's gamepad frame
// (x right, y up out of the face, z toward the player): a pad lying still reads y = +1 G, the push against gravity as
// SDL has it (the console's raw reads). The gyro's signs are UNVERIFIED (the "gyro check" line; MKW_PS5_GYRO_INVERT).
// input.c turns both into the Switch frame (input_motion_axes).
bool SDL_GetGamepadSensorData(SDL_Gamepad *g, SDL_SensorType t, float *data, int n) {
    if (!SDL_GamepadHasSensor(g, t) || n < 3) return false;
    plat_mutex_lock(&pad_lock);
    float v[3] = {0, 0, 0};
    int ok = live(g);
    if (ok) memcpy(v, pads[g->slot].d + (t == SDL_SENSOR_ACCEL ? PD_ACCEL : PD_GYRO), sizeof v);
    int inv = t == SDL_SENSOR_GYRO ? gyro_invert() : 0;
    plat_mutex_unlock(&pad_lock);
    float k = t == SDL_SENSOR_ACCEL ? SDL_STANDARD_GRAVITY : 1.0f;
    for (int i = 0; i < 3; i++) data[i] = (inv >> i & 1 ? -v[i] : v[i]) * k;
    return ok;
}

// ---- audio
// The stream: a thread pulls 256-frame grains from the mixer's callback and hands them to one port of the system output.
// - Stereo (the mixer asks for 2 channels): 48 kHz S16 stereo (format 1), as since D-047.
// - 5.1 (the mixer asks for 6: MKW_PS5_AUDIO_CHANNELS auto|8, audio/audio_mixer.c; ours, D-066): an 8-channel port,
//   float (format 5, FLOAT_8CH) or S16 (format 2, S16_8CH) when that open fails, in the PS4 SDK's native order
//   L R C LFE Ls Rs Le Re (the order of the SDK's per-channel volume flags as public homebrew SDKs and shadPS4 name
//   them; the _STD formats 6/7 swap the last two pairs): the game's FL FR FC LFE RL RR go to the first six slots and
//   Le Re stay silent. MKW_PS5_AUDIO_REAR=back puts the rear pair on Le Re instead, both on all four. The system mixes
//   the port down to what the user has (TV, headphones, receiver). Format numbers and order UNVERIFIED on the PS5: the
//   "sdl: audio port" line says what opened; if this open fails the mixer falls back to stereo.
// Pacing (D-066): the thread hands a grain over no more than MKW_PS5_AUDIO_AHEAD_MS (default 40, 5..200) ahead of the
// clock. When sceAudioOutOutput blocks (took >= 0.5 ms: the port holds a grain and waits for the one before), the next
// call is made only MKW_PS5_AUDIO_SPIN_US (default 1000; 0 = straight away as before) before the port can take it, so
// the thread does not spin inside the call for most of every grain (run 24: ~65% of a core there). Sleeps are plain
// nanosleep (no yield loop: a system call costs ~22 us on this console). Found later than the audio it handed over
// (the system ran dry: an audible gap, counted as "late"), it starts the count again from now instead of rushing
// grains out. Once a minute "sdl: audio minute N: ..." gives grains, late grains and the worst lateness, the blocking
// and slowest Output calls, errors and the port state (sceAudioOutGetPortState: layout UNVERIFIED, logged as read).
#define GRAIN 256u
enum { AO_FMT_S16_STEREO = 1, AO_FMT_S16_8CH = 2, AO_FMT_FLOAT_8CH = 5 };
struct SDL_AudioStream {
    SDL_AudioStreamCallback cb;
    void *user;
    int handle, rate, nch, format;   // nch: the mixer's channels (2 or 6); format: the port's
    float buf[6 * GRAIN];
    uint32_t have;   // frames in buf
    volatile int32_t run;
    PlatThread *thread;
};
int sceAudioOutClose(int32_t handle);
// PS4 SDK layout as public homebrew SDKs and shadPS4 give it (UNVERIFIED on the PS5; read into a larger buffer):
// u16 output (bits: 1 primary, 2 secondary, 4 tertiary, 0x40 headphone, 0x80 external), u8 channels, u8 reserved,
// s16 volume, u16 reroute counter, u64 flags, u64 reserved[2].
typedef struct { uint16_t output; uint8_t channel, reserved; int16_t volume; uint16_t reroute; uint64_t flag, rsv[2]; } AoPortState;
int sceAudioOutGetPortState(int32_t handle, void *state);

static int port_state(int h, AoPortState *st) {
    union { AoPortState s; uint8_t pad[128]; } u;
    memset(&u, 0, sizeof u);
    int r = sceAudioOutGetPortState(h, &u);
    *st = u.s;
    return r;
}

bool SDL_PutAudioStreamData(SDL_AudioStream *s, const void *data, int len) {
    uint32_t bpf = (uint32_t)s->nch * sizeof(float), frames = (uint32_t)len / bpf, room = GRAIN - s->have;
    if (frames > room) frames = room;
    memcpy(s->buf + (size_t)s->nch * s->have, data, (size_t)frames * bpf);
    s->have += frames;
    return true;
}

static inline float clip1(float v) { return v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v; }

// The grain in buf (s->have frames, zeros after) in the port's format: 2 -> S16 stereo; 6 -> 8 channels.
static void grain_convert(SDL_AudioStream *s, void *out, int rear) {
    if (s->format == AO_FMT_S16_STEREO) {
        int16_t *o = out;
        for (uint32_t i = 0; i < 2 * GRAIN; i++) o[i] = (int16_t)lrintf(clip1(i < 2 * s->have ? s->buf[i] : 0.0f) * 32767.0f);
        return;
    }
    float f[8];
    for (uint32_t i = 0; i < GRAIN; i++) {
        const float *x = s->buf + 6 * (size_t)i;
        int live = i < s->have;
        for (int c = 0; c < 4; c++) f[c] = live ? x[c] : 0.0f;
        float rl = live ? x[4] : 0.0f, rr = live ? x[5] : 0.0f;
        if (rear == 1) f[4] = f[5] = 0, f[6] = rl, f[7] = rr;                                   // back: Le Re
        else if (rear == 2) f[4] = f[6] = rl * 0.7071f, f[5] = f[7] = rr * 0.7071f;              // both
        else f[4] = rl, f[5] = rr, f[6] = f[7] = 0;                                              // surround: Ls Rs
        if (s->format == AO_FMT_FLOAT_8CH) {
            float *o = (float *)out + 8 * (size_t)i;
            for (int c = 0; c < 8; c++) o[c] = clip1(f[c]);
        } else {
            int16_t *o = (int16_t *)out + 8 * (size_t)i;
            for (int c = 0; c < 8; c++) o[c] = (int16_t)lrintf(clip1(f[c]) * 32767.0f);
        }
    }
}

static void audio_main(void *arg) {
    SDL_AudioStream *s = arg;
    int prio = scePthreadSetprio(pthread_self(), 256);   // above the game's threads (PS4 scale, UNVERIFIED here)
    char line[400];
    snprintf(line, sizeof line, "sdl: audio thread priority 256 -> %#x", prio);
    ps5_log(line);
    static float out[8 * GRAIN];   // big enough for every format (float 8ch); this thread's only
    const uint64_t grain_ns = (uint64_t)GRAIN * 1000000000ull / 48000;
    const uint64_t ahead_ns = (uint64_t)env_int("MKW_PS5_AUDIO_AHEAD_MS", 40, 5, 200) * 1000000ull;
    const uint64_t spin_ns = (uint64_t)env_int("MKW_PS5_AUDIO_SPIN_US", 1000, 0, 5000) * 1000ull;
    const char *re = cfg_get("MKW_PS5_AUDIO_REAR");
    const int rear = re && !strcmp(re, "back") ? 1 : re && !strcmp(re, "both") ? 2 : 0;
    uint64_t due = plat_now_ns(), last_ret = 0, minute_at = due + 60000000000ull, minute = 0;
    int blocked = 0;
    uint64_t grains = 0, late = 0, late_max = 0, blocks = 0, call_max = 0, call_sum = 0, errors = 0, errors_all = 0;
    while (__atomic_load_n(&s->run, __ATOMIC_ACQUIRE)) {
        uint64_t now = plat_now_ns(), wake = 0;
        if (due > now + ahead_ns) wake = due - ahead_ns;
        if (blocked && spin_ns && last_ret + grain_ns - spin_ns > wake) wake = last_ret + grain_ns - spin_ns;
        if (wake > now) plat_wait_ns(wake - now), now = plat_now_ns();
        if (now > due + grain_ns) {   // the system has played everything handed over: a gap of about now - due
            late++;
            if (now - due > late_max) late_max = now - due;
            due = now;
        }
        due += grain_ns;
        s->have = 0;
        s->cb(s->user, s, (int)(GRAIN * (uint32_t)s->nch * sizeof(float)), (int)(GRAIN * (uint32_t)s->nch * sizeof(float)));
        vk_video_audio(s->buf, s->nch, s->have);   // MKW_VIDEO_AUDIO (vk_video.c): a copy for the recording
        grain_convert(s, out, rear);
        uint64_t t0 = plat_now_ns();
        int r = sceAudioOutOutput(s->handle, out);
        uint64_t t1 = plat_now_ns(), took = t1 - t0;
        grains++, call_sum += took;
        if (took > call_max) call_max = took;
        last_ret = t1;
        blocked = r >= 0 && took >= 500000;
        if (blocked) {   // the port took this grain when the one before it started playing: it wants the next a grain
            blocks++;    // from now and runs dry a grain after that (the hardware's clock, not ours)
            due = t1 + grain_ns;
        }
        if (r < 0) {
            errors++;
            if (errors_all++ < 5) {
                snprintf(line, sizeof line, "sdl: sceAudioOutOutput -> %#x (grain %llu)", r, (unsigned long long)grains);
                ps5_log(line);
            }
            plat_wait_ns(grain_ns);
        }
        if (t1 >= minute_at) {
            AoPortState st;
            int ps = port_state(s->handle, &st);
            snprintf(line, sizeof line,
                     "sdl: audio minute %llu: %llu grains, late %llu (worst %.1f ms behind), Output blocked %llu, mean %.2f ms, "
                     "max %.2f ms, errors %llu; port %s state %#x: output %#x, channels %u, reroutes %u",
                     (unsigned long long)++minute, (unsigned long long)grains, (unsigned long long)late,
                     (double)late_max / 1e6, (unsigned long long)blocks, grains ? (double)call_sum / (double)grains / 1e6 : 0.0,
                     (double)call_max / 1e6, (unsigned long long)errors, s->nch == 6 ? "8ch" : "stereo", ps, st.output,
                     st.channel, st.reroute);
            ps5_log(line);
            grains = late = late_max = blocks = call_max = call_sum = errors = 0;
            minute_at = t1 + 60000000000ull;
        }
    }
}

// sceAudioOutOpen for the system user (255), then the user who started the title.
static int port_open(uint32_t format) {
    int h = sceAudioOutOpen(255, 0, 0, GRAIN, 48000, format);   // the main port
    if (h < 0) {
        int32_t u = -1;
        if (!sceUserServiceGetInitialUser(&u)) h = sceAudioOutOpen(u, 0, 0, GRAIN, 48000, format);
    }
    return h;
}

SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID devid, const SDL_AudioSpec *spec,
                                           SDL_AudioStreamCallback cb, void *user) {
    (void)devid;
    if (!spec || spec->format != SDL_AUDIO_F32 || (spec->channels != 2 && spec->channels != 6) || spec->freq != 48000 || !cb) {
        set_err("the console's output takes 48 kHz float stereo or 5.1 through a callback only");
        return NULL;
    }
    user_service();
    static int init_done, init_result;
    if (!init_done) init_result = sceAudioOutInit(), init_done = 1;
    char line[200];
    int h, format;
    if (spec->channels == 6) {
        format = AO_FMT_FLOAT_8CH;
        int hf = h = port_open(AO_FMT_FLOAT_8CH);
        if (hf < 0) format = AO_FMT_S16_8CH, h = port_open(AO_FMT_S16_8CH);
        if (hf >= 0) snprintf(line, sizeof line, "sdl: sceAudioOutInit %#x, 8-channel float port -> %#x", init_result, h);
        else snprintf(line, sizeof line, "sdl: sceAudioOutInit %#x, 8-channel float port -> %#x, 8-channel S16 port -> %#x",
                      init_result, hf, h);
    } else {
        format = AO_FMT_S16_STEREO;
        h = port_open(AO_FMT_S16_STEREO);
        snprintf(line, sizeof line, "sdl: sceAudioOutInit %#x, sceAudioOutOpen -> %#x", init_result, h);
    }
    ps5_log(line);
    if (h < 0) {
        set_err(spec->channels == 6 ? "no 8-channel port" : "sceAudioOutOpen failed");
        return NULL;
    }
    AoPortState st;
    int ps = port_state(h, &st);
    snprintf(line, sizeof line, "sdl: audio port %#x format %d (%s): state %#x, output %#x, channels %u, volume %d, reroutes %u",
             h, format, format == AO_FMT_FLOAT_8CH ? "float 8ch" : format == AO_FMT_S16_8CH ? "S16 8ch" : "S16 stereo",
             ps, st.output, st.channel, st.volume, st.reroute);
    ps5_log(line);
    SDL_AudioStream *s = calloc(1, sizeof *s);
    if (!s) {
        sceAudioOutClose(h);
        set_err("out of memory");
        return NULL;
    }
    s->cb = cb, s->user = user, s->handle = h, s->rate = spec->freq, s->nch = spec->channels, s->format = format;
    return s;
}

bool SDL_ResumeAudioStreamDevice(SDL_AudioStream *s) {
    if (s->thread) return true;
    s->run = 1;
    s->thread = plat_thread_new(audio_main, s, "audio out");
    return s->thread != NULL;
}

void SDL_DestroyAudioStream(SDL_AudioStream *s) {
    if (!s) return;
    if (s->thread) {
        __atomic_store_n(&s->run, 0, __ATOMIC_RELEASE);
        plat_thread_join(s->thread);
    }
    if (s->handle >= 0) sceAudioOutClose(s->handle);
    free(s);
}

SDL_AudioDeviceID SDL_GetAudioStreamDevice(SDL_AudioStream *s) { return s ? 1 : 0; }
const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID devid) { return devid ? "PS5 audio out" : NULL; }
