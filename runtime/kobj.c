/* Kernel objects other than sessions: events (a writable side that signals and a readable side
 * that waits) and the waits on them. Horizon semantics (Switch 1 SVC list, unverified on Switch 2
 * beyond the calls the boot has made): an event stays signalled until ClearEvent / ResetSignal;
 * WaitSynchronization returns the index of the first signalled handle or times out.
 * All state is under the host's one sync lock; waiters sleep on its condition. */
#include <stdio.h>
#include <stdlib.h>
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

enum { H_FREE, H_READABLE, H_WRITABLE, H_THREAD, H_SHMEM, H_TMEM };
typedef struct { int kind; KEvent *e; GuestThread *t; KSharedMemory *m; uint64_t addr, size; } HandleEntry;  /* addr/size: transfer memory */  /* threads: e is the exit event */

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
            handles[i].m = 0;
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
    thread_wake_event_waiters();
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

GuestThread *kobj_thread_locked(uint32_t h) {  /* with the sync lock already held */
    HandleEntry *he = handle_get(h);
    return he && he->kind == H_THREAD ? he->t : 0;
}

GuestThread *kobj_thread(uint32_t h) {
    host_sync_lock();
    GuestThread *t = kobj_thread_locked(h);
    host_sync_unlock();
    return t;
}

KSharedMemory *kshmem_new(const char *name, uint64_t size) {
    KSharedMemory *m = calloc(1, sizeof *m);
    snprintf(m->name, sizeof m->name, "%s", name);
    m->size = size;
    m->backing = m->data = calloc(1, size);
    return m;
}

uint32_t kshmem_handle(KSharedMemory *m) {
    host_sync_lock();
    uint32_t h = handle_new(H_SHMEM, 0);
    handles[h - FIRST_HANDLE].m = m;
    host_sync_unlock();
    return h;
}

/* Map / unmap: with guest addresses equal to host addresses the pages cannot be aliased portably,
 * so the contents move: into the guest range at map time (which then becomes `data`), back to the
 * service's copy at unmap time. One mapping at a time. */
static uint32_t shmem_svc(CpuState *c, int map) {
    host_sync_lock();
    HandleEntry *he = handle_get((uint32_t)c->x[0]);
    KSharedMemory *m = he && he->kind == H_SHMEM ? he->m : 0;
    host_sync_unlock();
    uint64_t addr = c->x[1], size = c->x[2];
    if (!m) return R_INVALID_HANDLE;
    if (size != m->size) rt_fatal("%s: mapped with size 0x%llx, object is 0x%llx", m->name, (unsigned long long)size, (unsigned long long)m->size);
    if (map) {
        if (m->mapped_at) rt_fatal("%s: mapped twice", m->name);
        if (host_commit((void *)(uintptr_t)addr, size)) rt_fatal("%s: host commit failed", m->name);
        memcpy((void *)(uintptr_t)addr, m->backing, size);
        mem_set(addr, size, MS_SHARED, (uint32_t)c->x[3] & (MP_R | MP_W));
        m->mapped_at = addr;
        m->data = (uint8_t *)(uintptr_t)addr;
        rt_log("svcMapSharedMemory(%s) at 0x%llx", m->name, (unsigned long long)addr);
    } else {
        if (m->mapped_at != addr) return R_INVALID_STATE;
        memcpy(m->backing, (void *)(uintptr_t)addr, size);
        m->data = m->backing;
        m->mapped_at = 0;
        mem_set(addr, size, MS_FREE, MP_NONE);
    }
    return R_SUCCESS;
}

/* Transfer memory: a client lends [addr, addr+size) to a service. Services are native code in
 * this process, so the memory is simply recorded; the owner keeps access (Horizon would make it
 * inaccessible to the owner until the handle is closed; nothing here relies on that). */
int kobj_transfer_memory(uint32_t h, uint64_t *addr, uint64_t *size) {
    host_sync_lock();
    HandleEntry *he = handle_get(h);
    int ok = he && he->kind == H_TMEM;
    if (ok) { *addr = he->addr; *size = he->size; }
    host_sync_unlock();
    return ok ? 0 : -1;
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
    GuestThread *self = thread_current();
    for (;;) {
        for (int i = 0; i < n; i++)
            if (ev[i]->signalled) {
                sched_acquire_locked(self);
                host_sync_unlock();
                c->x[0] = R_SUCCESS;
                c->x[1] = (uint64_t)i;
                return;
            }
        if (timeout == 0) break;
        /* CancelSynchronization: after signalled objects and a zero timeout, as in Horizon's
         * wait (order UNVERIFIED on Switch 2; Switch 1 behaviour). */
        if (self->sync_cancel) {
            self->sync_cancel = 0;
            sched_acquire_locked(self);
            host_sync_unlock();
            c->x[0] = R_CANCELLED;
            c->x[1] = (uint64_t)-1;
            return;
        }
        sched_release_locked(self);  /* blocking: the core goes to another thread */
        if (deadline == ~0ull && thread_running_count() <= 1) {
            host_sync_unlock();
            for (int i = 0; i < n; i++) rt_log("  waiting on 0x%x (%s)", hs[i], ev[i]->name);
            rt_backtrace(c);
            rt_fatal("svcWaitSynchronization: endless wait with no other thread to signal it");
        }
        self->event_wait = 1;
        int timed_out = host_cond_wait(self->cv, deadline);
        self->event_wait = 0;
        if (timed_out) break;
    }
    sched_acquire_locked(self);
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
        else if (n == 0x11) { he->e->signalled = 1; thread_wake_event_waiters(); }
        else if (n == 0x17 && !he->e->signalled) r = R_INVALID_STATE;
        else he->e->signalled = 0;
        host_sync_unlock();
        if (r == R_INVALID_HANDLE && n != 0x17) rt_fatal("svc 0x%x: bad event handle 0x%llx", n, (unsigned long long)c->x[0]);
        c->x[0] = r;
        return 1;
    }
    case 0x18: wait_sync(c); return 1;
    case 0x19: {  /* CancelSynchronization(thread handle w0): its WaitSynchronization, now or next, returns "cancelled" */
        host_sync_lock();
        GuestThread *t = (uint32_t)c->x[0] == 0xffff8000u ? thread_current() : kobj_thread_locked((uint32_t)c->x[0]);
        if (t) {
            t->sync_cancel = 1;
            if (t->event_wait) host_cond_signal(t->cv);
        }
        host_sync_unlock();
        static int logged;
        if (logged++ < 4) rt_log("svcCancelSynchronization(0x%x)%s", (uint32_t)c->x[0], t ? "" : ": no such thread");
        c->x[0] = t ? R_SUCCESS : R_INVALID_HANDLE;
        return 1;
    }
    case 0x15: {  /* CreateTransferMemory(addr x1, size x2, perm w3) -> w1 handle */
        host_sync_lock();
        uint32_t h = handle_new(H_TMEM, 0);
        handles[h - FIRST_HANDLE].addr = c->x[1];
        handles[h - FIRST_HANDLE].size = c->x[2];
        host_sync_unlock();
        c->x[0] = R_SUCCESS;
        c->x[1] = h;
        return 1;
    }
    case 0x13: c->x[0] = shmem_svc(c, 1); return 1;  /* MapSharedMemory(handle w0, addr x1, size x2, perm w3) */
    case 0x14: c->x[0] = shmem_svc(c, 0); return 1;  /* UnmapSharedMemory(handle w0, addr x1, size x2) */  /* WaitSynchronization(x1 handles, w2 count, x3 timeout ns) -> w1 index */
    default: return 0;
    }
}
