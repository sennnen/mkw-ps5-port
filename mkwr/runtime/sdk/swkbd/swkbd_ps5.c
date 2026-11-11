// The software keyboard's front end on the PS5 (swkbd.h text_entry_run; replaces swkbd_sdl.c there). Ours.
//
// MKW_PS5_IME=1 shows the system's on-screen keyboard (libSceImeDialog) for the game's text: the game's prompt as its
// title, the starting text in its field, the length limit, digits only for a numeric request, hidden text for a
// password. Off by default: the dialog's parameter layout is the PS4 one (UNVERIFIED on the PS5's library, see below),
// and whether a title of ours may open a system dialog is not tried yet. Off, or when the dialog cannot open, the
// starting text is taken at once, as swkbd_sdl.c does (the game's initial text, else the catalog's default name).
//
// The library is loaded when first needed (sceKernelLoadStartModule, sceKernelDlsym), not imported: an import the
// loader could not satisfy would stop the title before main. text_entry_run runs on the guest thread that called
// ShowKeyboard, its virtual core given up and the game's input blocked (swkbd.c), so it can poll the dialog's status
// while the other threads, the render and present threads among them, go on.
//
// The parameter layout (SceImeDialogParam, 0x60 bytes on the PS4): user id, type, supported languages (64-bit),
// enter label, input method, filter callback, option bits, max text length, the UTF-16 text buffer, position x/y
// (floats, 1920x1080 space), horizontal and vertical alignment, placeholder and title (UTF-16), 16 reserved bytes.
// Written from the layout the shadPS4 emulator documents for the PS4's libSceImeDialog (src/core/libraries/ime/
// ime_common.h, ime_dialog.h; GPL-2.0: read, not copied; docs/REFERENCES.md). The parameter is placed at the start of a
// zeroed 1 KiB block, so a PS5 library reading a longer structure finds zeros (the defaults) after it.
// What the local sources add (D-065): the PS5 library's exports (payload SDK stub, also ps5-framegen's
// vendor/PS5_PayloadSDK/sce_stubs/libSceImeDialog.c) are the PS4 set (Init, GetStatus, GetResult, Term, Abort,
// ForceClose, panel size and position) plus InitInternalWithSubInfo, which suggests the PS4 interface carried over;
// no header or sample on this Mac gives the PS5 layout itself, so it stays UNVERIFIED and MKW_PS5_IME stays off.
//
// Environment:
//   MKW_PS5_IME=1        the system keyboard (default 0: the starting text is taken)
//   MKW_SWKBD_TEST=cancel   Cancel pressed (as swkbd_sdl.c)
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "swkbd.h"
#include "platform/platform.h"
#include "platform/ps5_int.h"

int sceKernelLoadStartModule(const char *path, size_t argc, const void *argv, uint32_t flags, void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);

typedef struct {
    int32_t user_id;
    uint32_t type;                    // 0 default, 4 number
    uint64_t supported_languages;     // 0: the system's
    uint32_t enter_label;             // 0 default
    uint32_t input_method;            // 0 default
    void *filter;                     // text filter callback, none
    uint32_t option;                  // bits: 1 multiline, 4 password
    uint32_t max_text_length;
    uint16_t *input_text_buffer;      // UTF-16: the starting text in, the result out (max_text_length + 1 units)
    float posx, posy;
    uint32_t horizontal_alignment;    // 1 centre
    uint32_t vertical_alignment;      // 1 centre
    const uint16_t *placeholder;
    const uint16_t *title;
    int8_t reserved[16];
} ImeDialogParam;
_Static_assert(sizeof(ImeDialogParam) == 0x60 && offsetof(ImeDialogParam, filter) == 0x18 &&
               offsetof(ImeDialogParam, input_text_buffer) == 0x28 && offsetof(ImeDialogParam, placeholder) == 0x40,
               "SceImeDialogParam layout (PS4)");

enum { IME_TYPE_NUMBER = 4, IME_OPTION_PASSWORD = 4, IME_ALIGN_CENTER = 1 };
enum { IME_STATUS_NONE = 0, IME_STATUS_RUNNING = 1, IME_STATUS_FINISHED = 2 };
enum { IME_END_OK = 0, IME_END_CANCELED = 1, IME_END_ABORTED = 2 };

static struct {
    int (*init)(const void *param, const void *extended);
    int (*status)(void);
    int (*result)(void *result);   // {u32 end status, 12 reserved bytes}
    int (*term)(void);
} ime;

