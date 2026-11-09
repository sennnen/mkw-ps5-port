/* applet services (am): appletOE -> IApplicationProxy and the interfaces it hands out. Command
 * numbers follow Switch 1 (switchbrew's am list) until a request shows otherwise; each one that a
 * Switch 2 boot has actually used is noted in BINARY_MAP.md. Unknown commands are fatal. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

#define OBJ(name, fn) static void fn(CpuState *c, IpcCtx *x)

/* Applet state shared by the interfaces: their events, created on first use. */
static struct {
    KEvent *suspended_tick_changed, *gpu_error_detected;
    KEvent *message;           /* signalled while the message queue is non-empty */
    uint32_t queue[16];
    int nqueue;
    int started;
} am;

/* Applet messages (Switch 1 values): 15 FocusStateChanged. At start the application is in focus
 * and has been told so once (assumption: the Switch 1 launch sequence). */
static void am_start(void) {
    if (am.started) return;
    am.started = 1;
    am.message = kevent_new("am:Message");
    am.queue[am.nqueue++] = 15;
    kevent_signal(am.message);
}

static uint32_t event_handle(KEvent **e, const char *name) {
    if (!*e) *e = kevent_new(name);
    return kevent_readable_handle(*e);
}

/* Proxy getter 60 (Switch 2): nn::am::service::IGraphicsScalingParametersFunctions (named by the
 * SDK's type info). 10 GetGraphicsScalingParameters -> 12 bytes, the first u32 a level that
 * nn::oe::GetCurrentGraphicsScale maps 10/20/30 -> scale 0/1/2. Answered: level 20 and 1920x1080
 * for the other two words (their meaning is a guess); all UNVERIFIED. 1050
 * SetGraphicsScaleChangedNotificationEnabled: nothing changes the scale here. */
static void proxy60(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 10:
        ipc_out_u32(x, 20);
        ipc_out_u32(x, 1920);
        ipc_out_u32(x, 1080);
        return;
    case 1050:
        rt_log("am: SetGraphicsScaleChangedNotificationEnabled(%u)", x->req.nargs ? x->req.args[0] & 0xff : 0);
        return;
    default: ipc_unimplemented(c, x);
    }
}

/* An interface whose identity is not known yet: the first request on it is fatal and names it. */
static void unknown_object(CpuState *c, IpcCtx *x) { ipc_unimplemented(c, x); }

OBJ("ICommonStateGetter", common_state_getter) {
    am_start();
    switch (x->req.cmd) {
    case 0:  /* GetEventHandle -> copy handle: the message-queue event */
        x->copy[x->ncopy++] = kevent_readable_handle(am.message);
        return;
    case 1:  /* ReceiveMessage -> u32, or 0x680 (no message) */
        if (!am.nqueue) { x->result = 0x680; return; }
        ipc_out_u32(x, am.queue[0]);
        rt_log("am: message %u delivered", am.queue[0]);
        memmove(am.queue, am.queue + 1, sizeof am.queue[0] * (size_t)--am.nqueue);
        if (!am.nqueue) kevent_clear(am.message);
        return;
    case 5: ipc_out_u32(x, 1); return;   /* GetOperationMode -> u8: 1 console (docked) */
    case 6: ipc_out_u32(x, 1); return;   /* GetPerformanceMode -> u32: 1 boost (docked) */
    case 9: ipc_out_u32(x, 1); return;   /* GetCurrentFocusState -> u8: 1 in focus */
    case 900: return;  /* SetRequestExitToLibraryAppletAtExecuteNextProgramEnabled: no in, no out */
    case 66:           /* SetCpuBoostMode(u32) (nn::applet::SetCpuBoostMode in the backtrace): no effect here */
        rt_log("am: SetCpuBoostMode(%u)", x->req.nargs ? x->req.args[0] : 0);
        return;
    default: ipc_unimplemented(c, x);
    }
}

