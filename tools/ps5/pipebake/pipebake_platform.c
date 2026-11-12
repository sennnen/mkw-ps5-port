// The threads of the platform layer for the offline pipeline bake (pipebake.c): platform/linux.c holds them beside
// x86-64-only crash handlers (mcontext registers), and the build container is aarch64. Plain pthreads; priorities
// are not applied (the bake runs alone). The rest of the platform is platform/linux_{fs,sync,sys}.c as they are.
// Ours (D-107).
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "platform.h"

struct PlatThread { pthread_t t; PlatThreadFn fn; void *arg; };

static void *thread_main(void *p) {
    struct PlatThread *t = p;
    t->fn(t->arg);
    return NULL;
}

PlatThread *plat_thread_new_ex(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    (void)name;
    PlatThread *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn, t->arg = arg;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack ? stack : (size_t)8 << 20);
    int e = pthread_create(&t->t, &a, thread_main, t);
    pthread_attr_destroy(&a);
    if (e) {
        free(t);
        return NULL;
    }
    return t;
}
PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) { return plat_thread_new_ex(fn, arg, name, 0); }
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = plat_thread_new_ex(fn, arg, name, stack);
    if (t) pthread_detach(t->t);
    return t != NULL;
}
void plat_thread_join(PlatThread *t) {
    pthread_join(t->t, NULL);
    free(t);
}
int plat_thread_join_ns(PlatThread *t, uint64_t ns) {
    struct timespec at;
    clock_gettime(CLOCK_REALTIME, &at);
    uint64_t end = (uint64_t)at.tv_sec * 1000000000u + (uint64_t)at.tv_nsec + ns;
    at.tv_sec = (time_t)(end / 1000000000u), at.tv_nsec = (long)(end % 1000000000u);
    if (pthread_timedjoin_np(t->t, NULL, &at)) return 0;
    free(t);
    return 1;
}
void plat_thread_detach(PlatThread *t) { pthread_detach(t->t); }
uint32_t plat_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (uint32_t)n : 1;
}
void plat_thread_priority(int prio) { (void)prio; }
void plat_thread_set_priority(PlatThread *t, int prio) { (void)t, (void)prio; }
void plat_yield(void) { sched_yield(); }
