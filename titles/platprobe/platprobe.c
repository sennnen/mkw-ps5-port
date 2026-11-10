/* Checks the PS5 platform layer of the mkw-recomp port (mkwr/runtime/platform/ps5*.c, D-054) on the console before
 * the game runs on it: lazy direct memory through the fault handler, protections on 16 KiB pages, decommit, a
 * protection fault reaching the hook, deep lazy stacks, fibers, interruption by signal, the futex stand-in's locks
 * and condition variables, a file read into lazy memory, and sleeps. Logs "[mkw] probe ..." lines and "[mkw] done".
 * Built as one file (the platform sources are included) by tools/ps5/build-title.sh platprobe. */
#include "../../mkwr/runtime/platform/ps5.c"
#include "../../mkwr/runtime/platform/ps5_sync.c"
#include "../../mkwr/runtime/platform/ps5_fs.c"
#include "../../mkwr/runtime/platform/ps5_mem.c"
#include "../../mkwr/runtime/platform/ps5_sys.c"
#include "../../mkwr/runtime/platform/common.c"

#include <stdarg.h>

static int failures;
static void say(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = snprintf(line, sizeof line, "probe ");
    vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    ps5_log(line);
}
static void check(int ok, const char *what) {
    if (!ok) failures++;
    say("%s: %s", ok ? "ok  " : "FAIL", what);
}

// ---- memory
static volatile int hook_calls;
static uint64_t hook_page;
static int hook(uint64_t a) {   // a write to the read-only page: made writable, the write retries
    hook_calls++;
    if ((a & ~0x3fffull) != hook_page) return 0;
    return plat_mem_protect(hook_page, 0x4000, PLAT_PROT_RW);
}

