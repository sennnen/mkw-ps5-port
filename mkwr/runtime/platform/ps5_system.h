// The PS5 system's state for the rest of the runtime: the title's focus (PS button, system UI, home screen) and rest
// mode from libSceSystemService, and the system settings a title follows. Defined in ps5_sysevent.c. Ours (D-065).
//
// For the DualSense helper (ps5_sdl.c): ps5_enter_circle() says whether Circle confirms on this console (the system's
// "enter button" setting, or MKW_PS5_ENTER_BUTTON). When it returns 1, report Circle as SDL's south button (labelled
// CIRCLE) and Cross as east (labelled CROSS) in SDL_GetGamepadButton / SDL_GetGamepadButtonLabel: input.c's default
// layout (south = Switch A) then makes Circle confirm and Cross go back, and the game's glyphs follow the labels. It is
// cheap after the first call (read once) and safe from any thread, before cfg_init too (it reads the environment).
#pragma once
#include <stdint.h>

// As nn::oe::FocusState: in focus, out of focus (system UI over the game), background (home screen, another app).
enum { PS5_FOCUS_IN = 1, PS5_FOCUS_OUT = 2, PS5_FOCUS_BACKGROUND = 3 };

typedef struct {
    void (*focus)(int state);          // the focus changed (PS5_FOCUS_*); on the watcher thread, which may block in it
    void (*resumed)(uint64_t away_ns); // back from rest mode (ON_RESUME); away_ns: the gap the watcher saw, 0 unknown
    void (*suspending)(void);          // MKW_PS5_SUSPEND_NOTIFY=1 only: an event that may announce rest mode
} Ps5SysHooks;

// Starts the watcher thread once (MKW_PS5_SYSEVENTS=0: never). The hooks are kept; later calls do nothing.
void ps5_sys_watch(const Ps5SysHooks *hooks);
// The focus the watcher last reported, PS5_FOCUS_IN before it runs.
int ps5_sys_focus(void);
// sceSystemServiceParamGetInt: 1 with *value set, 0 when the call fails (each id logged the first time).
int ps5_sys_param_int(int32_t id, int32_t *value);
// 1 when Circle is the confirm button: MKW_PS5_ENTER_BUTTON=circle|cross, else (auto, default) the system setting
// (SCE_SYSTEM_SERVICE_PARAM_ID_ENTER_BUTTON_ASSIGN 1000: 0 Circle, 1 Cross; PS4 numbering, UNVERIFIED on the PS5).
int ps5_enter_circle(void);
