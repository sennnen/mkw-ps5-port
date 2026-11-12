// PS5 implementation of platform.h, time, locks and condition variables: linux_sync.c's lock words with the futex
// replaced by a table of condition variables keyed by address (the PS5 exposes no futex to titles). Ours (D-054).
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "platform.h"
#include "ps5_int.h"

// ---- the futex emulation, as a futex behaves: each waiter sleeps on its own condition variable (one per thread),
// queued in the bucket of its word's address; FUTEX_WAKE(n) wakes at most n waiters of that very word. (The first
// version woke a whole bucket per wake: with ~95 guest threads that thundering herd took 64% of the CPU, run 24.)
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FX_BUCKETS 1024
typedef struct FxWaiter {
    volatile uint32_t *w;
    struct FxWaiter *next;
    int woken;
    pthread_cond_t c;   // the thread's own, made once (fx_self)
} FxWaiter;
static struct { pthread_mutex_t m; FxWaiter *head; } fx[FX_BUCKETS];
static pthread_once_t fx_once = PTHREAD_ONCE_INIT;
static void fx_init(void) {
    for (int i = 0; i < FX_BUCKETS; i++) pthread_mutex_init(&fx[i].m, NULL);
}
// A thread inside futex_emul holds a bucket's mutex, which other threads' lock operations need: an interruption
// (ps5.c, plat_intr_stop) must not stop it there, or the interrupting thread can wait on that bucket forever while
// the stopped thread waits for it to resume (a real futex is one system call, so Linux never meets this).
_Thread_local volatile int ps5_in_futex;
static _Thread_local FxWaiter fx_me;
static _Thread_local int fx_me_ready;

static FxWaiter *fx_self(void) {
    if (!fx_me_ready) {
        pthread_condattr_t a;
        pthread_condattr_init(&a);
        pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
        pthread_cond_init(&fx_me.c, &a);
        pthread_condattr_destroy(&a);
        fx_me_ready = 1;
    }
    return &fx_me;
}

static void fx_unlink(unsigned b, FxWaiter *me) {
    for (FxWaiter **p = &fx[b].head; *p; p = &(*p)->next)
        if (*p == me) {
            *p = me->next;
            return;
        }
}

