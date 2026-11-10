#include <errno.h>
/* Host layer for POSIX hosts (the Mac, for offline runs of the runtime). The PS5 has its own
 * (platform/ps5), using sceKernelReserveVirtualRange and direct memory (HARDWARE.md). */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "rt.h"

void host_log(const char *line) { fprintf(stderr, "[mkw] %s\n", line); }
_Noreturn void host_exit(int code) { fflush(stderr); exit(code); }

/* The guest range must end at or below GUEST_ADDR_LIMIT (2^39, D-048). On the Mac (arm64) the
 * only room for it there is 0x7000000000..0x8000000000: the kernel keeps 0x1000000000..0x7000000000
 * permanently reserved and ignores lower hints. mmap with the hint 0x7000000000 (not MAP_FIXED:
 * never replaces a mapping) returns the lowest free range at or above it, usually the hint itself,
 * so guest addresses mostly repeat from run to run. libmalloc reserves ~24 GiB at a random place in
 * the same window and scatters 4 MiB regions in it; in about 1 process in 20 no 16 GiB gap is left
 * below 2^39 (measured, 15 of 300). The process then starts itself again, which draws a new
 * placement (at most 8 times). */
#if defined(__APPLE__)
#include <crt_externs.h>
#include <mach-o/dyld.h>
#endif
void *host_reserve(size_t size) {
    void *p = mmap((void *)(uintptr_t)0x7000000000ull, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p != MAP_FAILED && (uint64_t)(uintptr_t)p + size <= GUEST_ADDR_LIMIT) return p;
    if (p != MAP_FAILED) munmap(p, size);
#if defined(__APPLE__)
    const char *e = getenv("MKW_RESERVE_RESTARTS");
    int n = e ? atoi(e) : 0;
    char path[4096];
    uint32_t len = sizeof path;
    if (n < 8 && _NSGetExecutablePath(path, &len) == 0) {
        char v[16];
        snprintf(v, sizeof v, "%d", n + 1);
        setenv("MKW_RESERVE_RESTARTS", v, 1);
        fprintf(stderr, "[mkw] host: no free %zu MiB below 2^39 (first fit at %p); restarting the process (%d)\n",
                size >> 20, p, n + 1);
        fflush(stdout);
        fflush(stderr);
        execv(path, *_NSGetArgv());
    }
#endif
    return NULL;
}
/* Guest pages are 4 KiB; host pages may be larger (16 KiB on Apple silicon): widen to whole host
 * pages. Neighbouring guest pages becoming accessible to the host is harmless: guest permissions
 * live in the runtime's region map, not in host protections. */
int host_commit(void *addr, size_t size) {
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t lo = (uintptr_t)addr & ~(page - 1), hi = ((uintptr_t)addr + size + page - 1) & ~(page - 1);
    return mprotect((void *)lo, hi - lo, PROT_READ | PROT_WRITE);
}

/* The kernel already gives pages out on first touch. */
int host_commit_lazy(void *addr, size_t size) { return host_commit(addr, size); }
void host_touch(void *addr, size_t size) { (void)addr; (void)size; }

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
/* Critical sections under this lock are short; a contended pthread mutex costs a kernel call
 * (expensive on the PS5), so try for a while in user space first. */
