/* Kernel objects other than sessions: events (a writable side that signals and a readable side
 * that waits) and the waits on them. Horizon semantics (Switch 1 SVC list, unverified on Switch 2
 * beyond the calls the boot has made): an event stays signalled until ClearEvent / ResetSignal;
 * WaitSynchronization returns the index of the first signalled handle or times out.
 * All state is under the host's one sync lock; waiters sleep on its condition. */
#include <stdio.h>
#include <string.h>

#include "rt.h"

#define R_SUCCESS 0
#define R_INVALID_HANDLE 0xe401u
#define R_TIMED_OUT 0xea01u
#define R_CANCELLED 0xec01u
#define R_OUT_OF_RANGE 0xee01u
#define R_INVALID_STATE 0xfa01u

struct KEvent {
    char name[40];
    int signalled;
};

enum { H_FREE, H_READABLE, H_WRITABLE, H_THREAD };
typedef struct { int kind; KEvent *e; GuestThread *t; } HandleEntry;  /* threads: e is the exit event */

#define FIRST_HANDLE 0x40001u
#define MAX_HANDLES 4096
static HandleEntry handles[MAX_HANDLES];

static KEvent events[1024];
static int nevents;

KEvent *kevent_new(const char *name) {
    host_sync_lock();
    if (nevents >= 1024) rt_fatal("too many events");
    KEvent *e = &events[nevents++];
    host_sync_unlock();
    snprintf(e->name, sizeof e->name, "%s", name);
    return e;
}

static uint32_t handle_new(int kind, KEvent *e) {
    for (int i = 0; i < MAX_HANDLES; i++)
        if (handles[i].kind == H_FREE) {
            handles[i].kind = kind;
            handles[i].e = e;
            handles[i].t = 0;
            return FIRST_HANDLE + (uint32_t)i;
        }
    rt_fatal("kernel handle table full");
}

static HandleEntry *handle_get(uint32_t h) {
    if (h < FIRST_HANDLE || h - FIRST_HANDLE >= MAX_HANDLES) return 0;
    HandleEntry *he = &handles[h - FIRST_HANDLE];
    return he->kind == H_FREE ? 0 : he;
}

uint32_t kevent_readable_handle(KEvent *e) {
    host_sync_lock();
    uint32_t h = handle_new(H_READABLE, e);
    host_sync_unlock();
    return h;
}

void kevent_signal(KEvent *e) {
    host_sync_lock();
    e->signalled = 1;
    host_sync_wake_all();
    host_sync_unlock();
}

void kevent_clear(KEvent *e) {
    host_sync_lock();
    e->signalled = 0;
    host_sync_unlock();
}

uint32_t kobj_thread_handle(GuestThread *t) {
    host_sync_lock();
    uint32_t h = handle_new(H_THREAD, t->exit_event);
    handles[h - FIRST_HANDLE].t = t;
    host_sync_unlock();
    return h;
}

GuestThread *kobj_thread(uint32_t h) {
    host_sync_lock();
    HandleEntry *he = handle_get(h);
    GuestThread *t = he && he->kind == H_THREAD ? he->t : 0;
    host_sync_unlock();
    return t;
}

int kobj_close(uint32_t h) {
    host_sync_lock();
    HandleEntry *he = handle_get(h);
    if (he) he->kind = H_FREE;
    host_sync_unlock();
    return he ? 0 : -1;
}

static void wait_sync(CpuState *c) {
    const uint32_t *hs = (const uint32_t *)(uintptr_t)c->x[1];
    int n = (int)(uint32_t)c->x[2];
    int64_t timeout = (int64_t)c->x[3];
    if (n < 0 || n > 64) { c->x[0] = R_OUT_OF_RANGE; return; }
    KEvent *ev[64];
    host_sync_lock();
    for (int i = 0; i < n; i++) {
        HandleEntry *he = handle_get(hs[i]);
        if (!he || (he->kind != H_READABLE && he->kind != H_THREAD)) {
            host_sync_unlock();
            rt_backtrace(c);
            rt_fatal("svcWaitSynchronization: handle 0x%x is not an event or thread (waiting on other objects is not implemented)", hs[i]);
        }
        ev[i] = he->e;
    }
    uint64_t deadline = timeout < 0 ? ~0ull : host_ticks_ns() + (uint64_t)timeout;
    for (;;) {
        for (int i = 0; i < n; i++)
            if (ev[i]->signalled) {
                host_sync_unlock();
                c->x[0] = R_SUCCESS;
                c->x[1] = (uint64_t)i;
                return;
            }
        if (timeout == 0) break;
        if (deadline == ~0ull && thread_running_count() <= 1) {
            host_sync_unlock();
            for (int i = 0; i < n; i++) rt_log("  waiting on 0x%x (%s)", hs[i], ev[i]->name);
            rt_backtrace(c);
            rt_fatal("svcWaitSynchronization: endless wait with no other thread to signal it");
        }
        if (host_sync_wait(deadline)) break;
    }
    host_sync_unlock();
    c->x[0] = R_TIMED_OUT;
}

int kobj_svc(CpuState *c, uint32_t n) {
    switch (n) {
    case 0x45: {  /* CreateEvent -> w1 writable handle, w2 readable handle */
        KEvent *e = kevent_new("guest event");
        host_sync_lock();
        c->x[1] = handle_new(H_WRITABLE, e);
        c->x[2] = handle_new(H_READABLE, e);
        host_sync_unlock();
        c->x[0] = R_SUCCESS;
        return 1;
    }
    case 0x11: case 0x12: case 0x17: {  /* SignalEvent(writable), ClearEvent(either), ResetSignal(readable) */
        host_sync_lock();
        HandleEntry *he = handle_get((uint32_t)c->x[0]);
        uint32_t r = R_SUCCESS;
        if (!he || (n == 0x11 && he->kind != H_WRITABLE) || (n == 0x17 && he->kind != H_READABLE)) r = R_INVALID_HANDLE;
        else if (n == 0x11) { he->e->signalled = 1; host_sync_wake_all(); }
        else if (n == 0x17 && !he->e->signalled) r = R_INVALID_STATE;
        else he->e->signalled = 0;
        host_sync_unlock();
        if (r == R_INVALID_HANDLE && n != 0x17) rt_fatal("svc 0x%x: bad event handle 0x%llx", n, (unsigned long long)c->x[0]);
        c->x[0] = r;
        return 1;
    }
    case 0x18: wait_sync(c); return 1;  /* WaitSynchronization(x1 handles, w2 count, x3 timeout ns) -> w1 index */
    default: return 0;
    }
}