static long futex_emul(volatile uint32_t *w, int op, uint32_t val, const struct timespec *rel) {
    ps5_in_futex = 1;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    pthread_once(&fx_once, fx_init);
    unsigned b = (unsigned)((((uintptr_t)w) >> 2) * 0x9E3779B1u) % FX_BUCKETS;
    long r = 0;
    if (op == FUTEX_WAIT) {
        FxWaiter *me = fx_self();
        struct timespec at;
        if (rel) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            uint64_t t = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec + (uint64_t)rel->tv_sec * 1000000000u +
                         (uint64_t)rel->tv_nsec;
            at.tv_sec = (time_t)(t / 1000000000u), at.tv_nsec = (long)(t % 1000000000u);
        }
        pthread_mutex_lock(&fx[b].m);
        if (__atomic_load_n(w, __ATOMIC_ACQUIRE) != val) {
            errno = EAGAIN;
            r = -1;
        } else {
            me->w = w, me->woken = 0, me->next = fx[b].head, fx[b].head = me;
            while (!me->woken) {
                if (!rel) {
                    pthread_cond_wait(&me->c, &fx[b].m);
                } else if (pthread_cond_timedwait(&me->c, &fx[b].m, &at) == ETIMEDOUT && !me->woken) {
                    fx_unlink(b, me);
                    errno = ETIMEDOUT;
                    r = -1;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&fx[b].m);
    } else {
        int n = (int)val;
        pthread_mutex_lock(&fx[b].m);
        for (FxWaiter **p = &fx[b].head; *p && n > 0;) {
            FxWaiter *x = *p;
            if (x->w != w) {
                p = &x->next;
                continue;
            }
            *p = x->next;   // off the queue before it runs again: its next wait queues it afresh
            x->woken = 1;
            pthread_cond_signal(&x->c);
            n--, r++;
        }
        pthread_mutex_unlock(&fx[b].m);
    }
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    ps5_in_futex = 0;
    return r;
}

// ---- time

// Time from the CPU's timestamp counter, not clock_gettime: every system call costs ~22 us on this console
// (platprobe 2026-11-11: getpid, clock_gettime, sched_yield alike), and the runtime reads the clock all the time.
// The TSC runs at a constant rate (1596.3 MHz measured, HARDWARE.md); its frequency comes from the kernel once,
// and the count is anchored to CLOCK_MONOTONIC then, so both clocks agree. MKW_PS5_CLOCK=os keeps clock_gettime.
uint64_t sceKernelGetTscFrequency(void);
static uint64_t tsc0, ns0, tsc_mul;   // ns = ns0 + (tsc - tsc0) * tsc_mul >> 32
static int clock_mode;                // 0 not set up, 1 TSC, 2 the OS clock
static uint64_t os_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static void clock_setup(void) {
    const char *e = getenv("MKW_PS5_CLOCK");
    uint64_t hz = sceKernelGetTscFrequency();
    if ((e && !strcmp(e, "os")) || hz < 100000000u) {
        __atomic_store_n(&clock_mode, 2, __ATOMIC_RELEASE);
        return;
    }
    tsc_mul = (uint64_t)(((unsigned __int128)1000000000u << 32) / hz);
    tsc0 = __builtin_ia32_rdtsc();
    ns0 = os_now_ns();
    __atomic_store_n(&clock_mode, 1, __ATOMIC_RELEASE);
}

uint64_t plat_now_ns(void) {
    int m = __atomic_load_n(&clock_mode, __ATOMIC_ACQUIRE);
    if (!m) {
        static pthread_once_t once = PTHREAD_ONCE_INIT;   // not plat_once: its locks may read the clock
        pthread_once(&once, clock_setup);
        m = __atomic_load_n(&clock_mode, __ATOMIC_ACQUIRE);
    }
    if (m != 1) return os_now_ns();
    return ns0 + (uint64_t)(((unsigned __int128)(__builtin_ia32_rdtsc() - tsc0) * tsc_mul) >> 32);
}

uint64_t plat_counter(void) { return plat_now_ns(); }
uint64_t plat_counter_hz(void) { return 1000000000u; }

// The timer slack (50 us by default) is how late the kernel may wake a sleeping thread to batch wakeups. New threads
// inherit it from the thread that creates them.
void plat_timer_1ms(void) {}   // the PS5's timers have no slack setting

// clock_nanosleep wakes within the timer slack (50 us by default) of its deadline; the last PLAT_SPIN_NS are spent
// yielding so the deadline is met closely, as on Windows.
#define PLAT_SPIN_NS 100000u

void plat_sleep_ns(uint64_t ns) {
    uint64_t end = plat_now_ns() + ns;
    if (ns > PLAT_SPIN_NS) {
        uint64_t at = end - PLAT_SPIN_NS;
        for (uint64_t now = plat_now_ns(); now < at; now = plat_now_ns()) {   // relative sleeps (no clock_nanosleep)
            struct timespec ts = {(time_t)((at - now) / 1000000000u), (long)((at - now) % 1000000000u)};
            __atomic_fetch_add(&ps5_n_sleep, 1, __ATOMIC_RELAXED);
            nanosleep(&ts, NULL);
        }
    }
    while (plat_now_ns() < end) __atomic_fetch_add(&ps5_n_yield, 1, __ATOMIC_RELAXED), sched_yield();
}

void plat_wait_ns(uint64_t ns) {
    struct timespec ts = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
    __atomic_fetch_add(&ps5_n_sleep, 1, __ATOMIC_RELAXED);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

void plat_sleep_ms(uint32_t ms) {
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    __atomic_fetch_add(&ps5_n_sleep, 1, __ATOMIC_RELAXED);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

// ---- locks: a reader-writer lock in one 32-bit word, zero when free.
// bit 31: a writer holds it; bit 30: some thread sleeps on the word; bits 0-29: readers holding it.
// A thread that cannot take the lock sets the sleeper bit and waits on the futex; every release that finds the bit
// clears it and wakes all sleepers, which retry (and set it again if they still cannot get in). Readers do not enter
// while the sleeper bit is set, so a waiting writer is not starved by a stream of readers.

#define LK_W 0x80000000u
#define LK_S 0x40000000u
#define LK_R 0x3fffffffu
#define LK_SPINS 64
// A system call costs ~22 us on this console, so a contended lock is spun on for up to LK_SPIN_NS before its thread
// sleeps (64 pauses, ~1 us, on Linux where a futex costs well under 1 us). The clock is the TSC: cheap.
#define LK_SPIN_NS 30000u
static inline int lk_keep_spinning(int spin, uint64_t *t_spin) {
    if (spin < LK_SPINS) return 1;
    uint64_t now = plat_now_ns();
    if (!*t_spin) *t_spin = now;
    return now - *t_spin < LK_SPIN_NS;
}

// The kernel's own futex: FreeBSD's _umtx_op WAIT_UINT_PRIVATE / WAKE_PRIVATE, one system call each, as on Linux
// (the emulation above cost 61% of the CPU in mutexes and condition variables with ~95 guest threads, run 25).
// MKW_PS5_FUTEX=emul keeps the emulation.
struct ps5_umtx_time { struct timespec timeout; uint32_t flags, clockid; };
int _umtx_op(void *obj, int op, unsigned long val, void *uaddr, void *uaddr2);
#define UMTX_WAIT_UINT_PRIVATE 15
#define UMTX_WAKE_PRIVATE 16
static int use_umtx = -1;
static volatile uint64_t n_futex[4];   // waits, wakes, of them the locks' waits and wakes (ps5_futex_log)

static long futex(volatile uint32_t *w, int op, uint32_t val, const struct timespec *ts) {
    if (use_umtx < 0) {
        const char *e = getenv("MKW_PS5_FUTEX");
        use_umtx = !(e && !strcmp(e, "emul"));
    }
    __atomic_fetch_add(&n_futex[op == FUTEX_WAKE], 1, __ATOMIC_RELAXED);
    if (!use_umtx) return futex_emul(w, op, val, ts);
    if (op == FUTEX_WAKE) return _umtx_op((void *)w, UMTX_WAKE_PRIVATE, val, NULL, NULL);
    if (!ts) return _umtx_op((void *)w, UMTX_WAIT_UINT_PRIVATE, val, NULL, NULL);
    struct ps5_umtx_time t = {*ts, 0, CLOCK_MONOTONIC};   // relative
    return _umtx_op((void *)w, UMTX_WAIT_UINT_PRIVATE, val, (void *)(uintptr_t)sizeof t, &t);
}

static inline volatile uint32_t *lk(PlatMutex *m) { return (volatile uint32_t *)&m->p; }

// Sets the sleeper bit on s and sleeps while the word still equals the result.
static void lk_sleep(volatile uint32_t *w, uint32_t s) {
    if (!(s & LK_S) && !__atomic_compare_exchange_n(w, &s, s | LK_S, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    __atomic_fetch_add(&n_futex[2], 1, __ATOMIC_RELAXED);
    futex(w, FUTEX_WAIT, s | LK_S, NULL);
}

// One sleeper is woken, not all (ours, D-056: with ~95 guest threads on the kernel's big lock, waking all cost each
// of them two ~22 us system calls per unlock). A thread that slept takes the lock with the sleeper bit set again,
// so its own release wakes the next sleeper: at worst one spare wake when none is left, never a lost one.
static void lk_wake(volatile uint32_t *w) {
    __atomic_fetch_and(w, ~LK_S, __ATOMIC_RELAXED);
    __atomic_fetch_add(&n_futex[3], 1, __ATOMIC_RELAXED);
    futex(w, FUTEX_WAKE, 1, NULL);
}

// Futex system calls a second since the previous call (with the system-call cost line, ps5.c).
void ps5_futex_log(void) {
    static uint64_t last[4], t_last;
    uint64_t now = plat_now_ns(), c[4];
    for (int i = 0; i < 4; i++) c[i] = __atomic_load_n(&n_futex[i], __ATOMIC_RELAXED);
    double s = t_last ? (now - t_last) / 1e9 : 0;
    if (s > 0) {
        char line[160];
        snprintf(line, sizeof line, "platform: futex calls a second: %.0f waits (%.0f by locks), %.0f wakes (%.0f by locks)",
                 (c[0] - last[0]) / s, (c[2] - last[2]) / s, (c[1] - last[1]) / s, (c[3] - last[3]) / s);
        ps5_log(line);
    }
    for (int i = 0; i < 4; i++) last[i] = c[i];
    t_last = now;
}

void plat_mutex_init(PlatMutex *m) { m->p = 0; }

int plat_mutex_trylock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (!(s & (LK_W | LK_R)))
        if (__atomic_compare_exchange_n(w, &s, s | LK_W, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

// MKW_LOCK_PROF=1: time from finding a lock taken to getting it, per lock, for plat_lock_report (which locks the
// replay waits on: its recording spent 25-30 % of its wall time off the CPU, rt-k0/rt-k1). Off: one load per contention.
// Also how long a holder kept a lock that some thread slept waiting for, per the holder's caller: the waits name who
// waited, not which section to shorten (shadow_lock's ~1 ms waits at the fence, aq-on2, 06/11/2026).
#define LP_N 512
typedef struct { volatile uintptr_t a, ra, lk; volatile int64_t ns, n; } LpEnt;   // a: key of (lock, caller)
static LpEnt lp[LP_N], lp_hold[LP_N];
static int lp_on = -1;

// The locks this thread holds exclusively since MKW_LOCK_PROF found its first contention, with when and by whom.
#define LH_DEPTH 16
static __thread struct { const void *m; uintptr_t ra; uint64_t t; } lh[LH_DEPTH];
static __thread int nlh;

static uint64_t lp_begin(void) {
    if (lp_on < 0) {
        const char *e = getenv("MKW_LOCK_PROF");
        lp_on = e && *e && *e != '0';
    }
    return lp_on ? plat_now_ns() : 0;
}

static void lp_add(LpEnt *lp, const void *m, uint64_t t0, uintptr_t ra) {
    uintptr_t a = (uintptr_t)m, key = a ^ ra * 0x9E3779B97F4A7C15ull;
    uint64_t d = plat_now_ns() - t0;
    for (uint32_t i = (uint32_t)((key >> 3) * 0x9E3779B1u) % LP_N, k = 0; k < LP_N; k++, i = (i + 1) % LP_N) {
        uintptr_t cur = __atomic_load_n(&lp[i].a, __ATOMIC_RELAXED);
        if (!cur && __atomic_compare_exchange_n(&lp[i].a, &cur, key, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            cur = key, lp[i].ra = ra, lp[i].lk = a;
        if (cur == key && lp[i].ra == ra) {
            __atomic_fetch_add(&lp[i].ns, (int64_t)d, __ATOMIC_RELAXED), __atomic_fetch_add(&lp[i].n, 1, __ATOMIC_RELAXED);
            return;
        }
    }
}

static void lh_push(const void *m, uintptr_t ra) {
    if (nlh == LH_DEPTH) memmove(lh, lh + 1, sizeof lh - sizeof *lh), nlh--;   // one released by another thread
    lh[nlh].m = m, lh[nlh].ra = ra, lh[nlh++].t = plat_now_ns();
}

static void lh_pop(const void *m, int slept) {
    for (int i = nlh - 1; i >= 0; i--)
        if (lh[i].m == m) {
            if (slept) lp_add(lp_hold, m, lh[i].t, lh[i].ra);
            lh[i] = lh[--nlh];
            return;
        }
}

int plat_lock_report(int holds, char *buf, int size) {
    LpEnt *t = holds ? lp_hold : lp;
    int k = 0;
    for (int top = 0; top < 10; top++) {   // the ten longest waits since the last report, then reset
        int best = -1;
        for (int i = 0; i < LP_N; i++)
            if (t[i].a && t[i].ns > 0 && (best < 0 || t[i].ns > t[best].ns)) best = i;
        if (best < 0) break;
        if (k < size)
            k += snprintf(buf + k, (size_t)(size - k), "%s exe+%#lx from exe+%#lx %.1f ms (%lld)", top ? ";" : "",
                          (unsigned long)(t[best].lk - plat_exe_base()), (unsigned long)(t[best].ra - plat_exe_base()),
                          t[best].ns / 1e6, (long long)t[best].n);
        t[best].ns = -t[best].ns;   // taken; restored to zero below
    }
    for (int i = 0; i < LP_N; i++) t[i].ns = 0, t[i].n = 0;
    return k;
}

static inline __attribute__((always_inline)) void lock_at(PlatMutex *m, uintptr_t ra) {
    volatile uint32_t *w = lk(m);
    uint64_t t0 = 0, t_spin = 0;
    uint32_t slept = 0;   // LK_S once this thread has slept: it takes the lock with the bit set (lk_wake)
    for (int spin = 0;; spin++) {
        uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (!(s & (LK_W | LK_R))) {
            if (__atomic_compare_exchange_n(w, &s, s | LK_W | slept, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                if (t0) lp_add(lp, m, t0, ra);
                if (lp_on > 0) lh_push(m, ra);
                return;
            }
            continue;
        }
        if (!spin) t0 = lp_begin();
        if (lk_keep_spinning(spin, &t_spin)) plat_pause();
        else lk_sleep(w, s), t_spin = 0, slept = LK_S;
    }
}

void plat_mutex_lock(PlatMutex *m) { lock_at(m, (uintptr_t)__builtin_return_address(0)); }
void plat_mutex_lock_from(PlatMutex *m, uintptr_t ra) { lock_at(m, ra); }

void plat_mutex_unlock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_fetch_and(w, ~LK_W, __ATOMIC_RELEASE);
    if (lp_on > 0) lh_pop(m, (s & LK_S) != 0);
    if (s & LK_S) lk_wake(w);
}

int plat_mutex_trylock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (!(s & (LK_W | LK_S)))
        if (__atomic_compare_exchange_n(w, &s, s + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

void plat_mutex_lock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint64_t t0 = 0, t_spin = 0;
    uint32_t slept = 0;
    for (int spin = 0;; spin++) {
        uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (!(s & (LK_W | LK_S))) {
            if (__atomic_compare_exchange_n(w, &s, (s + 1) | slept, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                if (t0) lp_add(lp, m, t0, (uintptr_t)__builtin_return_address(0));
                return;
            }
            continue;
        }
        if (!spin) t0 = lp_begin();
        if (lk_keep_spinning(spin, &t_spin)) plat_pause();
        else lk_sleep(w, s), t_spin = 0, slept = LK_S;
    }
}

void plat_mutex_unlock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_sub_fetch(w, 1, __ATOMIC_RELEASE);
    if (!(s & LK_R) && (s & LK_S)) lk_wake(w);
}

// ---- condition variables: a sequence number in the first 32 bits. A waiter reads it before releasing the lock and
// sleeps only while it is unchanged, so a signal between the release and the sleep is not lost.

static inline volatile uint32_t *cv(PlatCond *c) { return (volatile uint32_t *)&c->p; }
// The upper 32 bits count the threads waiting (ours, D-055): a signal with none skips its wake, a ~22 us system
// call here. A waiter counts itself before it reads the sequence and a signaller bumps the sequence before it reads
// the count (both sequentially consistent), so either the waiter sees the new sequence or the signaller sees it.
static inline volatile uint32_t *cvn(PlatCond *c) { return (volatile uint32_t *)&c->p + 1; }

void plat_cond_init(PlatCond *c) { c->p = 0; }

// A waiter first spins up to CV_SPIN_NS watching the sequence (a signal then costs neither the wait's nor the wake's
// ~22 us system call), and counts itself a sleeper only when it goes to sleep, checking the sequence once more after.
// MKW_PS5_CV_SPIN_US (default 15): the game uses ~2 of the console's cores and waits on hand-offs, so spinning
// longer trades idle CPU for wake latency.
static uint64_t cv_spin_ns_v;
static inline uint64_t cv_spin_ns(void) {
    uint64_t v = __atomic_load_n(&cv_spin_ns_v, __ATOMIC_RELAXED);
    if (!v) {
        const char *e = getenv("MKW_PS5_CV_SPIN_US");
        v = (uint64_t)(e && *e ? atoi(e) : 15) * 1000u + 1;
        __atomic_store_n(&cv_spin_ns_v, v, __ATOMIC_RELAXED);
    }
    return v;
}
#define CV_SPIN_NS cv_spin_ns()
static int cv_spin(PlatCond *c, uint32_t seq) {   // 1: signalled while spinning
    uint64_t end = plat_now_ns() + CV_SPIN_NS;
    do {
        if (__atomic_load_n(cv(c), __ATOMIC_ACQUIRE) != seq) return 1;
        plat_pause();
    } while (plat_now_ns() < end);
    return 0;
}

void plat_cond_wait(PlatCond *c, PlatMutex *m) {
    uint32_t seq = __atomic_load_n(cv(c), __ATOMIC_SEQ_CST);
    plat_mutex_unlock(m);
    if (!cv_spin(c, seq)) {
        __atomic_add_fetch(cvn(c), 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(cv(c), __ATOMIC_SEQ_CST) == seq) futex(cv(c), FUTEX_WAIT, seq, NULL);
        __atomic_sub_fetch(cvn(c), 1, __ATOMIC_SEQ_CST);
    }
    plat_mutex_lock(m);
}

int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns) {
    uint32_t seq = __atomic_load_n(cv(c), __ATOMIC_SEQ_CST);
    plat_mutex_unlock(m);
    int timed_out = 0;
    if (!(ns > CV_SPIN_NS && cv_spin(c, seq))) {
        if (ns > CV_SPIN_NS) ns -= CV_SPIN_NS;
        struct timespec ts = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
        __atomic_add_fetch(cvn(c), 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(cv(c), __ATOMIC_SEQ_CST) == seq) {
            long r = futex(cv(c), FUTEX_WAIT, seq, &ts);
            timed_out = r == -1 && errno == ETIMEDOUT;
        }
        __atomic_sub_fetch(cvn(c), 1, __ATOMIC_SEQ_CST);
    }
    plat_mutex_lock(m);
    return !timed_out;
}

void plat_cond_signal(PlatCond *c) {
    __atomic_add_fetch(cv(c), 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(cvn(c), __ATOMIC_SEQ_CST)) futex(cv(c), FUTEX_WAKE, 1, NULL);
}

void plat_cond_broadcast(PlatCond *c) {
    __atomic_add_fetch(cv(c), 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(cvn(c), __ATOMIC_SEQ_CST)) futex(cv(c), FUTEX_WAKE, INT_MAX, NULL);
}

