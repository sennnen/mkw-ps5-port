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
#define REG_MAX 1024
static struct { pthread_t t; char name[32]; volatile int32_t live; } reg[REG_MAX];
static PlatMutex reg_lock = PLAT_MUTEX_INIT;

void ps5_thread_register(const char *name) {
    plat_mutex_lock(&reg_lock);
    for (int i = 0; i < REG_MAX; i++)
        if (!reg[i].live) {
            reg[i].t = pthread_self();
            snprintf(reg[i].name, sizeof reg[i].name, "%s", name ? name : "?");
            reg[i].live = 1;
            break;
        }
    plat_mutex_unlock(&reg_lock);
}

static void reg_drop(void) {
    plat_mutex_lock(&reg_lock);
    for (int i = 0; i < REG_MAX; i++)
        if (reg[i].live && pthread_equal(reg[i].t, pthread_self())) reg[i].live = 0;
    plat_mutex_unlock(&reg_lock);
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
    static uint64_t lo, hi;
    if (!hi) {
        Dl_info d = {0};
        dladdr((void *)stack_handler, &d);
        lo = (uint64_t)(uintptr_t)d.dli_fbase, hi = lo + 0xd000000;   // the code of the title (LOAD 0 is ~0xc1a7000)
    }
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

static void stacks_main(void *arg) {
    unsigned period = (unsigned)(uintptr_t)arg;
    for (;;) {
        plat_sleep_ns((uint64_t)period * 1000000000ull);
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

void ps5_stacks_start(void) {
    const char *e = getenv("MKW_PS5_STACKS");
    unsigned period = e ? (unsigned)atoi(e) : 0;
    if (!period) return;
    struct sigaction sa = {.sa_sigaction = stack_handler, .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    plat_thread_spawn(stacks_main, (void *)(uintptr_t)period, "ps5 stacks", 0);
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

static __thread PlatIntr *intr_me;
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

void plat_yield(void) { sched_yield(); }
