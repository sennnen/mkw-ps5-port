#include <stdio.h>
/* Guest threads: each one is a host thread running lifted code on its own CpuState. Handles come
 * from kobj.c (waiting on a thread handle waits for its exit). 0xFFFF8000 is Horizon's pseudo-handle
 * for the current thread.
 *
 * Scheduling is the host's: guest priorities are recorded (and used to pick which waiter gets a
 * lock first) but do not preempt, and core masks are recorded but not applied. That differs from
 * Horizon's per-core priority scheduler; listed in docs/EMULATION_LEDGER.md as a fidelity risk. */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rt.h"

#define MAX_THREADS 256
#define CURRENT_THREAD 0xffff8000u
#define R_SUCCESS 0
#define R_INVALID_HANDLE 0xe401u
#define R_INVALID_STATE 0xfa01u

static GuestThread threads[MAX_THREADS];
static int nthreads;
static _Thread_local GuestThread *current;

GuestThread *thread_new(int priority, int core, CpuState *c) {
    host_sync_lock();
    if (nthreads >= MAX_THREADS) rt_fatal("too many threads");
    GuestThread *t = &threads[nthreads++];
    memset(t, 0, sizeof *t);
    t->id = 0x50 + (uint64_t)nthreads;  /* thread ids: any unique values */
    host_sync_unlock();
    t->priority = priority;
    t->core = core;
    t->core_mask = 1ull << core;
    t->c = c;
    t->run_core = -1;
    t->cv = host_cond_new();
    t->exit_event = kevent_new("thread exit");
    t->handle = kobj_thread_handle(t);
    return t;
}

int thread_count(void) { return nthreads; }

int thread_running_count(void) {
    int n = 0;
    for (int i = 0; i < nthreads; i++) n += threads[i].started && !threads[i].exited;
    return n;
}

GuestThread *thread_at(int i) { return i >= 0 && i < nthreads ? &threads[i] : 0; }
void thread_set_current(GuestThread *t) {
    current = t;
    if (t) t->host = host_thread_self();
}
GuestThread *thread_current(void) { return current; }

GuestThread *thread_by_handle(uint32_t handle) {
    if (handle == CURRENT_THREAD) return current;
    return kobj_thread(handle);
}

void host_sleep_ns(uint64_t ns) {
    struct timespec t = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
    nanosleep(&t, 0);
}

/* Thread-local regions (TPIDRRO_EL0): 0x200 bytes each, carved from ThreadLocal pages. */
uint64_t thread_tlr_alloc(void) {
    static uint64_t page, used = 0x4000;
    host_sync_lock();
    if (used + 0x200 > 0x4000) {
        page = mem_alloc(0x4000, 0x4000, MS_THREADLOCAL, MP_R | MP_W);
        used = 0;
    }
    uint64_t a = page + used;
    used += 0x200;
    host_sync_unlock();
    memset((void *)(uintptr_t)a, 0, 0x200);
    return a;
}

static _Noreturn void thread_finish(GuestThread *t) {
    host_sync_lock();
    sched_release_locked(t);
    t->exited = 1;
    host_sync_unlock();
    rt_vlog("thread 0x%x exits", t->handle);
    kevent_signal(t->exit_event);
    pthread_exit(0);
}

static void *thread_main(void *p) {
    GuestThread *t = p;
    CpuState *c = t->c;
    thread_set_current(t);
    host_install_crash_handler();
    host_thread_started();
    sched_acquire(t);
    rt_thread_enter(c);
    GuestFn f = ft_lookup(t->entry);
    if (!f) rt_fatal("thread entry %s: no function there", ft_describe(t->entry));
    f(c);
    thread_finish(t);  /* returning from the entry: Horizon threads call svcExitThread instead */
}

