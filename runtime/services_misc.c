/* Small services: parental controls (pctl), add-on content (aoc:u), error context (ectx:aw).
 * Command numbers follow Switch 1 until a request shows otherwise. Policy for a personal offline
 * port: no parental restrictions, no add-on content. */
#include <stdio.h>
#include <string.h>

#include "rt.h"

/* ---- pctl: CreateService / CreateServiceWithoutInitialize(pid) -> IParentalControlService ---- */
static void pctl_service_object(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 1: return;  /* Initialize */
    default: ipc_unimplemented(c, x);
    }
}

void pctl_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: case 1: ipc_return_object(x, "pctl:IParentalControlService", pctl_service_object, 0); return;
    default: ipc_unimplemented(c, x);
    }
}

/* ---- acc:u0: accounts. One local offline user, always open and selected. The uid is ours; the
 * nickname is the PS5 user who launched the title (MKW_USER_NAME overrides; "Player" otherwise). Switch 1 command numbers. ---- */
const uint32_t rt_player_uid[4] = {0x504b4d00u, 0x00000001u, 0x7265796cu, 0x00000001u};  /* any non-zero 128-bit id */
#define player_uid rt_player_uid

static void acc_profile(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: case 1: {  /* Get(out ProfileBase, [1: out UserData buffer]) / GetBase -> ProfileBase (0x38 bytes) */
        uint8_t base[0x38] = {0};
        memcpy(base, player_uid, 16);              /* uid */
        uint64_t stamp = 0;                        /* last edit time */
        memcpy(base + 0x10, &stamp, 8);
        char nick[33];
        static int said;
        int host = hid_user_nickname(nick);
        if (!said++) rt_log("acc: nickname \"%s\" (%s)", nick, host ? "host user" : "MKW_USER_NAME or default");
        memcpy(base + 0x18, nick, 0x20);  /* 0x20 bytes, NUL-terminated: at most 31 bytes of name */
        uint32_t w[14];
        memcpy(w, base, sizeof base);
        for (int i = 0; i < 14; i++) ipc_out_u32(x, w[i]);
        if (x->req.cmd == 0) {
            IpcBuffer b = ipc_out_buffer(x, 0);
            if (b.size) memset((void *)(uintptr_t)b.addr, 0, b.size);
        }
        return;
    }
    case 10: ipc_out_u32(x, 0); return;  /* GetImageSize -> u32: no image */
    default: ipc_unimplemented(c, x);
    }
}

/* IManagerForApplication (acc:u0 101 GetBaasAccountManagerForApplication): the user's network
 * service account. The offline user is answered as available with a fixed account id; what an
 * unlinked account answers on the console is UNVERIFIED. */
static void acc_baas_manager(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: return;                                        /* CheckAvailability */
    case 1: ipc_out_u64(x, 0x504b4d0000000001ull); return; /* GetAccountId -> u64 (ours) */
    default: ipc_unimplemented(c, x);
    }
}

void acc_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: ipc_out_u32(x, 1); return;  /* GetUserCount -> s32 */
    case 1: {                           /* GetUserExistence(uid) -> bool */
        ipc_out_u32(x, x->req.nargs >= 4 && memcmp(x->req.args, player_uid, 16) == 0);
        return;
    }
    case 2: case 3: {                   /* ListAllUsers / ListOpenUsers -> uid array (C buffer) */
        IpcBuffer b = ipc_out_buffer(x, 0);
        if (b.size) memset((void *)(uintptr_t)b.addr, 0, b.size);
        if (b.size >= 16) memcpy((void *)(uintptr_t)b.addr, player_uid, 16);
        return;
    }
    case 4:                             /* GetLastOpenedUser -> uid */
        for (int i = 0; i < 4; i++) ipc_out_u32(x, player_uid[i]);
        return;
    case 5: ipc_return_object(x, "acc:IProfile", acc_profile, 0); return;  /* GetProfile(uid) */
    case 101: ipc_return_object(x, "acc:IManagerForApplication", acc_baas_manager, 0); return;  /* (uid) */
    case 50: ipc_out_u32(x, 0); return;  /* IsUserRegistrationRequestPermitted -> bool */
    case 150: ipc_out_u32(x, 0); return; /* IsUserAccountSwitchLocked -> bool (the SDK reads one byte) */
    case 51:                            /* TrySelectUserWithoutInteraction(bool) -> uid */
        for (int i = 0; i < 4; i++) ipc_out_u32(x, player_uid[i]);
        return;
    case 100: case 140: case 160:       /* InitializeApplicationInfo(...) variants: pid (+ args), no output */
        rt_log("acc: InitializeApplicationInfo (command %u)", x->req.cmd);
        return;
    default: ipc_unimplemented(c, x);
    }
}

/* ---- nifm:u: network interface manager. Offline by policy (online play is out of scope): a
 * request is never accepted and there is no connection. Switch 1 command numbers. ---- */
#define NIFM_NO_CONNECTION 0x00006e6eu  /* nifm module 110, description 55 (Switch 1 value; any failure works) */

static struct { KEvent *request_event, *request_event2; } nifm;

