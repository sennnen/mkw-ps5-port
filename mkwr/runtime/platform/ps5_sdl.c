// platform/ps5/SDL3/SDL.h on the console: gamepads over libScePad, the audio stream over libSceAudioOut. Ours (D-054).
//
// Gamepads: one per logged-in user, the user who started the title first (sceUserServiceGetInitialUser), the others
// in the order the system lists them; ids are slot + 1. The pad library's prototypes, constants and the ScePadData
// layout are the public PS4/PS5 homebrew ones the earlier PS5 runtime used (D-044; UNVERIFIED in parts: the first
// reads of each pad are logged raw). The face buttons report their PlayStation labels, so the game's button icons
// and input.c's layout follow (Cross is south, as SDL maps a DualSense). The light bar is set as each pad opens
// (MKW_PS5_LIGHTBAR, default red) and the adaptive triggers when MKW_PS5_TRIGGERS asks (default off, UNVERIFIED layout).
//
// Audio: a thread pulls 256-frame grains from the stream's callback and hands them to one port of the system output
// (48 kHz, 16-bit stereo; sceAudioOutOutput blocks until the previous grain is taken, which paces it), as the earlier
// runtime did (D-047).
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "SDL3/SDL.h"
#include "platform.h"
#include "ps5_int.h"

int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t type, int32_t index, const void *param);
int scePadClose(int32_t handle);
int scePadReadState(int32_t handle, void *data);
int scePadSetVibration(int32_t handle, const void *param);   // {u8 large motor, u8 small motor}
int scePadSetMotionSensorState(int32_t handle, bool enable);
// The light bar: {r, g, b, reserved}, as the PS4 homebrew headers have it (OpenOrbis OrbisPadColor; UNVERIFIED on the
// PS5's libScePad, which exports the same name).
typedef struct { uint8_t r, g, b, reserved; } ScePadLightBarParam;
int scePadSetLightBar(int32_t handle, const ScePadLightBarParam *param);
// The adaptive triggers (DualSense only). No header for them on this Mac: the layout below is the one public
// reverse-engineered PS5 headers give (written from that description, not copied), UNVERIFIED, so MKW_PS5_TRIGGERS is
// off by default. Per trigger a 4-byte mode, 4 bytes of padding and a 48-byte parameter union; positions 0..9 along the
// travel, feedback strength 1..8, vibration amplitude 1..8 and frequency 1..255 Hz.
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
SDL_JoystickID SDL_AttachVirtualJoystick(const SDL_VirtualJoystickDesc *desc) {
    (void)desc;
    set_err("no virtual joysticks on the console");
    return 0;
}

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

// ---- gamepads
#define MAX_PADS 4
enum { PAD_L3 = 0x2, PAD_R3 = 0x4, PAD_OPTIONS = 0x8, PAD_UP = 0x10, PAD_RIGHT = 0x20, PAD_DOWN = 0x40,
       PAD_LEFT = 0x80, PAD_L2 = 0x100, PAD_R2 = 0x200, PAD_L1 = 0x400, PAD_R1 = 0x800, PAD_TRIANGLE = 0x1000,
       PAD_CIRCLE = 0x2000, PAD_CROSS = 0x4000, PAD_SQUARE = 0x8000, PAD_TOUCHPAD = 0x100000 };

struct SDL_Gamepad {
    int slot;
};

static struct {
    int32_t user, handle;
    int reads, connected;
    uint8_t d[512];          // the last ScePadData
    uint64_t rumble_until;   // ns; 0 none
    uint64_t trig_until;     // ns: the trigger vibration (SDL_RumbleGamepadTriggers) ends, back to the resistance; 0 none
    int trig_amp;            // the trigger vibration amplitude last sent (1..8), 0 the resistance
    SDL_Gamepad g;
} pads[MAX_PADS];
static PlatMutex pad_lock = PLAT_MUTEX_INIT;
static int pads_ready;
static uint64_t scan_ns;