int thread_svc(CpuState *c, uint32_t n) {
    switch (n) {
    case 0x08: {  /* CreateThread(entry x1, arg x2, stack top x3, priority w4, core w5) -> w1 handle */
        int core = (int)(int32_t)c->x[5];
        if (core == -2) core = rt_npdm.main_core;  /* process default core */
        CpuState *nc = calloc(1, sizeof *nc);
        GuestThread *t = thread_new((int)(uint32_t)c->x[4], core < 0 ? 0 : core, nc);
        t->entry = c->x[1];
        t->arg = c->x[2];
        t->stack_top = c->x[3];
        t->tlr = thread_tlr_alloc();
        nc->x[0] = t->arg;
        nc->sp = t->stack_top;
        nc->tpidrro_el0 = t->tlr;
        nc->fpcr = c->fpcr;
        rt_vlog("svcCreateThread(entry %s, prio %d, core %d) = 0x%x", module_symbolize(t->entry), t->priority, t->core, t->handle);
        c->x[0] = R_SUCCESS;
        c->x[1] = t->handle;
        return 1;
    }
    case 0x09: {  /* StartThread(handle w0) */
        GuestThread *t = thread_by_handle((uint32_t)c->x[0]);
        if (!t) { c->x[0] = R_INVALID_HANDLE; return 1; }
        if (t->started) { c->x[0] = R_INVALID_STATE; return 1; }
        host_sync_lock();
        t->started = 1;
        host_sync_unlock();
        pthread_attr_t a;
        pthread_attr_init(&a);
        size_t stack_size = host_thread_stack_size();  /* host stack: lifted frames along the guest call depth */
        void *stack = host_thread_stack(stack_size);   /* host-provided memory, or NULL for the default */
        if (stack) pthread_attr_setstack(&a, stack, stack_size);
        else pthread_attr_setstacksize(&a, stack_size);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        pthread_t th;
        if (pthread_create(&th, &a, thread_main, t)) rt_fatal("pthread_create failed");
        pthread_attr_destroy(&a);
        c->x[0] = R_SUCCESS;
        return 1;
    }
    case 0x0a:  /* ExitThread */
        thread_finish(current);
    default:
        return 0;
    }
}

/* Every thread's state, for the boot's watchdog: what it waits on and its guest call stack. Blocked
 * threads are inside an SVC, where their registers are fully synced, so the stacks are exact. */
