// Host test of mkwr/runtime/platform/ps5_mem.c (ours, D-077): the PS5 file built for the Mac over a model of the
// console's memory calls (ps5_hosttest.h, below), hammered by threads while the reclaimer packs idle and cold memory
// into the packed store (MKW_PS5_CRAM) and the threads fault it back in. Every 4 KiB page's content is known (a
// version per page, its owner thread the only writer), so any loss, stale read or wrong unpacking shows as a mismatch.
//   tests/ps5_mem/run.sh [plain|asan|tsan] [seconds] [small]   ("small": a 4 MiB store, so it runs full)
// What runs at once:
//   workers   each owns the units u % WORKERS == i: reads and checks pages, writes them (a write to a packed or
//             write-protected unit: the fault pages it in and opens it), kernel writes into them (pread: EFAULT, then
//             ps5_mem_touch and again, as ps5_fs.c does), kernel reads from them (pwrite), decommits a unit or a page
//             and commits it again (zeroes). Most of the work goes to a small hot set that moves, so the rest idles.
//   readers   read and check the read-only textures (TEXA), so several threads fault the same packed unit at once.
//   textures  the texture cache's calls over 1 MiB textures (cold_check, cold_begin, the check, cold_commit), and
//             rewrites of the TEXB textures.
//   reclaimer reclaim_pass() every 20 ms (a forced one now and then), with the module's own reclaim thread beside it,
//             and an invariant check of the maps and the store under back_lock.
//   main      pins the PIN range for the GPU (ps5_mem_pin) after 2 s: never packed again from then on.
#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define HT_ASAN 1
#endif
#if __has_feature(thread_sanitizer)
#define HT_TSAN 1
#endif
#endif
// Where the Mac lets fixed ranges be placed (below 448 GiB nothing; ASan's shadow up to ~16.5 TiB; TSan's app ranges).
#ifdef HT_ASAN
#define PS_LIMIT (1ull << 45)
#define GUEST_BASE 0x180000000000ull
#else
#define PS_LIMIT (1ull << 40)
#define GUEST_BASE 0x9000000000ull
#endif

#include "ps5_mem.c"

#include <mach/mach_vm.h>
#include <stdatomic.h>

// ---- the model of the console's memory calls
#define POOL (512ull << 20)
#define POISON 0xdb   // released direct memory
#define JUNK 0xa5     // fresh direct memory: never what the guest sees (it is cleared first)
static int pool_fd = -1;
static uint8_t *pool_view;
static uint8_t pool_used[POOL / UNIT];
static volatile int pool_spin;
static volatile int64_t model_errors;
static int log_fd = 2;
static volatile int64_t log_bad_unpack, log_lines;

static void spin_lock(volatile int *l) {
    while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) sched_yield();
}
static void spin_unlock(volatile int *l) { __atomic_store_n(l, 0, __ATOMIC_RELEASE); }

static void say(const char *s) { (void)!write(log_fd, s, strlen(s)); }
static void model_error(const char *what, uint64_t a, uint64_t b) {
    char line[200];
    snprintf(line, sizeof line, "MODEL ERROR: %s %#llx %#llx\n", what, (unsigned long long)a, (unsigned long long)b);
    say(line);
    if (log_fd != 2) (void)!write(2, line, strlen(line));
    __atomic_add_fetch(&model_errors, 1, __ATOMIC_RELAXED);
}

static int host_prot_of(int p) {
    return (p & PS5_KERNEL_PROT_CPU_READ ? PROT_READ : 0) | (p & PS5_KERNEL_PROT_CPU_WRITE ? PROT_READ | PROT_WRITE : 0);
}

int32_t sceKernelAllocateDirectMemory(int64_t from, int64_t to, size_t len, size_t align, int type, int64_t *phys) {
    (void)type;
    if (!len || len % UNIT || align % UNIT) { model_error("allocate: bad size", len, align); return -1; }
    uint64_t n = len / UNIT, al = align ? align / UNIT : 1, lo = (uint64_t)from / UNIT, hi = (uint64_t)to / UNIT;
    if (hi > POOL / UNIT) hi = POOL / UNIT;
    lo = (lo + al - 1) / al * al;
    spin_lock(&pool_spin);
    for (uint64_t s = lo; s + n <= hi; s += al) {
        uint64_t k = 0;
        while (k < n && !pool_used[s + k]) k++;
        if (k < n) continue;
        memset(pool_used + s, 1, n);
        spin_unlock(&pool_spin);
        memset(pool_view + s * UNIT, JUNK, len);
        *phys = (int64_t)(s * UNIT);
        return 0;
    }
    spin_unlock(&pool_spin);
    return -1;
}

int32_t sceKernelReleaseDirectMemory(int64_t start, size_t len) {
    if (start < 0 || start % UNIT || len % UNIT || (uint64_t)start + len > POOL) { model_error("release: bad range", start, len); return -1; }
    memset(pool_view + start, POISON, len);   // a stale mapping now reads poison
    spin_lock(&pool_spin);
    for (uint64_t u = (uint64_t)start / UNIT; u < ((uint64_t)start + len) / UNIT; u++) {
        if (!pool_used[u]) model_error("release of free direct memory", u * UNIT, 0);
        pool_used[u] = 0;
    }
    spin_unlock(&pool_spin);
    return 0;
}