// ---- the DualSense's own features (read once, under pad_lock)
// MKW_PS5_LIGHTBAR: the light bar while the game runs. Unset: red; "player": the PlayStation player colours by slot
// (blue, red, green, pink); RRGGBB in hex; "0" or "off": left as the system sets it (SDL_SetGamepadLED is ignored too).
static int lightbar_rgb(int slot) {   // 0xRRGGBB, -1 off
    static const int player[MAX_PADS] = {0x0000ff, 0xff0000, 0x00ff00, 0xff00c0};
    const char *e = getenv("MKW_PS5_LIGHTBAR");
    if (!e || !*e) return 0xe60012;
    if (!strcmp(e, "0") || !strcmp(e, "off")) return -1;
    if (!strcmp(e, "player")) return player[slot];
    char *end;
    long v = strtol(e[0] == '#' ? e + 1 : e, &end, 16);
    return *end || v < 0 || v > 0xffffff ? 0xe60012 : (int)v;
}

static void lightbar_set(int s, int rgb) {
    if (rgb < 0 || pads[s].handle < 0) return;
    ScePadLightBarParam p = {(uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb, 0};
    int r = scePadSetLightBar(pads[s].handle, &p);
    static int logged;
    if (logged++ < 4) {
        char line[80];
        snprintf(line, sizeof line, "sdl: pad %d light bar %06x -> %#x", s, rgb, r);
        ps5_log(line);
    }
}

// MKW_PS5_TRIGGERS (default off, the layout is UNVERIFIED): "1" a steady resistance on R2 (ZR, hop and drift here) from
// a quarter of its travel and a lighter one on L2 (ZL, the item); "rpos,rstr,lpos,lstr" sets both (position 0..9,
// strength 1..8; a strength of 0 leaves that trigger free). While it is on, SDL_RumbleGamepadTriggers (MKW_RUMBLE_TRIGGERS,
// the menu's trigger vibration) vibrates the triggers instead for its duration.
static int trig_on = -1, trig_cfg[4] = {2, 4, 2, 2};
static int triggers_enabled(void) {
    if (trig_on < 0) {
        const char *e = getenv("MKW_PS5_TRIGGERS");
        int v[4];
        trig_on = e && *e && strcmp(e, "0");
        if (trig_on && sscanf(e, "%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3]) == 4)
            for (int i = 0; i < 4; i++) trig_cfg[i] = v[i] < 0 ? 0 : v[i] > (i & 1 ? 8 : 9) ? (i & 1 ? 8 : 9) : v[i];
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
    if (logged++ < 4) {
        char line[96];
        snprintf(line, sizeof line, "sdl: pad %d trigger effect (vibration %d) -> %#x", s, amp, r);
        ps5_log(line);
    }
}

static void pad_open(int s, int32_t user) {
    int32_t h = scePadOpen(user, 0, 0, NULL);
    char line[96];
    snprintf(line, sizeof line, "sdl: pad of user %#x in slot %d: scePadOpen -> %#x", user, s, h);
    ps5_log(line);
    if (h < 0) return;
    pads[s].user = user, pads[s].handle = h, pads[s].reads = 0, pads[s].connected = 0;
    pads[s].trig_until = 0, pads[s].trig_amp = 0;
    scePadSetMotionSensorState(h, true);
    lightbar_set(s, lightbar_rgb(s));
    triggers_set(s, 0);
}

static void scan(void) {   // pad_lock held: each logged-in user's pad keeps its slot; the first user gets slot 0
    int32_t initial = -1;
    sceUserServiceGetInitialUser(&initial);
    int32_t users[MAX_PADS];
    int n = login_order(users, MAX_PADS);
    for (int s = 0; s < MAX_PADS; s++) {
        if (pads[s].handle < 0) continue;
        int found = 0;
        for (int k = 0; k < n; k++) found |= users[k] == pads[s].user;
        if (!found) scePadClose(pads[s].handle), pads[s].handle = pads[s].user = -1, pads[s].connected = 0;
    }
    for (int k = 0; k < n; k++) {
        int have = 0;
        for (int s = 0; s < MAX_PADS; s++) have |= pads[s].handle >= 0 && pads[s].user == users[k];
        if (have) continue;
        int s = users[k] == initial ? 0 : 1;
        if (s == 0 && pads[0].handle >= 0) continue;
        while (s > 0 && s < MAX_PADS && pads[s].handle >= 0) s++;
        if (s < MAX_PADS) pad_open(s, users[k]);
    }
}

static void pads_init(void) {   // pad_lock held
    if (pads_ready) return;
    pads_ready = 1;
    for (int s = 0; s < MAX_PADS; s++) pads[s].user = pads[s].handle = -1, pads[s].g.slot = s;
    user_service();
    char line[64];
    snprintf(line, sizeof line, "sdl: scePadInit -> %#x", scePadInit());
    ps5_log(line);
}

static void read_all(void) {   // pad_lock held
    uint64_t now = plat_now_ns();
    if (!scan_ns || now - scan_ns > 1000000000ull) scan_ns = now, scan();
    for (int s = 0; s < MAX_PADS; s++) {
        if (pads[s].handle < 0) continue;
        uint8_t d[512] = {0};
        int r = scePadReadState(pads[s].handle, d);
        int conn = r == 0 && (d[76] || d[4] || d[5] || d[6] || d[7]);
        if (pads[s].reads < 3) {
            char hex[3 * 80 + 96];
            int k = snprintf(hex, sizeof hex, "sdl: pad %d read %d -> %#x, connected %d:", s, pads[s].reads, r, conn);
            for (int i = 0; i < 80 && k < (int)sizeof hex - 4; i++) k += snprintf(hex + k, sizeof hex - (size_t)k, " %02x", d[i]);
            ps5_log(hex);
        }
        pads[s].reads++;
        pads[s].connected = conn;
        if (conn) memcpy(pads[s].d, d, sizeof d);
        if (pads[s].rumble_until && now >= pads[s].rumble_until) {
            uint8_t v[2] = {0, 0};
            scePadSetVibration(pads[s].handle, v);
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
        if (pads[s].handle >= 0 && pads[s].connected && ids) ids[n++] = (SDL_JoystickID)(s + 1);
    plat_mutex_unlock(&pad_lock);
    if (count) *count = n;
    return ids;
}

SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID id) { return id >= 1 && id <= MAX_PADS ? &pads[id - 1].g : NULL; }
void SDL_CloseGamepad(SDL_Gamepad *g) { (void)g; }

bool SDL_GamepadConnected(SDL_Gamepad *g) {
    if (!g) return false;
    plat_mutex_lock(&pad_lock);
    int c = pads[g->slot].handle >= 0 && pads[g->slot].connected;
    plat_mutex_unlock(&pad_lock);
    return c;
}

SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *g) { return g ? (SDL_JoystickID)(g->slot + 1) : 0; }
const char *SDL_GetGamepadName(SDL_Gamepad *g) { (void)g; return "DualSense Wireless Controller"; }
SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad *g) { return g ? 1 : 0; }

bool SDL_GetBooleanProperty(SDL_PropertiesID props, const char *name, bool def) {
    if (props && !strcmp(name, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN)) return true;
    return def;
}

SDL_GamepadButtonLabel SDL_GetGamepadButtonLabel(SDL_Gamepad *g, SDL_GamepadButton b) {
    (void)g;
    return b == SDL_GAMEPAD_BUTTON_SOUTH ? SDL_GAMEPAD_BUTTON_LABEL_CROSS
         : b == SDL_GAMEPAD_BUTTON_EAST ? SDL_GAMEPAD_BUTTON_LABEL_CIRCLE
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

static uint32_t buttons_of(SDL_Gamepad *g) {
    uint32_t b;
    memcpy(&b, pads[g->slot].d, 4);
    return b;
}

bool SDL_GetGamepadButton(SDL_Gamepad *g, SDL_GamepadButton b) {
    if (!g) return false;
    static const uint32_t bit[SDL_GAMEPAD_BUTTON_COUNT] = {
        [SDL_GAMEPAD_BUTTON_SOUTH] = PAD_CROSS, [SDL_GAMEPAD_BUTTON_EAST] = PAD_CIRCLE,
        [SDL_GAMEPAD_BUTTON_WEST] = PAD_SQUARE, [SDL_GAMEPAD_BUTTON_NORTH] = PAD_TRIANGLE,
        [SDL_GAMEPAD_BUTTON_BACK] = PAD_TOUCHPAD, [SDL_GAMEPAD_BUTTON_START] = PAD_OPTIONS,
        [SDL_GAMEPAD_BUTTON_LEFT_STICK] = PAD_L3, [SDL_GAMEPAD_BUTTON_RIGHT_STICK] = PAD_R3,
        [SDL_GAMEPAD_BUTTON_LEFT_SHOULDER] = PAD_L1, [SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER] = PAD_R1,
        [SDL_GAMEPAD_BUTTON_DPAD_UP] = PAD_UP, [SDL_GAMEPAD_BUTTON_DPAD_DOWN] = PAD_DOWN,
        [SDL_GAMEPAD_BUTTON_DPAD_LEFT] = PAD_LEFT, [SDL_GAMEPAD_BUTTON_DPAD_RIGHT] = PAD_RIGHT,
        [SDL_GAMEPAD_BUTTON_TOUCHPAD] = PAD_TOUCHPAD};
    if (b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT || !bit[b]) return false;
    plat_mutex_lock(&pad_lock);
    int on = (buttons_of(g) & bit[b]) != 0;
    plat_mutex_unlock(&pad_lock);
    return on;
}

// Sticks 0..255 (centre ~128, down 255, as SDL's +y) to -32768..32767; triggers 0..255 to 0..32767.
Sint16 SDL_GetGamepadAxis(SDL_Gamepad *g, SDL_GamepadAxis a) {
    if (!g || a < 0 || a >= SDL_GAMEPAD_AXIS_COUNT) return 0;
    plat_mutex_lock(&pad_lock);
    const uint8_t *d = pads[g->slot].d;
    int v = a <= SDL_GAMEPAD_AXIS_RIGHTY ? ((int)d[4 + a] - 128) * 256 + (d[4 + a] > 128 ? d[4 + a] - 128 : 0)
                                         : (int)d[8 + (a - SDL_GAMEPAD_AXIS_LEFT_TRIGGER)] * 32767 / 255;
    plat_mutex_unlock(&pad_lock);
    return (Sint16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

bool SDL_RumbleGamepad(SDL_Gamepad *g, Uint16 low, Uint16 high, Uint32 ms) {
    if (!g) return false;
    plat_mutex_lock(&pad_lock);
    int ok = 0;
    if (pads[g->slot].handle >= 0) {
        uint8_t v[2] = {(uint8_t)(low >> 8), (uint8_t)(high >> 8)};
        ok = scePadSetVibration(pads[g->slot].handle, v) == 0;
        pads[g->slot].rumble_until = (low || high) && ms ? plat_now_ns() + (uint64_t)ms * 1000000u : 0;
    }
    plat_mutex_unlock(&pad_lock);
    return ok;
}

// Only with MKW_PS5_TRIGGERS on: both triggers vibrate with the stronger value (amplitude 1..8), sent only when it
// changes (a call per frame would cost a system call each); the resistance comes back when ms runs out or on 0.
bool SDL_RumbleGamepadTriggers(SDL_Gamepad *g, Uint16 l, Uint16 r, Uint32 ms) {
    if (!g) return false;
    plat_mutex_lock(&pad_lock);
    int s = g->slot, ok = 0;
    if (pads[s].handle >= 0 && triggers_enabled()) {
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
    int s = g->slot, ok = pads[s].handle >= 0 && lightbar_rgb(s) >= 0;
    if (ok) lightbar_set(s, red << 16 | green << 8 | blue);
    plat_mutex_unlock(&pad_lock);
    return ok;
}

bool SDL_GamepadHasSensor(SDL_Gamepad *g, SDL_SensorType t) { return g && (t == SDL_SENSOR_ACCEL || t == SDL_SENSOR_GYRO); }
bool SDL_SetGamepadSensorEnabled(SDL_Gamepad *g, SDL_SensorType t, bool on) { (void)on; return SDL_GamepadHasSensor(g, t); }
float SDL_GetGamepadSensorDataRate(SDL_Gamepad *g, SDL_SensorType t) { (void)g, (void)t; return 250.0f; }   // UNVERIFIED

// ScePadData: acceleration in G at +28, angular velocity in rad/s at +40, in the controller's frame (x right, y up out
// of the face, z toward the player: assumed the same as SDL's gamepad frame, UNVERIFIED).
bool SDL_GetGamepadSensorData(SDL_Gamepad *g, SDL_SensorType t, float *data, int n) {
    if (!SDL_GamepadHasSensor(g, t) || n < 3) return false;
    plat_mutex_lock(&pad_lock);
    float v[3];
    memcpy(v, pads[g->slot].d + (t == SDL_SENSOR_ACCEL ? 28 : 40), sizeof v);
    plat_mutex_unlock(&pad_lock);
    float k = t == SDL_SENSOR_ACCEL ? SDL_STANDARD_GRAVITY : 1.0f;
    for (int i = 0; i < 3; i++) data[i] = v[i] * k;
    return true;
}

// ---- audio
#define GRAIN 256u
struct SDL_AudioStream {
    SDL_AudioStreamCallback cb;
    void *user;
    int handle, rate;
    float buf[2 * GRAIN];
    uint32_t have;   // frames in buf
    volatile int32_t run;
    PlatThread *thread;
};

bool SDL_PutAudioStreamData(SDL_AudioStream *s, const void *data, int len) {
    uint32_t frames = (uint32_t)len / (2 * sizeof(float)), room = GRAIN - s->have;
    if (frames > room) frames = room;
    memcpy(s->buf + 2 * s->have, data, frames * 2 * sizeof(float));
    s->have += frames;
    return true;
}

static void audio_main(void *arg) {
    SDL_AudioStream *s = arg;
    int prio = scePthreadSetprio(pthread_self(), 256);   // above the game's threads (PS4 scale, UNVERIFIED here)
    char line[96];
    snprintf(line, sizeof line, "sdl: audio thread priority 256 -> %#x", prio);
    ps5_log(line);
    int16_t out[2 * GRAIN];
    // Paced by the clock as well: the port takes grains without blocking for long (run 24: the thread used ~65% of a
    // core inside sceAudioOutOutput), so a grain is never handed over more than 40 ms ahead of real time.
    const uint64_t grain_ns = (uint64_t)GRAIN * 1000000000ull / 48000;
    uint64_t due = plat_now_ns();
    while (__atomic_load_n(&s->run, __ATOMIC_ACQUIRE)) {
        uint64_t now = plat_now_ns();
        if (due > now + 40000000ull) plat_sleep_ns(due - now - 40000000ull);
        else if (now > due + 200000000ull) due = now;   // fell behind (a stall): start the count again
        due += grain_ns;
        s->have = 0;
        s->cb(s->user, s, (int)(GRAIN * 2 * sizeof(float)), (int)(GRAIN * 2 * sizeof(float)));
        for (uint32_t i = 0; i < 2 * GRAIN; i++) {
            float v = i < 2 * s->have ? s->buf[i] : 0.0f;
            v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
            out[i] = (int16_t)lrintf(v * 32767.0f);
        }
        if (sceAudioOutOutput(s->handle, out) < 0) plat_sleep_ns((uint64_t)GRAIN * 1000000000ull / 48000);
    }
}

SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID devid, const SDL_AudioSpec *spec,
                                           SDL_AudioStreamCallback cb, void *user) {
    (void)devid;
    if (!spec || spec->format != SDL_AUDIO_F32 || spec->channels != 2 || spec->freq != 48000 || !cb) {
        set_err("the console's output takes 48 kHz float stereo through a callback only");
        return NULL;
    }
    user_service();
    int i = sceAudioOutInit();
    int h = sceAudioOutOpen(255, 0, 0, GRAIN, 48000, 1);   // the system user, the main port, S16 stereo
    if (h < 0) {
        int32_t u = -1;
        if (!sceUserServiceGetInitialUser(&u)) h = sceAudioOutOpen(u, 0, 0, GRAIN, 48000, 1);
    }
    char line[96];
    snprintf(line, sizeof line, "sdl: sceAudioOutInit %#x, sceAudioOutOpen -> %#x", i, h);
    ps5_log(line);
    if (h < 0) {
        set_err("sceAudioOutOpen failed");
        return NULL;
    }
    SDL_AudioStream *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->cb = cb, s->user = user, s->handle = h, s->rate = spec->freq;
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
    free(s);
}

SDL_AudioDeviceID SDL_GetAudioStreamDevice(SDL_AudioStream *s) { return s ? 1 : 0; }
const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID devid) { return devid ? "PS5 audio out" : NULL; }
