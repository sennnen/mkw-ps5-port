/* Native services (D-023). sm: hands out sessions to the services below; each service is a
 * handler over parsed requests, reading x->req and setting x->result / x->out / returned objects.
 * Unknown services and commands are fatal, naming them, so the boot itself says what to implement
 * next. Command numbers are the Switch 1 ones until a request shows otherwise. */
#include <string.h>

#include "rt.h"

_Noreturn void ipc_unimplemented(CpuState *c, IpcCtx *x) {
    ipc_dump(x->obj_name, x->req.msg, 16);
    rt_backtrace(c);
    rt_fatal("%s: command %u not implemented (from %s)", x->obj_name, x->req.cmd, ft_describe(c->x[30]));
}

static void ipc_unimplemented_handler(CpuState *c, IpcCtx *x) { ipc_unimplemented(c, x); }

/* ---- lm: log manager. OpenLogger(pid) -> ILogger; ILogger: Log(buffer), SetDestination. ---- */
static void lm_logger(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: {  /* Log(buffer: binary log packet). Printable runs are shown. */
        IpcBuffer b = x->req.num_x ? x->req.x[0] : x->req.a[0];
        const uint8_t *p = (const uint8_t *)(uintptr_t)b.addr;
        char text[512];
        size_t n = 0;
        for (uint64_t i = 0; i < b.size && n < sizeof text - 1; i++)
            if (p[i] >= 0x20 && p[i] < 0x7f) text[n++] = (char)p[i];
            else if (n && text[n - 1] != ' ') text[n++] = ' ';
        text[n] = 0;
        rt_log("lm: %s", text);
        return;
    }
    case 1: return;  /* SetDestination */
    default: ipc_unimplemented(c, x);
    }
}

static void lm_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0: ipc_return_object(x, "lm:ILogger", lm_logger, 0); return;  /* OpenLogger(pid) */
    default: ipc_unimplemented(c, x);
    }
}

typedef struct { const char *name; ServiceHandler handler; } ServiceDef;
static const ServiceDef services[] = {
    {"lm", lm_service},
    {"appletOE", applet_oe_service},
    {"pctl", pctl_service},
    {"time:u", time_service},
    {"fsp-srv", fs_service},
    {"acc:u0", acc_service},
    {"nifm:u", nifm_service},
    {"friend:u", friend_service},
    {"aoc:u", aoc_service},
    {"hid", hid_service},
    {"prepo:u", prepo_service},
    {"aud:u", aud_service},
    {"hwopus", hwopus_service},
    {0, 0},
};

/* The NPDM's access list decides, as sm does on the console. Entries ending in '*' match prefixes. */
#define SM_NOT_ALLOWED 0x1015u  /* sm module 21, description 8 (Switch 1 value) */
static int service_permitted(const char *name) {
    for (int i = 0; i < rt_npdm.nservices; i++) {
        const char *p = rt_npdm.services[i];
        size_t n = strlen(p);
        if (n && p[n - 1] == '*' ? strncmp(p, name, n - 1) == 0 : strcmp(p, name) == 0) return 1;
    }
    return 0;
}

/* ---- sm: (TIPC): 0 RegisterClient(pid), 1 GetServiceHandle(name) -> move handle ---- */
static void sm_service(CpuState *c, IpcCtx *x) {
    switch (x->req.cmd) {
    case 0:
        rt_log("sm: RegisterClient");
        return;
    case 1: {
        char name[9] = {0};
        memcpy(name, x->req.args, 8);
        if (!service_permitted(name)) {
            rt_log("sm: GetServiceHandle(\"%s\"): not permitted by the NPDM", name);
            x->result = SM_NOT_ALLOWED;
            x->move[x->nmove++] = 0;  /* TIPC replies keep their fixed layout: the SDK reads the result after the handle slot */
            return;
        }
        for (const ServiceDef *d = services; d->name; d++)
            if (strcmp(d->name, name) == 0) {
                Session *s = session_new(name, d->handler, 0);
                x->move[x->nmove++] = s->handle;
                rt_log("sm: GetServiceHandle(\"%s\") = 0x%x", name, s->handle);
                return;
            }
        /* Not implemented yet: hand out a session anyway; its first request is fatal and names
         * the command, which saves a round of finding out. */
        Session *s = session_new(name, ipc_unimplemented_handler, 0);
        x->move[x->nmove++] = s->handle;
        rt_log("sm: GetServiceHandle(\"%s\") = 0x%x (not implemented yet)", name, s->handle);
        return;
    }
    default: ipc_unimplemented(c, x);
    }
}

Session *service_sm_session(void) { return session_new("sm:", sm_service, 0); }
