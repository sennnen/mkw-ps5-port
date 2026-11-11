/* Checks the PS5 platform layer of the mkw-recomp port (mkwr/runtime/platform/ps5*.c, D-054) on the console before
 * the game runs on it: lazy direct memory through the fault handler, protections on 16 KiB pages, decommit, a
 * protection fault reaching the hook, deep lazy stacks, fibers, interruption by signal, the futex stand-in's locks
 * and condition variables, a file read into lazy memory, sleeps, and the write watch (D-055). Logs "[mkw] probe ..." lines and "[mkw] done".
 * Built as one file (the platform sources are included) by tools/ps5/build-title.sh platprobe. */
// One translation unit: ps5.c's weak ps5_mem_tls_touch stub would clash with ps5_mem.c's. The macro renames the stub's
// definition (ps5_mem_tls_touch(void) -> ps5_mem_tls_touch_void) and sends ps5.c's call (ps5_mem_tls_touch()) to
// ps5_mem_tls_touch_, which calls the real one below.
void ps5_mem_tls_touch_(void);
#define ps5_mem_tls_touch(x) ps5_mem_tls_touch_##x()
#include "../../mkwr/runtime/platform/ps5.c"
#undef ps5_mem_tls_touch
#include "../../mkwr/runtime/platform/ps5_sync.c"
#include "../../mkwr/runtime/platform/ps5_fs.c"
#include "../../mkwr/runtime/platform/ps5_mem.c"
void ps5_mem_tls_touch_(void) { ps5_mem_tls_touch(); }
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

// ---- the write watch (ps5_mem.c, D-055): writes reported at 16 KiB host-page granularity, resets, file reads, decommit,
// a thaw by the fault hook, GPU-pinned memory, a writer racing resets, and what it costs.
static uint64_t wpg[8192];

// Every page in want[] is reported, and every reported page shares a host page with one of them.
static int reported_exactly(uint64_t a, uint64_t n, const uint64_t *want, int nw, uint64_t *count) {
    uint64_t k = plat_mem_written(a, n, wpg, 8192, 0);
    *count = k;
    if (k == UINT64_MAX) return 0;
    for (int i = 0; i < nw; i++) {
        int found = 0;
        for (uint64_t j = 0; j < k; j++) found |= wpg[j] == (want[i] & ~0xfffull);
        if (!found) return 0;
    }
    for (uint64_t j = 0; j < k; j++) {
        int near = 0;
        for (int i = 0; i < nw; i++) near |= (wpg[j] & ~0x3fffull) == (want[i] & ~0x3fffull);
        if (!near) return 0;
    }
    return 1;
}

static uint64_t ww_count(uint64_t a, uint64_t n) { return plat_mem_written(a, n, wpg, 8192, 0); }
static void ww_reset(uint64_t a, uint64_t n) { while (plat_mem_written(a, n, wpg, 8192, 1) == 8192) {} }

#define RACE_PAGES 8
static volatile uint32_t *race_p[RACE_PAGES];
static volatile int race_done;
static void race_writer(void *arg) {
    (void)arg;
    for (uint32_t v = 1; v <= 400000; v++) *race_p[v % RACE_PAGES] = v;
    __atomic_store_n(&race_done, 1, __ATOMIC_RELEASE);
}

static uint64_t par_base;
static void par_writer(void *arg) {   // one write per host page of its 4 MiB
    uint64_t lo = par_base + (uint64_t)(uintptr_t)arg * (4 << 20);
    for (uint64_t a = lo; a < lo + (4 << 20); a += 0x4000) *(volatile uint32_t *)(uintptr_t)a = 1;
}

static uint64_t sig_page;
static int sig_calls;
static int sig_hook(uint64_t a, uint64_t rip) {   // the watch hook of the signal-cost check
    (void)rip;
    if ((a & ~0x3fffull) != sig_page) return 0;
    sig_calls++;
    sceKernelMprotect((void *)(uintptr_t)sig_page, 0x4000, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE);
    return 1;
}