OBJ("ISelfController", self_controller) {
    switch (x->req.cmd) {
    case 1: case 2: return;  /* LockExit / UnlockExit (nn::oe::Enter/LeaveExitRequestHandlingSection) */
    /* Settings with no effect here (one process, no other applets, no sleep): accepted. */
    case 10:  /* SetScreenShotPermission(u32) */
    case 11:  /* SetOperationModeChangedNotification(u8) */
    case 12:  /* SetPerformanceModeChangedNotification(u8) */
    case 13:  /* SetFocusHandlingMode(u8, u8, u8) (nn::oe::SetFocusHandlingMode in the backtrace) */
    case 14:  /* SetRestartMessageEnabled(u8) */
    case 16:  /* SetOutOfFocusSuspendingEnabled(u8) */
    case 50:  /* SetHandlesRequestToDisplay(u8) */
    case 68:  /* SetAutoSleepDisabled(u8) */
        rt_log("am: ISelfController %u(0x%x) accepted", x->req.cmd, x->req.nargs ? x->req.args[0] : 0);
        return;
    case 91:  /* GetAccumulatedSuspendedTickChangedEvent -> copy handle. Never signalled: no suspends. */
        x->copy[x->ncopy++] = event_handle(&am.suspended_tick_changed, "am:SuspendedTickChanged");
        return;
    default: ipc_unimplemented(c, x);
    }
}

OBJ("IWindowController", window_controller) {
    switch (x->req.cmd) {
    case 1: ipc_out_u64(x, APPLET_RESOURCE_USER_ID); return;  /* GetAppletResourceUserId -> u64 */
    case 10: return;                                          /* AcquireForegroundRights */
    default: ipc_unimplemented(c, x);
    }
}

OBJ("IAudioController", audio_controller) {
    switch (x->req.cmd) {
    default: ipc_unimplemented(c, x);
    }
}

OBJ("IDisplayController", display_controller) {
    switch (x->req.cmd) {
    default: ipc_unimplemented(c, x);
    }
}

OBJ("ILibraryAppletCreator", library_applet_creator) {
    switch (x->req.cmd) {
    default: ipc_unimplemented(c, x);
    }
}

/* am storages (IStorage -> IStorageAccessor): a byte buffer owned by the runtime. */
typedef struct { uint8_t *data; uint64_t size; } AmStorage;

OBJ("IStorageAccessor", storage_accessor) {
    AmStorage *st = x->state;
    switch (x->req.cmd) {
    case 0: ipc_out_u64(x, st->size); return;  /* GetSize -> i64 */
    case 11: {                                  /* Read(i64 offset) -> buffer (type 0x22) */
        uint64_t off = ipc_arg_u64(x, 0);
        IpcBuffer b = ipc_out_buffer(x, 0);
        if (off > st->size || b.size > st->size - off) { x->result = 0x1aa80; return; }  /* am, 0xd5: out of range (UNVERIFIED code) */
        memcpy((void *)(uintptr_t)b.addr, st->data + off, b.size);
        return;
    }
    default: ipc_unimplemented(c, x);
    }
}

OBJ("IStorage", storage) {
    switch (x->req.cmd) {
    case 0: ipc_return_object(x, "am:IStorageAccessor", storage_accessor, x->state); return;  /* Open */
    default: ipc_unimplemented(c, x);
    }
}

/* The preselected-user launch parameter (kind 2): an application whose control data requires a
 * user account is started with the user chosen at launch. Layout from Switchbrew (secondary,
 * UNVERIFIED on Switch 2): u32 magic 0xc79497ca, u8 is_user_selected, 3 bytes padding, the 16-byte
 * user id, then zero padding up to 0x88 bytes. */
static AmStorage *preselected_user_storage(void) {
    static uint8_t buf[0x88];
    static AmStorage st = {buf, sizeof buf};
    uint32_t magic = 0xc79497cau;
    memcpy(buf, &magic, 4);
    buf[4] = 1;
    memcpy(buf + 8, rt_player_uid, 16);
    return &st;
}