static void memory(void) {
    const uint64_t base = 0x240000000ull, size = 64ull << 20;
    check(plat_mem_reserve(base, size, 1), "reserve 64 MiB at 0x240000000");
    check(!plat_mem_reserve(base, size, 1), "a second reserve of the same range fails");
    check(plat_mem_commit(base, 16 << 20), "commit 16 MiB");
    uint64_t t0 = plat_now_ns();
    for (uint64_t a = base; a < base + (16 << 20); a += 4096) *(volatile uint32_t *)(uintptr_t)a = (uint32_t)a;
    uint64_t t1 = plat_now_ns();
    int good = 1;
    for (uint64_t a = base; a < base + (16 << 20); a += 4096) good &= *(volatile uint32_t *)(uintptr_t)a == (uint32_t)a;
    check(good, "16 MiB written through first-touch faults reads back");
    say("first touch of 16 MiB: %.2f ms, %lld MiB backed", (t1 - t0) / 1e6, (long long)(ps5_mem_backed() >> 20));
    check(plat_mem_decommit(base + 0x10000, 0x10000), "decommit 64 KiB");
    uint64_t end;
    check(plat_mem_state(base + 0x10000, base + size, &end) == PLAT_MEM_RESERVED && end == base + 0x20000,
          "decommitted pages read as reserved");
    check(plat_mem_commit(base + 0x10000, 0x10000) && *(volatile uint32_t *)(uintptr_t)(base + 0x10000) == 0,
          "recommitted pages read zero");
    plat_mem_fault_hook(hook);
    hook_page = base + 0x40000;
    check(plat_mem_protect(hook_page, 0x4000, PLAT_PROT_READ), "protect one 16 KiB page read-only");
    int before = hook_calls;
    *(volatile uint32_t *)(uintptr_t)(hook_page + 8) = 0x1234;
    check(hook_calls == before + 1 && *(volatile uint32_t *)(uintptr_t)(hook_page + 8) == 0x1234,
          "a write to it reaches the fault hook once and retries");
    check(plat_mem_protect(base + 0x80000, 0x1000, PLAT_PROT_READ), "protect one 4 KiB page read-only");
    *(volatile uint32_t *)(uintptr_t)(base + 0x81000) = 7;   // its 16 KiB host page stays writable (a neighbour is RW)
    check(*(volatile uint32_t *)(uintptr_t)(base + 0x81000) == 7, "the neighbouring 4 KiB page stays writable");
    uint8_t b;
    check(!plat_mem_read(base + 0x2000000, &b, 1), "plat_mem_read of a reserved page fails without a fault");
    check(plat_mem_read(base, &b, 1), "plat_mem_read of a committed page works");
    void *p = plat_mem_alloc(256 << 20);
    check(p != NULL && (uint64_t)(uintptr_t)p >= (1ull << 39), "plat_mem_alloc 256 MiB above 2^39");
    if (p) {
        ((volatile uint8_t *)p)[100 << 20] = 1;
        check(((volatile uint8_t *)p)[100 << 20] == 1 && ((volatile uint8_t *)p)[200 << 20] == 0, "its pages back on touch");
    }
    // A file read straight into committed, never-touched memory (the kernel must not see EFAULT).
    plat_file_write("/app0/probe.bin", "0123456789abcdef", 16);
    PlatFile *f = plat_file_open("/app0/probe.bin");
    uint64_t dst = base + (8 << 20) + 0x123000;
    plat_mem_decommit(base + (8 << 20), 4 << 20);
    plat_mem_commit(base + (8 << 20), 4 << 20);
    int64_t got = f ? plat_file_pread(f, (void *)(uintptr_t)dst, 16, 0) : -9;
    check(got == 16 && !memcmp((void *)(uintptr_t)dst, "0123456789abcdef", 16), "pread into lazy guest memory");
    if (f) plat_file_close(f);
    {   // giving memory back: 32 MiB touched, decommitted, the direct memory free again, recommitted pages zero
        uint64_t r = base + (32 << 20);
        int64_t st = 0; size_t av0 = 0, av1 = 0, av2 = 0;
        plat_mem_commit(r, 32 << 20);
        for (uint64_t a = r; a < r + (32 << 20); a += 4096) *(volatile uint8_t *)(uintptr_t)a = 1;
        sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x10000, &st, &av0);
        int64_t b0 = ps5_mem_backed();
        plat_mem_decommit(r, 32 << 20);
        sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x10000, &st, &av1);
        int64_t b1 = ps5_mem_backed();
        plat_mem_commit(r, 32 << 20);
        int zero = 1;
        for (uint64_t a = r; a < r + (32 << 20); a += 4096) zero &= *(volatile uint8_t *)(uintptr_t)a == 0;
        *(volatile uint8_t *)(uintptr_t)(r + 5) = 3;
        sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0x10000, &st, &av2);
        say("give back: backed %lld -> %lld MiB; largest free direct block %zu -> %zu -> %zu MiB", (long long)(b0 >> 20),
            (long long)(b1 >> 20), av0 >> 20, av1 >> 20, av2 >> 20);
        check(b0 - b1 >= (32 << 20) && zero && *(volatile uint8_t *)(uintptr_t)(r + 5) == 3,
              "decommit gives 32 MiB back; recommitted pages read zero and back again on touch");
    }
    say("flexible memory: available %lld MiB", (long long)({ size_t a = 0; sceKernelAvailableFlexibleMemorySize(&a); a; }) >> 20);
}

// ---- threads, stacks, fibers, interruption, locks
static int deep(int n) {
    volatile char pad[4096];
    pad[0] = (char)n;
    return n ? deep(n - 1) + 1 + (pad[0] != (char)n) : 0;
}
static void deep_main(void *arg) { *(int *)arg = deep(16 * 1024) == 16 * 1024; }   // 64 MiB of stack frames

static PlatFiber *f_main, *f_a;
static int fiber_steps;
static void fiber_fn(void *arg) {
    (void)arg;
    for (;;) {
        fiber_steps++;
        plat_fiber_switch(f_main);
    }
}

static volatile int spin_run = 1;
static volatile uint64_t spins;
static PlatIntr *spin_intr;
static PlatEvent spin_ready;
static void spin_main(void *arg) {
    (void)arg;
    spin_intr = plat_intr_self();
    plat_event_set(&spin_ready);
    while (spin_run) spins++;
    plat_intr_free(spin_intr);
}

static PlatMutex mx = PLAT_MUTEX_INIT;
static PlatCond pcv;
static uint64_t counter;
static void inc_main(void *arg) {
    (void)arg;
    for (int i = 0; i < 100000; i++) {
        plat_mutex_lock(&mx);
        counter++;
        plat_mutex_unlock(&mx);
    }
}
static volatile int cv_flag;
static void cv_main(void *arg) {
    (void)arg;
    plat_sleep_ns(20000000);
    plat_mutex_lock(&mx);
    cv_flag = 1;
    plat_cond_broadcast(&pcv);
    plat_mutex_unlock(&mx);
}

