/* hello: first payload built by this repository. Prints a hello line and a probe of what the
 * port's design depends on: firmware, CPU features (what lifted code may assume), clocks, and how
 * much virtual address space a process can reserve (the Switch 2 guest address space is 39 bits).
 * Runs as an elfldr payload, i.e. in its own process, not a title: limits inside a title may
 * differ and are probed again by the capdump title. Output goes back over the elfldr socket. */
#include <cpuid.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>

int sceKernelGetHwModelName(char *);
long sceKernelGetCpuFrequency(void);

static void cpu_features(void) {
    unsigned a, b, c, d;
    char vendor[13] = {0};
    __cpuid(0, a, b, c, d);
    memcpy(vendor, &b, 4); memcpy(vendor + 4, &d, 4); memcpy(vendor + 8, &c, 4);
    unsigned max = a;
    __cpuid(1, a, b, c, d);
    printf("cpu: vendor %s family %u model %u stepping %u\n", vendor,
           ((a >> 8) & 15) + ((a >> 20) & 255), ((a >> 4) & 15) | ((a >> 12) & 0xf0), a & 15);
    printf("cpu: sse3 %u ssse3 %u sse4.1 %u sse4.2 %u popcnt %u aes %u pclmul %u avx %u fma %u f16c %u cx16 %u movbe %u\n",
           c & 1, (c >> 9) & 1, (c >> 19) & 1, (c >> 20) & 1, (c >> 23) & 1, (c >> 25) & 1, (c >> 1) & 1,
           (c >> 28) & 1, (c >> 12) & 1, (c >> 29) & 1, (c >> 13) & 1, (c >> 22) & 1);
    if (max >= 7) {
        __cpuid_count(7, 0, a, b, c, d);
        printf("cpu: avx2 %u bmi1 %u bmi2 %u adx %u sha %u avx512f %u vaes %u clflushopt %u clwb %u rdpid %u\n",
               (b >> 5) & 1, (b >> 3) & 1, (b >> 8) & 1, (b >> 19) & 1, (b >> 29) & 1, (b >> 16) & 1,
               (c >> 9) & 1, (b >> 23) & 1, (b >> 24) & 1, (c >> 22) & 1);
    }
    __cpuid(0x80000001, a, b, c, d);
    printf("cpu: lzcnt %u sse4a %u rdtscp %u\n", (c >> 5) & 1, (c >> 6) & 1, (d >> 27) & 1);
    __cpuid(0x80000008, a, b, c, d);
    printf("cpu: physical address bits %u, virtual address bits %u\n", a & 255, (a >> 8) & 255);
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void clocks(void) {
    struct timespec r;
    clock_getres(CLOCK_MONOTONIC, &r);
    double t0 = now();
    uint64_t c0 = __builtin_ia32_rdtsc();
    while (now() - t0 < 0.2) {}
    uint64_t c1 = __builtin_ia32_rdtsc();
    double t1 = now();
    printf("time: CLOCK_MONOTONIC resolution %ld ns; rdtsc %.1f MHz\n", r.tv_nsec, (c1 - c0) / (t1 - t0) / 1e6);
}

static void address_space(void) {
    /* Largest PROT_NONE reservation the kernel grants (no MAP_FIXED: nothing existing is touched). */
    for (int shift = 40; shift >= 30; shift--) {
        size_t size = (size_t)1 << shift;
        void *p = mmap(NULL, size, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p != MAP_FAILED) {
            printf("vm: reserved 2^%d bytes (%zu GiB) at %p\n", shift, size >> 30, p);
            /* Commit 64 MiB inside it and touch every page. */
            size_t commit = 64u << 20;
            int ok = mprotect(p, commit, PROT_READ | PROT_WRITE) == 0;
            if (ok) for (size_t i = 0; i < commit; i += 16384) ((volatile char *)p)[i] = 1;
            printf("vm: commit 64 MiB inside reservation: %s\n", ok ? "ok" : strerror(errno));
            munmap(p, size);
            return;
        }
        if (shift == 40) printf("vm: 2^40 refused (%s)\n", strerror(errno));
    }
    printf("vm: no reservation of 1 GiB or more granted\n");
}

int main(void) {
    char model[256] = "";
    printf("hello from MKW native (payload), built %s %s\n", __DATE__, __TIME__);
    printf("firmware: 0x%08x\n", kernel_get_fw_version());
    if (sceKernelGetHwModelName(model) == 0) printf("model: %s\n", model);
    printf("cpu: frequency %ld MHz, %ld online CPUs, page size %d\n", sceKernelGetCpuFrequency() / 1000000,
           sysconf(_SC_NPROCESSORS_ONLN), getpagesize());
    cpu_features();
    clocks();
    address_space();
    printf("hello: done\n");
    return 0;
}
