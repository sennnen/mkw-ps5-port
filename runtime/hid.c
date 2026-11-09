/* Input (D-023, D-044): replaced at the nn::hid function level. Every host controller is a Pro
 * Controller style pad ("full key"): host slot i = npad id i = player i + 1 (host_pads: the
 * DualSense pads on the console, none on the Mac). Npad 0 is always reported connected, so the
 * game never waits for a controller. The SDK's own hid code would talk to the hid service and read
 * its shared memory, whose Switch 2 layout is not documented; the functions the game calls are few
 * (main imports them by name: GetNpadStates for each style, GetNpadStyleSet, the six-axis and
 * vibration calls below), so it never reads hid shared memory itself.
 *
 * Layouts read from the SDK: npad ids 0-7, 0x10 (other), 0x20 (handheld) are valid; an npad state
 * is 40 bytes {s64 sampling number, u64 buttons, s32 stick L x/y, s32 stick R x/y, u32
 * attributes, pad} (nn::hid::detail::GetNpadStates stores buttons at +8 with a 40-byte stride);
 * a six-axis state is 96 bytes (detail::GetSixAxisSensorStates' stride); a six-axis handle is
 * {u8 style index + 3, u8 npad id, u8 sensor index, u8} (nn::hid::utility getters). Field order
 * inside the six-axis state, style bits and attribute bits are the Switch 1 ones (full key = bit 0;
 * attribute bit 0 = connected): UNVERIFIED on Switch 2.
 *
 * States are sampled at most every 4 ms into a 16-entry history per npad (like the hid service's
 * ring), so GetNpadStates returns the newest states with increasing sampling numbers.
 *
 * Testing without a controller (any host): MKW_INPUT_SCRIPT, or a file input.txt next to the
 * exefs, holds events "<when>:<actions>" separated by ';'. <when> is t=<seconds since start> or
 * f=<presented frames>; actions (separated by ',') are a button name to press it, -name to release
 * it, or LX/LY/RX/RY=<value> to set a stick (-32767..32767). Buttons: A B X Y L R ZL ZR PLUS
 * MINUS LS RS UP DOWN LEFT RIGHT. Example: "f=1800:A;f=1810:-A". They act on player 1. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

uint64_t nvnvk_presents(void);

#define STYLE_FULL_KEY 1u
#define STYLE_JOY_DUAL (1u << 2)
#define ATTR_CONNECTED 1u
#define HISTORY 16
#define SAMPLE_NS 4000000ull
#define NPADS 8
/* Stick direction bits are set past half deflection (UNVERIFIED threshold; the game may use
 * them for menu navigation). */
#define STICK_DIR_THRESHOLD 16384

typedef struct NpadSample { int64_t sampling; uint64_t buttons; int32_t sticks[4]; uint32_t attr; } NpadSample;
static struct {
    NpadSample ring[HISTORY];
    int head, fill;
    uint64_t six_sampling;
    float angle[3];
    uint64_t read_buttons;  /* last buttons the game read, for the log */
} npad[NPADS];
static HostPad pads[HOST_MAX_PADS];
static uint64_t last_sample_ns, start_ns;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int verbose;

/* ---- input script ---- */
typedef struct ScriptEvent { int by_frame; double at; uint64_t press, release; int axis; int32_t value; } ScriptEvent;
static ScriptEvent script[256];
static int nscript, script_next, script_parsed;
static uint64_t script_buttons;
static int32_t script_sticks[4];
static int script_stick_set[4];

static const struct { const char *name; uint64_t bit; } button_names[] = {
    {"A", NPAD_A}, {"B", NPAD_B}, {"X", NPAD_X}, {"Y", NPAD_Y}, {"L", NPAD_L}, {"R", NPAD_R}, {"ZL", NPAD_ZL},
    {"ZR", NPAD_ZR}, {"PLUS", NPAD_PLUS}, {"MINUS", NPAD_MINUS}, {"LS", NPAD_LS}, {"RS", NPAD_RS}, {"UP", NPAD_UP},
    {"DOWN", NPAD_DOWN}, {"LEFT", NPAD_LEFT}, {"RIGHT", NPAD_RIGHT},
};

