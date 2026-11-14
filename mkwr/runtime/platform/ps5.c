// PS5 implementation of platform.h: threads, interruption and fibers (linux.c's design on the console's FreeBSD-based
// libraries). The parts: ps5.c, ps5_sync.c, ps5_fs.c, ps5_mem.c, ps5_sys.c (ps5_int.h). Ours (D-054).
//
// Differences from Linux: every stack (threads, fibers, signal stacks) comes from ps5_mem.c, which takes direct memory
// (a title's anonymous mappings draw on ~420 MiB of flexible memory, which the game's threads would exhaust); CPU
// affinity and priority use the console's scePthread calls (signatures as in the public PS4 SDK: UNVERIFIED on the
// PS5); the interruption signal is SIGUSR2, which the earlier PS5 runtime used for its preemption.
#include <errno.h>
#include <pthread.h>
#include <pthread_np.h>
#include <sched.h>
#include <sys/resource.h>
#include <ps5platform/heap.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "platform.h"
#include "ps5_int.h"

int scePthreadGetaffinity(pthread_t thread, uint64_t *mask);
int scePthreadSetaffinity(pthread_t thread, uint64_t mask);
int scePthreadGetprio(pthread_t thread, int *prio);
int scePthreadSetprio(pthread_t thread, int prio);

// ---- threads

struct PlatThread {
    pthread_t t;
    PlatThreadFn fn;
    void *arg;
    volatile int32_t tid;
    void *stack;
    size_t size;
    volatile int32_t detached, done;
    char name[32];
};

#define ALT_STACK (64u << 10)   // a signal frame with the AVX state takes a few KiB; the fault handler's work the rest

// A signal stack for the calling thread, so the fault handler still runs when the thread's own stack faults (its lazy
// pages are committed by that handler). Never freed, as on Linux.
void alt_stack(void) {
    stack_t cur;
    if (!sigaltstack(NULL, &cur) && !(cur.ss_flags & SS_DISABLE)) return;
    void *p = ps5_stack_alloc_now(ALT_STACK);
    if (!p) return;
    stack_t ss = {.ss_sp = p, .ss_size = ALT_STACK};
    sigaltstack(&ss, NULL);
}

static uint64_t usable_cpus(void);

// ---- the stack report (MKW_PS5_STACKS=<seconds> in game/env.txt): every so often each thread the runtime started,
// and the main thread, logs where it is: its name, the instruction's offset in its module and the return addresses
// of the rbp chain (the runtime keeps frame pointers in the C it compiles at -O2? not always: the chain is a hint).
// Offsets in the title resolve against llvm-pie.elf (tools/ps5/build-mkwr.sh keeps it beside the title).
#include <dlfcn.h>
#include <ps5platform/kernel.h>
#define REG_MAX 1024
static struct { pthread_t t; char name[32]; volatile int32_t live; } reg[REG_MAX];
static PlatMutex reg_lock = PLAT_MUTEX_INIT;
static __thread int32_t my_reg;   // the calling thread's slot + 1 (0: none), for the profiler's signal handler

// Thread-locals are emulated on the PS5 (-femulated-tls): a thread's first access to one allocates it with malloc.
// A signal or fault handler must never be that first access (malloc inside a handler that interrupted malloc
// corrupts the heap: runs 20 and 23 crashed in a resource load with the profiler on). So each thread touches
// every thread-local a handler reads here, before any handler can run on it.
static __thread uint64_t prof_last_cpu, prof_last_wall;
extern _Thread_local volatile int ps5_in_futex;
static __thread PlatIntr *intr_me;
__attribute__((weak)) void ps5_mem_tls_touch(void) {}   // ps5_mem.c gives the real one
static void tls_touch(void) {
    volatile uint64_t v = prof_last_cpu + prof_last_wall + (uint64_t)ps5_in_futex + (uint64_t)(uintptr_t)intr_me + (uint64_t)my_reg;
    (void)v;
    ps5_mem_tls_touch();
}

void ps5_thread_register(const char *name) {
    tls_touch();
    plat_mutex_lock(&reg_lock);
    for (int i = 0; i < REG_MAX; i++)
        if (!reg[i].live) {
            reg[i].t = pthread_self();
            snprintf(reg[i].name, sizeof reg[i].name, "%s", name ? name : "?");
            reg[i].live = 1;
            my_reg = i + 1;
            break;
        }
    plat_mutex_unlock(&reg_lock);
}

static void reg_drop(void) {
    plat_mutex_lock(&reg_lock);
    for (int i = 0; i < REG_MAX; i++)
        if (reg[i].live && pthread_equal(reg[i].t, pthread_self())) reg[i].live = 0;
    my_reg = 0;
    plat_mutex_unlock(&reg_lock);
}

// The title's code: the executable mapping around one of its functions, found once outside any handler. dladdr knows
// nothing of the title on the console (the stack report printed bare addresses), so its base is the mapping's start:
// the ELF's text is linked at 0, so an offset from here resolves against llvm-pie.elf as it is.
static uint64_t text_lo, text_hi;

static void title_text(void) {
    if (text_hi) return;
    void *s = NULL, *e = NULL;
    uint32_t prot = 0, p2 = 0;
    if (!sceKernelQueryMemoryProtection((void *)(uintptr_t)title_text, &s, &e, &prot)) {
        uint64_t lo = (uint64_t)(uintptr_t)s, hi = (uint64_t)(uintptr_t)e;
        for (int i = 0; i < 64 && lo > 0x10000; i++) {   // the map may keep the text in several entries
            if (sceKernelQueryMemoryProtection((void *)(uintptr_t)(lo - 1), &s, &e, &p2) || p2 != prot ||
                (uint64_t)(uintptr_t)e != lo)
                break;
            lo = (uint64_t)(uintptr_t)s;
        }
        for (int i = 0; i < 64; i++) {
            if (sceKernelQueryMemoryProtection((void *)(uintptr_t)hi, &s, &e, &p2) || p2 != prot ||
                (uint64_t)(uintptr_t)s != hi)
                break;
            hi = (uint64_t)(uintptr_t)e;
        }
        text_lo = lo, text_hi = hi;
    } else {
        text_lo = 0x400000, text_hi = 0x400000 + 0xc1a8000;   // where it was on the console (run 9)
    }
    char line[160];
    snprintf(line, sizeof line, "platform: title text %#llx-%#llx (prot %#x)", (unsigned long long)text_lo,
             (unsigned long long)text_hi, prot);
    ps5_log(line);
}

static void where(char *out, size_t cap, uint64_t a) {
    Dl_info d = {0};
    if (dladdr((void *)(uintptr_t)a, &d) && d.dli_fbase) {
        const char *n = d.dli_fname ? strrchr(d.dli_fname, '/') : NULL;
        snprintf(out, cap, "%s+%#llx", n ? n + 1 : d.dli_fname ? d.dli_fname : "?",
                 (unsigned long long)(a - (uint64_t)(uintptr_t)d.dli_fbase));
    } else {
        snprintf(out, cap, "%#llx", (unsigned long long)a);
    }
}

