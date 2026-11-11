// The PS5 system's events for the title (ps5_system.h): a thread polls libSceSystemService for the title's status and
// its events, and tells the runtime when the title loses or regains the focus (the PS button's control centre or
// another system screen over the game, the home screen) and when the console comes back from rest mode. ov_system.c
// turns that into nn::oe focus messages and pauses the game as a Switch suspends it. Ours (D-065).
//
// Layouts (no header for them on this Mac; the PS4 ones as the public homebrew SDKs describe them, UNVERIFIED on the
// PS5's library, so the first status and every event are logged raw):
//   SceSystemServiceStatus: s32 number of events waiting, then bools: system UI overlaid, in background execution,
//                           CPU mode 7, live streaming, out of the VR play area; reserved bytes (125) after.
//   SceSystemServiceEvent:  s32 event type, then an 8 KiB parameter union. ON_RESUME is 0x10000000.
// A title is frozen in rest mode and runs on after it; the PS4's SDK gives no event before it unless the title asks
// (sceSystemServiceEnableSuspendNotification), whose event number and answer we do not know: MKW_PS5_SUSPEND_NOTIFY.
//
// Environment (read once):
//   MKW_PS5_SYSEVENTS=0            no watcher (the game keeps the focus whatever the console shows)
//   MKW_PS5_SYSEVENT_MS=<ms>       poll period, default 100
//   MKW_PS5_FOCUS_DEBOUNCE_MS=<ms> how long the system UI must stay up before the focus goes, default 300 (a
//                                  notification toast should not pause the race; the home screen goes at once)
//   MKW_PS5_SUSPEND_NOTIFY=1       ask for the suspend notification and treat an event we do not know as one (make the
//                                  save safe, sceSystemServiceDeclareReadyForSuspend); default 0, experimental
//   MKW_PS5_ENTER_BUTTON=auto|circle|cross   the confirm button (ps5_enter_circle), default auto (the system's)
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform.h"
#include "ps5_int.h"
#include "ps5_system.h"

int sceSystemServiceGetStatus(void *status);
int sceSystemServiceReceiveEvent(void *event);
int sceSystemServiceParamGetInt(int32_t id, int32_t *value);
int sceSystemServiceEnableSuspendNotification(void);   // arguments UNVERIFIED (none on the PS4 as far as known)
int sceSystemServiceDeclareReadyForSuspend(void);      // arguments UNVERIFIED

enum { EVENT_ON_RESUME = 0x10000000 };
enum { PARAM_LANG = 1, PARAM_DATE_FORMAT = 2, PARAM_TIME_FORMAT = 3, PARAM_TIME_ZONE = 4, PARAM_SUMMERTIME = 5,
       PARAM_ENTER_BUTTON = 1000 };

typedef struct {
    int32_t events;
    uint8_t ui_overlaid, background, cpu_mode7, live_streaming, out_of_vr_area;
    uint8_t reserved[251];   // 125 on the PS4; more room in case the PS5's is longer
} SysStatus;

static const char *const focus_names[] = {"?", "in focus", "out of focus (system UI over the game)",
                                          "in the background (home screen or another app)"};

static int env_int(const char *name, int def) {
    const char *e = getenv(name);
    return e && *e ? atoi(e) : def;
}

__attribute__((format(printf, 1, 2))) static void logf_(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    ps5_log(line);
}

int ps5_sys_param_int(int32_t id, int32_t *value) {
    static volatile int32_t logged[8];   // ids 1-7 and 1000 (slot 0)
    int32_t v = -1;
    int r = sceSystemServiceParamGetInt(id, &v);
    int slot = id == PARAM_ENTER_BUTTON ? 0 : id > 0 && id < 8 ? id : -1;
    if (slot >= 0 && !plat_xchg32(&logged[slot], 1))
        logf_("platform: system setting %d: sceSystemServiceParamGetInt -> %#x, value %d", (int)id, (unsigned)r, (int)v);
    if (r) return 0;
    if (value) *value = v;
    return 1;
}

int ps5_enter_circle(void) {
    static volatile int32_t cached = -1;
    int32_t c = cached;
    if (c >= 0) return (int)c;
    const char *e = getenv("MKW_PS5_ENTER_BUTTON");
    const char *from = "MKW_PS5_ENTER_BUTTON";
    if (e && !strcmp(e, "circle")) c = 1;
    else if (e && !strcmp(e, "cross")) c = 0;
    else {
        int32_t v = 1;
        from = ps5_sys_param_int(PARAM_ENTER_BUTTON, &v) ? "the system setting" : "default (the setting did not read)";
        c = v == 0;
    }
    if (plat_cas32(&cached, c, -1) == -1)
        logf_("platform: confirm button %s (%s)", c ? "Circle" : "Cross", from);
    return (int)cached;
}

// ---- the watcher
static Ps5SysHooks hooks;
static volatile int32_t focus = PS5_FOCUS_IN;

int ps5_sys_focus(void) { return (int)focus; }