static void write_watch(void) {
    const uint64_t base = 0x280000000ull, size = 64ull << 20;
    uint64_t k;
    check(plat_mem_reserve(base, size, 1), "ww: reserve 64 MiB watched at 0x280000000");
    check(plat_mem_written(base + size, 0x1000, wpg, 16, 0) == UINT64_MAX, "ww: memory outside a watched range is untracked");
    check(plat_mem_commit(base, 48 << 20), "ww: commit 48 MiB");
    check(ww_count(base, size) == 0, "ww: nothing is written after the commit");
    volatile uint32_t sink = 0;
    for (uint64_t a = base; a < base + (4 << 20); a += 4096) sink += *(volatile uint32_t *)(uintptr_t)a;
    check(ww_count(base, size) == 0 && sink == 0, "ww: reads (first touch of 4 MiB) are not writes");

    const uint64_t w[] = {base + 0x5000, base + 0x123000, base + 0x123ffc, base + (5 << 20) + 0x3000, base + (20 << 20) + 0x8000};
    for (int i = 0; i < 5; i++) *(volatile uint32_t *)(uintptr_t)w[i] = 0xabc0u + (uint32_t)i;
    int ok = reported_exactly(base, size, w, 5, &k);
    char list[300];
    int at = 0;
    for (uint64_t j = 0; j < k && j < 16 && k != UINT64_MAX; j++)
        at += snprintf(list + at, sizeof list - (size_t)at, " +%#llx", (unsigned long long)(wpg[j] - base));
    list[at] = 0;
    say("ww: %llu pages reported after 5 writes (4 host pages, one of them unbacked before):%s", (unsigned long long)k, list);
    check(ok && k <= 16, "ww: the written pages are reported, nothing outside their host pages");
    check(*(volatile uint32_t *)(uintptr_t)w[4] == 0xabc4u, "ww: a first write to an unbacked page landed");
    check(ww_count(base, size) == k, "ww: a query without reset changes nothing");
    check(plat_mem_written(base, size, wpg, 8192, 1) == k, "ww: a reset query reports the same pages");
    check(ww_count(base, size) == 0, "ww: nothing is reported after the reset");
    *(volatile uint32_t *)(uintptr_t)(w[0] + 4) = 1;
    check(reported_exactly(base, size, w, 1, &k), "ww: a write after the reset is reported again");
    ww_reset(base, size);
    const uint64_t m[] = {base + (1 << 20), base + (2 << 20), base + (3 << 20)};
    for (int i = 0; i < 3; i++) *(volatile uint32_t *)(uintptr_t)m[i] = 5;
    uint64_t one = plat_mem_written(base, size, wpg, 1, 1), first = wpg[0];
    // the 3 other pages of m[0]'s host page stay dirty (its host page is armed again)
    const uint64_t rest[] = {m[0] + 0x1000, m[1], m[2]};
    check(one == 1 && first == m[0] && reported_exactly(base, size, rest, 3, &k) && k == 11,
          "ww: max 1 reports the first page and resets only it");
    ww_reset(base, size);

    // A file read into watched memory: the kernel does not fault, ps5_mem_touch opens the pages and holds them open.
    PlatFile *f = plat_file_open("/app0/probe.bin");
    uint64_t dst = base + (6 << 20) + 0x1007;
    int64_t got = f ? plat_file_pread(f, (void *)(uintptr_t)dst, 16, 0) : -9;
    check(got == 16 && !memcmp((void *)(uintptr_t)dst, "0123456789abcdef", 16), "ww: pread into armed watched memory");
    check(reported_exactly(base, size, &dst, 1, &k), "ww: the page the kernel wrote is reported");
    plat_mem_written(base, size, wpg, 8192, 1);
    check(reported_exactly(base, size, &dst, 1, &k), "ww: it stays reported through a reset while held open for the kernel");
    got = f ? plat_file_pread(f, (void *)(uintptr_t)(dst + 0x100), 16, 0) : -9;
    check(got == 16, "ww: a second pread into the held page");
    if (f) plat_file_close(f);
    plat_sleep_ns(2200000000ull);
    ww_reset(base, size);
    check(ww_count(base, size) == 0, "ww: after the hold a reset clears it");
    *(volatile uint32_t *)(uintptr_t)dst = 9;
    check(reported_exactly(base, size, &dst, 1, &k), "ww: and a CPU write to it is caught again");
    ww_reset(base, size);

    // Decommit: the pages are not written any more; recommitted, they start clean.
    uint64_t d = base + (7 << 20);
    *(volatile uint32_t *)(uintptr_t)(d + 0x10) = 1;
    *(volatile uint32_t *)(uintptr_t)(d + 0x20000) = 1;
    check(plat_mem_decommit(d, 0x10000) && ww_count(d, 0x10000) == 0, "ww: decommit clears the written pages");
    uint64_t d2 = d + 0x20000;
    check(reported_exactly(d, 0x40000, &d2, 1, &k), "ww: a written page outside the decommit stays reported");
    check(plat_mem_commit(d, 0x10000) && ww_count(d, 0x10000) == 0, "ww: recommitted pages are not written");
    *(volatile uint32_t *)(uintptr_t)(d + 0x10) = 2;
    check(reported_exactly(d, 0x10000, &d, 1, &k), "ww: a write to a recommitted page is reported");
    ww_reset(base, size);
    plat_mem_decommit(d + 0x31000, 0x1000);   // one 4 KiB page of a host page whose neighbours stay committed
    *(volatile uint32_t *)(uintptr_t)(d + 0x30000) = 3;
    uint64_t d3 = d + 0x30000;
    check(reported_exactly(d, 0x40000, &d3, 1, &k) && k == 3, "ww: a part-decommitted host page reports its 3 committed pages");
    ww_reset(base, size);

    // A frozen-like page: read-only by protection, the fault hook thaws it, the retried write is reported.
    hook_page = base + (8 << 20);
    *(volatile uint32_t *)(uintptr_t)hook_page = 1;
    ww_reset(base, size);
    check(plat_mem_protect(hook_page, 0x4000, PLAT_PROT_READ), "ww: protect a written, reset page read-only");
    int before = hook_calls;
    *(volatile uint32_t *)(uintptr_t)(hook_page + 8) = 0x55;
    check(hook_calls == before + 1 && *(volatile uint32_t *)(uintptr_t)(hook_page + 8) == 0x55, "ww: the write goes to the fault hook once");
    check(reported_exactly(base, size, &hook_page, 1, &k), "ww: after the thaw the write is reported");
    ww_reset(base, size);

    // GPU-pinned memory: the write watch still works; the GPU bits stay on an armed page.
    uint64_t gp = base + (10 << 20);
    ps5_mem_pin((void *)(uintptr_t)gp, 0x10000);
    *(volatile uint32_t *)(uintptr_t)gp = 1;
    check(reported_exactly(base, size, &gp, 1, &k), "ww: a write to GPU-pinned memory is reported");
    ww_reset(base, size);
    void *qs = NULL, *qe = NULL;
    uint32_t prot = 0;
    int qr = sceKernelQueryMemoryProtection((void *)(uintptr_t)gp, &qs, &qe, &prot);
    say("ww: pinned armed page: query %#x prot %#x (%p..%p)", qr, prot, qs, qe);
    check(!qr && prot == (PS5_KERNEL_PROT_CPU_READ | GPU_RW), "ww: an armed pinned page is CPU read, GPU read-write");
    *(volatile uint32_t *)(uintptr_t)(gp + 0x4000) = 2;
    uint64_t gp2 = gp + 0x4000;
    check(reported_exactly(base, size, &gp2, 1, &k), "ww: and its next write is caught");
    ww_reset(base, size);

    // A writer racing reset queries: what the last query of a page reported is what the page holds at the end.
    for (int i = 0; i < RACE_PAGES; i++) race_p[i] = (volatile uint32_t *)(uintptr_t)(base + (12 << 20) + (uint64_t)i * 0x14000);
    uint32_t shadow[RACE_PAGES] = {0};
    uint64_t queries = 0, seen_pages = 0;
    PlatThread *t = plat_thread_new(race_writer, NULL, "race");
    for (int last = 0; !last;) {
        last = __atomic_load_n(&race_done, __ATOMIC_ACQUIRE);
        if (last) plat_thread_join(t);
        k = plat_mem_written(base + (12 << 20), 1 << 20, wpg, 8192, 1);
        queries++;
        for (uint64_t j = 0; j < k && k != UINT64_MAX; j++)
            for (int i = 0; i < RACE_PAGES; i++)
                if (wpg[j] == ((uint64_t)(uintptr_t)race_p[i] & ~0xfffull)) shadow[i] = *race_p[i], seen_pages++;
    }
    int same = 1;
    for (int i = 0; i < RACE_PAGES; i++) same &= shadow[i] == *race_p[i];
    say("ww: race: %llu reset queries, %llu page reports, %lld write faults so far", (unsigned long long)queries,
        (unsigned long long)seen_pages, (long long)ww_n_faults);
    check(same, "ww: no write lost to a racing reset");
    ww_reset(base, size);

    // Costs: 16 MiB committed, never touched; one write per host page (1024).
    uint64_t c = base + (24 << 20), cn = 16 << 20, t0, t1;
    int64_t f0 = ww_n_faults;
    t0 = plat_now_ns();
    for (uint64_t a = c; a < c + cn; a += 0x4000) *(volatile uint32_t *)(uintptr_t)a = 1;
    t1 = plat_now_ns();
    say("ww cost: first writes (backing + write watch), 1024 host pages: %.2f ms, %lld write faults", (t1 - t0) / 1e6,
        (long long)(ww_n_faults - f0));
    t0 = plat_now_ns();
    k = ww_count(c, cn);
    t1 = plat_now_ns();
    uint64_t tq = t1 - t0;
    t0 = plat_now_ns();
    ww_reset(c, cn);
    t1 = plat_now_ns();
    say("ww cost: query of 16 MiB with %llu written pages %.1f us; reset (re-arm 1024 host pages) %.1f us", (unsigned long long)k,
        tq / 1e3, (t1 - t0) / 1e3);
    f0 = ww_n_faults;
    t0 = plat_now_ns();
    for (uint64_t a = c; a < c + cn; a += 0x4000) *(volatile uint32_t *)(uintptr_t)a = 2;
    t1 = plat_now_ns();
    double per = (t1 - t0) / 1e3 / 1024;
    say("ww cost: armed writes, 1024 host pages: %.2f ms, %.2f us per write fault (%lld faults)", (t1 - t0) / 1e6, per,
        (long long)(ww_n_faults - f0));
    t0 = plat_now_ns();
    for (uint64_t a = c; a < c + cn; a += 0x4000) *(volatile uint32_t *)(uintptr_t)a = 3;
    t1 = plat_now_ns();
    say("ww cost: the same writes once open: %.3f ms", (t1 - t0) / 1e6);
    t0 = plat_now_ns();
    k = ww_count(base, size);
    t1 = plat_now_ns();
    say("ww cost: query of all 64 MiB (%llu written): %.1f us", (unsigned long long)k, (t1 - t0) / 1e3);
    ww_reset(c, cn);
    par_base = c;
    PlatThread *pt[4];
    t0 = plat_now_ns();
    for (int i = 0; i < 4; i++) pt[i] = plat_thread_new(par_writer, (void *)(uintptr_t)i, "wwpar");
    for (int i = 0; i < 4; i++) plat_thread_join(pt[i]);
    t1 = plat_now_ns();
    k = ww_count(c, cn);
    say("ww cost: 4 threads, 256 armed host pages each: %.2f ms (with thread start), %llu pages reported", (t1 - t0) / 1e6,
        (unsigned long long)k);
    check(k == 4096, "ww: all 4096 pages of 1024 host pages written by 4 threads are reported");
    ww_reset(c, cn);
    {   // What a fault costs: sceKernelMprotect alone (16 KiB, 64 KiB, 2 MiB; CPU only and GPU-pinned), and a signal.
        uint8_t *q = plat_mem_alloc(4 << 20);
        for (int i = 0; i < 4 << 20; i += 4096) q[i] = 1;
        const int R = PS5_KERNEL_PROT_CPU_READ, RW = R | PS5_KERNEL_PROT_CPU_WRITE;
        uint64_t sz[3] = {0x4000, 0x10000, 2 << 20};
        for (int z = 0; z < 3; z++) {
            uint64_t s0 = plat_now_ns();
            for (int i = 0; i < 500; i++) {
                sceKernelMprotect(q + (2 << 20), sz[z], R);
                sceKernelMprotect(q + (2 << 20), sz[z], RW);
            }
            say("ww cost: sceKernelMprotect of %llu KiB (CPU only): %.2f us per call", (unsigned long long)(sz[z] >> 10),
                (plat_now_ns() - s0) / 1e3 / 1000);
        }
        uint64_t s0 = plat_now_ns();
        for (int i = 0; i < 500; i++) {
            sceKernelMprotect((void *)(uintptr_t)gp, 0x4000, R | GPU_RW);
            sceKernelMprotect((void *)(uintptr_t)gp, 0x4000, RW | GPU_RW);
        }
        say("ww cost: sceKernelMprotect of 16 KiB (GPU-pinned): %.2f us per call", (plat_now_ns() - s0) / 1e3 / 1000);
        lock_back();
        apply_prot(gp, 0x10000);   // back to what the bookkeeping says
        unlock_back();
        s0 = plat_now_ns();
        for (int i = 0; i < 1000; i++) sceKernelMprotect(q, 0x4000, RW);   // a no-change call
        say("ww cost: sceKernelMprotect that changes nothing: %.2f us per call", (plat_now_ns() - s0) / 1e3 / 1000);
    }
    {   // Kernel entry costs: are all system calls this slow, or only protection changes?
        uint64_t s0 = plat_now_ns();
        for (int i = 0; i < 1000; i++) (void)getpid();
        say("ww cost: getpid: %.2f us per call", (plat_now_ns() - s0) / 1e3 / 1000);
        s0 = plat_now_ns();
        for (int i = 0; i < 1000; i++) sched_yield();
        say("ww cost: sched_yield: %.2f us per call", (plat_now_ns() - s0) / 1e3 / 1000);
        struct timespec ts;
        s0 = plat_now_ns();
        for (int i = 0; i < 1000; i++) clock_gettime(CLOCK_MONOTONIC, &ts);
        say("ww cost: clock_gettime: %.3f us per call", (plat_now_ns() - s0) / 1e3 / 1000);
        uint8_t *an = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (an != MAP_FAILED) {
            an[0] = 1;
            s0 = plat_now_ns();
            for (int i = 0; i < 500; i++) {
                mprotect(an, 0x4000, PROT_READ);
                mprotect(an, 0x4000, PROT_READ | PROT_WRITE);
            }
            say("ww cost: mprotect of 16 KiB of flexible (anonymous) memory: %.2f us per call", (plat_now_ns() - s0) / 1e3 / 1000);
            munmap(an, 1 << 20);
        }
        uint8_t *q = plat_mem_alloc(1 << 20);
        q[0] = 1;
        s0 = plat_now_ns();
        for (int i = 0; i < 500; i++) {
            mprotect(q, 0x4000, PROT_READ);
            mprotect(q, 0x4000, PROT_READ | PROT_WRITE);
        }
        say("ww cost: libc mprotect of 16 KiB of direct memory: %.2f us per call", (plat_now_ns() - s0) / 1e3 / 1000);
    }
    {   // A signal round trip: a fault on a read-only page of untracked memory that a watch hook opens again.
        uint8_t *q = plat_mem_alloc(1 << 20);
        q[0] = 1;
        sig_page = (uint64_t)(uintptr_t)q;
        plat_mem_watch_hook(sig_hook);
        uint64_t mp = 0;
        for (int i = 0; i < 500; i++) {
            sceKernelMprotect(q, 0x4000, PS5_KERNEL_PROT_CPU_READ);
            uint64_t m0 = plat_now_ns();
            q[8] = (uint8_t)i;
            mp += plat_now_ns() - m0;
        }
        plat_mem_watch_hook(NULL);
        say("ww cost: a write fault opened by a hook (2 signals, 1 mprotect; untracked page): %.2f us per write, %d hook calls",
            mp / 1e3 / 500, sig_calls);
    }
    // A first-write sweep at 4 KiB steps, all host pages armed: one fault per host page, not per 4 KiB page.
    f0 = ww_n_faults;
    for (uint64_t a = c; a < c + cn; a += 0x1000) *(volatile uint32_t *)(uintptr_t)a = 4;
    check(ww_n_faults - f0 == 1024, "ww: 4096 page writes cost 1024 faults");
    ww_reset(base, size);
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
__attribute__((unused)) static void map_limits(void) {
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
__attribute__((unused)) static void zero_views(void) {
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

// Does a thread blocked in the kernel's futex (_umtx_op WAIT_UINT_PRIVATE, via plat_mutex) cost CPU? Eight threads
// wait on a word nobody changes for 5 s; the process's CPU time and each thread's own CPU clock say.
static volatile uint32_t blk_word;
static volatile uint64_t blk_cpu[8];
static void blk_main(void *arg) {
    int i = (int)(intptr_t)arg;
    extern int _umtx_op(void *, int, unsigned long, void *, void *);
    struct { struct timespec t; uint32_t f, c; } to = {{5, 0}, 0, CLOCK_MONOTONIC};
    uint64_t c0 = plat_self_cpu_ns();
    _umtx_op((void *)&blk_word, 15, 0, (void *)(uintptr_t)sizeof to, &to);
    blk_cpu[i] = plat_self_cpu_ns() - c0;
}
static void blocked_cost(void) {
    uint64_t p0 = plat_process_cpu_ns(), w0 = plat_now_ns();
    PlatThread *t[8];
    for (int i = 0; i < 8; i++) t[i] = plat_thread_new(blk_main, (void *)(intptr_t)i, "blk");
    for (int i = 0; i < 8; i++) plat_thread_join(t[i]);
    say("blocked cost: 8 threads in _umtx_op wait %.2f s wall: process CPU %.2f s; thread CPU clocks %.3f %.3f %.3f %.3f s",
        (plat_now_ns() - w0) / 1e9, (plat_process_cpu_ns() - p0) / 1e9, blk_cpu[0] / 1e9, blk_cpu[1] / 1e9, blk_cpu[2] / 1e9,
        blk_cpu[3] / 1e9);
}

int main(void) {
    blocked_cost();
    dirs();
    say("start: direct memory %lld MiB", (long long)(sceKernelGetDirectMemorySize() >> 20));
    memory();
    write_watch();
    threads();
    say("%d failures", failures);
    plat_exit(failures != 0);
}