static void threads(void) {
    int ok = 0;
    PlatThread *t = plat_thread_new_ex(deep_main, &ok, "deep", 256u << 20);
    if (t) plat_thread_join(t);
    check(t && ok, "64 MiB of recursion on a 256 MiB lazy stack");
    f_main = plat_fiber_self();
    f_a = plat_fiber_new(256u << 20, fiber_fn, NULL);
    for (int i = 0; i < 1000; i++) plat_fiber_switch(f_a);
    check(fiber_steps == 1000, "1000 fiber round trips");
    plat_event_init(&spin_ready, 1, 0);
    PlatThread *s = plat_thread_new(spin_main, NULL, "spin");
    plat_event_wait(&spin_ready);
    int stopped = 0;
    uint64_t t0 = plat_now_ns();
    for (int i = 0; i < 100; i++) {
        uint64_t rip, rsp;
        if (plat_intr_stop(spin_intr, &rip, &rsp)) stopped++, plat_intr_resume(spin_intr, 0);
        plat_sleep_ns(1000000);
    }
    say("interruption: %d of 100 stops, %.1f us each on average", stopped, (plat_now_ns() - t0) / 1e3 / 100 - 1000);
    check(stopped >= 90, "a spinning thread stops on the signal and resumes");
    spin_run = 0;
    plat_thread_join(s);
    PlatThread *w[4];
    for (int i = 0; i < 4; i++) w[i] = plat_thread_new(inc_main, NULL, "inc");
    for (int i = 0; i < 4; i++) plat_thread_join(w[i]);
    check(counter == 400000, "4 threads x 100000 locked increments");
    plat_cond_init(&pcv);
    PlatThread *c = plat_thread_new(cv_main, NULL, "pcv");
    plat_mutex_lock(&mx);
    while (!cv_flag) plat_cond_wait(&pcv, &mx);
    plat_mutex_unlock(&mx);
    plat_thread_join(c);
    check(cv_flag, "a condition variable wakes its waiter");
    t0 = plat_now_ns();
    plat_sleep_ns(5000000);
    say("sleep 5 ms took %.3f ms", (plat_now_ns() - t0) / 1e6);
    uint64_t all, first;
    say("cores: %d, CPUs %#llx, first of each core %#llx, cpu count %u", plat_cpu_cores(&all, &first),
        (unsigned long long)all, (unsigned long long)first, plat_cpu_count());
}

static void dirs(void) {
    for (int i = 0; i < 2; i++) {
        errno = 0;
        int r = mkdir("/app0/probedir", 0755);
        int e = errno;
        struct stat st;
        int l = lstat("/app0/probedir", &st), lm = l ? -1 : (int)st.st_mode;
        int s2 = stat("/app0/probedir", &st), sm = s2 ? -1 : (int)st.st_mode;
        say("mkdir %d: %d errno %d; lstat %d mode %#o; stat %d mode %#o; kind %d; plat_fs_mkdir %d", i, r, e, l, lm, s2,
            sm, plat_fs_kind("/app0/probedir"), plat_fs_mkdir("/app0/probedir"));
    }
}