static void stack_handler(int sig, siginfo_t *si, void *uc) {
    (void)sig, (void)si;
    int saved = errno;
    const mcontext_t *m = &((const ucontext_t *)uc)->uc_mcontext;
    const char *name = "?";
    for (int i = 0; i < REG_MAX; i++)
        if (reg[i].live && pthread_equal(reg[i].t, pthread_self())) name = reg[i].name;
    char line[900], w[96];
    where(w, sizeof w, (uint64_t)m->mc_rip);
    int n = snprintf(line, sizeof line, "stacks: %s at %s rsp %#llx:", name, w, (unsigned long long)m->mc_rsp);
    uint64_t sp = (uint64_t)m->mc_rsp, bp = (uint64_t)m->mc_rbp;
    for (int i = 0; i < 10 && bp > sp && bp < sp + (8u << 20) && !(bp & 7) && n < (int)sizeof line - 100; i++) {
        where(w, sizeof w, ((const uint64_t *)(uintptr_t)bp)[1]);
        n += snprintf(line + n, sizeof line - (size_t)n, " %s", w);
        bp = ((const uint64_t *)(uintptr_t)bp)[0];
    }
    ps5_log(line);
    // Return addresses into the title found on the stack (a thread stopped inside a system library has no usable
    // rbp chain): the first ten words that point into the title's code.
    uint64_t lo = text_lo, hi = text_hi;   // title_text, from ps5_stacks_start
    n = snprintf(line, sizeof line, "stacks:   %s scan:", name);
    const uint64_t *q = (const uint64_t *)(uintptr_t)(m->mc_rsp & ~7ull);
    for (int i = 0, k = 0; i < 4096 && k < 12 && n < (int)sizeof line - 24; i++) {
        uint64_t v = q[i];
        if (v > lo + 0x1000 && v < hi) n += snprintf(line + n, sizeof line - (size_t)n, " %#llx", (unsigned long long)v), k++;
        if (((uintptr_t)(q + i + 1) & 0xfff) == 0 && !plat_mem_readable((uint64_t)(uintptr_t)(q + i + 1), 8)) break;
    }
    ps5_log(line);
    errno = saved;
}

// The cost of a system call now (getpid, 200 times): it was ~22 us in one probe run and ~1 us in another (D-056).
void ps5_syscall_cost_log(const char *when) {
    uint64_t t0 = plat_now_ns();
    for (int i = 0; i < 200; i++) (void)getpid();
    char line[96];
    snprintf(line, sizeof line, "platform: a system call costs %.2f us (%s)", (plat_now_ns() - t0) / 200.0 / 1000.0, when);
    ps5_log(line);
    // The process's CPU since the previous line, user and kernel apart (cores busy: CPU seconds a second).
    static uint64_t last_u, last_s, last_t, last_y, last_sl;
    static long last_v, last_iv;
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru)) return;
    uint64_t u = (uint64_t)ru.ru_utime.tv_sec * 1000000u + (uint64_t)ru.ru_utime.tv_usec;
    uint64_t k = (uint64_t)ru.ru_stime.tv_sec * 1000000u + (uint64_t)ru.ru_stime.tv_usec, t = plat_now_ns() / 1000u;
    if (last_t && t > last_t) {
        char l2[256];
        double sec = (t - last_t) / 1e6;
        snprintf(l2, sizeof l2, "platform: CPU over %.1f s: %.2f cores in user code, %.2f in the kernel; %ld voluntary, %ld "
                 "involuntary switches (%.0f and %.0f a second)", sec, (double)(u - last_u) / (t - last_t),
                 (double)(k - last_s) / (t - last_t), ru.ru_nvcsw, ru.ru_nivcsw, (ru.ru_nvcsw - last_v) / sec,
                 (ru.ru_nivcsw - last_iv) / sec);
        ps5_log(l2);
        // Ours (perf, D-075): the sleeps and yields the runtime makes itself (each a system call, ~22 us here), and how
        // long a short sleep really takes (the waits that sleep in steps: RADV's GPU wait sleeps 1 ms at a time).
        uint64_t y = __atomic_load_n(&ps5_n_yield, __ATOMIC_RELAXED), sl = __atomic_load_n(&ps5_n_sleep, __ATOMIC_RELAXED);
        uint64_t a0 = plat_now_ns();
        for (int i = 0; i < 5; i++) {
            struct timespec ts = {0, 100000};
            nanosleep(&ts, NULL);
        }
        uint64_t a1 = plat_now_ns();
        for (int i = 0; i < 3; i++) {
            struct timespec ts = {0, 1000000};
            nanosleep(&ts, NULL);
        }
        uint64_t a2 = plat_now_ns();
        for (int i = 0; i < 20; i++) sched_yield();
        uint64_t a3 = plat_now_ns();
        snprintf(l2, sizeof l2, "platform: runtime yields %.0f a second, sleeps %.0f a second; nanosleep 100 us takes %.0f us, "
                 "1 ms takes %.0f us, sched_yield %.1f us", (y - last_y) / sec, (sl - last_sl) / sec, (a1 - a0) / 5e3,
                 (a2 - a1) / 3e3, (a3 - a2) / 20e3);
        ps5_log(l2);
        last_y = y, last_sl = sl;
    } else {
        last_y = __atomic_load_n(&ps5_n_yield, __ATOMIC_RELAXED), last_sl = __atomic_load_n(&ps5_n_sleep, __ATOMIC_RELAXED);
    }
    last_u = u, last_s = k, last_t = t, last_v = ru.ru_nvcsw, last_iv = ru.ru_nivcsw;
    struct ps5_heap_stats hs;
    ps5_heap_stats(&hs);
    char l3[200];
    snprintf(l3, sizeof l3, "platform: title heap %zu MiB mapped (peak %zu), %llu fallbacks to libc; guest memory backed %lld MiB",
             hs.mapped_bytes >> 20, hs.peak_bytes >> 20, hs.libc_fallbacks, (long long)(ps5_mem_backed() >> 20));
    ps5_log(l3);
}

// MKW_PS5_STATS=<s> (ours): the system-call cost, futex calls and the CPU split every s seconds without the stack
// report, whose signals to every thread cost the game ~25% of its speed for a moment (the 0.76x dips of run 52).
static void stats_main(void *arg) {
    unsigned period = (unsigned)(uintptr_t)arg;
    for (;;) {
        plat_sleep_ns((uint64_t)period * 1000000000ull);
        ps5_syscall_cost_log("stats");
        ps5_futex_log();
        ps5_mem_probe_log();
        ps5_mem_zero_census_log();
    }
}

void ps5_stats_start(void) {
    const char *e = getenv("MKW_PS5_STATS");
    unsigned period = e ? (unsigned)atoi(e) : 0;
    if (period) plat_thread_spawn(stats_main, (void *)(uintptr_t)period, "ps5 stats", 0);
}