// The system settings a title follows, logged once at start: the language (ps5_sys.c maps it), the date and time
// formats (the game has none of its own: logged only), the time zone the system keeps against what localtime says.
static void settings_log(void) {
    int32_t v;
    for (int32_t id = PARAM_LANG; id <= PARAM_SUMMERTIME; id++) ps5_sys_param_int(id, &v);
    ps5_enter_circle();
    time_t t = time(NULL);
    struct tm l;
    if (localtime_r(&t, &l))
        logf_("platform: localtime says UTC%+ld min (dst %d, zone %s); the system's zone setting is above (id 4, "
              "minutes; sign UNVERIFIED)", (long)l.tm_gmtoff / 60, l.tm_isdst, l.tm_zone ? l.tm_zone : "?");
}

static void event_log(const uint8_t *ev, int r) {
    char hex[3 * 32 + 1];
    int k = 0;
    for (int i = 0; i < 32; i++) k += snprintf(hex + k, sizeof hex - (size_t)k, " %02x", ev[i]);
    int32_t type;
    memcpy(&type, ev, 4);
    logf_("platform: system event %#x (sceSystemServiceReceiveEvent -> %#x):%s", (unsigned)type, (unsigned)r, hex);
}

static void watch_main(void *arg) {
    (void)arg;
    ps5_thread_register("sysevent");
    const uint32_t period = (uint32_t)env_int("MKW_PS5_SYSEVENT_MS", 100);
    const uint64_t debounce = (uint64_t)env_int("MKW_PS5_FOCUS_DEBOUNCE_MS", 300) * 1000000ull;
    const int notify = env_int("MKW_PS5_SUSPEND_NOTIFY", 0);
    settings_log();
    if (notify)
        logf_("platform: sceSystemServiceEnableSuspendNotification -> %#x (MKW_PS5_SUSPEND_NOTIFY=1)",
              (unsigned)sceSystemServiceEnableSuspendNotification());
    static uint8_t ev[16384] __attribute__((aligned(16)));
    SysStatus st, was;
    memset(&was, 0, sizeof was);
    int fails = 0, first = 1, pending = PS5_FOCUS_IN;
    uint64_t pending_since = 0, last = plat_now_ns();
    for (;;) {
        plat_sleep_ms(period ? period : 100);
        uint64_t now = plat_now_ns(), gap = now - last;
        last = now;
        if (gap > 5000000000ull)   // the title did not run: rest mode, if the clock counts through it (UNVERIFIED)
            logf_("platform: the system watcher slept %.1f s (rest mode?)", (double)gap / 1e9);
        memset(&st, 0, sizeof st);
        int r = sceSystemServiceGetStatus(&st);
        if (r) {
            if (++fails <= 3 || fails % 600 == 0) logf_("platform: sceSystemServiceGetStatus -> %#x (%d failures)", (unsigned)r, fails);
            if (fails >= 50 && first) {
                ps5_log("platform: the system status does not read: no focus or rest mode events (watcher stops)");
                return;
            }
            continue;
        }
        fails = 0;
        if (first || memcmp(&st.ui_overlaid, &was.ui_overlaid, 5)) {
            logf_("platform: system status: %d events, overlaid %u, background %u, cpu mode 7 %u, streaming %u, out of "
                  "VR area %u", (int)st.events, st.ui_overlaid, st.background, st.cpu_mode7, st.live_streaming,
                  st.out_of_vr_area);
            first = 0;
        }
        was = st;
        for (int i = 0; i < st.events && i < 8; i++) {
            memset(ev, 0, 64);
            int e = sceSystemServiceReceiveEvent(ev);
            if (e) break;
            event_log(ev, e);
            int32_t type;
            memcpy(&type, ev, 4);
            if (type == EVENT_ON_RESUME) {
                ps5_log("platform: back from rest mode (ON_RESUME)");
                if (hooks.resumed) hooks.resumed(gap > 5000000000ull ? gap : 0);
            } else if (notify && (uint32_t)type != 0xffffffffu) {
                ps5_log("platform: an event we do not know with MKW_PS5_SUSPEND_NOTIFY=1: taken as a suspend notice");
                if (hooks.suspending) hooks.suspending();
                logf_("platform: sceSystemServiceDeclareReadyForSuspend -> %#x", (unsigned)sceSystemServiceDeclareReadyForSuspend());
            }
        }
        int want = st.background ? PS5_FOCUS_BACKGROUND : st.ui_overlaid ? PS5_FOCUS_OUT : PS5_FOCUS_IN;
        if (want != pending) pending = want, pending_since = now;
        if (pending == focus) continue;
        if (pending == PS5_FOCUS_OUT && focus == PS5_FOCUS_IN && now - pending_since < debounce) continue;
        plat_xchg32(&focus, pending);
        logf_("platform: the title is %s", focus_names[pending]);
        if (hooks.focus) hooks.focus(pending);
    }
}

void ps5_sys_watch(const Ps5SysHooks *h) {
    static volatile int32_t started;
    if (plat_xchg32(&started, 1)) return;
    if (!env_int("MKW_PS5_SYSEVENTS", 1)) {
        ps5_log("platform: MKW_PS5_SYSEVENTS=0: no focus or rest mode events");
        return;
    }
    if (h) hooks = *h;
    if (!plat_thread_spawn(watch_main, NULL, "sysevent", 256u << 10))
        ps5_log("platform: the system watcher thread did not start");
}