int32_t sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, int64_t phys, size_t align) {
    (void)align;
    if (phys < 0 || (uint64_t)phys + len > POOL) { model_error("map: bad range", phys, len); return -1; }
    for (uint64_t u = (uint64_t)phys / UNIT; u < ((uint64_t)phys + len) / UNIT; u++)
        if (!__atomic_load_n(&pool_used[u], __ATOMIC_RELAXED)) { model_error("map of free direct memory", u * UNIT, (uint64_t)(uintptr_t)*addr); return -1; }
    void *p = mmap(*addr, len, host_prot_of(prot), MAP_SHARED | ((flags & PS5_KERNEL_MAP_FIXED) ? MAP_FIXED : 0), pool_fd, phys);
    if (p == MAP_FAILED) return -1;
    *addr = p;
    return 0;
}

int64_t sceKernelGetDirectMemorySize(void) { return (int64_t)POOL; }

int32_t sceKernelAvailableDirectMemorySize(int64_t from, int64_t to, size_t align, int64_t *at, size_t *avail) {
    (void)align;
    uint64_t lo = (uint64_t)from / UNIT, hi = (uint64_t)to / UNIT, best = 0, best_at = 0;
    if (hi > POOL / UNIT) hi = POOL / UNIT;
    spin_lock(&pool_spin);
    for (uint64_t s = lo; s < hi;) {
        if (pool_used[s]) { s++; continue; }
        uint64_t e = s;
        while (e < hi && !pool_used[e]) e++;
        if (e - s > best) best = e - s, best_at = s;
        s = e;
    }
    spin_unlock(&pool_spin);
    *at = (int64_t)(best_at * UNIT), *avail = best * UNIT;
    return 0;
}

int32_t sceKernelMprotect(const void *addr, size_t len, int prot) {
    return mprotect((void *)(uintptr_t)addr, len, host_prot_of(prot)) ? -1 : 0;
}

// A hint is taken exactly when it is free (mach_vm_allocate refuses an occupied range instead of replacing it), else
// the range goes anywhere, as the console's search does.
int32_t sceKernelReserveVirtualRange(void **addr, size_t len, int flags, size_t align) {
    (void)align;
    if (flags & PS5_KERNEL_MAP_FIXED) {
        void *p = mmap(*addr, len, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
        return p == *addr ? 0 : -1;
    }
    if (*addr) {
        mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)*addr;
        if (mach_vm_allocate(mach_task_self(), &a, len, VM_FLAGS_FIXED) == KERN_SUCCESS) {
            mprotect((void *)(uintptr_t)a, len, PROT_NONE);
            return 0;
        }
    }
    void *p = mmap(NULL, len, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) return -1;
    *addr = p;
    return 0;
}

int32_t sceKernelMunmap(void *addr, size_t len) { return munmap(addr, len) ? -1 : 0; }
int32_t sceKernelQueryMemoryProtection(void *addr, void **start, void **end, uint32_t *prot) {
    (void)addr, (void)start, (void)end, (void)prot;
    return -1;
}
int32_t sceKernelAvailableFlexibleMemorySize(size_t *avail) { *avail = 400u << 20; return 0; }
void ps5_heap_stats(struct ps5_heap_stats *s) { memset(s, 0, sizeof *s); }
uint64_t radv_ps5_allocated_bytes;

// ---- the rest of the platform layer ps5_mem.c calls
_Thread_local volatile int ps5_in_futex;
void ps5_log(const char *line) {
    if (strstr(line, "did not unpack") || strstr(line, "failed (") || strstr(line, "out of direct memory") ||
        strstr(line, "holds the backing lock"))
        __atomic_add_fetch(&log_bad_unpack, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&log_lines, 1, __ATOMIC_RELAXED);
    char buf[700];
    snprintf(buf, sizeof buf, "%s\n", line);
    say(buf);
}
uint64_t plat_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
void plat_sleep_ns(uint64_t ns) {
    struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
}
void plat_sleep_ms(uint32_t ms) { plat_sleep_ns((uint64_t)ms * 1000000ull); }
void plat_mutex_lock(PlatMutex *m) { spin_lock((volatile int *)(void *)&m->p); }
void plat_mutex_unlock(PlatMutex *m) { spin_unlock((volatile int *)(void *)&m->p); }
int plat_exe_path(char *out, size_t n) { (void)out, (void)n; return 0; }
void plat_thread_priority(int prio) { (void)prio; }
_Noreturn void plat_exit(int code) { _exit(code); }

