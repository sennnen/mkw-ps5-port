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
int host_commit(void *addr, size_t size) { return mprotect(addr, size, PROT_READ | PROT_WRITE); }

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