static void nifm_request(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: ipc_out_u32(x, 1); return;                    /* GetRequestState -> s32: 1 (on hold / not accepted) */
    case 1: x->result = NIFM_NO_CONNECTION; return;       /* GetResult */
    case 2:                                               /* GetSystemEventReadableHandles -> two copy handles */
        if (!nifm.request_event) { nifm.request_event = kevent_new("nifm:Request"); nifm.request_event2 = kevent_new("nifm:Request2"); }
        x->copy[x->ncopy++] = kevent_readable_handle(nifm.request_event);
        x->copy[x->ncopy++] = kevent_readable_handle(nifm.request_event2);
        return;
    case 3: case 4: return;                               /* Cancel, Submit: nothing happens */
    default:
        if (x->req.cmd >= 5 && x->req.cmd <= 30 && !x->req.num_b && !x->req.num_c) {  /* setters: accepted */
            rt_log("nifm: IRequest %u accepted", x->req.cmd);
            return;
        }
        ipc_unimplemented(c, x);
    }
}

static void nifm_general(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 1: for (int i = 0; i < 4; i++) ipc_out_u32(x, 0); return;  /* GetClientId -> 16 bytes */
    case 4: ipc_return_object(x, "nifm:IRequest", nifm_request, 0); return;  /* CreateRequest(s32 preset) */
    case 12: x->result = NIFM_NO_CONNECTION; return;     /* GetCurrentIpAddress */
    case 18: x->result = NIFM_NO_CONNECTION; return;     /* GetInternetConnectionStatus */
    case 21: case 22: ipc_out_u32(x, 0); return;         /* IsAnyInternetRequestAccepted / IsAnyForegroundRequestAccepted -> bool */
    default: ipc_unimplemented(c, x);
    }
}

void nifm_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 4: case 5: ipc_return_object(x, "nifm:IGeneralService", nifm_general, 0); return;  /* CreateGeneralService(Old) */
    default: ipc_unimplemented(c, x);
    }
}

/* ---- friend:u: friends. Offline: no friends, presence and play-session declarations are
 * accepted and dropped. Switch 1 command numbers. ---- */
static KEvent *friend_completion;

static void friend_service_object(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0:  /* GetCompletionEvent -> copy handle */
        if (!friend_completion) friend_completion = kevent_new("friend:Completion");
        x->copy[x->ncopy++] = kevent_readable_handle(friend_completion);
        return;
    case 1: return;                                  /* Cancel */
    case 10120: case 10420:                          /* Is(Friend|Blocked)UserListCacheAvailable(uid) -> bool: the empty list is */
        ipc_out_u32(x, 1);
        return;
    case 10121: case 10421:                          /* Ensure(Friend|Blocked)UserListAvailable: done */
        return;
    case 10400:                                      /* GetBlockedUserListIds -> count 0 */
    case 10100: case 10101: case 10102:              /* GetFriendListIds / GetFriendList / UpdateFriendInfo -> count 0 */
        ipc_out_u32(x, 0);
        return;
    case 10600: case 10601: case 10610:              /* Declare(Open|Close)OnlinePlaySession, UpdateUserPresence */
        rt_log("friend: command %u dropped (offline)", x->req.cmd);
        return;
    case 10700: case 10701: {  /* GetPlayHistoryRegistrationKey(...) -> 0x40-byte key (B buffer). Ours: the uid
                                * repeated; the console's key format is UNVERIFIED (it is opaque to the game). */
        IpcBuffer b = ipc_out_buffer(x, 0);
        for (uint64_t k = 0; k + 16 <= b.size; k += 16) memcpy((uint8_t *)(uintptr_t)b.addr + k, player_uid, 16);
        return;
    }
    case 10702: case 10703:    /* AddPlayHistory: dropped */
        rt_log("friend: play history dropped (offline)");
        return;
    default: ipc_unimplemented(c, x);
    }
}

void friend_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: ipc_return_object(x, "friend:IFriendService", friend_service_object, 0); return;  /* CreateFriendService */
    default: ipc_unimplemented(c, x);
    }
}

/* aoc:u (nn::aoc, add-on content): the base game with no add-on content installed. Command
 * numbers from Switchbrew (secondary, UNVERIFIED on Switch 2); the SDK calls 50 at start-up. */
void aoc_service(CpuState *c, IpcCtx *x) {
    static KEvent *list_changed;
    switch (x->req.cmd) {
    case 0: case 2: ipc_out_u32(x, 0); return;      /* CountAddOnContent(ByApplicationId) -> 0 */
    case 1: case 3: ipc_out_u32(x, 0); return;      /* ListAddOnContent(ByApplicationId) -> 0 entries written */
    case 8: case 10:                                /* GetAddOnContentListChangedEvent(WithProcessId): never signalled */
        if (!list_changed) list_changed = kevent_new("aoc:ListChanged");
        x->copy[x->ncopy++] = kevent_readable_handle(list_changed);
        return;
    case 50: return;                                /* CheckAddOnContentMountStatus: nothing mounted, fine */
    default: ipc_unimplemented(c, x);
    }
}

/* prepo:u (play reports, telemetry): offline, so reports are accepted and dropped. The save
 * commands have no output; 10105 is what nn::prepo::PlayReport::Save(uid) sends in this SDK. */
void prepo_service(CpuState *c, IpcCtx *x) {
    static unsigned reports;
    switch (x->req.cmd) {
    case 10100: case 10101: case 10102: case 10103: case 10104: case 10105:
        if (!reports++) rt_log("prepo: play reports dropped (offline; command %u)", x->req.cmd);
        return;
    default: ipc_unimplemented(c, x);
    }
}