static void script_parse(const char *s) {
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", s);
    char *save1 = 0;
    for (char *ev = strtok_r(buf, ";\n", &save1); ev; ev = strtok_r(0, ";\n", &save1)) {
        while (*ev == ' ') ev++;
        if (!*ev) continue;
        char *colon = strchr(ev, ':');
        if (!colon || (ev[0] != 't' && ev[0] != 'f') || ev[1] != '=') { rt_log("hid: input script: bad event '%s'", ev); continue; }
        *colon = 0;
        double at = atof(ev + 2);
        int by_frame = ev[0] == 'f';
        char *save2 = 0;
        for (char *a = strtok_r(colon + 1, ",", &save2); a && nscript < (int)(sizeof script / sizeof script[0]); a = strtok_r(0, ",", &save2)) {
            while (*a == ' ') a++;
            ScriptEvent e = {by_frame, at, 0, 0, -1, 0};
            const char *axes[4] = {"LX=", "LY=", "RX=", "RY="};
            for (int k = 0; k < 4; k++)
                if (strncmp(a, axes[k], 3) == 0) { e.axis = k; e.value = (int32_t)strtol(a + 3, 0, 0); }
            if (e.axis < 0) {
                int release = *a == '-';
                const char *n = a + (release || *a == '+');
                for (size_t k = 0; k < sizeof button_names / sizeof button_names[0]; k++)
                    if (strcmp(n, button_names[k].name) == 0) *(release ? &e.release : &e.press) = button_names[k].bit;
                if (!e.press && !e.release) { rt_log("hid: input script: unknown action '%s'", a); continue; }
            }
            script[nscript++] = e;
        }
    }
    /* stable sort by time within each clock (events of one clock stay in order) */
    for (int i = 1; i < nscript; i++)
        for (int j = i; j > 0 && script[j - 1].by_frame == script[j].by_frame && script[j - 1].at > script[j].at; j--) {
            ScriptEvent t = script[j]; script[j] = script[j - 1]; script[j - 1] = t;
        }
    rt_log("hid: input script with %d actions: %s", nscript, s);
}

static void script_init(void) {
    script_parsed = 1;
    const char *s = getenv("MKW_INPUT_SCRIPT");
    if (s && *s) script_parse(s);
}

/* Applies every due event (each event is applied once, in order of its own clock). */
static void script_step(uint64_t now) {
    double secs = (double)(now - start_ns) / 1e9;
    double frames = (double)nvnvk_presents();
    for (int i = 0; i < nscript; i++) {
        ScriptEvent *e = &script[i];
        if (e->at < 0) continue;  /* done */
        if ((e->by_frame ? frames : secs) < e->at) continue;
        script_buttons = (script_buttons | e->press) & ~e->release;
        if (e->axis >= 0) { script_sticks[e->axis] = e->value; script_stick_set[e->axis] = 1; }
        rt_log("hid: input script at %.1f s, frame %.0f: buttons now 0x%llx", secs, frames, (unsigned long long)script_buttons);
        e->at = -1;
        script_next++;
    }
}

static uint64_t stick_bits(const int32_t *s) {
    uint64_t b = 0;
    for (int k = 0; k < 2; k++) {
        int32_t x = s[2 * k], y = s[2 * k + 1];
        int base = 16 + 4 * k;  /* left, up, right, down */
        if (x < -STICK_DIR_THRESHOLD) b |= 1ull << base;
        if (y > STICK_DIR_THRESHOLD) b |= 1ull << (base + 1);
        if (x > STICK_DIR_THRESHOLD) b |= 1ull << (base + 2);
        if (y < -STICK_DIR_THRESHOLD) b |= 1ull << (base + 3);
    }
    return b;
}

