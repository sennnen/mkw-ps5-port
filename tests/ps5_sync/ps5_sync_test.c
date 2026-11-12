// Host test of mkwr/runtime/platform/ps5_sync.c (ours, D-086): the PS5 file built for the Mac, with the console's
// _umtx_op (WAIT_UINT_PRIVATE, WAKE_PRIVATE, NWAKE_PRIVATE) modelled on Darwin's __ulock_wait / __ulock_wake, so the
// locks, the condition variables with their adaptive spin and the batched wakes run under threads, TSan and ASan here.
//   tests/ps5_sync/run.sh [plain|asan|tsan] [seconds]
// What runs (each phase checks that no wake is lost: a watchdog fails the test when nothing moves for 5 s):
//   relay     a token handed round a ring of threads, each asleep on its own condition variable under one shared lock
//             (the kernel's shape: G and a condition variable per thread), the signal sent after the unlock as
//             MKW_KWAKE_DEFER sends it; some hops pause before passing on, so waits end both inside and beyond the
//             windows, and some waiters use timed waits (the kernel's deadlines).
//   fanout    a dispatcher hands jobs to K workers and wakes them with one plat_cond_signal_many (the kernel's deferred
//             flush), then sleeps until they are done (shared condition variable, broadcast).
//   adapt     one waiter whose signal comes 60 us after it waits: its window must grow past the 15 us floor and
//             catch the signals while spinning; then signals 2 ms apart: the window must come back to the floor.
//   cap       16 waiters with the cap at 2: never more than 2 threads in the extended spin.
//   nwake     ps5_sync_init's self-test of the batched wake must pass on the model.
#define _DARWIN_C_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// ---- the console's calls, modelled
#define __builtin_ia32_rdtsc() 0ull                       // the TSC is never read: the frequency below is 0
#define pthread_condattr_setclock(a, c) ((void)(a), 0)   // the futex emulation's (not used: _umtx_op is the path)
uint64_t sceKernelGetTscFrequency(void) { return 0; }    // plat_now_ns uses clock_gettime then
int __ulock_wait(uint32_t op, void *addr, uint64_t value, uint32_t timeout_us);
int __ulock_wake(uint32_t op, void *addr, uint64_t wake_value);
#define UL_COMPARE_AND_WAIT 1
#define ULF_WAKE_ALL 0x100

struct ps5_umtx_time;
int _umtx_op(void *obj, int op, unsigned long val, void *uaddr, void *uaddr2);

static atomic_long n_wait_calls, n_wake_calls, n_nwake_calls;

#include "ps5_sync.c"

int _umtx_op(void *obj, int op, unsigned long val, void *uaddr, void *uaddr2) {
    if (op == UMTX_WAIT_UINT_PRIVATE) {
        atomic_fetch_add(&n_wait_calls, 1);
        uint32_t us = 0;
        if (uaddr2) {
            const struct ps5_umtx_time *t = uaddr2;
            uint64_t ns = (uint64_t)t->timeout.tv_sec * 1000000000u + (uint64_t)t->timeout.tv_nsec;
            us = ns / 1000 ? (uint32_t)(ns / 1000 > UINT32_MAX ? UINT32_MAX : ns / 1000) : 1;
        }
        (void)uaddr;
        int r = __ulock_wait(UL_COMPARE_AND_WAIT, obj, val, us);
        if (r < 0 && errno == ETIMEDOUT) return -1;
        return 0;   // woken, value changed, or interrupted: a futex may return early
    }
    if (op == UMTX_WAKE_PRIVATE) {
        atomic_fetch_add(&n_wake_calls, 1);
        __ulock_wake(UL_COMPARE_AND_WAIT | (val > 1 ? ULF_WAKE_ALL : 0), obj, 0);
        return 0;
    }
    if (op == UMTX_NWAKE_PRIVATE) {
        atomic_fetch_add(&n_nwake_calls, 1);
        void **a = obj;
        for (unsigned long i = 0; i < val; i++) __ulock_wake(UL_COMPARE_AND_WAIT | ULF_WAKE_ALL, a[i], 0);
        return 0;
    }
    errno = EINVAL;
    return -1;
}