void alt_stack(void) {
#if defined(HT_ASAN) || defined(HT_TSAN)
    const size_t sz = 1u << 20;
#else
    const size_t sz = 64u << 10;   // the console's (ps5.c ALT_STACK): the fault handler unpacks on it
#endif
    stack_t cur;
    if (!sigaltstack(NULL, &cur) && !(cur.ss_flags & SS_DISABLE)) return;
    stack_t ss = {.ss_sp = malloc(sz), .ss_size = sz};
    if (ss.ss_sp) sigaltstack(&ss, NULL);
}

typedef struct { PlatThreadFn fn; void *arg; } Start;
static void *thread_main(void *p) {
    Start s = *(Start *)p;
    free(p);
    alt_stack();
    s.fn(s.arg);
    return NULL;
}
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    (void)name, (void)stack;
    Start *s = malloc(sizeof *s);
    *s = (Start){fn, arg};
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int ok = !pthread_create(&t, &at, thread_main, s);
    pthread_attr_destroy(&at);
    return ok;
}

// ---- the guest's memory and what each page holds
#define GUEST_UNITS 3072u               // 192 MiB
#define PAGES_PER_UNIT (UNIT / PG)
#define GUEST_PAGES (GUEST_UNITS * PAGES_PER_UNIT)
#define TEX_UNITS 256u                   // [0, 256): textures, 16 units each; TEXA the first half (never written)
#define TEXA_UNITS 128u
#define TEX_SIZE (16u * UNIT)
#define PIN_LO 256u                      // [256, 320): pinned for the GPU after 2 s
#define PIN_HI 320u
#define OWN_LO 256u                      // [256, GUEST_UNITS): the workers'
#define WORKERS 4
#define ZERO_LO 2560u                    // [2560, GUEST_UNITS): never written at the start, so the zero passes give back
                                         // runs of them (D-090) while the workers read and write them