/* Lock held. Takes a new sample of every npad when the last one is older than SAMPLE_NS. */
static void sample(void) {
    uint64_t now = host_ticks_ns();
    if (last_sample_ns && now - last_sample_ns < SAMPLE_NS) return;
    uint64_t dt = last_sample_ns ? now - last_sample_ns : SAMPLE_NS;
    last_sample_ns = now;
    if (!script_parsed) script_init();
    host_pads(pads);
    if (nscript && script_next < nscript) script_step(now);
    pads[0].connected = 1;
    pads[0].buttons |= script_buttons;
    for (int k = 0; k < 4; k++)
        if (script_stick_set[k]) pads[0].sticks[k] = script_sticks[k];
    for (int i = 0; i < NPADS; i++) {
        HostPad *p = &pads[i];
        NpadSample s = {0};
        s.sampling = npad[i].fill ? npad[i].ring[npad[i].head].sampling + 1 : 1;
        if (p->connected) {
            s.buttons = (p->buttons & 0xffffull) | stick_bits(p->sticks);
            memcpy(s.sticks, p->sticks, sizeof s.sticks);
            s.attr = ATTR_CONNECTED;
            for (int k = 0; k < 3; k++) npad[i].angle[k] += p->gyro[k] * (float)dt / 1e9f;
        }
        npad[i].head = (npad[i].head + 1) % HISTORY;
        npad[i].ring[npad[i].head] = s;
        if (npad[i].fill < HISTORY) npad[i].fill++;
        npad[i].six_sampling++;
    }
}

static void nothing(CpuState *c) { (void)c; }
static void ok(CpuState *c) { c->x[0] = 0; }

static uint32_t npad_id(CpuState *c, int arg) { return *(const uint32_t *)(uintptr_t)c->x[arg]; }
static int npad_index(uint32_t id) { return id < NPADS ? (int)id : -1; }

static int connected(int i) { return i >= 0 && i < HOST_MAX_PADS && (i == 0 || pads[i].connected); }

static void get_style_set(CpuState *c) {  /* (const uint32_t& id) -> BitFlagSet<32, NpadStyleTag> */
    uint32_t id = npad_id(c, 0);
    pthread_mutex_lock(&lock);
    sample();
    c->x[0] = connected(npad_index(id)) ? STYLE_FULL_KEY : 0;
    pthread_mutex_unlock(&lock);
}

/* GetNpadStates(State* out, int count, const uint32_t& id) -> int written, newest first. Only full
 * key pads are connected; other styles (and ids 0x10, 0x20) report one disconnected state. */
static uint64_t calls_full_key, calls_other;
static void fill_states(CpuState *c, int full_key) {
    uint8_t *out = (uint8_t *)(uintptr_t)c->x[0];
    int count = (int)(int32_t)c->x[1];
    uint32_t id = npad_id(c, 2);
    int i = npad_index(id);
    if (count < 1) { c->x[0] = 0; return; }
    pthread_mutex_lock(&lock);
    sample();
    uint64_t n_calls = full_key ? ++calls_full_key : ++calls_other;
    if (n_calls <= 4 || (verbose && (n_calls & (n_calls - 1)) == 0))
        rt_log("hid: GetNpadStates(%s, count %d, id 0x%x) call %llu", full_key ? "full key" : "other style", count, id,
               (unsigned long long)n_calls);
    int n = 0;
    if (full_key && i >= 0 && connected(i)) {
        n = count < npad[i].fill ? count : npad[i].fill;
        for (int k = 0; k < n; k++) {
            const NpadSample *s = &npad[i].ring[(npad[i].head - k + HISTORY) % HISTORY];
            uint8_t *o = out + 40 * k;
            memset(o, 0, 40);
            memcpy(o, &s->sampling, 8);
            memcpy(o + 8, &s->buttons, 8);
            memcpy(o + 16, s->sticks, 16);
            memcpy(o + 32, &s->attr, 4);
        }
        uint64_t b = npad[i].ring[npad[i].head].buttons;
        if (b != npad[i].read_buttons) {
            rt_log("hid: game read npad %u (full key) buttons 0x%llx -> 0x%llx (sampling %lld, frame %llu)", id,
                   (unsigned long long)npad[i].read_buttons, (unsigned long long)b,
                   (long long)npad[i].ring[npad[i].head].sampling, (unsigned long long)nvnvk_presents());
            npad[i].read_buttons = b;
        }
    } else {
        int64_t s = i >= 0 && npad[i].fill ? npad[i].ring[npad[i].head].sampling : 1;
        memset(out, 0, 40);
        memcpy(out, &s, 8);
        n = 1;
    }
    pthread_mutex_unlock(&lock);
    c->x[0] = (uint64_t)n;
}
static void get_states_full_key(CpuState *c) { fill_states(c, 1); }
static void get_states_other(CpuState *c) { fill_states(c, 0); }