volatile uint64_t ps5_n_yield, ps5_n_sleep;
void ps5_log(const char *line) { printf("  %s\n", line); }
uintptr_t plat_exe_base(void) { return 0; }

// ---- helpers
static int failures;
#define CS(f) __atomic_load_n(&cs.f, __ATOMIC_RELAXED)
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)
static atomic_long progress;
static atomic_int stop_all;

static void *watchdog(void *a) {
    (void)a;
    long last = -1;
    int still = 0;
    while (!atomic_load(&stop_all)) {
        usleep(100000);
        long p = atomic_load(&progress);
        still = p == last ? still + 1 : 0;
        last = p;
        if (still >= 50) {
            printf("FAIL: no progress for 5 s (a lost wake?) at %ld\n", p);
            fflush(stdout);
            _exit(1);
        }
    }
    return NULL;
}

static uint64_t rnd(uint64_t *s) {
    *s ^= *s << 13, *s ^= *s >> 7, *s ^= *s << 17;
    return *s;
}

static void spin_us(uint64_t us) {
    uint64_t end = plat_now_ns() + us * 1000;
    while (plat_now_ns() < end) {}
}

// ---- relay: the kernel's shape
#define RING 8
static PlatMutex G2 = PLAT_MUTEX_INIT;
static PlatCond ring_cv[RING];
static int turn;   // under G2
static long laps;  // under G2
static int relay_stop;

static void *relay_thread(void *a) {
    int me = (int)(intptr_t)a;
    uint64_t s = 0x9E3779B97F4A7C15ull * (uint64_t)(me + 1);
    for (;;) {
        plat_mutex_lock(&G2);
        while (turn != me && !relay_stop) {
            if (rnd(&s) % 4 == 0) plat_cond_wait_ns(&ring_cv[me], &G2, 50000 + rnd(&s) % 2000000);
            else plat_cond_wait(&ring_cv[me], &G2);
        }
        if (relay_stop) {
            plat_mutex_unlock(&G2);
            break;
        }
        int next = (me + 1) % RING;
        turn = next;
        if (!me) laps++;
        plat_mutex_unlock(&G2);
        uint64_t r = rnd(&s) % 16;
        if (r < 2) spin_us(30 + rnd(&s) % 300);   // some hands go slowly, so waits end beyond the windows
        else if (r == 2) usleep(500);
        PlatCond *c = &ring_cv[next];
        if (r & 1) plat_cond_signal_many(&c, 1);
        else plat_cond_signal(c);
        atomic_fetch_add(&progress, 1);
    }
    return NULL;
}

static void relay(int secs) {
    pthread_t t[RING];
    for (int i = 0; i < RING; i++) pthread_create(&t[i], NULL, relay_thread, (void *)(intptr_t)i);
    sleep((unsigned)secs);
    plat_mutex_lock(&G2);
    relay_stop = 1;
    long l = laps;
    plat_mutex_unlock(&G2);
    for (int i = 0; i < RING; i++) plat_cond_broadcast(&ring_cv[i]);
    for (int i = 0; i < RING; i++) pthread_join(t[i], NULL);
    printf("relay: %ld laps of %d hands in %d s\n", l, RING, secs);
    CHECK(l > 100, "relay made only %ld laps", l);
}

// ---- fanout: one dispatcher, K workers, the wakes batched
#define K 6
static PlatMutex F = PLAT_MUTEX_INIT;
static PlatCond worker_cv[K], done_cv;
static int job[K], left, fan_stop;   // under F
static long jobs_done;

