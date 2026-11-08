/* Input (D-023: replaced at the nn::hid function level). The game sees one Pro Controller style
 * pad ("full key") as player 1, fed by the host (host_input: the PS5 pad on the console, nothing
 * yet on the Mac). The SDK's own hid code would talk to the hid service and read its shared
 * memory, whose Switch 2 layout is not documented; the functions the game calls are few.
 *
 * Layouts read from the SDK: npad ids 0-7, 0x10 (other), 0x20 (handheld) are valid; an npad state
 * is 40 bytes {s64 sampling number, u64 buttons, s32 stick L x/y, s32 stick R x/y, u32
 * attributes, pad} (nn::hid::detail::GetNpadStates stores buttons at +8 with a 40-byte stride).
 * Style bits and attribute bits are the Switch 1 ones (full key = bit 0, handheld = bit 1;
 * attribute bit 0 = connected): UNVERIFIED on Switch 2. */
#include <string.h>

#include "rt.h"

#define STYLE_FULL_KEY 1u
#define ATTR_CONNECTED 1u

static uint64_t sampling;

static void nothing(CpuState *c) { (void)c; }
static void ok(CpuState *c) { c->x[0] = 0; }

static uint32_t npad_id(CpuState *c, int arg) { return *(const uint32_t *)(uintptr_t)c->x[arg]; }

static void get_style_set(CpuState *c) {  /* (const uint32_t& id) -> BitFlagSet<32, NpadStyleTag> */
    c->x[0] = npad_id(c, 0) == 0 ? STYLE_FULL_KEY : 0;
}

/* GetNpadStates(State* out, int count, const uint32_t& id) -> int written. The newest state first.
 * Only the full-key pad of player 1 is connected; other styles report a disconnected state. */
static void fill_states(CpuState *c, int connected) {
    uint8_t *out = (uint8_t *)(uintptr_t)c->x[0];
    int count = (int)(int32_t)c->x[1];
    if (count < 1) { c->x[0] = 0; return; }
    HostInput in = {0};
    if (connected) host_input(&in);
    memset(out, 0, 40);
    int64_t s = (int64_t)__atomic_add_fetch(&sampling, 1, __ATOMIC_RELAXED);
    memcpy(out, &s, 8);
    memcpy(out + 8, &in.buttons, 8);
    memcpy(out + 16, in.sticks, 16);
    uint32_t attr = connected ? ATTR_CONNECTED : 0;
    memcpy(out + 32, &attr, 4);
    c->x[0] = 1;
}
static void get_states_full_key(CpuState *c) { fill_states(c, npad_id(c, 2) == 0); }
static void get_states_other(CpuState *c) { fill_states(c, 0); }

static void get_touch_states(CpuState *c) { c->x[0] = 0; }  /* (states, count) -> int: no touches */

/* Handles: (handles*, count, const uint32_t& id, style set) -> int written. Values only need to be
 * distinct and non-zero for the null paths below. */
static void get_handles(CpuState *c) {
    uint32_t *h = (uint32_t *)(uintptr_t)c->x[0];
    int count = (int)(int32_t)c->x[1];
    uint32_t id = npad_id(c, 2);
    int n = count < 2 ? count : 2;
    for (int i = 0; i < n; i++) h[i] = 0x100u | id << 4 | (uint32_t)i;
    c->x[0] = (uint64_t)(n < 0 ? 0 : n);
}
static void get_six_axis_states(CpuState *c) { c->x[0] = 0; }  /* (states, count, handle) -> int */

/* ShowControllerSupport(ResultInfo* out, const Arg&) -> Result: one player, pad 0. */
static void show_controller_support(CpuState *c) {
    uint8_t *info = (uint8_t *)(uintptr_t)c->x[0];
    int32_t players = 1;
    uint32_t id = 0;
    memcpy(info, &players, 4);
    memcpy(info + 4, &id, 4);
    c->x[0] = 0;
}

static void get_aruid(CpuState *c) { c->x[0] = APPLET_RESOURCE_USER_ID; }

void hid_install(void) {
    static const struct { const char *sym; GuestFn fn; } o[] = {
        {"_ZN2nn3hid14InitializeNpadEv", nothing},
        {"_ZN2nn3hid21InitializeTouchScreenEv", nothing},
        {"_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", nothing},
        {"_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", nothing},
        {"_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", nothing},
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
        {"_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", get_handles},
        {"_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", nothing},
        {"_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE", get_six_axis_states},
        {"_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", get_handles},
        {"_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", nothing},
        {"_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", nothing},
        {"_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE", show_controller_support},
        {"_ZN2nn3hid7utility23GetAppletResourceUserIdEv", get_aruid},
        {"_ZN2nn3hid6detail20AppletResourceHolder10DeactivateEv", nothing},
    };
    for (size_t i = 0; i < sizeof o / sizeof o[0]; i++) {
        if (!rt_export("sdk", o[i].sym)) { rt_log("hid: sdk has no %s (skipped)", o[i].sym); continue; }
        native_override("sdk", o[i].sym, o[i].fn);
    }
}

/* hid (IHidServer) requests that reach IPC because the SDK calls them below the overridden
 * game-facing functions. Vibration has no output yet: values are accepted and dropped. Command
 * 214 is what this SDK's nn::hid::detail::SendVibrationValues sends (seen in a request; Switch 1
 * used 206). */
void hid_service(CpuState *c, IpcCtx *x) {
    static int said;
    switch (x->req.cmd) {
    case 214:
        if (!said++) rt_log("hid: vibration values dropped (no vibration output yet)");
        return;
    default: ipc_unimplemented(c, x);
    }
}