OBJ("IApplicationFunctions", application_functions) {
    switch (x->req.cmd) {
    case 1: {  /* PopLaunchParameter(u32 kind) -> IStorage. Each parameter can be popped once; when there
                * is none, 0x480 (am, description 2), which nn::applet::TryPopFromApplicationParameterChannel
                * treats as "empty" (it aborts on any other failure). Kind 1 = user channel (none),
                * kind 2 = preselected user. */
        static int user_popped;
        uint32_t kind = x->req.args[0];
        rt_log("am: PopLaunchParameter(kind %u)", kind);
        if (kind == 2 && !user_popped) {
            user_popped = 1;
            ipc_return_object(x, "am:IStorage", storage, preselected_user_storage());
            return;
        }
        x->result = 0x480;
        return;
    }
    case 21: {  /* GetDesiredLanguage -> u64 language code (a string such as "en-GB"): MKW_LANGUAGE, else the
                 * host system's language (PS5 settings), else en-GB (hid.c) */
        char code[8];
        int from = hid_language(code);
        uint64_t v;
        memcpy(&v, code, 8);
        rt_log("am: desired language %s (%s)", code, getenv("MKW_LANGUAGE") && *getenv("MKW_LANGUAGE") ? "MKW_LANGUAGE" : from ? "system" : "default");
        ipc_out_u64(x, v);
        return;
    }
    case 40: ipc_out_u32(x, 1); return;  /* NotifyRunning -> bool */
    case 23: {  /* GetDisplayVersion -> 0x10-byte string (nn::oe::GetDisplayVersion). The control data is not
                 * in the dump; base game assumed "1.0.0" (UNVERIFIED), MKW_DISPLAY_VERSION overrides. */
        const char *v = getenv("MKW_DISPLAY_VERSION");
        char ver[16] = {0};
        snprintf(ver, sizeof ver, "%s", v && *v ? v : "1.0.0");
        uint32_t w[4];
        memcpy(w, ver, 16);
        for (int i = 0; i < 4; i++) ipc_out_u32(x, w[i]);
        return;
    }
    case 130:  /* GetGpuErrorDetectedSystemEvent -> copy handle. Never signalled. */
        x->copy[x->ncopy++] = event_handle(&am.gpu_error_detected, "am:GpuErrorDetected");
        return;
    default: ipc_unimplemented(c, x);
    }
}

OBJ("IDebugFunctions", debug_functions) {
    switch (x->req.cmd) {
    default: ipc_unimplemented(c, x);
    }
}

OBJ("IApplicationProxy", application_proxy) {
    switch (x->req.cmd) {
    case 0: ipc_return_object(x, "am:ICommonStateGetter", common_state_getter, 0); return;
    case 1: ipc_return_object(x, "am:ISelfController", self_controller, 0); return;
    case 2: ipc_return_object(x, "am:IWindowController", window_controller, 0); return;
    case 3: ipc_return_object(x, "am:IAudioController", audio_controller, 0); return;
    case 4: ipc_return_object(x, "am:IDisplayController", display_controller, 0); return;
    case 11: ipc_return_object(x, "am:ILibraryAppletCreator", library_applet_creator, 0); return;
    case 20: ipc_return_object(x, "am:IApplicationFunctions", application_functions, 0); return;
    case 1000: ipc_return_object(x, "am:IDebugFunctions", debug_functions, 0); return;
    default: {
        /* Switch 2 adds getters beyond the Switch 1 list (seen: 40, 60, each with no input and one
         * object out, sent by sdk's generic get-object helper). Hand out a named placeholder; its
         * first request says what it is. */
        if (x->req.nargs > 4 || x->req.num_x || x->req.num_a) ipc_unimplemented(c, x);
        if (x->req.cmd == 60) { ipc_return_object(x, "am:IApplicationProxy#60", proxy60, 0); return; }
        char name[32];
        snprintf(name, sizeof name, "am:IApplicationProxy#%u", x->req.cmd);
        rt_log("am: IApplicationProxy getter %u -> placeholder object", x->req.cmd);
        ipc_return_object(x, name, unknown_object, 0);
        return;
    }
    }
}

/* appletOE: 0 OpenApplicationProxy(pid, copy handle to own process) -> IApplicationProxy.
 * The Switch 2 SDK sends command 10 with the same pid and process handle (not in the Switch 1
 * list); taken here as the same request, unverified until the proxy's own commands confirm it. */
void applet_oe_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: case 10:
        ipc_dump("appletOE", x->req.msg, 24);
        ipc_return_object(x, "am:IApplicationProxy", application_proxy, 0); return;
    default: ipc_unimplemented(c, x);
    }
}