static void get_touch_states(CpuState *c) { c->x[0] = 0; }  /* (states, count) -> int: no touches */

static int style_index(uint32_t style) {
    for (int k = 0; k < 32; k++)
        if (style >> k & 1) return k;
    return 0;
}

/* Handles: (handles*, count, const uint32_t& id, style set) -> int written. Six-axis and vibration
 * handles alike: {u8 style index + 3, u8 npad id, u8 index, u8 0}. A Pro Controller has one sensor
 * and two vibration devices (left, right); joy-dual two of each. */
static void make_handles(CpuState *c, int max) {
    uint32_t *h = (uint32_t *)(uintptr_t)c->x[0];
    int count = (int)(int32_t)c->x[1];
    uint32_t id = npad_id(c, 2), style = (uint32_t)c->x[3];
    int n = count < max ? count : max;
    for (int i = 0; i < n; i++) h[i] = (uint32_t)(style_index(style) + 3) | (id & 0xff) << 8 | (uint32_t)i << 16;
    c->x[0] = (uint64_t)(n < 0 ? 0 : n);
}
static void get_six_axis_handles(CpuState *c) {
    uint32_t style = (uint32_t)c->x[3];
    static int said;
    if (said++ < 4) rt_log("hid: GetSixAxisSensorHandles(id 0x%x, style 0x%x)", npad_id(c, 2), style);
    make_handles(c, style & STYLE_JOY_DUAL ? 2 : 1);
}
static void get_vibration_handles(CpuState *c) {
    static int said;
    if (said++ < 4) rt_log("hid: GetVibrationDeviceHandles(id 0x%x, style 0x%x)", npad_id(c, 2), (uint32_t)c->x[3]);
    make_handles(c, 2);
}

/* GetSixAxisSensorStates(State* out, int count, const Handle&) -> int written. Switch 1 field
 * order (UNVERIFIED on Switch 2): s64 delta time (ns), s64 sampling number, acceleration[3] (G),
 * angular velocity[3] (revolutions/s), angle[3] (revolutions), direction 3x3, u32 attributes
 * (bit 0 connected), u32. */
static void get_six_axis_states(CpuState *c) {
    uint8_t *out = (uint8_t *)(uintptr_t)c->x[0];
    int count = (int)(int32_t)c->x[1];
    uint32_t handle = *(const uint32_t *)(uintptr_t)c->x[2];
    int i = npad_index(handle >> 8 & 0xff);
    if (count < 1) { c->x[0] = 0; return; }
    pthread_mutex_lock(&lock);
    sample();
    static int said;
    if (said++ < 4) rt_log("hid: GetSixAxisSensorStates(count %d, handle 0x%x)", count, handle);
    memset(out, 0, 96);
    if (i >= 0) {
        HostPad *p = &pads[i];
        int64_t dt = (int64_t)SAMPLE_NS, s = (int64_t)npad[i].six_sampling;
        memcpy(out, &dt, 8);
        memcpy(out + 8, &s, 8);
        float f[18];
        if (connected(i) && p->has_motion) {
            memcpy(f, p->accel, 12);
            memcpy(f + 3, p->gyro, 12);
            memcpy(f + 6, npad[i].angle, 12);
            memcpy(f + 9, p->rot, 36);
        } else {  /* at rest, flat: 1 G down, identity orientation (UNVERIFIED rest values) */
            memset(f, 0, sizeof f);
            f[2] = -1.0f;
            f[9] = f[13] = f[17] = 1.0f;
        }
        memcpy(out + 16, f, 72);
        uint32_t attr = connected(i) ? ATTR_CONNECTED : 0;
        memcpy(out + 88, &attr, 4);
    }
    pthread_mutex_unlock(&lock);
    c->x[0] = 1;
}