void host_sync_lock(void) {
    for (int i = 0; i < 256; i++) {
        if (pthread_mutex_trylock(&sync_lock) == 0) return;
#if defined(__x86_64__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    }
    pthread_mutex_lock(&sync_lock);
}
void host_sync_unlock(void) { pthread_mutex_unlock(&sync_lock); }
void host_sync_wake_all(void) { pthread_cond_broadcast(&sync_cond); }
/* Per-thread wake-ups on the sync lock (runtime: each guest thread waits on its own, so a wake
 * reaches only the threads whose state changed instead of every sleeping thread). */
void *host_cond_new(void) {
    pthread_cond_t *cv = malloc(sizeof *cv);
    pthread_cond_init(cv, 0);
    return cv;
}
void host_cond_signal(void *cv) { pthread_cond_signal((pthread_cond_t *)cv); }
int host_cond_wait(void *cv, uint64_t deadline_ns) {  /* sync lock held; 1 if the deadline passed */
    if (deadline_ns == ~0ull) { pthread_cond_wait((pthread_cond_t *)cv, &sync_lock); return 0; }
    uint64_t now = host_ticks_ns();
    if (now >= deadline_ns) return 1;
    uint64_t rel = deadline_ns - now;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(rel / 1000000000ull);
    ts.tv_nsec += (long)(rel % 1000000000ull);
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait((pthread_cond_t *)cv, &sync_lock, &ts);
    return host_ticks_ns() >= deadline_ns;
}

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

/* Crashes: report the faulting address and the guest's view (runtime hook), then exit. Runs on an
 * alternate stack per thread so stack overflows are reported too. */
#include <signal.h>
/* Write watchpoint (diagnostics): MKW_WATCH=addr,len write-protects addr's host page once it is
 * committed; a write fault in the page is reported if it lands in [addr, addr+len), the page is
 * made writable so the write proceeds, and a helper thread re-arms it a moment later. */
#include <dlfcn.h>
#include <sys/ucontext.h>
static uint64_t watch_addr, watch_len, watch_page;
static volatile int watch_armed;
static void watch_protect(int on) {
    if (watch_page) mprotect((void *)(uintptr_t)watch_page, (size_t)sysconf(_SC_PAGESIZE), on ? PROT_READ : PROT_READ | PROT_WRITE);
    watch_armed = on;
}
static void *watch_rearm(void *p) {
    (void)p;
    for (;;) { usleep(200); if (!watch_armed) watch_protect(1); }
    return 0;
}
void host_watch_arm(void) {
    const char *e = getenv("MKW_WATCH");
    if (!e || watch_page) return;
    char *end;
    int relative = *e == '+';  /* "+offset": relative to the guest reservation base */
    watch_addr = strtoull(e + relative, &end, 0) + (relative ? rt_layout.code : 0);
    watch_len = *end == ',' ? strtoull(end + 1, 0, 0) : 8;
    watch_page = watch_addr & ~(uint64_t)(sysconf(_SC_PAGESIZE) - 1);
    watch_protect(1);
    pthread_t t;
    pthread_create(&t, 0, watch_rearm, 0);
    pthread_detach(t);
    rt_log("watch: 0x%llx + 0x%llx armed", (unsigned long long)watch_addr, (unsigned long long)watch_len);
}

static void on_crash(int sig, siginfo_t *si, void *uc) {
    uint64_t a = (uint64_t)(uintptr_t)si->si_addr;
    if (watch_page && a >= watch_page && a < watch_page + (uint64_t)sysconf(_SC_PAGESIZE)) {
        if (a >= watch_addr && a < watch_addr + watch_len) {
            uint64_t pc = 0;
#if defined(__aarch64__)
            pc = ((ucontext_t *)uc)->uc_mcontext->__ss.__pc;
#elif defined(__x86_64__)
            pc = ((ucontext_t *)uc)->uc_mcontext->__ss.__rip;
#endif
            Dl_info info;
            const char *fn = dladdr((void *)(uintptr_t)pc, &info) && info.dli_sname ? info.dli_sname : "?";
            rt_watch_hit(a, fn);
        }
        watch_protect(0);
        return;
    }
    rt_crash(sig, a);
    _exit(128 + sig);
}
void host_install_crash_handler(void) {
    static _Thread_local char alt[64 * 1024];
    stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
    sigaltstack(&ss, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    sigaction(SIGILL, &sa, 0);
}

/* Directory listing and positional reads for the file-system services. */
#include <dirent.h>
int host_list_dir(const char *path, void (*cb)(void *ctx, const char *name, int is_dir, uint64_t size), void *ctx) {
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    char full[4096];
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue;
        snprintf(full, sizeof full, "%s/%s", path, e->d_name);
        struct stat st;
        if (stat(full, &st)) continue;
        cb(ctx, e->d_name, S_ISDIR(st.st_mode), (uint64_t)st.st_size);
    }
    closedir(d);
    return 0;
}

/* Small cache of open descriptors keyed by path (read-only files are read many times). */
#include <pthread.h>
static struct { char path[1024]; int fd, busy; uint64_t used; } fd_cache[64];
static uint64_t fd_clock;
static pthread_mutex_t fd_lock = PTHREAD_MUTEX_INITIALIZER;
long host_read_at(const char *path, uint64_t off, void *buf, size_t n) {
    /* A slot is never closed while a read through it is in progress (busy count). */
    pthread_mutex_lock(&fd_lock);
    int slot = -1, victim = -1;
    for (int i = 0; i < 64; i++) {
        if (fd_cache[i].path[0] && strcmp(fd_cache[i].path, path) == 0) { slot = i; break; }
        if (!fd_cache[i].busy && (victim < 0 || fd_cache[i].used < fd_cache[victim].used)) victim = i;
    }
    if (slot < 0) {
        int fd = open(path, O_RDONLY);
        if (fd < 0) { pthread_mutex_unlock(&fd_lock); return -1; }
        if (victim < 0) {  /* every slot busy: read through a private descriptor */
            pthread_mutex_unlock(&fd_lock);
            ssize_t r = pread(fd, buf, n, (off_t)off);
            close(fd);
            return (long)r;
        }
        if (fd_cache[victim].path[0]) close(fd_cache[victim].fd);
        snprintf(fd_cache[victim].path, sizeof fd_cache[victim].path, "%s", path);
        fd_cache[victim].fd = fd;
        slot = victim;
    }
    fd_cache[slot].used = ++fd_clock;
    fd_cache[slot].busy++;
    int fd = fd_cache[slot].fd;
    pthread_mutex_unlock(&fd_lock);
    ssize_t r = pread(fd, buf, n, (off_t)off);
    pthread_mutex_lock(&fd_lock);
    fd_cache[slot].busy--;
    pthread_mutex_unlock(&fd_lock);
    return (long)r;
}

/* No controllers on the Mac (headless): input comes from MKW_INPUT_SCRIPT (runtime/hid.c). */
void host_pads(HostPad pads[HOST_MAX_PADS]) { memset(pads, 0, sizeof(HostPad) * HOST_MAX_PADS); }
void host_rumble(int slot, float left, float right) { (void)slot; (void)left; (void)right; }
int host_language(char code[8]) { (void)code; return 0; }   /* MKW_LANGUAGE on the Mac */
int host_user_name(char *out, size_t size) { (void)out; (void)size; return 0; }  /* MKW_USER_NAME */

/* Audio: no output device on the Mac (the mixer paces itself; MKW_AUDIO_WAV records the mix). */
unsigned host_audio_open(void) { return 0; }
void host_audio_output(const int16_t *frames) { (void)frames; }

/* Recursive lock for the guest memory map (runtime/memory.c). */
static pthread_mutex_t map_lock;
static pthread_once_t map_once = PTHREAD_ONCE_INIT;
static void map_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&map_lock, &a);
}
void host_map_lock(void) { pthread_once(&map_once, map_lock_init); pthread_mutex_lock(&map_lock); }
void host_map_unlock(void) { pthread_mutex_unlock(&map_lock); }