static uint32_t ver[GUEST_PAGES];        // the page's version: its owner's only (0: zeroes)
static volatile int stop, pinned_done, running;
static volatile int64_t verify_errors, kernel_fail, ops_done[WORKERS + 4], efault_retries, decommits, tex_nostamp;
static volatile int64_t invariant_errors, invariant_checks;
static volatile uint64_t op_max_ns;      // the longest single operation of a worker or a reader (a stall)
static void op_time(uint64_t t0) {
    uint64_t dt = plat_now_ns() - t0, o = __atomic_load_n(&op_max_ns, __ATOMIC_RELAXED);
    while (dt > o && !__atomic_compare_exchange_n(&op_max_ns, &o, dt, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static uint64_t ua(uint32_t u) { return GUEST_BASE + (uint64_t)u * UNIT; }
static uint64_t pa(uint32_t p) { return GUEST_BASE + (uint64_t)p * PG; }
static uint32_t mix32(uint64_t x) {
    x ^= x >> 33, x *= 0xff51afd7ed558ccdull, x ^= x >> 33, x *= 0xc4ceb9fe1a85ec53ull, x ^= x >> 33;
    return (uint32_t)x;
}
static int kind_of(uint32_t unit) { return (int)(mix32(unit * 7919u + 13) & 3); }

// A page's content: kind 0 sparse (packs to nearly nothing), 1 text-like, 2 random (does not pack), 3 half random.
static void gen(uint8_t *d, uint32_t page, uint32_t v) {
    if (!v) { memset(d, 0, PG); return; }
    int kind = kind_of(page / PAGES_PER_UNIT);
    uint64_t s = ((uint64_t)page * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)v * 0xD1B54A32D192ED03ull) ^ 1;
    switch (kind) {
    case 0:
        memset(d, 0, PG);
        memcpy(d, &page, 4), memcpy(d + 4, &v, 4), memcpy(d + 2048, &s, 8);
        break;
    case 1:
        for (int i = 0; i < (int)PG; i += 32) snprintf((char *)d + i, 32, "page %08x ver %08x line %04x..", page, v, i);
        break;
    default:
        for (int i = 0; i < (int)PG; i += 8) {
            s ^= s << 13, s ^= s >> 7, s ^= s << 17;
            memcpy(d + i, &s, 8);
        }
        if (kind == 3) memset(d + PG / 2, 0, PG / 2);
        break;
    }
}

static void mismatch(const char *who, uint32_t page, uint32_t v, const uint8_t *got, const uint8_t *want) {
    int64_t n = __atomic_add_fetch(&verify_errors, 1, __ATOMIC_RELAXED);
    if (n > 12) return;
    int off = 0;
    while (off < (int)PG && got[off] == want[off]) off++;
    GibMap *g = gm(pa(page));
    uint64_t a = pa(page);
    char line[300];
    snprintf(line, sizeof line, "VERIFY ERROR (%s): page %u (unit %u, kind %d) ver %u: byte %d is %#x, wants %#x; unit "
             "backed %d swapped %d ro %d cold %d pinned %d mine %d\n", who, page, (unsigned)(page / PAGES_PER_UNIT),
             kind_of((uint32_t)(page / PAGES_PER_UNIT)), v, off, got[off], want[off], unit_bit(g->backed, a), unit_bit(g->swapped, a),
             unit_bit(g->ro, a), unit_bit(g->cold, a), unit_bit(g->pinned, a), unit_bit(g->mine, a));
    say(line);
    (void)!write(2, line, strlen(line));
}

static int check_page(const char *who, uint32_t page, uint32_t v) {
    uint8_t want[PG], got[PG];
    gen(want, page, v);
    memcpy(got, (const void *)(uintptr_t)pa(page), PG);   // faults it in when it is packed
    if (!memcmp(got, want, PG)) return 1;
    mismatch(who, page, v, got, want);
    return 0;
}

static uint64_t rnd(uint64_t *s) { *s ^= *s << 13, *s ^= *s >> 7, *s ^= *s << 17; return *s; }

// ps5_fs.c's way with a guest buffer: the call, and on EFAULT the memory touched and the call again (at most 4 times).
static ssize_t kernel_pread(int fd, void *p, size_t n, off_t off) {
    ssize_t k;
    int ef = 0;
    while ((k = pread(fd, p, n, off)) < 0 && (errno == EINTR || (errno == EFAULT && ef++ < 4))) {
        if (errno == EFAULT) ps5_mem_touch(p, n), __atomic_add_fetch(&efault_retries, 1, __ATOMIC_RELAXED);
    }
    return k;
}
static ssize_t kernel_pwrite(int fd, const void *p, size_t n, off_t off) {
    ssize_t k;
    int ef = 0;
    while ((k = pwrite(fd, p, n, off)) < 0 && (errno == EINTR || (errno == EFAULT && ef++ < 4))) {
        if (errno == EFAULT) ps5_mem_touch(p, n), __atomic_add_fetch(&efault_retries, 1, __ATOMIC_RELAXED);
    }
    return k;
}

static char tmp_dir[600];

static void worker(void *arg) {
    int id = (int)(uintptr_t)arg;
    uint64_t s = 0x1234567ull * (uint64_t)(id + 1);
    char path[700];
    snprintf(path, sizeof path, "%s/kio.%d", tmp_dir, id);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    unlink(path);
    uint32_t mine_n = 0, mine[GUEST_UNITS];
    for (uint32_t u = OWN_LO; u < GUEST_UNITS; u++)
        if (u % WORKERS == (uint32_t)id) mine[mine_n++] = u;
    uint32_t hot[64], hot_n = mine_n / 20 < 64 ? mine_n / 20 : 64;
    uint64_t hot_at = 0;
    uint8_t buf[PG], back_buf[PG];
    __atomic_add_fetch(&running, 1, __ATOMIC_RELAXED);
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        uint64_t t = plat_now_ns();
        if (t - hot_at > 1500000000ull) {   // the hot set moves: what it leaves idles, what it reaches comes back
            for (uint32_t i = 0; i < hot_n; i++) hot[i] = mine[rnd(&s) % mine_n];
            hot_at = t;
        }
        uint32_t u = rnd(&s) % 100 < 85 ? hot[rnd(&s) % hot_n] : mine[rnd(&s) % mine_n];
        uint32_t page = u * PAGES_PER_UNIT + (uint32_t)(rnd(&s) % PAGES_PER_UNIT);
        int pinned = u >= PIN_LO && u < PIN_HI;
        uint32_t op = (uint32_t)(rnd(&s) % 1000);
        uint64_t op_t0 = plat_now_ns();
        if (op < 550) {
            check_page("read", page, ver[page]);
        } else if (op < 800) {   // a write: faults in and opens what is packed or write-protected
            uint32_t v = ver[page] + 1 ? ver[page] + 1 : 1;
            gen(buf, page, v);
            memcpy((void *)(uintptr_t)pa(page), buf, PG);
            ver[page] = v;
        } else if (op < 880) {   // the kernel writes into the page
            uint32_t v = ver[page] + 1 ? ver[page] + 1 : 1;
            gen(buf, page, v);
            if (pwrite(fd, buf, PG, 0) != (ssize_t)PG || kernel_pread(fd, (void *)(uintptr_t)pa(page), PG, 0) != (ssize_t)PG) {
                __atomic_add_fetch(&kernel_fail, 1, __ATOMIC_RELAXED);
                say("KERNEL WRITE FAILED\n");
                // the page may hold part of it: what it holds now is unknown, so it is written again by the CPU
                memcpy((void *)(uintptr_t)pa(page), buf, PG);
            }
            ver[page] = v;
        } else if (op < 960) {   // the kernel reads the page
            gen(buf, page, ver[page]);
            if (kernel_pwrite(fd, (const void *)(uintptr_t)pa(page), PG, PG) != (ssize_t)PG ||
                pread(fd, back_buf, PG, PG) != (ssize_t)PG) {
                __atomic_add_fetch(&kernel_fail, 1, __ATOMIC_RELAXED);
                say("KERNEL READ FAILED\n");
            } else if (memcmp(back_buf, buf, PG)) {
                mismatch("kernel read", page, ver[page], back_buf, buf);
            }
        } else if (op < 980 && !pinned) {   // the unit decommitted and committed again: zeroes
            plat_mem_decommit(ua(u), UNIT);
            plat_mem_commit(ua(u), UNIT);
            for (uint32_t p = u * PAGES_PER_UNIT; p < (u + 1) * PAGES_PER_UNIT; p++) ver[p] = 0;
            __atomic_add_fetch(&decommits, 1, __ATOMIC_RELAXED);
        } else if (!pinned) {   // one page of it: the unit's ends are paged in and kept (decommit's end-unit path)
            plat_mem_decommit(pa(page), PG);
            plat_mem_commit(pa(page), PG);
            ver[page] = 0;
            __atomic_add_fetch(&decommits, 1, __ATOMIC_RELAXED);
        }
        op_time(op_t0);
        __atomic_add_fetch(&ops_done[id], 1, __ATOMIC_RELAXED);
    }
    close(fd);
    __atomic_sub_fetch(&running, 1, __ATOMIC_RELEASE);
}

static void reader(void *arg) {
    int id = (int)(uintptr_t)arg;
    uint64_t s = 0xabcdefull + (uint64_t)id;
    __atomic_add_fetch(&running, 1, __ATOMIC_RELAXED);
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        uint32_t page = (uint32_t)(rnd(&s) % (TEXA_UNITS * PAGES_PER_UNIT));
        uint64_t op_t0 = plat_now_ns();
        check_page("texture read", page, 1);
        op_time(op_t0);
        __atomic_add_fetch(&ops_done[WORKERS + id], 1, __ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&running, 1, __ATOMIC_RELEASE);
}

static void textures(void *arg) {
    (void)arg;
    uint64_t s = 0x777ull;
    uint32_t stamp[TEX_UNITS / 16] = {0};
    uint8_t buf[PG];
    __atomic_add_fetch(&running, 1, __ATOMIC_RELAXED);
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        for (uint32_t t = 0; t < TEX_UNITS / 16; t++) {
            const void *p = (const void *)(uintptr_t)ua(t * 16);
            if (t >= TEXA_UNITS / 16 && rnd(&s) % 40 == 0) {   // TEXB: rewritten now and then
                for (uint32_t q = t * 16 * PAGES_PER_UNIT; q < (t + 1) * 16 * PAGES_PER_UNIT; q++) {
                    uint32_t v = ver[q] + 1 ? ver[q] + 1 : 1;
                    gen(buf, q, v);
                    memcpy((void *)(uintptr_t)pa(q), buf, PG);
                    ver[q] = v;
                }
            }
            if (ps5_mem_cold_check(p, TEX_SIZE, stamp[t])) continue;   // unchanged since its commit
            ps5_mem_cold_begin(p, TEX_SIZE);
            for (uint32_t q = t * 16 * PAGES_PER_UNIT; q < (t + 1) * 16 * PAGES_PER_UNIT; q++)   // the cache's hash
                check_page("texture hash", q, ver[q]);
            stamp[t] = ps5_mem_cold_commit(p, TEX_SIZE);
            if (!stamp[t]) __atomic_add_fetch(&tex_nostamp, 1, __ATOMIC_RELAXED);
        }
        __atomic_add_fetch(&ops_done[WORKERS + 2], 1, __ATOMIC_RELAXED);
        plat_sleep_ms(5);
    }
    __atomic_sub_fetch(&running, 1, __ATOMIC_RELEASE);
}