void thread_dump(int summary_only) {
    static const char *const kinds[] = {"running", "mutex", "condvar", "address"};
    /* A consistent snapshot: first one line per live thread taken under the sync lock, then the
     * detailed (unlocked) dump. */
    host_sync_lock();
    char line[8192];
    int n = 0;
    for (int i = 0; i < nthreads && n < (int)sizeof line - 64; i++) {
        GuestThread *t = &threads[i];
        if (!t->started || t->exited) continue;
        n += snprintf(line + n, sizeof line - (size_t)n, " %x:%s%s%d", t->handle,
                      t->run_core >= 0 ? "C" : t->sched_ready ? "R" : "W", t->wait_kind ? kinds[t->wait_kind & 3] : "",
                      t->run_core >= 0 ? t->run_core : t->priority);
        if (t->wait_kind == 1 && t->wait_addr)  /* mutex: the lock word holds the owner's handle (bit 30: waiters) */
            n += snprintf(line + n, sizeof line - (size_t)n, "(owner %x)", *(const uint32_t *)(uintptr_t)t->wait_addr & ~0x40000000u);
    }
    char cores[256];
    sched_cores_text(cores, sizeof cores);
    host_sync_unlock();
    rt_log("cores:%s", cores);
    /* Core time since the last snapshot, for threads that held a core over 1 s of it. */
    {
        static uint64_t last[1024];
        char busy[512];
        int b = 0;
        for (int i = 0; i < nthreads && i < 1024 && b < (int)sizeof busy - 32; i++) {
            GuestThread *t = &threads[i];
            uint64_t ns = t->core_ns + (t->run_core >= 0 ? host_ticks_ns() - t->core_since : 0);
            if (ns - last[i] > 1000000000ull) b += snprintf(busy + b, sizeof busy - (size_t)b, " %x:%llums", t->handle, (unsigned long long)((ns - last[i]) / 1000000));
            last[i] = ns;
        }
        rt_log("core time (threads over 1 s since last):%s", busy);
    }
    /* In lines of at most ~200 characters (the console log cuts longer lines). */
    for (int at = 0, part = 0; at < n; part++) {
        int end = at + 200 < n ? at + 200 : n;
        while (end < n && line[end] != ' ') end--;
        if (end <= at) end = n;
        rt_log("threads%s:%.*s", part ? " (cont.)" : " (C core / R ready / W waiting; core or priority)", end - at, line + at);
        at = end;
    }
    if (summary_only) return;
    for (int i = 0; i < nthreads; i++) {
        GuestThread *t = &threads[i];
        if (!t->started) continue;
        rt_log("thread 0x%x prio %d: %s%s at 0x%llx, entry %s; core %d%s, mask 0x%llx", t->handle, t->priority,
               t->exited ? "exited " : "", kinds[t->wait_kind & 3],
               (unsigned long long)(t->wait_kind == 2 ? t->wait_key : t->wait_addr), module_symbolize(t->entry),
               sched_core_of(t), t->sched_ready ? " (ready, waiting for a core)" : "", (unsigned long long)t->core_mask);
        if (t->in_runtime || t->preempt) rt_log("  in runtime %d, preempt requested %d", t->in_runtime, t->preempt);
        if (!t->exited && t->c) rt_backtrace(t->c);
        if (t->wait_kind == 3) {  /* address wait: the word and its neighbourhood */
            const int32_t *w = (const int32_t *)(uintptr_t)(t->wait_addr & ~0xfull);
            rt_log("  words at 0x%llx: %d %d %d %d %d %d %d %d", (unsigned long long)(t->wait_addr & ~0xfull), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
        if (!t->exited && t->c && getenv("MKW_DUMP_X23")) {
            uint64_t v = t->c->x[23];
            MemRegion mr;
            mem_query(v, &mr);
            rt_log("  x23=0x%llx (region state 0x%x perm %u)", (unsigned long long)v, mr.state, mr.perm);
            if ((mr.perm & MP_R) && mr.state != MS_FREE) {
                const uint32_t *w = (const uint32_t *)(uintptr_t)v;
                rt_log("  x23=0x%llx: %08x %08x %08x %08x %08x %08x %08x %08x", (unsigned long long)v, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
            }
        }
        if (!t->exited && t->c) {  /* registers that point at strings (names of what it works on) */
            for (int r = 19; r <= 28; r++) {
                uint64_t v = t->c->x[r];
                MemRegion mr;
                mem_query(v, &mr);
                if (!(mr.perm & MP_R) || mr.state == MS_FREE) continue;
                for (int off = 0; off <= 16; off += 8) {
                    uint64_t p = *(uint64_t *)(uintptr_t)(v + off);
                    MemRegion pr;
                    mem_query(p, &pr);
                    if (!(pr.perm & MP_R) || pr.state == MS_FREE) continue;
                    const unsigned char *str = (const unsigned char *)(uintptr_t)p;
                    int n = 0;
                    while (n < 80 && str[n] >= 0x20 && str[n] < 0x7f) n++;
                    if (n >= 4 && str[n] == 0) rt_log("  x%d+%d -> \"%.*s\"", r, off, n, str);
                }
            }
        }
    }
}

void thread_dump_all(void) { thread_dump(0); }

void thread_wake(GuestThread *t) { if (t && t->cv) host_cond_signal(t->cv); }
void thread_wake_event_waiters(void) {
    for (int i = 0; i < nthreads; i++)
        if (threads[i].event_wait) host_cond_signal(threads[i].cv);
}