static void stacks_main(void *arg) {
    unsigned period = (unsigned)(uintptr_t)arg;
    for (;;) {
        plat_sleep_ns((uint64_t)period * 1000000000ull);
        if (!getenv("MKW_PS5_STATS")) {   // the stats thread logs them otherwise (their rates keep one previous sample)
            ps5_syscall_cost_log("stack report");
            ps5_futex_log();
        }
        ps5_log("stacks: report");
        plat_mutex_lock(&reg_lock);
        for (int i = 0; i < REG_MAX; i++)
            if (reg[i].live && !pthread_equal(reg[i].t, pthread_self())) {
                pthread_kill(reg[i].t, SIGUSR1);
                plat_sleep_ns(2000000);   // one at a time, so the lines do not interleave
            }
        plat_mutex_unlock(&reg_lock);
    }
}

// Every registered thread's stack now, once (the stall watch, gfx_window_ps5.c, D-141): the same lines as the report.
void ps5_stacks_dump(const char *why) {
    static int ready;
    if (!ready) {
        title_text();
        struct sigaction sa = {.sa_sigaction = stack_handler, .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
        sigemptyset(&sa.sa_mask);
        sigaction(SIGUSR1, &sa, NULL);
        ready = 1;
    }
    char line[200];
    snprintf(line, sizeof line, "stacks: dump (%s)", why);
    ps5_log(line);
    plat_mutex_lock(&reg_lock);
    for (int i = 0; i < REG_MAX; i++)
        if (reg[i].live && !pthread_equal(reg[i].t, pthread_self())) {
            pthread_kill(reg[i].t, SIGUSR1);
            plat_sleep_ns(2000000);
        }
    plat_mutex_unlock(&reg_lock);
}

void ps5_stacks_start(void) {
    const char *e = getenv("MKW_PS5_STACKS");
    unsigned period = e ? (unsigned)atoi(e) : 0;
    if (!period) return;
    title_text();
    struct sigaction sa = {.sa_sigaction = stack_handler, .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    plat_thread_spawn(stacks_main, (void *)(uintptr_t)period, "ps5 stacks", 0);
}

// ---- the sampling profiler (MKW_PS5_PROF=<hz> in game/env.txt), ours (D-055). A thread sends SIGPROF to every
// registered thread hz times a second; the handler adds the interrupted instruction to a fixed hash table (no locks,
// no allocation, no logging). A sample weighs the thread's CPU time since its previous sample, so blocked threads
// count for nothing (MKW_PS5_PROF_WALL=1: one per sample instead). Keys, by kind:
//   title: the instruction's 16-byte bucket in the title's code;
//   sys:   an instruction in a system library (>= 0x800000000), keyed by the first return address into the title
//          found in the 64 words above rsp ("called from") and the library's 1 MiB region;
//   other: anything else.
// Every MKW_PS5_PROF_PERIOD seconds (30) the same thread logs the top buckets, then more of them packed ("prof+"),
// and per-thread totals, then starts over. tools/ps5/prof.py resolves the offsets against llvm-pie.elf.
#define PROF_SLOTS 65536u   // a power of two
#define PROF_PROBE 64
#define PROF_STACK_WORDS 64
#define PROF_LIB 0x800000000ull
enum { PK_TITLE = 1, PK_SYS = 2, PK_OTHER = 3 };   // never 0: a zero key is an empty slot
#define PK_NOCALLER 0xfffffffull
#define PK_BLOCKED (1ull << 50)   // PK_SYS: the thread was mostly off the CPU since its previous sample

typedef struct { uint64_t key, aux, n; } ProfSlot;   // aux: the last instruction seen (sys, other)

static ProfSlot *prof_tab[2];
static uint64_t *prof_thr[2];   // per registry slot (REG_MAX: unregistered): weight, samples
static uint64_t prof_lost[2];
static volatile int32_t prof_cur;
static int prof_wall;
static uint64_t prof_cap_us;   // a sample weighs at most this (a thread off the CPU for long, the first sample)
static uint64_t prof_stall_ns;   // stall mode (prof_main): samples are call chains

// Stall mode's samples (D-100): per thread, the interrupted instruction and the first CH_N return addresses into the
// title found on the stack (a thread asleep in a futex is named by who called the wait, its caller, and theirs).
// Words that only look like return addresses can appear (stale stack): read the chains with that in mind.
#define CH_N 5
#define CH_SLOTS 16384u
#define CH_WORDS 384
typedef struct { uint64_t key, rip, ra[CH_N], n, thr; } ChainSlot;
static ChainSlot *chain_tab[2];
static uint64_t chain_lost[2];

static void chain_sample(int c, uint64_t t, const mcontext_t *m) {
    uint64_t ra[CH_N] = {0}, rip = (uint64_t)m->mc_rip;
    int n = 0;
    const uint64_t *q = (const uint64_t *)(uintptr_t)(m->mc_rsp & ~7ull);
    for (int i = 0; i < CH_WORDS && n < CH_N; i++) {
        if (i && ((uintptr_t)(q + i) & 0x3fff) == 0 && !plat_mem_readable((uint64_t)(uintptr_t)(q + i), 8)) break;
        uint64_t v = q[i];
        if (v > text_lo + 0x1000 && v < text_hi && (!n || ra[n - 1] != v)) ra[n++] = v;
    }
    uint64_t site = rip >= text_lo && rip < text_hi ? rip >> 4 : rip >> 12;   // a library: its 4 KiB page
    uint64_t key = t * 0x9e3779b97f4a7c15ull ^ site * 0xc2b2ae3d27d4eb4full;
    for (int i = 0; i < n; i++) key = (key ^ ra[i]) * 0x100000001b3ull;
    key |= 1;
    ChainSlot *tab = chain_tab[c];
    uint32_t h = (uint32_t)(key >> 40) & (CH_SLOTS - 1);
    for (int i = 0; i < 64; i++, h = (h + 1) & (CH_SLOTS - 1)) {
        uint64_t k = __atomic_load_n(&tab[h].key, __ATOMIC_RELAXED);
        if (!k) {
            uint64_t z = 0;
            if (__atomic_compare_exchange_n(&tab[h].key, &z, key, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                tab[h].rip = rip, tab[h].thr = t;
                for (int j = 0; j < CH_N; j++) tab[h].ra[j] = ra[j];
                k = key;
            } else k = z;
        }
        if (k == key) {
            __atomic_fetch_add(&tab[h].n, 1, __ATOMIC_RELAXED);
            return;
        }
    }
    __atomic_fetch_add(&chain_lost[c], 1, __ATOMIC_RELAXED);
}

static void prof_handler(int sig, siginfo_t *si, void *uc) {
    (void)sig, (void)si;
    int saved = errno;
    const mcontext_t *m = &((const ucontext_t *)uc)->uc_mcontext;
    int c = __atomic_load_n(&prof_cur, __ATOMIC_ACQUIRE);
    uint64_t t = my_reg ? (uint64_t)(my_reg - 1) : REG_MAX, w = 1, off = 0;
    if (!prof_wall) {
        struct timespec ts;
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) goto out;
        uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec, last = prof_last_cpu;
        uint64_t wall = plat_now_ns(), wlast = prof_last_wall;
        prof_last_cpu = now, prof_last_wall = wall;
        w = last && now > last ? (now - last) / 1000 : 0;
        if (w > prof_cap_us) w = prof_cap_us;
        // A thread that used less than half of the wall time since its previous sample spent the rest blocked, and a
        // blocked thread is sampled where it sleeps (a futex in libkernel): its CPU time went elsewhere before it
        // blocked. Such library samples are keyed apart (PK_BLOCKED), so "sys" means CPU time in system calls.
        off = wlast && wall > wlast && w * 2000 < wall - wlast;
    }
    __atomic_fetch_add(&prof_thr[c][t * 2 + 1], 1, __ATOMIC_RELAXED);
    if (chain_tab[c]) chain_sample(c, t, m);
    if (!w) goto out;
    __atomic_fetch_add(&prof_thr[c][t * 2], w, __ATOMIC_RELAXED);
    uint64_t rip = (uint64_t)m->mc_rip, key, aux = 0;
    if (rip >= text_lo && rip < text_hi) {
        key = (uint64_t)PK_TITLE << 62 | t << 51 | (rip - text_lo) >> 4;
    } else if (rip >= PROF_LIB) {
        uint64_t caller = PK_NOCALLER;
        const uint64_t *q = (const uint64_t *)(uintptr_t)(m->mc_rsp & ~7ull);
        for (int i = 0; i < PROF_STACK_WORDS; i++) {
            if (i && ((uintptr_t)(q + i) & 0x3fff) == 0 && !plat_mem_readable((uint64_t)(uintptr_t)(q + i), 8)) break;
            uint64_t v = q[i];
            if (v > text_lo + 0x1000 && v < text_hi) {
                caller = (v - text_lo) >> 4;
                break;
            }
        }
        key = (uint64_t)PK_SYS << 62 | t << 51 | off << 50 | (rip >> 20 & 0x3fffff) << 28 | caller, aux = rip;
    } else {
        key = (uint64_t)PK_OTHER << 62 | t << 51 | (rip >> 12 & 0x7ffffffffull), aux = rip;
    }
    ProfSlot *tab = prof_tab[c];
    uint32_t h = (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 40) & (PROF_SLOTS - 1);
    for (int i = 0; i < PROF_PROBE; i++, h = (h + 1) & (PROF_SLOTS - 1)) {
        uint64_t k = __atomic_load_n(&tab[h].key, __ATOMIC_RELAXED);
        if (!k) {
            uint64_t z = 0;
            k = __atomic_compare_exchange_n(&tab[h].key, &z, key, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) ? key : z;
        }
        if (k == key) {
            __atomic_fetch_add(&tab[h].n, w, __ATOMIC_RELAXED);
            if (aux) __atomic_store_n(&tab[h].aux, aux, __ATOMIC_RELAXED);
            goto out;
        }
    }
    __atomic_fetch_add(&prof_lost[c], w, __ATOMIC_RELAXED);
out:
    errno = saved;
}

#define PROF_KEEP 512
static ProfSlot prof_top[PROF_KEEP];   // the reporter's alone

static void prof_name(char *out, size_t cap, uint64_t t, char (*names)[32]) {
    snprintf(out, cap, "%s", t < REG_MAX && names[t][0] ? names[t] : "?");
    for (char *p = out; *p; p++)
        if (*p == ' ') *p = '_';
}

static void prof_report(int c, unsigned period, int ntop, int nmore) {
    static char names[REG_MAX][32];
    plat_mutex_lock(&reg_lock);
    for (int i = 0; i < REG_MAX; i++) memcpy(names[i], reg[i].name, sizeof names[i]);
    plat_mutex_unlock(&reg_lock);
    ProfSlot *tab = prof_tab[c];
    uint64_t *thr = prof_thr[c];
    uint64_t kind[4] = {0}, sys_called = 0, sys_blocked = 0, total = 0, used = 0;
    int keep = ntop + nmore, nk = 0;
    if (keep > PROF_KEEP) keep = PROF_KEEP;
    for (uint32_t i = 0; i < PROF_SLOTS; i++) {
        ProfSlot s = tab[i];
        if (!s.key || !s.n) continue;
        used++, total += s.n, kind[s.key >> 62] += s.n;
        if (s.key >> 62 == PK_SYS && (s.key & PK_NOCALLER) != PK_NOCALLER) sys_called += s.n;
        if (s.key >> 62 == PK_SYS && (s.key & PK_BLOCKED)) sys_blocked += s.n;
        if (nk == keep && s.n <= prof_top[nk - 1].n) continue;
        int j = nk < keep ? nk++ : nk - 1;
        while (j > 0 && prof_top[j - 1].n < s.n) prof_top[j] = prof_top[j - 1], j--;
        prof_top[j] = s;
    }
    char line[256];
    double all = total ? (double)total : 1;
    snprintf(line, sizeof line,
             "prof: report %us unit %s total %llu title %.1f%% sys %.1f%% (%.1f%% called from the title; %.1f%% of a thread "
             "found asleep there, its CPU time spent before it blocked) other %.1f%% buckets %llu lost %llu",
             period, prof_wall ? "samples" : "us", (unsigned long long)total, kind[PK_TITLE] * 100 / all,
             kind[PK_SYS] * 100 / all, sys_called * 100 / all, sys_blocked * 100 / all, kind[PK_OTHER] * 100 / all,
             (unsigned long long)used,
             (unsigned long long)prof_lost[c]);
    ps5_log(line);
    // Per thread name (worker pools share one): CPU time and share of one core, samples taken.
    struct { char name[32]; uint64_t w, n; int k; } tn[48];
    int ntn = 0;
    uint64_t rest_w = 0;
    for (uint64_t t = 0; t <= REG_MAX; t++) {
        uint64_t w = thr[t * 2], n = thr[t * 2 + 1];
        if (!n) continue;
        char nm[32];
        prof_name(nm, sizeof nm, t, names);
        int j = 0;
        while (j < ntn && strcmp(tn[j].name, nm)) j++;
        if (j == ntn) {
            if (ntn == 48) { rest_w += w; continue; }
            snprintf(tn[j].name, sizeof tn[j].name, "%s", nm), tn[j].w = tn[j].n = 0, tn[j].k = 0, ntn++;
        }
        tn[j].w += w, tn[j].n += n, tn[j].k++;
    }
    for (int a = 1; a < ntn; a++)   // by weight, heaviest first
        for (int b = a; b > 0 && tn[b - 1].w < tn[b].w; b--) {
            __typeof__(tn[0]) x = tn[b];
            tn[b] = tn[b - 1], tn[b - 1] = x;
        }
    for (int j = 0; j < ntn && j < 32; j++) {
        if (prof_wall)
            snprintf(line, sizeof line, "prof: thread %s x%d samples %llu %.1f%%", tn[j].name, tn[j].k,
                     (unsigned long long)tn[j].n, tn[j].w * 100 / all);
        else
            snprintf(line, sizeof line, "prof: thread %s x%d cpu %llums %.1f%% of a core, samples %llu %.1f%%",
                     tn[j].name, tn[j].k, (unsigned long long)(tn[j].w / 1000), tn[j].w / 10000.0 / period,
                     (unsigned long long)tn[j].n, tn[j].w * 100 / all);
        ps5_log(line);
    }
    if (rest_w) {
        snprintf(line, sizeof line, "prof: thread (more names) %llu", (unsigned long long)rest_w);
        ps5_log(line);
    }
    // The top buckets, one a line.
    for (int i = 0; i < nk && i < ntop; i++) {
        const ProfSlot *s = &prof_top[i];
        char nm[32];
        prof_name(nm, sizeof nm, s->key >> 51 & 0x7ff, names);
        int n = snprintf(line, sizeof line, "prof: %llu %.2f%% %s ", (unsigned long long)s->n, s->n * 100 / all, nm);
        uint64_t k = s->key >> 62, low = s->key & PK_NOCALLER;
        if (k == PK_TITLE)
            snprintf(line + n, sizeof line - (size_t)n, "title+%#llx", (unsigned long long)(low << 4));
        else if (k == PK_SYS && low != PK_NOCALLER)
            snprintf(line + n, sizeof line - (size_t)n, "%s@%#llx from title+%#llx",
                     s->key & PK_BLOCKED ? "asleep" : "sys", (unsigned long long)s->aux, (unsigned long long)(low << 4));
        else
            snprintf(line + n, sizeof line - (size_t)n, "%s@%#llx", k == PK_SYS ? "sys" : "other",
                     (unsigned long long)s->aux);
        ps5_log(line);
    }
    // The next ones packed, for the per-function totals: <n>t<offset> (title), <n>c<offset> (sys called from),
    // <n>s (sys, no caller found), <n>o (other).
    int n = 0;
    for (int i = ntop; i < nk; i++) {
        const ProfSlot *s = &prof_top[i];
        if (!n) n = snprintf(line, sizeof line, "prof+");
        uint64_t k = s->key >> 62, low = s->key & PK_NOCALLER;
        if (k == PK_TITLE)
            n += snprintf(line + n, sizeof line - (size_t)n, " %llut%llx", (unsigned long long)s->n,
                          (unsigned long long)(low << 4));
        else if (k == PK_SYS && low != PK_NOCALLER)
            n += snprintf(line + n, sizeof line - (size_t)n, " %llu%c%llx", (unsigned long long)s->n,
                          s->key & PK_BLOCKED ? 'b' : 'c', (unsigned long long)(low << 4));
        else
            n += snprintf(line + n, sizeof line - (size_t)n, " %llu%c", (unsigned long long)s->n,
                          k == PK_SYS ? 's' : 'o');
        if (n > 170 || i == nk - 1) ps5_log(line), n = 0;
    }
    ps5_log("prof: end");
    memset(tab, 0, PROF_SLOTS * sizeof *tab);
    memset(thr, 0, (REG_MAX + 1) * 2 * sizeof *thr);
    prof_lost[c] = 0;
}

static unsigned prof_env(const char *name, unsigned def, unsigned lo, unsigned hi) {
    const char *e = getenv(name);
    unsigned v = e && *e ? (unsigned)atoi(e) : def;
    return v < lo ? lo : v > hi ? hi : v;
}

// Stall mode (MKW_PS5_PROF_STALL_MS=N, D-100): a tick samples only while the replay's current recording has run N ms
// or more (perf.c perf_stall_since), and only the threads whose names begin with one of MKW_PS5_PROF_THREADS
// (comma-separated; "vk " by default in this mode: the replay, its chunk threads, submit, completion, present). So the
// report says where those threads are during the replay's long frames, and nothing else.
extern volatile uint64_t perf_stall_since __attribute__((weak));
static char prof_only[8][24];
static int prof_nonly;
static uint64_t st_ticks, st_runs, st_longest;   // this period: ticks that sampled, recordings sampled, longest one

// The heaviest chains of the period, one a line: "prof: chain <samples> <thread> <where> < <return addresses>", title
// offsets as t<hex>, a library instruction as s<hex>. tools/ps5/prof_chains.py resolves them.
static void chain_report(int c, int ntop) {
    static char names[REG_MAX][32];
    plat_mutex_lock(&reg_lock);
    for (int i = 0; i < REG_MAX; i++) memcpy(names[i], reg[i].name, sizeof names[i]);
    plat_mutex_unlock(&reg_lock);
    ChainSlot *tab = chain_tab[c];
    uint64_t total = 0;
    for (uint32_t i = 0; i < CH_SLOTS; i++) total += tab[i].key ? tab[i].n : 0;
    char line[400];
    snprintf(line, sizeof line, "prof: chains %llu samples, %llu lost", (unsigned long long)total,
             (unsigned long long)chain_lost[c]);
    ps5_log(line);
    for (int top = 0; top < ntop; top++) {
        int best = -1;
        for (uint32_t i = 0; i < CH_SLOTS; i++)
            if (tab[i].key && tab[i].n && (best < 0 || tab[i].n > tab[best].n)) best = (int)i;
        if (best < 0) break;
        ChainSlot *s = &tab[best];
        char nm[32];
        prof_name(nm, sizeof nm, s->thr, names);
        int o = snprintf(line, sizeof line, "prof: chain %llu %s ", (unsigned long long)s->n, nm);
        if (s->rip >= text_lo && s->rip < text_hi) o += snprintf(line + o, sizeof line - (size_t)o, "t%llx",
                                                                 (unsigned long long)(s->rip - text_lo));
        else o += snprintf(line + o, sizeof line - (size_t)o, "s%llx", (unsigned long long)s->rip);
        for (int j = 0; j < CH_N && s->ra[j]; j++)
            o += snprintf(line + o, sizeof line - (size_t)o, " < t%llx", (unsigned long long)(s->ra[j] - text_lo));
        ps5_log(line);
        s->n = 0;   // listed
    }
    memset(tab, 0, CH_SLOTS * sizeof *tab);
    chain_lost[c] = 0;
}

static int prof_wanted(const char *name) {
    if (!prof_nonly) return 1;
    for (int i = 0; i < prof_nonly; i++)
        if (!strncmp(name, prof_only[i], strlen(prof_only[i]))) return 1;
    return 0;
}

static void prof_main(void *arg) {
    unsigned hz = (unsigned)(uintptr_t)arg;
    uint64_t st_seen = 0;
    unsigned period = prof_env("MKW_PS5_PROF_PERIOD", 30, 1, 3600);
    int ntop = (int)prof_env("MKW_PS5_PROF_TOP", 40, 0, 200);
    int nmore = (int)prof_env("MKW_PS5_PROF_MORE", 300, 0, PROF_KEEP);
    uint64_t tick = 1000000000ull / hz, next = plat_now_ns() + tick, report = plat_now_ns() + period * 1000000000ull;
    for (;;) {
        uint64_t now = plat_now_ns();
        if (next > now) {   // nanosleep, not plat_sleep_ns: that spins for the last stretch
            struct timespec ts = {(time_t)((next - now) / 1000000000u), (long)((next - now) % 1000000000u)};
            nanosleep(&ts, NULL);
            continue;
        }
        next += tick;
        if (next < now) next = now + tick;   // fell behind: no burst
        int sample = 1;
        if (prof_stall_ns) {
            uint64_t since = &perf_stall_since ? __atomic_load_n(&perf_stall_since, __ATOMIC_RELAXED) : 0;
            sample = since && now > since && now - since >= prof_stall_ns;
            if (sample) {
                st_ticks++;
                if (since != st_seen) st_runs++, st_seen = since;
                if (now - since > st_longest) st_longest = now - since;
            }
        }
        if (sample) {
            plat_mutex_lock(&reg_lock);
            for (int i = 0; i < REG_MAX; i++)
                if (reg[i].live && !pthread_equal(reg[i].t, pthread_self()) && prof_wanted(reg[i].name))
                    pthread_kill(reg[i].t, SIGPROF);
            plat_mutex_unlock(&reg_lock);
        }
        if (now >= report) {
            if (prof_stall_ns) {
                char line[200];
                snprintf(line, sizeof line, "prof: stall mode: %llu ticks sampled in %llu recordings of %llu ms or more "
                         "(longest %.0f ms) over %us", (unsigned long long)st_ticks, (unsigned long long)st_runs,
                         (unsigned long long)(prof_stall_ns / 1000000), st_longest / 1e6, period);
                ps5_log(line);
                st_ticks = st_runs = st_longest = 0;
            }
            int c = __atomic_load_n(&prof_cur, __ATOMIC_RELAXED);
            __atomic_store_n(&prof_cur, c ^ 1, __ATOMIC_RELEASE);
            plat_sleep_ns(20000000);   // the handlers still on the old table finish
            prof_report(c, period, ntop, nmore);
            if (chain_tab[c]) chain_report(c, ntop);
            if (prof_stall_ns) {   // with MKW_LOCK_PROF=1: the period's longest lock waits and the holders that caused them
                static char lb[1600];
                if (plat_lock_report(0, lb, sizeof lb)) {
                    char l2[1700];
                    snprintf(l2, sizeof l2, "prof: lock waits (MKW_LOCK_PROF):%s", lb);
                    ps5_log(l2);
                }
                if (plat_lock_report(1, lb, sizeof lb)) {
                    char l2[1700];
                    snprintf(l2, sizeof l2, "prof: lock holds that made a thread sleep (MKW_LOCK_PROF):%s", lb);
                    ps5_log(l2);
                }
            }
            report = plat_now_ns() + period * 1000000000ull;
            next = plat_now_ns() + tick;
        }
    }
}

void ps5_prof_start(void) {
    unsigned hz = prof_env("MKW_PS5_PROF", 0, 0, 5000);
    if (!hz) return;
    title_text();
    prof_wall = prof_env("MKW_PS5_PROF_WALL", 0, 0, 1);
    prof_stall_ns = (uint64_t)prof_env("MKW_PS5_PROF_STALL_MS", 0, 0, 10000) * 1000000ull;
    const char *only = getenv("MKW_PS5_PROF_THREADS");
    if (!only && prof_stall_ns) only = "vk ";
    for (const char *q = only; q && *q && prof_nonly < 8;) {
        size_t k = strcspn(q, ",");
        snprintf(prof_only[prof_nonly], sizeof prof_only[0], "%.*s", (int)(k < 23 ? k : 23), q);
        if (k) prof_nonly++;
        q += k + (q[k] == ',');
    }
    if (prof_stall_ns) prof_wall = 1;   // a stall is wall time: a sample counts one
    struct timespec a = {0}, b = {0};
    if (!prof_wall && clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a)) prof_wall = 1;   // no thread CPU clock: count samples
    if (!prof_wall) {
        uint64_t end = plat_now_ns() + 2000000;
        while (plat_now_ns() < end) {}
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b) || (b.tv_sec == a.tv_sec && b.tv_nsec == a.tv_nsec)) prof_wall = 1;
    }
    prof_cap_us = 10000000ull / hz;   // ten ticks, at least 0.1 s: the reporter's own pause is not lost
    if (prof_cap_us < 100000) prof_cap_us = 100000;
    size_t tsz = PROF_SLOTS * sizeof(ProfSlot), rsz = (REG_MAX + 1) * 2 * sizeof(uint64_t);
    size_t sz = (2 * (tsz + rsz) + 0xffff) & ~(size_t)0xffff;
    char *p = ps5_stack_alloc_now(sz);   // backed at once: the handler must never fault on it
    if (!p) {
        ps5_log("prof: no memory for the tables");
        return;
    }
    memset(p, 0, sz);
    prof_tab[0] = (ProfSlot *)p, prof_tab[1] = (ProfSlot *)(p + tsz);
    prof_thr[0] = (uint64_t *)(p + 2 * tsz), prof_thr[1] = (uint64_t *)(p + 2 * tsz + rsz);
    if (prof_stall_ns) {   // stall mode: call chains too
        size_t csz = ((size_t)2 * CH_SLOTS * sizeof(ChainSlot) + 0xffff) & ~(size_t)0xffff;
        char *q = ps5_stack_alloc_now(csz);
        if (q) {
            memset(q, 0, csz);
            chain_tab[0] = (ChainSlot *)q, chain_tab[1] = (ChainSlot *)(q + (size_t)CH_SLOTS * sizeof(ChainSlot));
        }
    }
    struct sigaction sa = {.sa_sigaction = prof_handler, .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGUSR1);   // the interruption handler must never stop a thread inside this one
    sigaddset(&sa.sa_mask, SIGUSR2);
    sigaction(SIGPROF, &sa, NULL);
    char line[200];
    snprintf(line, sizeof line, "prof: %u Hz, report every %us, unit %s, title text %#llx-%#llx; stall mode %llu ms, "
             "threads %s", hz, prof_env("MKW_PS5_PROF_PERIOD", 30, 1, 3600), prof_wall ? "samples" : "us of thread CPU",
             (unsigned long long)text_lo, (unsigned long long)text_hi, (unsigned long long)(prof_stall_ns / 1000000),
             only ? only : "all");
    ps5_log(line);
    plat_thread_spawn(prof_main, (void *)(uintptr_t)hz, "ps5 prof", 0);
}