/* Vibration: VibrationValue = {float amplitude low, frequency low, amplitude high, frequency high}.
 * Device 0 = left, 1 = right of a Pro Controller; the DualSense's left (large) motor gets the left
 * device's stronger band, the right (small) motor the right device's. */
static float vib[NPADS][2];
static void vibrate(uint32_t handle, const float *v) {
    int i = npad_index(handle >> 8 & 0xff), side = handle >> 16 & 1;
    if (i < 0) return;
    float a = v[0] > v[2] ? v[0] : v[2];
    pthread_mutex_lock(&lock);
    a = a < 0 ? 0 : a > 1 ? 1 : a;
    static int said;
    if (said < 4 && a > 0) { said++; rt_log("hid: vibration npad %d side %d: %.2f/%.0f Hz, %.2f/%.0f Hz", i, side, v[0], v[1], v[2], v[3]); }
    int changed = vib[i][side] != a;
    vib[i][side] = a;
    float l = vib[i][0], r = vib[i][1];
    pthread_mutex_unlock(&lock);
    if (changed) host_rumble(i, l, r);
}
static void send_vibration_value(CpuState *c) {  /* (const VibrationDeviceHandle&, const VibrationValue&) */
    vibrate(*(const uint32_t *)(uintptr_t)c->x[0], (const float *)(uintptr_t)c->x[1]);
}

/* ShowControllerSupport(ResultInfo* out, const Arg&) -> Result: one player, pad 0 (local
 * multiplayer assignment is a later step). */
static void show_controller_support(CpuState *c) {
    const uint8_t *arg = (const uint8_t *)(uintptr_t)c->x[1];
    rt_log("hid: ShowControllerSupport (arg: players %u..%u) -> 1 player, npad 0", arg[0], arg[1]);
    uint8_t *info = (uint8_t *)(uintptr_t)c->x[0];
    int32_t players = 1;
    uint32_t id = 0;
    memcpy(info, &players, 4);
    memcpy(info + 4, &id, 4);
    c->x[0] = 0;
}

static void set_supported_styles(CpuState *c) {
    rt_log("hid: SetSupportedNpadStyleSet(0x%x)", (uint32_t)c->x[0]);
}
static void set_supported_ids(CpuState *c) {  /* (const uint32_t* ids, size_t count) */
    const uint32_t *ids = (const uint32_t *)(uintptr_t)c->x[0];
    size_t n = c->x[1];
    char buf[256] = "";
    for (size_t k = 0; k < n && k < 16; k++) snprintf(buf + strlen(buf), sizeof buf - strlen(buf), " 0x%x", ids[k]);
    rt_log("hid: SetSupportedNpadIdType(%zu ids:%s)", n, buf);
}
static void set_hold_type(CpuState *c) { rt_log("hid: SetNpadJoyHoldType(%llu)", (unsigned long long)c->x[0]); }
static void start_six_axis(CpuState *c) {
    static int said;
    if (said++ < 4) rt_log("hid: StartSixAxisSensor(handle 0x%x)", *(const uint32_t *)(uintptr_t)c->x[0]);
}

static void get_aruid(CpuState *c) { c->x[0] = APPLET_RESOURCE_USER_ID; }

/* ---- system language and the user's nickname (am, acc) ---- */
int hid_language(char code[8]) {
    const char *lang = getenv("MKW_LANGUAGE");
    memset(code, 0, 8);
    if (lang && *lang) { snprintf(code, 8, "%s", lang); return 1; }
    if (host_language(code) && code[0]) return 1;
    memcpy(code, "en-GB", 6);
    return 0;
}

/* A Switch nickname is at most 10 characters in a 33-byte UTF-8 field (Switch 1; UNVERIFIED on
 * Switch 2): longer host names are cut at a character boundary. */