// How many direct-memory mappings a title may hold, and how many bytes: 64 KiB pieces into one 8 GiB reservation
// until refused, then (after giving them back) 64 MiB pieces.
#include <sys/resource.h>
static void map_limits(void) {
    struct rlimit rl;
    if (!getrlimit(RLIMIT_AS, &rl)) say("rlimit AS cur %#llx max %#llx", (unsigned long long)rl.rlim_cur, (unsigned long long)rl.rlim_max);
    if (!getrlimit(RLIMIT_DATA, &rl)) say("rlimit DATA cur %#llx max %#llx", (unsigned long long)rl.rlim_cur, (unsigned long long)rl.rlim_max);
    // The game's address space: 64 GiB + 14 GiB reservations and 300 stacks of 256 MiB
    int nres = 0;
    for (int i = 0; i < 300; i++) {
        void *p = NULL;
        if (!sceKernelReserveVirtualRange(&p, 256ull << 20, 0, 0x10000)) nres++;
    }
    void *big = (void *)(uintptr_t)0x5000000000ull, *big2 = (void *)(uintptr_t)0x6000000000ull;
    int rb = sceKernelReserveVirtualRange(&big, 64ull << 30, 0, 0x10000), rb2 = sceKernelReserveVirtualRange(&big2, 14ull << 30, 0, 0x10000);
    say("reserved %d stacks of 256 MiB, 64 GiB (%#x), 14 GiB (%#x)", nres, rb, rb2);
    for (int pass = 0; pass < 1; pass++) {
        uint64_t piece = 16ull << 20, size = 12ull << 30;
        void *alias = (void *)(uintptr_t)0x4000000000ull;   // a second view of each piece (as a GPU mapping would be)
        if (sceKernelReserveVirtualRange(&alias, size, 0, 0x10000)) { say("map limits: no alias reservation"); return; }
        void *base = (void *)(uintptr_t)0x3000000000ull;
        if (sceKernelReserveVirtualRange(&base, size, 0, 0x10000)) { say("map limits: no reservation"); return; }
        uint64_t n = 0; int ra = 0, rm = 0;
        int64_t first = -1;
        for (; (n + 1) * piece <= size; n++) {
            int64_t phys = 0;
            ra = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), piece, 0x10000, PS5_KERNEL_DIRECT_TYPE_CPU, &phys);
            if (ra) break;
            void *at = (char *)base + n * piece;
            int gpu = n * piece < (6ull << 30) ? PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE : 0;
            rm = sceKernelMapDirectMemory(&at, piece, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE | gpu,
                                          PS5_KERNEL_MAP_FIXED, phys, 0x10000);
            if (rm) say("map limits: refused (%#x) at %llu MiB, %s", rm, (unsigned long long)(n * piece >> 20), gpu ? "GPU" : "CPU only");
            if (0) {
                void *at2 = (char *)alias + n * piece;
                rm = sceKernelMapDirectMemory(&at2, piece, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                              PS5_KERNEL_MAP_FIXED, phys, 0x10000);
                if (rm) { say("map limits: second view refused (%#x) at %llu MiB allocated, %llu MiB mapped", rm,
                              (unsigned long long)((n + 1) * piece >> 20), (unsigned long long)((2 * n + 1) * piece >> 20)); break; }
            }
            if (rm) { sceKernelReleaseDirectMemory(phys, piece); break; }
            if (first < 0) first = phys;
        }
        say("map limits: %llu pieces of %llu KiB mapped (%llu MiB) before allocate %#x / map %#x", (unsigned long long)n,
            (unsigned long long)(piece >> 10), (unsigned long long)(n * piece >> 20), ra, rm);
        sceKernelMunmap(base, size);   // gives the mappings back; the direct memory stays allocated (probe only)
    }
}

// RADV maps one 2 MiB zero block under every unbound piece of a sparse image: how many views of one block may a
// title hold? 2 MiB views until refused, then 64 KiB views (of another block) in a fresh range.
static void zero_views(void) {
    for (int pass = 0; pass < 2; pass++) {
        uint64_t view = pass ? 64ull << 10 : 2ull << 20, size = 64ull << 30;
        void *base = (void *)(uintptr_t)(pass ? 0x6000000000ull : 0x5000000000ull);
        if (sceKernelReserveVirtualRange(&base, size, 0, 0x200000)) { say("zero views: no reservation"); return; }
        int64_t phys = 0;
        if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), 2 << 20, 2 << 20, PS5_KERNEL_DIRECT_TYPE_CPU, &phys)) return;
        uint64_t n = 0;
        int rm = 0;
        for (; (n + 1) * view <= size; n++) {
            void *at = (char *)base + n * view;
            rm = sceKernelMapDirectMemory(&at, view, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE,
                                          PS5_KERNEL_MAP_FIXED, phys, view);
            if (rm) break;
        }
        say("zero views: %llu views of %llu KiB of one block (%llu MiB of views) before map %#x", (unsigned long long)n,
            (unsigned long long)(view >> 10), (unsigned long long)(n * view >> 20), rm);
        sceKernelMunmap(base, size);
    }
}

int main(void) {
    dirs();
    zero_views();
    plat_exit(0);
    say("start: direct memory %lld MiB", (long long)(sceKernelGetDirectMemorySize() >> 20));
    memory();
    threads();
    say("%d failures", failures);
    plat_exit(failures != 0);
}