static void *thread_main(void *p) {
    PlatThread *t = p;
    alt_stack();
    ps5_thread_register(t->name);
    __atomic_store_n(&t->tid, (int32_t)pthread_getthreadid_np(), __ATOMIC_RELEASE);
    if (t->name[0]) pthread_set_name_np(pthread_self(), t->name);
    uint64_t m = usable_cpus();   // a title thread starts on fewer CPUs than it may use (the earlier runtime's log)
    if (m) scePthreadSetaffinity(pthread_self(), m);
    t->fn(t->arg);
    reg_drop();
    // A detached thread's stack is reused once the thread is surely off it (ps5_stack_free_later).
    if (__atomic_load_n(&t->detached, __ATOMIC_ACQUIRE)) ps5_stack_free_later(t->stack, t->size);
    __atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) {
    return plat_thread_new_ex(fn, arg, name, 0);
}

PlatThread *plat_thread_new_ex(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    if (name) snprintf(t->name, sizeof t->name, "%s", name);
    t->size = stack ? (stack + 0xffff) & ~(size_t)0xffff : PLAT_STACK_DEFAULT;
    t->stack = ps5_stack_alloc(t->size);
    if (!t->stack) {
        free(t);
        return NULL;
    }
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstack(&a, t->stack, t->size);
    int e = pthread_create(&t->t, &a, thread_main, t);
    pthread_attr_destroy(&a);
    if (e) {
        ps5_stack_free(t->stack, t->size);
        free(t);
        return NULL;
    }
    return t;
}