int hid_user_nickname(char out[33]) {
    char name[128] = "";
    const char *env = getenv("MKW_USER_NAME");
    int from_host = 0;
    if (env && *env) snprintf(name, sizeof name, "%s", env);
    else if (host_user_name(name, sizeof name) && name[0]) from_host = 1;
    else snprintf(name, sizeof name, "Player");
    memset(out, 0, 33);
    int chars = 0;
    size_t o = 0;
    for (size_t k = 0; name[k] && chars < 10;) {
        size_t len = 1;
        unsigned char b = (unsigned char)name[k];
        if (b >= 0xf0) len = 4; else if (b >= 0xe0) len = 3; else if (b >= 0xc0) len = 2;
        if (o + len > 31) break;  /* ProfileBase holds 0x20 bytes, NUL included */
        memcpy(out + o, name + k, len);
        o += len; k += len; chars++;
    }
    return from_host;
}

void hid_install(void) {
    static const struct { const char *sym; GuestFn fn; } o[] = {
        {"_ZN2nn3hid14InitializeNpadEv", nothing},
        {"_ZN2nn3hid21InitializeTouchScreenEv", nothing},
        {"_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", set_supported_styles},
        {"_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", set_supported_ids},
        {"_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", set_hold_type},
        {"_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKjNS0_17NpadJoyDeviceTypeE", nothing},
        {"_ZN2nn3hid23MergeSingleJoyAsDualJoyERKjS2_", ok},
        {"_ZN2nn3hid18SwapNpadAssignmentERKjS2_", nothing},
        {"_ZN2nn3hid14DisconnectNpadERKj", nothing},
        {"_ZN2nn3hid15GetNpadStyleSetERKj", get_style_set},
        {"_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", get_states_full_key},
        {"_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj", get_states_other},
        {"_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj", get_states_other},
        {"_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", get_states_other},
        {"_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", get_states_other},
        {"_ZN2nn3hid20GetTouchScreenStatesILm16EEEiPNS0_16TouchScreenStateIXT_EEEi", get_touch_states},
        {"_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", get_six_axis_handles},
        {"_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", start_six_axis},
        {"_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE", get_six_axis_states},
        {"_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", get_vibration_handles},
        {"_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", nothing},
        {"_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", send_vibration_value},
        {"_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE", show_controller_support},
        {"_ZN2nn3hid7utility23GetAppletResourceUserIdEv", get_aruid},
        {"_ZN2nn3hid6detail20AppletResourceHolder10DeactivateEv", nothing},
    };
    start_ns = host_ticks_ns();
    const char *v = getenv("MKW_HID_LOG");
    verbose = v && *v == '1';
    for (size_t i = 0; i < sizeof o / sizeof o[0]; i++) {
        if (!rt_export("sdk", o[i].sym)) { rt_log("hid: sdk has no %s (skipped)", o[i].sym); continue; }
        native_override("sdk", o[i].sym, o[i].fn);
    }
}

/* hid (IHidServer) requests that reach IPC because the SDK calls them below the overridden
 * game-facing functions. Command 214 is what this SDK's nn::hid::detail::SendVibrationValues
 * sends (seen in a request; Switch 1 used 206 with an A buffer of handles and one of values,
 * which is how it is read here: UNVERIFIED for 214). */
void hid_service(CpuState *c, IpcCtx *x) {
    static int said;
    switch (x->req.cmd) {
    case 214: {
        IpcBuffer h = ipc_in_buffer(x, 0), v = ipc_in_buffer(x, 1);
        if (!said++)
            rt_log("hid: SendVibrationValues: %d A / %d X buffers, sizes 0x%llx and 0x%llx", x->req.num_a, x->req.num_x,
                   (unsigned long long)h.size, (unsigned long long)v.size);
        uint64_t n = h.size / 4;
        if (n && v.size == n * 16)
            for (uint64_t k = 0; k < n; k++)
                vibrate(((const uint32_t *)(uintptr_t)h.addr)[k], (const float *)(uintptr_t)(v.addr + 16 * k));
        return;
    }
    default: ipc_unimplemented(c, x);
    }
}
