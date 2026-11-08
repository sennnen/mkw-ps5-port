/* Guest threads and their handles. For now only the main thread exists (created by the boot code
 * with the NPDM's priority, core and stack size); svcCreateThread will add host threads. Handle
 * 0xFFFF8000 is Horizon's pseudo-handle for the current thread. */
#include <string.h>
#include <time.h>

#include "rt.h"

#define MAX_THREADS 256
#define CURRENT_THREAD 0xffff8000u

static GuestThread threads[MAX_THREADS];
static int nthreads;
static _Thread_local GuestThread *current;

GuestThread *thread_register(uint32_t handle, int priority, int core, CpuState *c) {
    if (nthreads >= MAX_THREADS) rt_fatal("too many threads");
    GuestThread *t = &threads[nthreads++];
    memset(t, 0, sizeof *t);
    t->handle = handle;
    t->id = 0x50 + (uint64_t)nthreads;  /* thread ids: any unique values */
    t->priority = priority;
    t->core = core;
    t->core_mask = 1ull << core;
    t->c = c;
    return t;
}

void thread_set_current(GuestThread *t) { current = t; }
GuestThread *thread_current(void) { return current; }

GuestThread *thread_by_handle(uint32_t handle) {
    if (handle == CURRENT_THREAD) return current;
    for (int i = 0; i < nthreads; i++)
        if (threads[i].handle == handle) return &threads[i];
    return 0;
}

void host_sleep_ns(uint64_t ns) {
    struct timespec t = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
    nanosleep(&t, 0);
}