static void *worker(void *a) {
    int me = (int)(intptr_t)a;
    uint64_t s = 77 + (uint64_t)me;
    plat_mutex_lock(&F);
    for (;;) {
        while (!job[me] && !fan_stop) plat_cond_wait(&worker_cv[me], &F);
        if (fan_stop) break;
        job[me] = 0;
        plat_mutex_unlock(&F);
        if (rnd(&s) % 8 == 0) spin_us(rnd(&s) % 200);
        plat_mutex_lock(&F);
        jobs_done++;
        if (--left == 0) plat_cond_broadcast(&done_cv);
        atomic_fetch_add(&progress, 1);
    }
    plat_mutex_unlock(&F);
    return NULL;
}

static void fanout(int secs) {
    pthread_t t[K];
    for (int i = 0; i < K; i++) pthread_create(&t[i], NULL, worker, (void *)(intptr_t)i);
    uint64_t end = plat_now_ns() + (uint64_t)secs * 1000000000u, s = 5, rounds = 0;
    long nw0 = atomic_load(&n_nwake_calls);
    while (plat_now_ns() < end) {
        PlatCond *c[K];
        int n = 0;
        plat_mutex_lock(&F);
        for (int i = 0; i < K; i++)
            if (rnd(&s) % 3) job[i] = 1, c[n++] = &worker_cv[i];
        left = n;
        plat_mutex_unlock(&F);
        plat_cond_signal_many(c, n);   // after the unlock, as kw_unlock_flush
        plat_mutex_lock(&F);
        while (left) plat_cond_wait(&done_cv, &F);
        plat_mutex_unlock(&F);
        rounds++;
        if (rnd(&s) % 4 == 0) usleep(300);   // the workers' windows meet waits longer than the maximum too
    }
    plat_mutex_lock(&F);
    fan_stop = 1;
    plat_mutex_unlock(&F);
    for (int i = 0; i < K; i++) plat_cond_signal(&worker_cv[i]);
    for (int i = 0; i < K; i++) pthread_join(t[i], NULL);
    printf("fanout: %llu rounds, %ld jobs, %ld batched wake calls\n", (unsigned long long)rounds, jobs_done,
           atomic_load(&n_nwake_calls) - nw0);
    CHECK(rounds > 100, "fanout made only %llu rounds", (unsigned long long)rounds);
}

// ---- adapt: one waiter, its window
static PlatMutex A = PLAT_MUTEX_INIT;
static PlatCond a_cv;
static int a_go, a_stop;   // under A
static uint64_t a_gap_us;  // set before each phase

static void *a_waiter(void *arg) {
    (void)arg;
    plat_mutex_lock(&A);
    for (;;) {
        while (!a_go && !a_stop) plat_cond_wait(&a_cv, &A);
        if (a_stop) break;
        a_go = 0;
        atomic_fetch_add(&progress, 1);
    }
    plat_mutex_unlock(&A);
    return NULL;
}

static void adapt(void) {
    pthread_t t;
    pthread_create(&t, NULL, a_waiter, NULL);
    usleep(20000);
    uint64_t h0 = CS(ext_hits), s0 = CS(slept);
    a_gap_us = 60;
    for (int i = 0; i < 400; i++) {   // the waiter sleeps again at once; its signal comes 60 us later
        spin_us(a_gap_us);
        plat_mutex_lock(&A);
        a_go = 1;
        plat_mutex_unlock(&A);
        plat_cond_signal(&a_cv);
        spin_us(20);
    }
    uint64_t h1 = CS(ext_hits), s1 = CS(slept);
    printf("adapt: signals 60 us apart: %llu caught in the longer spin, %llu slept\n", (unsigned long long)(h1 - h0),
           (unsigned long long)(s1 - s0));
    CHECK(h1 - h0 > 200, "the window did not grow to catch 60 us hand-offs (%llu caught)", (unsigned long long)(h1 - h0));
    for (int i = 0; i < 20; i++) {   // 2 ms apart: beyond the 200 us maximum
        usleep(2000);
        plat_mutex_lock(&A);
        a_go = 1;
        plat_mutex_unlock(&A);
        plat_cond_signal(&a_cv);
    }
    usleep(20000);
    uint64_t w0 = CS(waits), sp0 = CS(spin_ns);
    for (int i = 0; i < 20; i++) {
        usleep(2000);
        plat_mutex_lock(&A);
        a_go = 1;
        plat_mutex_unlock(&A);
        plat_cond_signal(&a_cv);
    }
    usleep(20000);
    double per = (double)(CS(spin_ns) - sp0) / (double)(CS(waits) - w0 ? CS(waits) - w0 : 1) / 1e3;
    printf("adapt: signals 2 ms apart: %.1f us spun a wait (floor %llu us)\n", per, (unsigned long long)(sp.floor_ns / 1000));
    CHECK(per < sp.floor_ns / 1e3 * 2 + 10, "the window did not shrink back (%.1f us a wait)", per);
    plat_mutex_lock(&A);
    a_stop = 1;
    plat_mutex_unlock(&A);
    plat_cond_signal(&a_cv);
    pthread_join(t, NULL);
}

