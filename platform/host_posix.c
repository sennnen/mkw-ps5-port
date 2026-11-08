/* Host layer for POSIX hosts (the Mac, for offline runs of the runtime). The PS5 has its own
 * (platform/ps5), using sceKernelReserveVirtualRange and direct memory (HARDWARE.md). */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "rt.h"

void host_log(const char *line) { fprintf(stderr, "[mkw] %s\n", line); }
_Noreturn void host_exit(int code) { fflush(stderr); exit(code); }

void *host_reserve(size_t size) {
    void *p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
/* Guest pages are 4 KiB; host pages may be larger (16 KiB on Apple silicon): widen to whole host
 * pages. Neighbouring guest pages becoming accessible to the host is harmless: guest permissions
 * live in the runtime's region map, not in host protections. */
int host_commit(void *addr, size_t size) {
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t lo = (uintptr_t)addr & ~(page - 1), hi = ((uintptr_t)addr + size + page - 1) & ~(page - 1);
    return mprotect((void *)lo, hi - lo, PROT_READ | PROT_WRITE);
}

uint64_t host_ticks_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

void *host_read_file(const char *path, size_t *size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    fstat(fd, &st);
    void *buf = malloc((size_t)st.st_size);
    size_t got = 0;
    while (buf && got < (size_t)st.st_size) {
        ssize_t r = read(fd, (char *)buf + got, (size_t)st.st_size - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got != (size_t)st.st_size) { free(buf); return NULL; }
    *size = got;
    return buf;
}

/* One process-wide lock and condition for guest synchronisation objects (kobj.c). Waiters
 * re-check their objects after every wake-up. */
#include <pthread.h>
static pthread_mutex_t sync_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sync_cond = PTHREAD_COND_INITIALIZER;
void host_sync_lock(void) { pthread_mutex_lock(&sync_lock); }
void host_sync_unlock(void) { pthread_mutex_unlock(&sync_lock); }
void host_sync_wake_all(void) { pthread_cond_broadcast(&sync_cond); }
int host_sync_wait(uint64_t deadline_ns) {  /* deadline on host_ticks_ns's clock; ~0 = none. 1 on timeout */
    if (deadline_ns == ~0ull) { pthread_cond_wait(&sync_cond, &sync_lock); return 0; }
    uint64_t now = host_ticks_ns();
    if (now >= deadline_ns) return 1;
    uint64_t rel = deadline_ns - now;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);  /* pthread_cond_timedwait takes CLOCK_REALTIME on macOS */
    ts.tv_sec += (time_t)(rel / 1000000000ull);
    ts.tv_nsec += (long)(rel % 1000000000ull);
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(&sync_cond, &sync_lock, &ts);
    return host_ticks_ns() >= deadline_ns;
}
