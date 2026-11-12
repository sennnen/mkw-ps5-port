// Adapted from MacNativeGames games/totk/runtime/threads.c @ b75be8c (MIT, Copyright (c) 2026 MacNativeGames
// contributors; itself from d2r-mobile dm/host/hle_thread.c), d2r-mobile dm/host/thread.c @ 53e7c5b (MIT, Copyright
// (c) 2026 jhaizhou) and LAS Recomp runtime/kernel.c @ da35b83 (MIT, Copyright (c) 2026 Peiikai); the preemption of
// virtual cores from MacNativeGames threads.c @ 33e8fa8 (MIT, as above).
// Threads, synchronization, virtual cores and fibers of the Horizon kernel.
//
// One guest thread = one Windows thread with a 256 MiB reserved host stack (every guest BL is a host call) and its own
// Cpu. The SDK's nn::os runs as lifted code; only the kernel under it is the host. Every wait hangs on one global lock
// G with one condition variable per thread; wake order is the kernel's: lower priority value first, then first come.
// Semantics follow the public Horizon kernel (KConditionVariable, KAddressArbiter, KSynchronization).
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "kernel_int.h"
#include "platform/platform.h"

const char *const s_name[S_N] = {"off", "run", "core", "host", "sleep", "sync", "cv", "lock", "addr"};
PlatMutex G = PLAT_MUTEX_INIT;
HandleSlot g_h[MAX_H];
_Thread_local RtThread *tcur;
RtThread *g_all, *g_wait, *g_main;
uint64_t g_next_id = 0x51, g_wseq, g_created;
uint64_t g_main_stack;


uint64_t kern_now_ns(void) { return plat_now_ns(); }
int st_of(int kind) {
    return kind == W_LOCK ? S_LOCK : kind == W_CONDVAR ? S_CV : kind == W_ADDRESS ? S_ADDR : S_SYNC;
}

// ---- handles (caller holds G)
uint32_t h_new(int type, void *obj) {
    for (int i = 1; i < MAX_H; i++)
        if (!g_h[i].type) {
            g_h[i].type = type;
            g_h[i].obj = obj;
            return 0x1000 + i;
        }
    rt_fatal("kernel: handle table full (%d handles)", MAX_H);
}

void *h_peek(uint32_t h, int type) {
    if (h == H_CUR_THREAD && type == O_THREAD) return tcur;
    unsigned i = h - 0x1000;
    if (i == 0 || i >= MAX_H || g_h[i].type != type) return NULL;
    return g_h[i].obj;
}

void *h_get(uint32_t h, int type) {
    void *o = h_peek(h, type);
    if (!o) rt_log("kernel: invalid handle %#x (want kind %d)", h, type);
    return o;
}