// The library's entry points, once; 0 when it does not load.
static int ime_load(void) {
    static int state;   // 0 not tried, 1 ready, -1 failed (under swkbd.c's one-keyboard lock)
    if (state) return state > 0;
    state = -1;
    static const char *const paths[] = {"/system/common/lib/libSceImeDialog.sprx", "libSceImeDialog.sprx"};
    int h = -1;
    for (size_t i = 0; i < sizeof paths / sizeof paths[0] && h < 0; i++) {
        h = sceKernelLoadStartModule(paths[i], 0, NULL, 0, NULL, NULL);
        rt_log("swkbd: sceKernelLoadStartModule(%s) -> %#x", paths[i], (unsigned)h);
    }
    if (h < 0) return 0;
    void *p[4] = {0};
    static const char *const names[4] = {"sceImeDialogInit", "sceImeDialogGetStatus", "sceImeDialogGetResult",
                                         "sceImeDialogTerm"};
    for (int i = 0; i < 4; i++)
        if (sceKernelDlsym(h, names[i], &p[i]) != 0 || !p[i]) {
            rt_log("swkbd: %s not found in libSceImeDialog", names[i]);
            return 0;
        }
    memcpy(&ime.init, &p[0], sizeof p[0]);
    memcpy(&ime.status, &p[1], sizeof p[1]);
    memcpy(&ime.result, &p[2], sizeof p[2]);
    memcpy(&ime.term, &p[3], sizeof p[3]);
    state = 1;
    return 1;
}

// The system keyboard: 1 confirmed (text in out), 0 cancelled, -1 it could not open (the caller falls back).
static int ime_run(const SwkbdRequest *req, uint16_t *out, size_t cap, size_t *n) {
    if (!ime_load()) return -1;
    static uint16_t text[KB_LIMIT + 1];
    static const uint16_t empty[1] = {0};
    static union { ImeDialogParam p; uint8_t block[1024]; } arg;
    memset(&arg, 0, sizeof arg);
    memset(text, 0, sizeof text);
    size_t k = 0;
    while (k < (size_t)req->max_len && req->initial[k]) k++;
    memcpy(text, req->initial, k * 2);
    int32_t user = -1;
    if (!ps5_user(0, &user, NULL, 0)) user = 0xff;   // no logged-in user found: the system user (UNVERIFIED)
    arg.p.user_id = user;
    arg.p.type = req->numeric ? IME_TYPE_NUMBER : 0;
    arg.p.option = req->password ? IME_OPTION_PASSWORD : 0;
    arg.p.max_text_length = (uint32_t)req->max_len;
    arg.p.input_text_buffer = text;
    arg.p.posx = 960.0f, arg.p.posy = 540.0f;
    arg.p.horizontal_alignment = arg.p.vertical_alignment = IME_ALIGN_CENTER;
    arg.p.placeholder = empty;
    arg.p.title = req->prompt[0] ? req->prompt : empty;
    int r = ime.init(&arg, NULL);
    rt_log("swkbd: sceImeDialogInit(user %#x, %d units%s%s) -> %#x", (unsigned)user, req->max_len,
           req->numeric ? ", digits" : "", req->password ? ", password" : "", (unsigned)r);
    if (r < 0) return -1;
    uint64_t t0 = plat_now_ns();
    int s, none = 0;
    for (;;) {   // the player may take as long as on the Switch; a dialog that is gone (status none) ends it
        s = ime.status();
        if (s == IME_STATUS_FINISHED || s < 0) break;
        if (s == IME_STATUS_NONE && ++none > 120) break;   // ~2 s without the dialog
        plat_sleep_ms(16);
    }
    struct { uint32_t end; int8_t reserved[12]; uint8_t spare[240]; } res;
    memset(&res, 0, sizeof res);
    res.end = IME_END_ABORTED;
    int g = s == IME_STATUS_FINISHED ? ime.result(&res) : -1;
    int t = ime.term();
    rt_log("swkbd: the system keyboard closed after %.1f s: status %d, sceImeDialogGetResult -> %#x end %u, "
           "sceImeDialogTerm -> %#x", (double)(plat_now_ns() - t0) / 1e9, s, (unsigned)g, res.end, (unsigned)t);
    if (s != IME_STATUS_FINISHED || g < 0) return -1;
    if (res.end != IME_END_OK) { *n = 0; return 0; }
    text[KB_LIMIT] = 0;
    k = 0;
    while (k < cap && k < KB_LIMIT && text[k]) k++;
    memcpy(out, text, k * 2);
    *n = k;
    return 1;
}

int text_entry_run(const SwkbdRequest *req, uint16_t *out, size_t cap, size_t *n) {
    const char *test = cfg_get("MKW_SWKBD_TEST");
    if (test && !strcmp(test, "cancel")) { *n = 0; return 0; }
    const char *on = cfg_get("MKW_PS5_IME");
    if (on && *on && strcmp(on, "0")) {
        int r = ime_run(req, out, cap, n);
        if (r >= 0) return r;
        rt_log("swkbd: the system keyboard did not open: the starting text is taken");
    }
    size_t k = 0;
    while (k < cap && req->initial[k]) k++;
    memcpy(out, req->initial, k * 2);
    *n = k;
    rt_log("swkbd: no text entry on this host (MKW_PS5_IME=1 for the system keyboard): the %s name is taken",
           req->game_initial ? "game's" : "default");
    return k > 0;
}