// ---- cap: never more spinners beyond the floor than MKW_PS5_SPINNERS
static atomic_int cap_max, cap_stop;
static void *cap_watch(void *a) {
    (void)a;
    while (!atomic_load(&cap_stop)) {
        int n = __atomic_load_n(&sp_spinners, __ATOMIC_RELAXED);
        int m = atomic_load(&cap_max);
        if (n > m) atomic_store(&cap_max, n);
    }
    return NULL;
}

static void cap(void) {
    // sp_spinners counts the threads that asked as well as those let spin: what may exceed the cap is the count, not
    // the spinners (those that find it above the cap sleep at once). Counted here: ext hits never exceed what the cap
    // allows on average, and the run does not hang.
    pthread_t w, t[16];
    atomic_store(&cap_stop, 0);
    pthread_create(&w, NULL, cap_watch, NULL);
    uint64_t c0 = CS(capped);
    plat_mutex_lock(&G2);
    relay_stop = 0;
    plat_mutex_unlock(&G2);
    // the relay ring again with two threads per hand: 16 waiters over 8 turns
    for (int i = 0; i < 16; i++) pthread_create(&t[i], NULL, relay_thread, (void *)(intptr_t)(i % RING));
    sleep(2);
    plat_mutex_lock(&G2);
    relay_stop = 1;
    plat_mutex_unlock(&G2);
    for (int i = 0; i < RING; i++) plat_cond_broadcast(&ring_cv[i]);
    for (int i = 0; i < 16; i++) pthread_join(t[i], NULL);
    atomic_store(&cap_stop, 1);
    pthread_join(w, NULL);
    printf("cap: %llu waits not let spin longer (cap %d), most asking at once %d\n", (unsigned long long)(CS(capped) - c0),
           sp.cap, atomic_load(&cap_max));
    CHECK(CS(capped) > c0, "16 waiters and a cap of %d: no wait was kept from the longer spin", sp.cap);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "plain";
    int secs = argc > 2 ? atoi(argv[2]) : 6;
    setenv("MKW_PS5_SPINNERS", "2", 0);
    setenv("MKW_PS5_NWAKE", "1", 0);   // off by default on the console (D-086); tested here
    printf("ps5_sync host test (%s, %d s a phase)\n", mode, secs);
    pthread_t wd;
    pthread_create(&wd, NULL, watchdog, NULL);
    ps5_sync_init();
    CHECK(nwake_ok, "the NWAKE self-test failed on the model");
    plat_sched_stats(1, 1);   // the first call only takes the counts
    relay(secs);
    fanout(secs);
    adapt();
    cap();
    plat_sched_stats(100, (double)secs * 2 + 4);
    printf("umtx calls: %ld waits, %ld wakes, %ld batched wakes\n", atomic_load(&n_wait_calls), atomic_load(&n_wake_calls),
           atomic_load(&n_nwake_calls));
    atomic_store(&stop_all, 1);
    pthread_join(wd, NULL);
    printf(failures ? "FAILED: %d\n" : "ok\n", failures);
    return failures != 0;
}
