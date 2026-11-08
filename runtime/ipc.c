/* IPC sessions and dispatch (D-023). A session handle names either one native object or, after
 * ConvertCurrentObjectToDomain, a domain: a table of objects addressed by ID in each request's
 * domain header. Handlers see an IpcCtx (parsed request in, result/output/objects out); the
 * framework writes the reply in the format the session needs (new handles for objects on plain
 * sessions, object IDs on domains). The request and reply live in the calling thread's message
 * buffer (TPIDRRO_EL0 + 0, 0x100 bytes). */
#include <stdio.h>
#include <string.h>

#include "rt.h"

#define MAX_SESSIONS 1024
static Session sessions[MAX_SESSIONS];
static uint32_t next_handle = 0x20001;

Session *session_new(const char *name, ServiceHandler handler, void *state) {
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (!sessions[i].handle && !sessions[i].refs) {
            memset(&sessions[i], 0, sizeof sessions[i]);
            sessions[i].handle = next_handle++;
            snprintf(sessions[i].obj.name, sizeof sessions[i].obj.name, "%s", name);
            sessions[i].obj.handler = handler;
            sessions[i].obj.state = state;
            return &sessions[i];
        }
    rt_fatal("too many IPC sessions");
}

Session *session_by_handle(uint32_t h) {
    if (!h) return 0;
    for (int i = 0; i < MAX_SESSIONS; i++)
        if (sessions[i].handle == h) return &sessions[i];
    return 0;
}

void session_close(uint32_t h) {
    Session *s = session_by_handle(h);
    if (!s) return;
    s->handle = 0;
    if (s->domain_of) { s->domain_of->refs--; s->domain_of = 0; }
}

static Session *domain_table(Session *s) { return s->domain_of ? s->domain_of : s; }

void ipc_dump(const char *what, const uint32_t *msg, int words) {
    char line[256];
    for (int i = 0; i < words; i += 8) {
        int n = snprintf(line, sizeof line, "  %s +%03x:", what, i * 4);
        for (int k = i; k < i + 8 && k < words; k++) n += snprintf(line + n, sizeof line - (size_t)n, " %08x", msg[k]);
        rt_log("%s", line);
    }
}

void ipc_return_object(IpcCtx *x, const char *name, ServiceHandler h, void *state) {
    if (x->nobj >= 8) rt_fatal("%s: too many objects in one reply", x->obj_name);
    IpcObject *o = &x->obj[x->nobj++];
    memset(o, 0, sizeof *o);
    snprintf(o->name, sizeof o->name, "%s", name);
    o->handler = h;
    o->state = state;
}

static int domain_add(Session *s, IpcObject *o) {
    for (int i = 0; i < MAX_DOMAIN_OBJECTS; i++)
        if (!s->domain[i].handler) { s->domain[i] = *o; return i + 1; }
    rt_fatal("%s: domain full", s->obj.name);
}

void ipc_dispatch(CpuState *c, Session *se, uint32_t *msg) {
    IpcCtx x;
    memset(&x, 0, sizeof x);
    x.session = se;
    if (ipc_parse(msg, &x.req, se->is_domain)) {
        ipc_dump(se->obj.name, msg, 32);
        rt_fatal("%s: malformed request (from %s)", se->obj.name, ft_describe(c->x[30]));
    }
    IpcRequest *r = &x.req;
    if (r->type == 2) { session_close(se->handle); return; }  /* close the session */

    /* The object this request is for. */
    IpcObject *target = &se->obj;
    Session *D = domain_table(se);
    if (se->is_domain && !r->tipc && (r->type == 4 || r->type == 6)) {
        if (r->domain_cmd == 2) {  /* close one domain object */
            if (r->object_id >= 1 && r->object_id <= MAX_DOMAIN_OBJECTS) memset(&D->domain[r->object_id - 1], 0, sizeof(IpcObject));
            ipc_reply(r, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0);
            return;
        }
        if (r->object_id < 1 || r->object_id > MAX_DOMAIN_OBJECTS || !D->domain[r->object_id - 1].handler) {
            rt_backtrace(c);
            rt_fatal("%s: request for unknown domain object %u", se->obj.name, r->object_id);
        }
        target = &D->domain[r->object_id - 1];
    }
    snprintf(x.obj_name, sizeof x.obj_name, "%s", target->name);
    x.state = target->state;

    if (!r->tipc && (r->type == 5 || r->type == 7)) {  /* control requests: session protocol */
        switch (r->cmd) {
        case 0: {  /* ConvertCurrentObjectToDomain -> object id */
            if (!se->is_domain) {
                se->is_domain = 1;
                D->domain[0] = se->obj;
            }
            uint32_t id = 1;
            ipc_reply(r, 0, &id, 1, 0, 0, 0, 0, 0, 0, 0);
            return;
        }
        case 3: {  /* QueryPointerBufferSize -> u16 */
            uint32_t size = 0x8000;
            ipc_reply(r, 0, &size, 1, 0, 0, 0, 0, 0, 0, 0);
            return;
        }
        case 2: case 4: {  /* CloneCurrentObject(Ex) -> a new session on the same object */
            Session *n = session_new(se->obj.name, se->obj.handler, se->obj.state);
            if (se->is_domain) {
                n->is_domain = 1;
                n->domain_of = D;
                D->refs++;
            }
            ipc_reply(r, 0, 0, 0, &n->handle, 1, 0, 0, 0, 0, 0);
            return;
        }
        default:
            ipc_dump(se->obj.name, msg, 16);
            rt_fatal("%s: control command %u not implemented (from %s)", se->obj.name, r->cmd, ft_describe(c->x[30]));
        }
    }

    target->handler(c, &x);

    /* Returned objects: new sessions (moved handles) or, on a domain, new object ids. */
    uint32_t move[8], ids[8];
    int nmove = 0, nids = 0;
    for (int i = 0; i < x.nobj; i++) {
        if (se->is_domain) ids[nids++] = (uint32_t)domain_add(D, &x.obj[i]);
        else move[nmove++] = session_new(x.obj[i].name, x.obj[i].handler, x.obj[i].state)->handle;
    }
    for (int i = 0; i < x.nmove; i++) move[nmove++] = x.move[i];
    int domain_msg = se->is_domain && (r->type == 4 || r->type == 6);
    ipc_reply(r, x.result, x.out, x.nout, move, nmove, x.copy, x.ncopy, domain_msg, ids, nids);
}