size_t host_thread_stack_size(void) { return 64u << 20; }  /* plenty on the Mac */
void *host_thread_stack(size_t size) { (void)size; return NULL; }

/* ---- asynchronous preemption (runtime/sched.c) ---- */
uintptr_t host_thread_self(void) { return (uintptr_t)pthread_self(); }
static void (*preempt_handler)(void *uc);
static void on_preempt_signal(int sig, siginfo_t *si, void *uc) {
    (void)sig; (void)si;
    int saved = errno;
    if (preempt_handler) preempt_handler(uc);
    errno = saved;
}
void host_preempt_install(void (*handler)(void *ucontext)) {
    preempt_handler = handler;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_preempt_signal;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;  /* interrupted host calls resume */
    sigaction(SIGUSR2, &sa, 0);
}
void host_preempt_signal(uintptr_t host_thread) { if (host_thread) pthread_kill((pthread_t)host_thread, SIGUSR2); }
uint64_t host_signal_pc(const void *uc) {
#if defined(__aarch64__)
    return ((const ucontext_t *)uc)->uc_mcontext->__ss.__pc;
#else
    return ((const ucontext_t *)uc)->uc_mcontext->__ss.__rip;
#endif
}

/* Vulkan on the Mac: the loader (MoltenVK behind it), headless. */
void *host_vk_get_instance_proc_addr(void) {
    static void *f;
    if (!f) {
        void *lib = dlopen("libvulkan.1.dylib", RTLD_NOW);
        if (!lib) lib = dlopen("/opt/homebrew/lib/libvulkan.1.dylib", RTLD_NOW);
        if (lib) f = dlsym(lib, "vkGetInstanceProcAddr");
    }
    return f;
}

void host_thread_started(void) {}  /* the Mac schedules host threads freely */