// The maps and the store agree, under back_lock: no unit both backed and packed, each packed unit's slots inside a
// backed chunk, marked in use and nobody else's, the counts as the maps say; pinned units backed and never packed.
static uint16_t inv_bits[1u << 17];
static void invariants(void) {
    static int said;
    lock_back();
    memset(inv_bits, 0, sizeof(uint16_t) * cram_chunks);
    int64_t swapped = 0, bad = 0;
    uint64_t slots = 0, bytes = 0;
    for (uint32_t u = 0; u < GUEST_UNITS; u++) {
        uint64_t a = ua(u);
        GibMap *g = gm(a);
        int b = unit_bit(g->backed, a), sw = unit_bit(g->swapped, a);
        if (b && sw) bad++, said < 8 && (say("INVARIANT: a unit both backed and packed\n"), said++);
        if (unit_bit(g->nopack, a) && !unit_bit(g->cold, a)) bad++, said < 8 && (say("INVARIANT: nopack but not cold\n"), said++);
        if (pinned_done && u >= PIN_LO && u < PIN_HI && (sw || !b))
            bad++, said < 8 && (say("INVARIANT: a pinned unit packed or not backed\n"), said++);
        if (!sw) continue;
        swapped++;
        uint32_t slot = *unit_phys(a), c = slot / CRAM_CHUNK_SLOTS, q = slot % CRAM_CHUNK_SLOTS;
        if (c >= cram_chunks || cram_phys[c] == CRAM_NOPHYS) { bad++, said < 8 && (say("INVARIANT: slot in no chunk\n"), said++); continue; }
        const CramHdr *h = (const CramHdr *)(cram_base + (uint64_t)slot * CRAM_SLOT);
        uint32_t k = cram_slots_of(h->csize);
        uint16_t m = (uint16_t)(((1u << k) - 1) << q);
        if (!k || k > CRAM_MAX_SLOTS || q + k > CRAM_CHUNK_SLOTS || (cram_bits[c] & m) != m || (inv_bits[c] & m)) {
            bad++, said < 8 && (say("INVARIANT: a packed unit's slots are not its own\n"), said++);
            continue;
        }
        inv_bits[c] |= m, slots += k, bytes += h->csize + sizeof *h;
    }
    uint64_t bits = 0;
    uint32_t backed_chunks = 0, empty_chunks = 0;
    for (uint32_t c = 0; c < cram_chunks; c++) {
        if (cram_phys[c] == CRAM_NOPHYS) {
            if (cram_bits[c] && cram_bits[c] != 0) bad++, said < 8 && (say("INVARIANT: slots in use in an unbacked chunk\n"), said++);
            if (c < cram_hole) bad++, said < 8 && (say("INVARIANT: an unbacked chunk below cram_hole\n"), said++);
            continue;
        }
        if (c >= cram_hi) bad++, said < 8 && (say("INVARIANT: a backed chunk above cram_hi\n"), said++);
        backed_chunks++, empty_chunks += !cram_bits[c];
        bits += (uint64_t)__builtin_popcount(cram_bits[c]);
    }
    if (backed_chunks != cram_backed || empty_chunks != cram_empty || empty_chunks > CRAM_SPARE + 1)
        bad++, said < 8 && (say("INVARIANT: the store's chunk counts\n"), said++);
    if (swapped != __atomic_load_n(&swapped_units, __ATOMIC_RELAXED) || (uint64_t)swapped != cram_units ||
        slots != cram_slots || bits != cram_slots || bytes != cram_bytes) {
        bad++;
        if (said++ < 8) {
            char line[300];
            snprintf(line, sizeof line, "INVARIANT: counts: packed %lld (count %lld, store %llu), slots %llu (store %llu, bits %llu), "
                     "bytes %llu (store %llu)\n", (long long)swapped, (long long)swapped_units, (unsigned long long)cram_units,
                     (unsigned long long)slots, (unsigned long long)cram_slots, (unsigned long long)bits,
                     (unsigned long long)bytes, (unsigned long long)cram_bytes);
            say(line);
        }
    }
    unlock_back();
    if (bad) __atomic_add_fetch(&invariant_errors, bad, __ATOMIC_RELAXED);
    __atomic_add_fetch(&invariant_checks, 1, __ATOMIC_RELAXED);
}