// ---- wait primitives: a wait list and the lock that guards it (G and g_wait; an address queue for WaitForAddress)
static void wait_unlink(RtThread **list, RtThread *t) {
    for (RtThread **p = list; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
    t->next = NULL;
}

// The waiter to wake in kernel order. Lock waits match by lock address, condvar waits by key, arbiter waits by
// address.
RtThread *pick_in(RtThread *list, int kind, uint64_t a) {
    RtThread *b = NULL;
    for (RtThread *t = list; t; t = t->next) {
        if (t->wkind != kind || (kind == W_CONDVAR ? t->wkey : t->waddr) != a) continue;
        if (!b || t->prio < b->prio || (t->prio == b->prio && t->wseq < b->wseq)) b = t;
    }
    return b;
}

RtThread *pick(int kind, uint64_t a) { return pick_in(g_wait, kind, a); }

// ---- wakes with fewer system calls (ours, D-056). A system call costs ~22 us on the PS5 (kstuff), and every wait
// here hangs on a condition variable: a signal to a sleeper is one, its sleep another. Three switches, on by default
// on the PS5 only ("0" elsewhere keeps upstream's behaviour; "ab" with MKW_AB):
// - MKW_KWAKE_DEFER: a signal made under G (or an address queue's lock) is sent after that lock is released (unlock,
//   kw_relock; SignalToAddress for its queue's lock), so G is not held through the wake's system call, and the woken thread does not wake into a lock still
//   held. The waiter's predicate (woke, cur_core, started) is set under the lock as before and every waiter re-checks
//   it under the lock before it sleeps, so a signal after the release is not lost (the usual signal-after-unlock).
//   A deferred target may meanwhile run, exit and be closed: thr_free keeps the memory of a thread (kw_zombies) while
//   any signal may still be on its way (kw_inflight), so a late signal is only a spurious wake of a live condition
//   variable, which every waiter here tolerates.
// - MKW_KWAKE_CORE (kernel_cores.c wake_to_core): a woken thread that gave its core up and has no free core to go to
//   is put in the core queue by its waker and stays asleep until core_grant gives it one, instead of being woken to
//   find no core and sleep again (one wake and one sleep fewer).
// - MKW_KWAKE_SYNC: a signalled event or an exited thread wakes only the WaitSynchronization waiters that would end
//   their wait now (sync_ready: the same check the waiter makes), not every one to re-check and sleep again.
#define KW_PEND 32
int kw_npend;                          // holding G
static RtThread *kw_pend[KW_PEND];
static volatile int64_t kw_inflight;
static RtThread *kw_zombies;   // exited and closed threads not freed yet (holding G)
static int kw_defer = -1, kw_sync = -1;
static volatile uint64_t g_kw_defer_n;
uint64_t g_kw_core, g_kw_grant, g_kw_sync_skip;   // holding G

void kw_hold(int n) { __atomic_add_fetch(&kw_inflight, n, __ATOMIC_SEQ_CST); }

int kw_defer_on(void) {
    if (kw_defer < 0) kw_defer = rt_knob("KWAKE_DEFER", KW_DEF);
    return RT_KNOB_ON(kw_defer);
}

void kw_count_deferred(int n) { __atomic_add_fetch(&g_kw_defer_n, (uint64_t)n, __ATOMIC_RELAXED); }

void wake_signal(RtThread *t) {   // holding G
    if (kw_npend < KW_PEND && kw_defer_on()) {
        kw_hold(1);
        kw_pend[kw_npend++] = t;
        return;
    }
    plat_cond_signal(&t->cv);
}

// Several signals go out in one system call where the platform has one (plat_cond_signal_many, D-086).
static volatile uint64_t g_kw_flush[3];   // flushes, of them with two or more signals, the signals in those

void kw_signal_many(RtThread *const *t, int n) {
    PlatCond *c[KW_PEND];
    for (int i = 0; i < n;) {
        int k = 0;
        for (; k < KW_PEND && i < n; k++, i++) c[k] = &t[i]->cv;
        plat_cond_signal_many(c, k);
    }
    __atomic_fetch_add(&g_kw_flush[0], 1, __ATOMIC_RELAXED);
    if (n > 1) __atomic_fetch_add(&g_kw_flush[1], 1, __ATOMIC_RELAXED), __atomic_fetch_add(&g_kw_flush[2], (uint64_t)n, __ATOMIC_RELAXED);
}

// Releases G, then sends the signals made under it (holding G).
void kw_unlock_flush(void) {
    RtThread *p[KW_PEND];
    int n = kw_npend;
    memcpy(p, kw_pend, (size_t)n * sizeof *p);
    kw_npend = 0;
    plat_mutex_unlock(&G);
    kw_signal_many(p, n);
    kw_count_deferred(n);
    kw_hold(-n);
}

int kw_relock(PlatMutex *m) {
    if (m != &G || !kw_npend) return 0;   // only G's holders defer signals
    kw_unlock_flush();
    plat_mutex_lock(&G);
    return 1;
}

static void kw_free(RtThread *t) {
    mem_kernel_free(t->tlr, TLR_SIZE + THREAD_OBJ_SIZE);
    mem_kernel_free(t->tls, TLS_SIZE);
    plat_aligned_free(t->cpu);
    free(t);
}

static void kw_reap(void) {   // holding G
    if (!kw_zombies || __atomic_load_n(&kw_inflight, __ATOMIC_SEQ_CST)) return;
    for (RtThread *t = kw_zombies, *n; t; t = n) {
        n = t->all;
        kw_free(t);
    }
    kw_zombies = NULL;
}

// The counts a second, every 5 s while a switch is on (holding G).
static void kw_log(void) {
    static uint64_t t_last, last[4];
    uint64_t now = kern_now_ns();
    if (now - t_last < 5000000000ull) return;
    kw_reap();
    uint64_t c[4] = {__atomic_load_n(&g_kw_defer_n, __ATOMIC_RELAXED), g_kw_core, g_kw_grant, g_kw_sync_skip};
    if (t_last && (kw_defer > 0 || kw_sync > 0 || kw_core_on())) {
        double s = (now - t_last) / 1e9;
        rt_log("kernel: wakes a second: %.0f signalled after the lock, %.0f left asleep in the core queue, %.0f given a "
               "free core, %.0f WaitSynchronization wakes skipped (MKW_KWAKE_DEFER, _CORE, _SYNC)",
               (c[0] - last[0]) / s, (c[1] - last[1]) / s, (c[2] - last[2]) / s, (c[3] - last[3]) / s);
    }
    // D-086: the guest's yields (SVC 0x0B with 0, -1, -2) and how the deferred signals were sent
    static uint64_t ly[3], lf[3];
    uint64_t y[3], fl[3];
    for (int i = 0; i < 3; i++)
        y[i] = __atomic_load_n(&g_yield_n[i], __ATOMIC_RELAXED), fl[i] = __atomic_load_n(&g_kw_flush[i], __ATOMIC_RELAXED);
    if (t_last) {
        double s = (now - t_last) / 1e9;
        rt_log("kernel: guest yields a second: %.0f gave the virtual core to a waiter, %.0f answered by a %d us spin, %.0f "
               "by sched_yield (MKW_YIELD_SPIN_US); deferred signals: %.0f sends a second, %.0f of them with 2+ signals "
               "(%.0f signals)", (y[0] - ly[0]) / s, (y[1] - ly[1]) / s, kw_yield_spin_us(), (y[2] - ly[2]) / s,
               (fl[0] - lf[0]) / s, (fl[1] - lf[1]) / s, (fl[2] - lf[2]) / s);
    }
    memcpy(ly, y, sizeof y);
    memcpy(lf, fl, sizeof fl);
    memcpy(last, c, sizeof c);
    t_last = now;
}

void wake_mark(RtThread **list, RtThread *t, uint32_t res) {
    wait_unlink(list, t);
    t->wkind = W_NONE;
    t->wres = res;
    __atomic_store_n(&t->woke, 1, __ATOMIC_RELEASE);   // wake_to_core reads it under G, a queue's waker writes it
    t->waker = tcur ? tcur->handle : 0;
    if (rt_trace & RT_TRACE_SCHED) t->wake_at = kern_now_ns();
    if (g_crit_on) crit_add(CRIT_WAKE, t->handle, t->waker, 0, 0, t->wake_at);
}

void wake_in(RtThread **list, RtThread *t, uint32_t res) {
    wake_mark(list, t, res);
    if (list != &g_wait) plat_cond_signal(&t->cv);   // under an address queue's lock, not G
    else if (!wake_to_core(t)) wake_signal(t);
}

void wake(RtThread *t, uint32_t res) { wake_in(&g_wait, t, res); }

void wake_sync_waiters(void) {
    if (kw_sync < 0) kw_sync = rt_knob("KWAKE_SYNC", KW_DEF);
    int all = !RT_KNOB_ON(kw_sync);
    for (RtThread *w = g_wait; w;) {
        RtThread *n = w->next;
        if (w->wkind == W_SYNC) {
            if (all || sync_ready(w)) wake(w, (uint32_t)-1);
            else g_kw_sync_skip++;
        }
        w = n;
    }
}

static void wait_enqueue(RtThread **list, RtThread *t, int kind, uint64_t seq) {
    t->wkind = kind;
    __atomic_store_n(&t->woke, 0, __ATOMIC_RELAXED);
    t->wseq = seq;
    t->next = *list;
    *list = t;
}

// The wait re-checks the deadline against the clock, because it may also end early. The time left is rounded up to
// whole ms (Windows' SleepConditionVariableSRW counts ms; totk-pc-recomp did the same on Linux), so a 100 us timeout
// ends after 1 ms. MKW_WAIT_NS=1 waits the exact time (Linux futex): three in-race A/B runs gave +3.8, -0.9 and
// +1.0 ms per frame (waitns-ab1..3, 06/11/2026), and with the address queues +0.7 mean, -1.0 median (waitns-ab4): no
// gain over the noise, so it stays off.
static int g_wait_ns = -1;

// Sleeps until woken or ns pass (ns < 0: no limit), holding m, which guards list (t is on it).
static uint32_t wait_woken(RtThread *t, int64_t ns, PlatMutex *m, RtThread **list) {
    uint64_t now = kern_now_ns();
    int forever = ns < 0 || (uint64_t)ns > UINT64_MAX - now;
    uint64_t deadline = forever ? 0 : now + (uint64_t)ns;
    while (!t->woke) {
        if (kw_relock(m)) continue;   // signals this thread made under m go out before it sleeps
        if (forever) {
            plat_cond_wait(&t->cv, m);
            continue;
        }
        now = kern_now_ns();
        if (now >= deadline) {
            wait_unlink(list, t);
            t->wkind = W_NONE;
            return R_TIMEOUT;
        }
        if (g_wait_ns < 0) g_wait_ns = rt_knob("WAIT_NS", "0");
        uint64_t left = deadline - now;
        if (!RT_KNOB_ON(g_wait_ns)) left = (left + 999999) / 1000000 * 1000000;
        plat_cond_wait_ns(&t->cv, m, left);
    }
    if (t->wake_at) {
        uint64_t d = kern_now_ns() - t->wake_at;
        t->lw_ns += d;
        t->lw_n++;
        if (d > t->lw_max) t->lw_max = d;
        t->wake_at = 0;
    }
    return t->wres;
}

uint32_t block_inner(RtThread *t, int kind, int64_t ns) {   // holding G
    wait_enqueue(&g_wait, t, kind, ++g_wseq);
    if (ns == 0) {
        wait_unlink(&g_wait, t);
        t->wkind = W_NONE;
        return R_TIMEOUT;
    }
    kw_log();
    return wait_woken(t, ns, &G, &g_wait);
}

// ---- address queues: WaitForAddress / SignalToAddress wait and wake under the lock of one of ADDR_QUEUES lists,
// by address, instead of G and the single list g_wait that every other wait shares. They were the largest part of
// the waits for G in a race (~470 ms per 1.6 s, MKW_LOCK_PROF, waitns-ab2, 06/11/2026), and
// every priority lookup (eff_prio) walked them on g_wait. The address's value is still read and
// changed only under its queue's lock, as before under G. G is taken only to give the virtual core up and back.
// MKW_ADDR_QUEUES=0 keeps them on G and g_wait as before; read once, since a run cannot switch with threads waiting.
#define ADDR_QUEUES 256
static struct { PlatMutex m; RtThread *head; } g_aq[ADDR_QUEUES];
static int g_aq_on = -1;
static volatile uint64_t g_aseq;

AddrQueue addr_queue(uint64_t addr) {
    if (g_aq_on < 0) g_aq_on = rt_knob("ADDR_QUEUES", "1") == 1;
    if (!g_aq_on) return (AddrQueue){&G, &g_wait};
    unsigned i = (unsigned)(((addr >> 2) * 0x9E3779B97F4A7C15ull) >> 56) % ADDR_QUEUES;
    return (AddrQueue){&g_aq[i].m, &g_aq[i].head};
}

// WaitForAddress's wait, holding q.m (and returning holding it).
uint32_t addr_block(RtThread *t, AddrQueue q, int64_t ns) {
    if (q.m == &G) return block(t, W_ADDRESS, ns);
    if (ns == 0) return R_TIMEOUT;
    t->waker = 0;
    wait_enqueue(q.list, t, W_ADDRESS, __atomic_add_fetch(&g_aseq, 1, __ATOMIC_RELAXED));
    plat_mutex_unlock(q.m);
    lock();
    core_put(t);
    t->parked = cores_enabled();   // MKW_KWAKE_CORE: its waker may queue it for a core (wake_to_core)
    acct(t, S_ADDR);
    t->nblk++;
    kw_log();
    unlock();
    plat_mutex_lock(q.m);
    uint32_t r = wait_woken(t, ns, q.m, q.list);
    plat_mutex_unlock(q.m);
    lock();
    core_take(t);
    unlock();
    plat_mutex_lock(q.m);
    return r;
}

// ---- locks: tag word = owner handle | WAITERS_BIT

// Release the lock at addr: hand it to the best waiter, or clear it.
void lock_handoff(uint64_t addr) {
    RtThread *w = pick(W_LOCK, addr);
    int more = 0;
    if (!w) {
        st32(addr, 0);
        return;
    }
    for (RtThread *t = g_wait; t; t = t->next)
        if (t != w && t->wkind == W_LOCK && t->waddr == addr) {
            more = 1;
            break;
        }
    st32(addr, w->wtag | (more ? WAITERS_BIT : 0));
    wake(w, 0);
}

// A condvar waiter takes its lock: directly if free (and wakes), else it becomes a lock waiter behind the others.
void lock_acquire_for(RtThread *t, uint64_t addr, uint32_t tag) {
    uint32_t v = ld32(addr);
    for (;;) {
        if (v == 0) {
            if (cas32(addr, &v, tag)) {
                wake(t, 0);
                return;
            }
            continue;
        }
        if (cas32(addr, &v, v | WAITERS_BIT)) break;
    }
    acct(t, S_LOCK);
    t->wobj = v & ~WAITERS_BIT;
    t->wkind = W_LOCK;
    t->waddr = addr;
    t->wtag = tag;
    t->wseq = ++g_wseq;
}

// ---- threads
RtThread *thr_new(int prio, int core, uint64_t mask) {
    RtThread *t = calloc(1, sizeof *t);
    Cpu *c = plat_aligned_alloc(sizeof(Cpu), 64);
    if (!t || !c) rt_fatal("kernel: thread allocation");
    memset(c, 0, sizeof *c);
    plat_cond_init(&t->cv);
    t->prio = prio;
    t->core = core;
    t->mask = mask;
    t->cur_core = -1;
    // TLR (0x200) and the "current thread object" the SDK reads through TLR+0x1F8, in one guest-visible block.
    t->tlr = mem_kernel_alloc(TLR_SIZE + THREAD_OBJ_SIZE, TLR_SIZE);
    *(uint64_t *)(t->tlr + 0x1F8) = (uint64_t)(uintptr_t)(t->tlr + TLR_SIZE);
    t->tls = mem_kernel_alloc(TLS_SIZE, 16);
    c->tpidrro = (uint64_t)(uintptr_t)t->tlr;
    c->tpidr = (uint64_t)(uintptr_t)t->tls;
    c->excl_addr = ~0ull;
    c->thread = t;
    t->cpu = t->cur = c;
    return t;
}

void thr_link(RtThread *t) {   // holding G
    t->handle = h_new(O_THREAD, t);
    t->id = g_next_id++;
    t->all = g_all;
    g_all = t;
    g_created++;
}

void thr_free(RtThread *t) {   // holding G; t has exited and its handle is closed
    for (RtThread **p = &g_all; *p; p = &(*p)->all)
        if (*p == t) {
            *p = t->all;
            break;
        }
    t->all = kw_zombies;   // freed once no deferred signal may still reach it (MKW_KWAKE_DEFER)
    kw_zombies = t;
    kw_reap();
}

// The end of every guest thread, on its own host context after the unwind: give the core up, signal the thread
// object, free it if its handle is already closed. t is not touched after the unlock.
static void thread_finish(RtThread *t) {
    if (t->base_fiber) plat_fiber_unself();
    t->base_fiber = NULL;
    tcur = NULL;
    lock();
    core_put(t);
    acct(t, S_OFF);
    if (t->hthr) plat_intr_free(t->hthr);   // no waiter interrupts a thread without a core
    t->hthr = NULL;
    t->exited = 1;
    wake_sync_waiters();
    if (t->closed) thr_free(t);
    unlock();
}

// ExitThread: back to the thread start with a non-unwinding longjmp; no SEH unwinding through lifted frames.
// (__builtin_setjmp is not usable: on Win64 LLVM saves the frame address, which is not rbp when the frame register
// is offset, and the landing code then reads its locals through the wrong base.)
__attribute__((noreturn)) void exit_now(RtThread *t) { longjmp(t->exit_jmp, 1); }

// The calling host thread, for ap_try (MKW_ASYNC_PREEMPT) and dg_sample (MKW_CORE_DIAG).
static PlatIntr *ap_open_self(void) {
    if (!cores_enabled() || (!g_ap_int && g_diag <= 0)) return NULL;
    PlatIntr *h = plat_intr_self();
    if (!h) rt_log("kernel: no interruption handle for this thread: it is not preempted asynchronously");
    return h;
}

// MKW_GUEST_HOST_PRIO (ours, D-061; default off): a guest thread's Horizon priority (28 best .. 59) picks its host
// priority, so on a console where every wake is a costly system call the game's urgent threads (priority <= 40) get
// a CPU before the others. Applied by the thread itself (thread start, SetThreadPriority on itself).
void kw_host_prio(RtThread *t) {
    static int on = -1;
    if (on < 0) on = rt_knob("GUEST_HOST_PRIO", "0");
    if (!RT_KNOB_ON(on) || t != tcur) return;
    plat_thread_priority(t->prio <= 40 ? PLAT_PRIO_ABOVE_NORMAL : PLAT_PRIO_NORMAL);
}

void thread_main(void *p) {
    RtThread *t = p;
    tcur = t;
    t->tid = plat_thread_id();
    kw_host_prio(t);
    PlatIntr *self = ap_open_self();
    lock();
    t->hthr = self;
    while (!t->started) plat_cond_wait(&t->cv, &G);
    core_take(t);
    unlock();
    Cpu *c = t->cpu;
    c->sp = t->stack_top & ~15ull;
    if (!setjmp(t->exit_jmp)) {
        rt_call(c, t->entry, 1, t->arg);
        char d[128];
        rt_fatal("guest thread %#x: entry %s returned (Horizon threads end with ExitThread)", t->handle,
                 ldr_describe(t->entry, d, sizeof d));
    }
    thread_finish(tcur);
    return;
}

uint64_t kern_threads_created(void) {
    lock();
    uint64_t n = g_created;
    unlock();
    return n;
}

Cpu *kern_cpu(void) { return tcur ? tcur->cur : NULL; }

uint32_t kern_main_thread(Cpu **cpu) {
    if (tcur) {
        if (!tcur->is_main) rt_fatal("kern_main_thread on guest thread %#x, not the main thread", tcur->handle);
        *cpu = tcur->cpu;
        return tcur->handle;
    }
    if (g_main) rt_fatal("kern_main_thread: the main thread already runs on another host thread");
    const RtGuestLayout *L = mem_layout();
    uint64_t stack = L->stack.base + L->stack.size - MAIN_STACK;
    if (!plat_mem_commit(stack, MAIN_STACK))
        rt_fatal("kernel: commit the main thread stack at %#llx failed", (unsigned long long)stack);
    RtThread *t = thr_new(MAIN_PRIO, MAIN_CORE, APP_MASK);
    t->started = 1;
    t->is_main = 1;
    t->stack_top = stack + MAIN_STACK;
    t->cpu->sp = t->stack_top;
    t->tid = plat_thread_id();
    perf_main_thread();
    PlatIntr *self = ap_open_self();
    lock();
    t->hthr = self;
    thr_link(t);
    g_main = t;
    g_main_stack = stack;
    core_take(t);
    unlock();
    tcur = t;
    *cpu = t->cpu;
    return t->handle;
}

void kern_main_stack(uint64_t *base, uint64_t *size) {
    uint64_t b = __atomic_load_n(&g_main_stack, __ATOMIC_ACQUIRE);
    *base = b;
    *size = b ? MAIN_STACK : 0;
}

static void guest_main(void *p) {
    void (*fn)(Cpu *) = (void (*)(Cpu *))p;
    Cpu *c;
    kern_main_thread(&c);
    if (!setjmp(tcur->exit_jmp)) fn(c);
    thread_finish(tcur);
    return;
}

void kern_run_on_guest_main(void (*fn)(Cpu *c)) {
    PlatThread *h = plat_thread_new_ex(guest_main, (void *)fn, "guest main", HOST_STACK);
    if (!h) rt_fatal("kernel: cannot start the guest main thread");
    plat_thread_join(h);
}

// The OS timer ends a wait late by up to PLAT_WAIT_LATE_NS (Windows' high-resolution waitable timer: 0.3-0.5 ms; the
// SDK's 20 us polling sleeps, main thread and job workers, about 1.5 per frame each, took 460-515 us). Sleeps up to
// twice that spin on the clock instead (1 ms on Windows, 120 us on Linux); the virtual core is already given up.
#define SLEEP_SPIN_NS (2 * PLAT_WAIT_LATE_NS)
void sleep_ns(RtThread *t, int64_t ns) {
    (void)t;
    if (ns <= SLEEP_SPIN_NS) {
        uint64_t end = kern_now_ns() + (uint64_t)ns;
        while (kern_now_ns() < end) plat_pause();
        return;
    }
    plat_wait_ns((uint64_t)ns);
}

// ---- handles and events for host services (svc.c's transfer memory and the service overrides)
uint32_t kern_handle_new(int kind, void *obj) {
    if (kind != KERN_TMEM) rt_fatal("kern_handle_new: kind %d", kind);
    lock();
    uint32_t h = h_new(kind, obj);
    unlock();
    return h;
}

void *kern_handle_get(uint32_t h, int kind) {
    lock();
    void *o = h_peek(h, kind);
    unlock();
    return o;
}

uint32_t kern_event_new(void) {
    Event *e = calloc(1, sizeof *e);
    if (!e) rt_fatal("kernel: event allocation");
    e->refs = 1;
    lock();
    uint32_t hw = h_new(O_EVENT_W, e);
    unlock();
    return hw;
}

// Copy-handle transfer of the readable end: each call gives the client its own handle to the same event.
uint32_t kern_event_readable(uint32_t hw) {
    lock();
    Event *e = h_peek(hw, O_EVENT_W);
    if (!e) rt_fatal("kern_event_readable: %#x is not a writable event handle", hw);
    e->refs++;
    uint32_t hr = h_new(O_EVENT_R, e);
    unlock();
    return hr;
}

void kern_event_signal(uint32_t hw) {
    lock();
    Event *e = h_peek(hw, O_EVENT_W);
    if (!e) rt_fatal("kern_event_signal: %#x is not a writable event handle", hw);
    e->signaled = 1;
    wake_sync_waiters();
    unlock();
}

// System events of host services: the SDK's own nn::os::CreateSystemEvent creates the kernel event (SVC 0x45) on a
// guest thread; the writable handle is kept, so any thread (host audio tick included) can signal it later.
static struct { uint64_t ev; uint32_t wh; } g_se[512];
static int g_nse;
static PlatMutex g_se_lock = PLAT_MUTEX_INIT;

static uint32_t se_find(uint64_t ev) {
    plat_mutex_lock_shared(&g_se_lock);
    uint32_t wh = 0;
    for (int i = 0; i < g_nse && !wh; i++)
        if (g_se[i].ev == ev) wh = g_se[i].wh;
    plat_mutex_unlock_shared(&g_se_lock);
    return wh;
}

void kern_bind_system_event(Cpu *c, uint64_t ev, int autoclear) {
    if (se_find(ev)) return;
    if (!tcur || !c) rt_fatal("kern_bind_system_event(%#llx) on a host thread", (unsigned long long)ev);
    static uint64_t create, getw;
    if (!create) {
        create = ldr_symbol("_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb");
        getw = ldr_symbol("_ZN2nn2os30GetWritableHandleOfSystemEventEPKNS0_15SystemEventTypeE");
        if (!create || !getw) rt_fatal("kern_bind_system_event: the SDK's system event functions are not loaded");
    }
    uint32_t r = (uint32_t)rt_call(c, create, 3, ev, (uint64_t)(autoclear ? 1 : 0), (uint64_t)1);
    if (r) rt_fatal("kern_bind_system_event: CreateSystemEvent(%#llx) failed %#x", (unsigned long long)ev, r);
    uint32_t wh = (uint32_t)rt_call(c, getw, 1, ev);
    plat_mutex_lock(&g_se_lock);
    if (g_nse == (int)(sizeof g_se / sizeof *g_se)) rt_fatal("kern_bind_system_event: table full");
    g_se[g_nse].ev = ev;
    g_se[g_nse++].wh = wh;
    plat_mutex_unlock(&g_se_lock);
}

// An event not bound yet is bound on the spot with manual clear, which needs a guest thread.
void kern_signal_system_event(uint64_t ev) {
    uint32_t wh = se_find(ev);
    if (!wh) {
        kern_bind_system_event(kern_cpu(), ev, 0);
        wh = se_find(ev);
    }
    kern_event_signal(wh);
}
