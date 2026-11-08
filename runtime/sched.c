/* Guest scheduling on host threads, modelled on Horizon's per-core priority scheduler, because the
 * game relies on it: threads pinned to the same core never run at the same time, and the highest-
 * priority ready thread on a core runs (seen: a loader thread at priority 48 on core 0 must not
 * overtake the main thread, priority 44, also pinned to core 0).
 *
 * Each guest core has at most one running guest thread (it holds the core). A thread needs a core
 * to execute guest code; it gives the core up whenever it blocks (waits, locks, condition
 * variables, address arbitration, sleep, exit) and takes one again before continuing. A core goes
 * to the best ready thread allowed on it: lowest priority number, then earliest to become ready.
 * A thread may run on any core in its affinity mask (Horizon migrates threads to idle cores in
 * their mask). Preemption: a running thread yields at its next SVC when a ready thread of higher
 * priority wants its core (Horizon preempts at once; between SVCs lifted code runs on).
 *
 * All state is under the host sync lock. */
#include <string.h>

#include "rt.h"

#define NCORES 6
static GuestThread *running[NCORES];
static uint64_t ready_seq;

#include <stdlib.h>
static int one_core = -1;  /* MKW_ONE_CORE=1: every thread on core 0 (diagnostics: full serialisation) */
static int allowed(const GuestThread *t, int core) {
    if (one_core < 0) one_core = getenv("MKW_ONE_CORE") != 0;
    if (one_core) return core == 0;
    uint64_t m = t->core_mask ? t->core_mask : (1ull << (t->core >= 0 ? t->core : 0));
    return (m >> core) & 1;
}

/* Is t the best ready thread for this core? */
static int best_for(const GuestThread *t, int core) {
    for (int i = 0; i < thread_count(); i++) {
        GuestThread *u = thread_at(i);
        if (u == t || !u->sched_ready || u->exited || !allowed(u, core)) continue;
        if (u->priority < t->priority || (u->priority == t->priority && u->sched_seq < t->sched_seq)) return 0;
    }
    return 1;
}

static int pick_core(const GuestThread *t) {
    /* Prefer the ideal core when it is free. */
    if (t->core >= 0 && t->core < NCORES && allowed(t, t->core) && !running[t->core] && best_for(t, t->core)) return t->core;
    for (int k = 0; k < NCORES; k++)
        if (allowed(t, k) && !running[k] && best_for(t, k)) return k;
    return -1;
}

void sched_acquire_locked(GuestThread *t) {
    if (t->run_core >= 0) return;
    t->sched_ready = 1;
    t->sched_seq = ++ready_seq;
    int k;
    while ((k = pick_core(t)) < 0) host_sync_wait(~0ull);
    running[k] = t;
    t->run_core = k;
    t->sched_ready = 0;
}

void sched_release_locked(GuestThread *t) {
    if (t->run_core < 0) return;
    running[t->run_core] = 0;
    t->run_core = -1;
    host_sync_wake_all();
}

void sched_acquire(GuestThread *t) { host_sync_lock(); sched_acquire_locked(t); host_sync_unlock(); }
void sched_release(GuestThread *t) { host_sync_lock(); sched_release_locked(t); host_sync_unlock(); }

/* At SVC entry: give the core up if a ready thread of higher priority wants it, or if this
 * thread's affinity no longer allows its core. */
void sched_check(GuestThread *t) {
    if (!t) return;
    host_sync_lock();
    if (t->run_core >= 0) {
        int k = t->run_core, yield = !allowed(t, k);
        for (int i = 0; i < thread_count() && !yield; i++) {
            GuestThread *u = thread_at(i);
            if (u != t && u->sched_ready && !u->exited && allowed(u, k) && u->priority < t->priority) yield = 1;
        }
        if (yield) {
            sched_release_locked(t);
            sched_acquire_locked(t);
        }
    }
    host_sync_unlock();
}

/* svcSleepThread(0 / -1 / -2): yield to other ready threads of the same priority (to the back of
 * the queue). */
void sched_yield_guest(GuestThread *t) {
    host_sync_lock();
    sched_release_locked(t);
    sched_acquire_locked(t);
    host_sync_unlock();
}

int sched_core_of(const GuestThread *t) { return t->run_core; }