static void reclaimer(void *arg) {
    (void)arg;
    uint64_t n = 0;
    __atomic_add_fetch(&running, 1, __ATOMIC_RELAXED);
    while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
        reclaim_pass(++n % 25 == 0);   // a forced pass (an allocation failed) now and then
        if (n % 10 == 5) {   // a packing-ahead step (D-090), as the module's thread makes every 2 s
            in_pass = 1;
            steady_step(2000000000ull);
            in_pass = 0;
        }
        swap_log();
        invariants();
        plat_sleep_ms(20);
        __atomic_add_fetch(&ops_done[WORKERS + 3], 1, __ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&running, 1, __ATOMIC_RELEASE);
}

static volatile int watch_faults;
static uint64_t watch_block;
// The access in a leaf of its own: the handler reads the word at the stack pointer (the caller's return address),
// which in main would be one of ASan's red zones.
static __attribute__((noinline)) uint8_t watch_read(uint64_t a) { return *(volatile uint8_t *)(uintptr_t)a; }
static int watch_hook(uint64_t a) {   // the fault hook of the access-watch check (memory.c's thaw_fault on the console)
    if (!watch_block || a < watch_block || a >= watch_block + HPG) return 0;
    __atomic_add_fetch(&watch_faults, 1, __ATOMIC_RELAXED);
    return plat_mem_protect(watch_block, HPG, PLAT_PROT_RW);
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "plain";
    int seconds = argc > 2 ? atoi(argv[2]) : 20;
    int small = argc > 3 && !strcmp(argv[3], "small");
    const char *td = getenv("TMPDIR");
    snprintf(tmp_dir, sizeof tmp_dir, "%s", td && *td ? td : "/tmp");
    char path[700];
    snprintf(path, sizeof path, "%s/ps5_mem_test.%s.log", tmp_dir, mode);
    log_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (log_fd < 0) log_fd = 2;
    snprintf(path, sizeof path, "%s/ps5_mem_pool.%d", tmp_dir, (int)getpid());
    pool_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    unlink(path);
    if (pool_fd < 0 || ftruncate(pool_fd, (off_t)POOL)) { perror("pool"); return 2; }
    pool_view = mmap(NULL, POOL, PROT_READ | PROT_WRITE, MAP_SHARED, pool_fd, 0);
    if (pool_view == MAP_FAILED) { perror("pool view"); return 2; }
    memset(pool_view, JUNK, POOL);

    setenv("MKW_PS5_CRAM", "1", 1);
    setenv("MKW_PS5_CRAM_MIB", "64", 1);
    setenv("MKW_PS5_CRAM_IDLE_S", "20", 1);        // 2 ticks
    setenv("MKW_PS5_CRAM_TICK_MS", "100", 1);
    setenv("MKW_PS5_SWAP_BELOW_MIB", "100000", 1);  // always short: packing every pass
    setenv("MKW_PS5_SWAP_PASS_MIB", "16", 1);
    setenv("MKW_PS5_ZERO_RECLAIM", "1", 1);         // the module's own reclaim thread too, every second
    setenv("MKW_PS5_MEM_LINE", "2", 1);
    setenv("MKW_PS5_CRAM_HIGH_MIB", "0", 1);        // D-090: no packing ahead in the first passes (set after them)
    setenv("MKW_PS5_CRAM_RATE_MIB", "64", 1);
    setenv("MKW_PS5_PASS_SLICE_US", "500", 1);      // paced passes, small slices
    setenv("MKW_PS5_ZERO_RUN", "8", 1);
    alt_stack();
    ps5_mem_init();
    if (!plat_mem_reserve(GUEST_BASE, (uint64_t)GUEST_UNITS * UNIT, 0) || !plat_mem_commit(GUEST_BASE, (uint64_t)GUEST_UNITS * UNIT)) {
        fprintf(stderr, "the guest range could not be reserved at %#llx\n", GUEST_BASE);
        return 2;
    }
    uint8_t buf[PG];
    for (uint32_t p = 0; p < ZERO_LO * PAGES_PER_UNIT; p++) {   // everything written once (version 1) but the zero units
        ver[p] = 1;
        gen(buf, p, 1);
        memcpy((void *)(uintptr_t)pa(p), buf, PG);
    }
    // D-093: an access watch (MKW_EARLY_READ on the PS5): a whole host page made inaccessible faults on a read, the
    // fault reaches the hook, which gives the access back; one 4 KiB page of four alone is not watched.
    {
        if (plat_mem_watch_page() != HPG) { fprintf(stderr, "watch page %llu\n", (unsigned long long)plat_mem_watch_page()); return 2; }
        uint64_t b = pa(0);
        plat_mem_fault_hook(watch_hook);
        int ok = plat_mem_protect(b, PG, PLAT_PROT_NONE);
        uint8_t v = watch_read(b);   // the host page is still readable: no fault
        ok &= __atomic_load_n(&watch_faults, __ATOMIC_RELAXED) == 0 && plat_mem_protect(b, PG, PLAT_PROT_RW);
        ok &= plat_mem_protect(b, HPG, PLAT_PROT_NONE);
        watch_block = b;
        uint8_t w = watch_read(b + 2 * PG + 5);   // faults; the hook opens the block
        gen(buf, 0, 1);
        uint8_t want0 = buf[0];
        gen(buf, 2, 1);
        ok &= __atomic_load_n(&watch_faults, __ATOMIC_RELAXED) == 1 && v == want0 && w == buf[5];
        plat_mem_fault_hook(NULL);
        if (!ok) { fprintf(stderr, "access watch: FAIL (faults %d)\n", (int)watch_faults); return 1; }
        fprintf(stderr, "access watch: a 16 KiB block faulted once and was opened by the hook\n");
    }
    // First the passes only follow (MKW_PS5_ZERO_RECLAIM_MIB between the free memory and half of it): no packing.
    int64_t st = 0;
    size_t avail = 0;
    sceKernelAvailableDirectMemorySize(0, dmem_end, UNIT, &st, &avail);
    reclaim_below_mib = (avail >> 20) * 2 / 3;
    ps5_mem_reclaim_start();
    uint64_t below_keep = swap_below_mib;
    swap_below_mib = 0;   // D-090: packing what is missing is gated on the free memory alone now: none in the first passes
    if (!__atomic_load_n(&cram_on, __ATOMIC_RELAXED)) { fprintf(stderr, "cram did not start (see the log)\n"); return 2; }
    if (small) cram_chunks = 64;   // a 4 MiB store: it runs full
    for (int i = 0; i < 4; i++) reclaim_pass(0);
    while (__atomic_exchange_n(&pass_busy, 1, __ATOMIC_ACQUIRE)) plat_sleep_ms(1);   // the counters, between passes
    int64_t tracked_ok = cram_hashed_bytes > 0 && !cram_packed_units;
    __atomic_store_n(&pass_busy, 0, __ATOMIC_RELEASE);
    reclaim_below_mib = 100000;   // short of memory from now on
    swap_below_mib = getenv("HT_STEADY_ONLY") ? 0 : below_keep;   // HT_STEADY_ONLY=1: only the packing-ahead steps pack
    cram_high_mib = 100000;       // and packing ahead (D-090) in the module thread's steps

    for (int i = 0; i < WORKERS; i++) plat_thread_spawn(worker, (void *)(uintptr_t)i, "worker", 0);
    for (int i = 0; i < 2; i++) plat_thread_spawn(reader, (void *)(uintptr_t)i, "reader", 0);
    plat_thread_spawn(textures, NULL, "textures", 0);
    plat_thread_spawn(reclaimer, NULL, "reclaimer", 0);

    int64_t last[WORKERS + 4] = {0};
    int idle[WORKERS + 4] = {0};
    for (int t = 0; t < seconds; t++) {
        plat_sleep_ms(1000);
        if (t == 2) {   // a GPU import over units that may be packed now
            ps5_mem_pin((const void *)(uintptr_t)ua(PIN_LO), (size_t)(PIN_HI - PIN_LO) * UNIT);
            __atomic_store_n(&pinned_done, 1, __ATOMIC_RELEASE);
        }
        for (int i = 0; i < WORKERS + 4; i++) {
            int64_t n = __atomic_load_n(&ops_done[i], __ATOMIC_RELAXED);
            idle[i] = n == last[i] ? idle[i] + 1 : 0;
            last[i] = n;
            if (idle[i] >= 15) {   // a thread made no progress for 15 s: a deadlock
                fprintf(stderr, "STUCK: thread %d made no progress for 15 s (back_lock owner %d)\n", i, back_owner);
                _exit(3);
            }
        }
        lock_back();   // the pass's counters change under it
        uint64_t pk = cram_packed_units, in = swap_in_bytes / UNIT, un = cram_units, by = cram_bytes;
        unlock_back();
        fprintf(stderr, "%2ds: %llu units packed, %llu paged in, %llu MiB packed now into %llu MiB; errors %lld\n", t + 1,
                (unsigned long long)pk, (unsigned long long)in, (unsigned long long)(un >> 4), (unsigned long long)(by >> 20),
                (long long)(verify_errors + invariant_errors + model_errors));
    }
    __atomic_store_n(&stop, 1, __ATOMIC_RELAXED);
    for (int w = 0; __atomic_load_n(&running, __ATOMIC_ACQUIRE); w++) {   // the threads end (detached)
        if (w == 1500) {
            fprintf(stderr, "STUCK: %d threads did not end within 15 s\n", running);
            printf("FAIL\n");
            _exit(3);
        }
        plat_sleep_ms(10);
    }
    // No pass from here on (the module's reclaim thread waits for pass_busy to the end; the counters stay as they are).
    while (__atomic_exchange_n(&pass_busy, 1, __ATOMIC_ACQUIRE)) plat_sleep_ms(1);
    for (uint32_t p = 0; p < GUEST_PAGES; p++) check_page("final", p, ver[p]);
    invariants();
    lock_back();
    unlock_back();
    int64_t ops = 0;
    for (int i = 0; i < WORKERS + 4; i++) ops += ops_done[i];
    printf("ps5_mem host test (%s%s, %d s): %lld operations; %llu units packed (%llu chosen idle), %llu paged in, %llu cancelled "
           "by a write, %llu did not pack, %llu stops for a full store, %lld efault retries, %lld decommits, %lld cold opens; "
           "the first passes followed only: %s\n",
           mode, small ? ", small store" : "", seconds, (long long)ops, (unsigned long long)cram_packed_units,
           (unsigned long long)cram_mine_out, (unsigned long long)(swap_in_bytes / UNIT), (unsigned long long)cram_cancelled,
           (unsigned long long)cram_kept_units, (unsigned long long)cram_full, (long long)efault_retries, (long long)decommits,
           (unsigned long long)cold_opens, tracked_ok ? "yes" : "NO");
    printf("stalls: longest operation %.1f ms; back_lock waits by other threads %llu (%.1f ms); faults %llu (%.1f ms, %llu on "
           "units a pass held); passes held back_lock %.1f ms, paced %.1f ms, gave way %llu times; zero units given back %llu MiB, "
           "packed ahead %llu MiB\n",
           op_max_ns / 1e6, (unsigned long long)st_wait_n, st_wait_ns / 1e6, (unsigned long long)st_fault_n, st_fault_ns / 1e6,
           (unsigned long long)st_rfault_n, st_hold_ns / 1e6, st_nap_ns / 1e6, (unsigned long long)st_yield_n,
           (unsigned long long)(zero_bytes >> 20), (unsigned long long)(steady_bytes >> 20));
    printf("errors: %lld content, %lld invariant (of %lld checks), %lld model, %lld kernel calls, %llu bad loads, %lld bad log "
           "lines, %lld textures without a stamp\n",
           (long long)verify_errors, (long long)invariant_errors, (long long)invariant_checks, (long long)model_errors,
           (long long)kernel_fail, (unsigned long long)cram_bad, (long long)log_bad_unpack, (long long)tex_nostamp);
    int fail = verify_errors || invariant_errors || model_errors || kernel_fail || cram_bad || log_bad_unpack ||
               !cram_packed_units || !(swap_in_bytes / UNIT) || !tracked_ok || op_max_ns > 2000000000ull;
    printf("%s\n", fail ? "FAIL" : "PASS");
    fflush(stdout);
    _exit(fail);   // the module's reclaim thread still runs: no teardown under it
}