// The CPUs a title thread may run on: each of 0-15 that scePthreadSetaffinity accepts alone, probed once on the
// calling thread (whose mask is put back). Zen 2 numbers the two threads of a core next to each other: UNVERIFIED.
static uint64_t usable_cpus(void) {
    static volatile uint64_t mask;
    static volatile int32_t probed;
    if (__atomic_load_n(&probed, __ATOMIC_ACQUIRE)) return mask;
    static PlatMutex m = PLAT_MUTEX_INIT;
    plat_mutex_lock(&m);
    if (!probed) {
        uint64_t before = 0, ok = 0;
        scePthreadGetaffinity(pthread_self(), &before);
        for (int i = 0; i < 16; i++)
            if (scePthreadSetaffinity(pthread_self(), 1ull << i) == 0) ok |= 1ull << i;
        scePthreadSetaffinity(pthread_self(), ok ? ok : before);
        mask = ok;
        char line[128];
        snprintf(line, sizeof line, "platform: a title thread may run on CPUs %#llx (started on %#llx)",
                 (unsigned long long)ok, (unsigned long long)before);
        ps5_log(line);
        __atomic_store_n(&probed, 1, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&m);
    return mask;
}

int plat_cpu_cores(uint64_t *all, uint64_t *first) {
    uint64_t m = usable_cpus();
    *all = m, *first = 0;
    int cores = 0;
    for (int i = 0; i < 64; i += 2)
        if (m >> i & 3) *first |= 1ull << (m >> i & 1 ? i : i + 1), cores++;
    return cores;
}

// No process-wide affinity on the console either: the threads started after this inherit it from their creator, and
// thread_main widens each new thread to every usable CPU (a mask set here narrows only the caller).
int plat_process_affinity(uint64_t mask) { return scePthreadSetaffinity(pthread_self(), mask) == 0; }

uint64_t plat_self_cpu_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

uint64_t plat_thread_cpu_ns(uint32_t tid) { (void)tid; return 0; }   // no per-thread accounting open to titles

// ---- thread interruption: linux.c's signal handshake (see there).
enum { INTR_IDLE, INTR_REQ, INTR_STOPPED, INTR_GO };
#define INTR_WAIT_NS 200000u
#define INTR_SIG SIGUSR2

struct PlatIntr {
    pthread_t pt;
    volatile int32_t state;
    uint64_t rip, rsp, to;
};

static volatile int32_t intr_ready;

static void intr_handler(int sig, siginfo_t *si, void *uc) {
    (void)sig, (void)si;
    PlatIntr *t = intr_me;
    ucontext_t *u = uc;
    extern _Thread_local volatile int ps5_in_futex;
    if (!t || ps5_in_futex) return;   // holding a futex bucket (ps5_sync.c): the caller times out, as for a blocked thread
    int saved = errno;
    t->rip = (uint64_t)u->uc_mcontext.mc_rip;
    t->rsp = (uint64_t)u->uc_mcontext.mc_rsp;
    int32_t req = INTR_REQ;
    if (__atomic_compare_exchange_n(&t->state, &req, INTR_STOPPED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != INTR_GO) plat_pause();
        if (t->to) u->uc_mcontext.mc_rip = (__register_t)t->to;
        __atomic_store_n(&t->state, INTR_IDLE, __ATOMIC_RELEASE);
    }
    errno = saved;
}

PlatIntr *plat_intr_self(void) {
    static PlatMutex install = PLAT_MUTEX_INIT;
    if (!__atomic_load_n(&intr_ready, __ATOMIC_ACQUIRE)) {
        plat_mutex_lock(&install);
        if (!intr_ready) {
            struct sigaction sa = {.sa_sigaction = intr_handler, .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
            sigemptyset(&sa.sa_mask);
            if (!sigaction(INTR_SIG, &sa, NULL)) __atomic_store_n(&intr_ready, 1, __ATOMIC_RELEASE);
        }
        plat_mutex_unlock(&install);
    }
    if (!intr_ready) return NULL;
    PlatIntr *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->pt = pthread_self();
    intr_me = t;
    return t;
}

void plat_intr_free(PlatIntr *t) {
    if (!t) return;
    if (intr_me == t) intr_me = NULL;
    free(t);
}

int plat_intr_stop(PlatIntr *t, uint64_t *rip, uint64_t *rsp) {
    int32_t idle = INTR_IDLE;
    if (!__atomic_compare_exchange_n(&t->state, &idle, INTR_REQ, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    if (pthread_kill(t->pt, INTR_SIG)) {
        __atomic_store_n(&t->state, INTR_IDLE, __ATOMIC_RELEASE);
        return 0;
    }
    uint64_t end = plat_now_ns() + INTR_WAIT_NS;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != INTR_STOPPED) {
        if (plat_now_ns() < end) {
            plat_pause();
            continue;
        }
        int32_t req = INTR_REQ;
        if (__atomic_compare_exchange_n(&t->state, &req, INTR_IDLE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    }
    *rip = t->rip;
    *rsp = t->rsp;
    return 1;
}

int plat_intr_resume(PlatIntr *t, uint64_t to) {
    t->to = to;
    __atomic_store_n(&t->state, INTR_GO, __ATOMIC_RELEASE);
    return 1;
}

// ---- fibers: linux.c's stack switch, unchanged (the System V ABI is the same), on stacks from ps5_mem.c.
struct PlatFiber {
    void *sp;
    void *stack;
    size_t size;
};

void plat_fiber_swap(void **save, void *load);
void plat_fiber_entry(void);
__asm__(".text\n"
        ".globl plat_fiber_swap\n"
        ".type plat_fiber_swap, @function\n"
        ".p2align 4\n"
        "plat_fiber_swap:\n"
        "    .cfi_startproc\n"
        "    pushq %rbp\n"
        "    pushq %rbx\n"
        "    pushq %r12\n"
        "    pushq %r13\n"
        "    pushq %r14\n"
        "    pushq %r15\n"
        "    subq $16, %rsp\n"
        "    stmxcsr 8(%rsp)\n"
        "    fnstcw (%rsp)\n"
        "    movq %rsp, (%rdi)\n"
        "    movq %rsi, %rsp\n"
        "    fldcw (%rsp)\n"
        "    ldmxcsr 8(%rsp)\n"
        "    addq $16, %rsp\n"
        "    popq %r15\n"
        "    popq %r14\n"
        "    popq %r13\n"
        "    popq %r12\n"
        "    popq %rbx\n"
        "    popq %rbp\n"
        "    ret\n"
        "    .cfi_endproc\n"
        ".size plat_fiber_swap, .-plat_fiber_swap\n"
        ".globl plat_fiber_entry\n"
        ".type plat_fiber_entry, @function\n"
        ".p2align 4\n"
        "plat_fiber_entry:\n"
        "    movq %r13, %rdi\n"
        "    callq *%r12\n"
        "    ud2\n"
        ".size plat_fiber_entry, .-plat_fiber_entry\n");

static __thread PlatFiber *fiber_cur;
static __thread PlatFiber fiber_own;

PlatFiber *plat_fiber_self(void) {
    fiber_own = (PlatFiber){0};
    fiber_cur = &fiber_own;
    return &fiber_own;
}

void plat_fiber_unself(void) { fiber_cur = NULL; }

PlatFiber *plat_fiber_new(size_t stack, void (*fn)(void *arg), void *arg) {
    PlatFiber *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    stack = (stack + 0xffff) & ~(size_t)0xffff;
    void *m = ps5_stack_alloc(stack);   // its lowest 64 KiB is never committed: an overflow faults
    if (!m) {
        free(f);
        return NULL;
    }
    f->stack = m, f->size = stack;
    uint64_t *top = (uint64_t *)(((uintptr_t)m + stack) & ~(uintptr_t)15);
    uint64_t *sp = top - 10;   // fpu state (2 words), r15, r14, r13, r12, rbx, rbp, return address, padding
    sp[0] = 0x037f;
    sp[1] = 0x1f80;
    sp[2] = sp[3] = 0;
    sp[4] = (uint64_t)(uintptr_t)arg;
    sp[5] = (uint64_t)(uintptr_t)fn;
    sp[6] = sp[7] = 0;
    sp[8] = (uint64_t)(uintptr_t)plat_fiber_entry;
    sp[9] = 0;
    f->sp = sp;
    return f;
}

void plat_fiber_switch(PlatFiber *to) {
    PlatFiber *from = fiber_cur;
    fiber_cur = to;
    plat_fiber_swap(&from->sp, to->sp);
}

void plat_fiber_free(PlatFiber *f) {
    if (!f) return;
    if (f->stack) ps5_stack_free(f->stack, f->size);
    free(f);
}

int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = plat_thread_new_ex(fn, arg, name, stack);
    if (t) plat_thread_detach(t);
    return t != NULL;
}

void plat_thread_join(PlatThread *t) {
    pthread_join(t->t, NULL);
    ps5_stack_free(t->stack, t->size);
    free(t);
}

int plat_thread_join_ns(PlatThread *t, uint64_t ns) {
    struct timespec at;
    clock_gettime(CLOCK_REALTIME, &at);
    uint64_t end = (uint64_t)at.tv_sec * 1000000000u + (uint64_t)at.tv_nsec + ns;
    at.tv_sec = (time_t)(end / 1000000000u), at.tv_nsec = (long)(end % 1000000000u);
    if (pthread_timedjoin_np(t->t, NULL, &at)) return 0;
    ps5_stack_free(t->stack, t->size);
    free(t);
    return 1;
}

// The struct stays allocated, as on Linux; the stack is given back by the thread itself (thread_main), or here when it
// has already ended.
void plat_thread_detach(PlatThread *t) {
    __atomic_store_n(&t->detached, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) {
        pthread_join(t->t, NULL);
        ps5_stack_free(t->stack, t->size);
        return;
    }
    pthread_detach(t->t);
}

uint64_t plat_thread_affinity(PlatThread *t, uint64_t mask) {
    pthread_t th = t ? t->t : pthread_self();
    uint64_t old = 0;
    if (scePthreadGetaffinity(th, &old)) return 0;
    uint64_t m = mask & (usable_cpus() ? usable_cpus() : ~0ull);
    if (!m || scePthreadSetaffinity(th, m)) return 0;
    return old;
}

uint32_t plat_cpu_count(void) {
    uint64_t m = usable_cpus();
    int n = __builtin_popcountll(m);
    return n > 0 ? (uint32_t)n : 1;
}

// Windows' levels on the PS4 scale (256 highest .. 767 lowest, 700 the default; UNVERIFIED on the PS5): applied only
// when the thread's current value reads as being on that scale.
static int sce_prio(int prio) {
    return prio <= PLAT_PRIO_IDLE ? 767 : prio == PLAT_PRIO_LOWEST ? 750 : prio == PLAT_PRIO_BELOW_NORMAL ? 720
         : prio == PLAT_PRIO_NORMAL ? 700 : prio == PLAT_PRIO_ABOVE_NORMAL ? 650 : prio == PLAT_PRIO_HIGHEST ? 600
         : 500;
}

static void set_prio(pthread_t th, int prio) {
    int cur = -1;
    if (!scePthreadGetprio(th, &cur) && cur >= 256 && cur <= 767) scePthreadSetprio(th, sce_prio(prio));
}

void plat_thread_priority(int prio) { set_prio(pthread_self(), prio); }

void plat_thread_set_priority(PlatThread *t, int prio) { set_prio(t->t, prio); }

int plat_thread_priority_get(void) {
    int p = -1;
    if (scePthreadGetprio(pthread_self(), &p) || p < 256 || p > 767) return PLAT_PRIO_NORMAL;
    return p >= 767 ? PLAT_PRIO_IDLE : p >= 750 ? PLAT_PRIO_LOWEST : p >= 720 ? PLAT_PRIO_BELOW_NORMAL
         : p >= 700 ? PLAT_PRIO_NORMAL : p >= 650 ? PLAT_PRIO_ABOVE_NORMAL : p >= 600 ? PLAT_PRIO_HIGHEST
         : PLAT_PRIO_TIME_CRITICAL;
}

volatile uint64_t ps5_n_yield, ps5_n_sleep;   // plat_yield and the runtime's own sleeps (ps5_sync.c), for the stats
void plat_yield(void) {
    __atomic_fetch_add(&ps5_n_yield, 1, __ATOMIC_RELAXED);
    ps5_yield_note((uintptr_t)__builtin_return_address(0));
    sched_yield();
}
