#include <stdio.h>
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
 * their mask).
 *
 * Preemption, as on Horizon, happens as soon as a ready thread of higher priority wants a core:
 * the running thread is interrupted by a host signal (host_preempt_signal) and gives the core up
 * inside the signal handler, pausing its host thread wherever its lifted code was. A thread inside
 * runtime code (an SVC or a native function, in_runtime > 0) is not interrupted; it gives the core
 * up at its next SVC instead (sched_check). Requests are re-sent every millisecond until honoured,
 * in case the signal arrived while the thread was in runtime code. Before this, preemption happened
 * only at SVCs, which can fall inside a game spinlock's critical section and deadlock a higher-
 * priority thread spinning on the same core (seen: worker threads pinned to core 2).
 *
 * All state is under the host sync lock. */
#include <string.h>

#include "rt.h"

#define NCORES 6
static GuestThread *running[NCORES];
static uint64_t ready_seq;
static int nwaiting;  /* threads ready but without a core (under the lock; read racily as a hint) */
/* Per core: the best (lowest) priority among threads waiting for a core they may use there, 64 when
 * none. Written under the lock whenever the waiting set changes; read without it by the fast
 * paths of sched_check and sched_yield_guest. */
static int want[NCORES] = {64, 64, 64, 64, 64, 64};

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

/* Does a ready thread of higher priority than t want t's core? */
static int outranked(const GuestThread *t) {
    int k = t->run_core;
    if (k < 0) return 0;
    if (!allowed(t, k)) return 1;
    for (int i = 0; i < thread_count(); i++) {
        GuestThread *u = thread_at(i);
        if (u != t && u->sched_ready && !u->exited && allowed(u, k) && u->priority < t->priority) return 1;
    }
    return 0;
}

static void preempt_init(void);

/* t is ready but has no core: ask the lowest-priority thread running on a core t may use (and
 * that t outranks) to give it up. */
static void request_preempt(GuestThread *t) {
    GuestThread *victim = 0;
    for (int k = 0; k < NCORES; k++) {
        GuestThread *r = running[k];
        if (!allowed(t, k) || !r || r->priority <= t->priority || !best_for(t, k)) continue;
        if (!victim || r->priority > victim->priority) victim = r;
    }
    if (!victim) return;
    preempt_init();
    victim->preempt = 1;
    if (!victim->in_runtime) host_preempt_signal(victim->host);
}

static void recompute_want(void) {
    int w[NCORES] = {64, 64, 64, 64, 64, 64};
    if (nwaiting)
        for (int i = 0; i < thread_count(); i++) {
            GuestThread *u = thread_at(i);
            if (!u->sched_ready || u->exited) continue;
            for (int k = 0; k < NCORES; k++)
                if (u->priority < w[k] && allowed(u, k)) w[k] = u->priority;
        }
    for (int k = 0; k < NCORES; k++) __atomic_store_n(&want[k], w[k], __ATOMIC_RELAXED);
}

void sched_acquire_locked(GuestThread *t) {
    if (t->run_core >= 0) return;
    t->sched_ready = 1;
    nwaiting++;
    t->sched_seq = ++ready_seq;
    int k;
    if ((k = pick_core(t)) < 0) {
        recompute_want();
        request_preempt(t);
        while ((k = pick_core(t)) < 0) host_cond_wait(t->cv, ~0ull);
        running[k] = t;
        t->run_core = k;
        t->core_since = host_ticks_ns();
        t->sched_ready = 0;
        nwaiting--;
        recompute_want();
        return;
    }
    running[k] = t;
    t->run_core = k;
    t->core_since = host_ticks_ns();
    t->sched_ready = 0;
    nwaiting--;
}

void sched_release_locked(GuestThread *t) {
    t->preempt = 0;
    if (t->run_core < 0) return;
    int k = t->run_core;
    running[k] = 0;
    t->run_core = -1;
    t->core_ns += host_ticks_ns() - t->core_since;
    /* Wake the thread this core now goes to (the best ready one allowed on it). The others stay
     * asleep; one that loses the race asks again through the preemption resender. */
    GuestThread *best = 0;
    for (int i = 0; i < thread_count(); i++) {
        GuestThread *u = thread_at(i);
        if (!u->sched_ready || u->exited || !allowed(u, k)) continue;
        if (!best || u->priority < best->priority || (u->priority == best->priority && u->sched_seq < best->sched_seq)) best = u;
    }
    if (best) thread_wake(best);
}

void sched_acquire(GuestThread *t) { host_sync_lock(); sched_acquire_locked(t); host_sync_unlock(); }
void sched_release(GuestThread *t) { host_sync_lock(); sched_release_locked(t); host_sync_unlock(); }

/* At SVC entry (and from the preemption signal): give the core up if a ready thread of higher
 * priority wants it, or if this thread's affinity no longer allows its core. */
void sched_check(GuestThread *t) {
    if (!t) return;
    /* Fast path, without the lock: nobody is waiting for a core and the affinity still allows this
     * one. A thread that becomes ready meanwhile is handled by the preemption request it makes. */
    int k = t->run_core;
    if (!t->preempt && k >= 0 && allowed(t, k) && __atomic_load_n(&want[k], __ATOMIC_RELAXED) >= t->priority) return;
    host_sync_lock();
    t->preempt = 0;
    if (outranked(t)) {
        sched_release_locked(t);
        sched_acquire_locked(t);
    }
    host_sync_unlock();
}

/* The preemption signal, on the interrupted thread. Only lifted code is interrupted: it holds no
 * runtime lock, so taking the sync lock here is safe. */
/* Sampling profiler (rt_profile): host pcs of the threads holding cores, every 2 ms, counted in
 * 16-byte buckets; sched_profile_report() prints the hottest. */
int rt_profile;
int rt_draws;
int rt_verbose;
#define PROF_SLOTS 65536
static struct { uint64_t pc, n; } prof[PROF_SLOTS];
static uint64_t prof_total;
static void prof_add(uint64_t pc) {
    uint64_t key = pc >> 4, h = (key * 0x9e3779b97f4a7c15ull) >> 48;
    for (int i = 0; i < 64; i++, h = (h + 1) & (PROF_SLOTS - 1)) {
        uint64_t cur = __atomic_load_n(&prof[h].pc, __ATOMIC_RELAXED);
        if (cur == 0) {
            uint64_t z = 0;
            if (!__atomic_compare_exchange_n(&prof[h].pc, &z, key, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && z != key) continue;
            cur = key;
        }
        if (cur == key) { __atomic_add_fetch(&prof[h].n, 1, __ATOMIC_RELAXED); __atomic_add_fetch(&prof_total, 1, __ATOMIC_RELAXED); return; }
    }
}

static void on_preempt(void *uc) {
    GuestThread *t = thread_current();
    if (rt_profile) prof_add(host_signal_pc(uc));
    if (t && t->sample) { t->sample_pc = host_signal_pc(uc); t->sample = 0; }
    if (!t || t->in_runtime || !ft_host_pc_is_lifted(host_signal_pc(uc))) return;
    t->in_runtime++;
    sched_check(t);
    t->in_runtime--;
}

#include <pthread.h>
static void *preempt_resender(void *arg) {
    (void)arg;
    for (;;) {
        host_sleep_ns(1000000);
        if (!__atomic_load_n(&nwaiting, __ATOMIC_RELAXED)) continue;  /* nothing waits for a core */
        host_sync_lock();
        /* Every ready thread still without a core asks again: the threads holding the cores it may
         * use can have changed since it became ready. */
        for (int i = 0; i < thread_count(); i++) {
            GuestThread *t = thread_at(i);
            if (!t->sched_ready || t->exited) continue;
            if (pick_core(t) < 0) request_preempt(t);
            else thread_wake(t);  /* a core it may take is free: make sure it is awake */
        }
        for (int k = 0; k < NCORES; k++) {
            GuestThread *r = running[k];
            if (r && r->preempt && !outranked(r)) r->preempt = 0;
        }
        host_sync_unlock();
    }
    return 0;
}

static void preempt_init(void) {
    static int done;
    if (done) return;
    done = 1;
    /* Runtime code must lie outside the lifted code's address range, or the signal could pause a
     * thread holding a runtime lock. */
    const void *probe[] = {(const void *)sched_check, (const void *)rt_svc, (const void *)host_read_at,
                           (const void *)ft_lookup, (const void *)guest_call_fn, (const void *)rt_log};
    for (unsigned i = 0; i < sizeof probe / sizeof probe[0]; i++)
        if (ft_host_pc_is_lifted((uint64_t)(uintptr_t)probe[i])) {
            rt_log("sched: runtime code inside the lifted range; asynchronous preemption off");
            return;
        }
    host_preempt_install(on_preempt);
    pthread_t th;
    pthread_create(&th, 0, preempt_resender, 0);
    pthread_detach(th);
}

/* svcSleepThread(0 / -1 / -2): yield to other ready threads of the same priority (to the back of
 * the queue). */
void sched_yield_guest(GuestThread *t) {
    /* Nobody of the same or higher priority waits for this core: yielding changes nothing. */
    int k = t->run_core;
    if (k >= 0 && !t->preempt && __atomic_load_n(&want[k], __ATOMIC_RELAXED) > t->priority) return;
    host_sync_lock();
    sched_release_locked(t);
    sched_acquire_locked(t);
    host_sync_unlock();
}

int sched_core_of(const GuestThread *t) { return t->run_core; }

/* Diagnostics: interrupt each thread holding a core and log the host function it is in (lifted
 * functions are named after their guest address). */
#include <dlfcn.h>
void sched_sample_running(void) {
    preempt_init();
    GuestThread *th[NCORES] = {0};
    host_sync_lock();
    for (int k = 0; k < NCORES; k++)
        if ((th[k] = running[k])) { th[k]->sample = 1; host_preempt_signal(th[k]->host); }
    host_sync_unlock();
    host_sleep_ns(20000000);
    for (int k = 0; k < NCORES; k++) {
        if (!th[k]) continue;
        Dl_info info = {0};
        uint64_t pc = th[k]->sample_pc;
        rt_log("core %d: thread 0x%x host pc 0x%llx%s%s", k, th[k]->handle, (unsigned long long)pc,
               th[k]->sample ? " (no sample)" : ft_host_pc_is_lifted(pc) ? " (lifted code)" : " (runtime code)",
               th[k]->in_runtime ? ", in runtime" : "");
        const char *fn = th[k]->sample ? "(no sample)" : dladdr((void *)(uintptr_t)pc, &info) && info.dli_sname ? info.dli_sname : "?";
        rt_log("core %d: thread 0x%x at host %s+0x%llx (guest x19 %llx x20 %llx = +0x%llx, x21 %llx)", k, th[k]->handle, fn,
               (unsigned long long)(th[k]->sample || !info.dli_saddr ? 0 : pc - (uint64_t)(uintptr_t)info.dli_saddr),
               (unsigned long long)th[k]->c->x[19], (unsigned long long)th[k]->c->x[20],
               (unsigned long long)(th[k]->c->x[20] - rt_layout.code), (unsigned long long)th[k]->c->x[21]);
    }
}

static void *profiler(void *arg) {
    (void)arg;
    for (;;) {
        host_sleep_ns(2000000);
        host_sync_lock();
        for (int k = 0; k < NCORES; k++)
            if (running[k]) host_preempt_signal(running[k]->host);
        host_sync_unlock();
    }
    return 0;
}

void sched_profile_start(void) {
    if (!rt_profile) return;
    preempt_init();
    pthread_t th;
    pthread_create(&th, 0, profiler, 0);
    pthread_detach(th);
    rt_log("profiler: sampling the threads holding cores every 2 ms");
}

static int prof_cmp(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[1], y = ((const uint64_t *)b)[1];
    return x < y ? 1 : x > y ? -1 : 0;
}
void sched_profile_report(void) {
    if (!rt_profile) return;
    static uint64_t top[PROF_SLOTS][2];
    int n = 0;
    for (int i = 0; i < PROF_SLOTS; i++) if (prof[i].n) { top[n][0] = prof[i].pc << 4; top[n][1] = prof[i].n; n++; }
    qsort(top, (size_t)n, sizeof top[0], prof_cmp);
    /* Where this binary is loaded, for symbolising the addresses offline when dladdr cannot. */
    rt_log("profile: sched_profile_report is at %p", (void *)(uintptr_t)sched_profile_report);
    rt_log("profile: %llu samples, %d distinct 16-byte buckets; hottest:", (unsigned long long)prof_total, n);
    for (int i = 0; i < n && i < 80; i++) {
        Dl_info info = {0};
        int ok = dladdr((void *)(uintptr_t)top[i][0], &info) && info.dli_sname;
        rt_log("  prof %6.2f%% 0x%llx %s%s+0x%llx", 100.0 * (double)top[i][1] / (double)(prof_total ? prof_total : 1),
               (unsigned long long)top[i][0], ft_host_pc_is_lifted(top[i][0]) ? "L " : "R ", ok ? info.dli_sname : "?",
               ok ? (unsigned long long)(top[i][0] - (uint64_t)(uintptr_t)info.dli_saddr) : 0ull);
    }
}

/* Diagnostics (sync lock held): which thread each core is given to, and the waiting summary. */
int sched_cores_text(char *out, int size) {
    int n = 0;
    for (int k = 0; k < NCORES && n < size; k++)
        n += snprintf(out + n, (size_t)(size - n), " %d:%x", k, running[k] ? running[k]->handle : 0);
    if (n < size) n += snprintf(out + n, (size_t)(size - n), " waiting %d want", nwaiting);
    for (int k = 0; k < NCORES && n < size; k++) n += snprintf(out + n, (size_t)(size - n), " %d", want[k]);
    return n;
}
