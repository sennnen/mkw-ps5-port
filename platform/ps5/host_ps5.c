/* The runtime's host layer on the PS5 (a homebrew title process). Same interface as
 * platform/host_posix.c (runtime/rt.h, "host platform").
 *
 * Guest memory (D-020, HARDWARE.md "Title process"): one 16 GiB range from
 * sceKernelReserveVirtualRange at a fixed hint (hints below 1 TiB are honoured), so guest
 * addresses equal host addresses and repeat from run to run. Committing maps direct memory at
 * fixed addresses inside that range, in 64 KiB units tracked by a bitmap (a unit is mapped once;
 * later commits of the same unit are no-ops). Mappings are CPU read/write and GPU read/write, so the
 * graphics layer can use guest memory directly.
 *
 * Logging goes to the kernel log (klog), which tools/ps5/klog.sh captures on the Mac. */
#include <dirent.h>
#include <errno.h>
#include <ucontext.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <ps5platform/kernel.h>

#include "rt.h"

int sceKernelDebugOutText(int channel, const char *text);

void host_log(const char *line) {
    char buf[1100];
    snprintf(buf, sizeof buf, "[mkw] %s\n", line);
    sceKernelDebugOutText(0, buf);
}

/* A title process that calls exit()/_exit() is killed with SIGSYS, which the console records as
 * an app crash (crash report, notification). So the title stops here and logs "done"; the
 * launcher (tools/ps5/run-title.py) then ends it through the control service, which is clean. */
_Noreturn void host_exit(int code) {
    host_log(code ? "exit (failure)" : "exit");
    host_log("done");
    for (;;) sleep(3600);
}

/* ---- guest memory ---- */
#define UNIT 0x10000ull
static uint64_t res_base, res_size;
static uint8_t *committed;           /* one bit per 64 KiB unit of the reservation */
static pthread_mutex_t commit_lock = PTHREAD_MUTEX_INITIALIZER;

void *host_reserve(size_t size) {
    static const uint64_t hints[] = {0x1000000000ull, 0x2000000000ull, 0x4000000000ull, 0x8000000000ull};
    for (size_t i = 0; i < sizeof hints / sizeof hints[0]; i++) {
        void *p = (void *)(uintptr_t)hints[i];
        if (sceKernelReserveVirtualRange(&p, size, 0, UNIT) == 0) {
            res_base = (uint64_t)(uintptr_t)p;
            res_size = size;
            committed = calloc(size / UNIT / 8 + 1, 1);
            return p;
        }
    }
    return NULL;
}

static int unit_done(uint64_t u) { return committed[u >> 3] >> (u & 7) & 1; }
static void unit_mark(uint64_t u) { committed[u >> 3] |= (uint8_t)(1u << (u & 7)); }

int host_commit(void *addr, size_t size) {
    uint64_t a = (uint64_t)(uintptr_t)addr;
    if (a < res_base || a + size > res_base + res_size) return -1;
    uint64_t first = (a - res_base) / UNIT, last = (a + size - res_base + UNIT - 1) / UNIT;
    pthread_mutex_lock(&commit_lock);
    int r = 0;
    for (uint64_t u = first; u < last && r == 0;) {
        if (unit_done(u)) { u++; continue; }
        uint64_t v = u;
        while (v < last && !unit_done(v)) v++;
        size_t len = (size_t)((v - u) * UNIT);
        int64_t phys = 0;
        static int64_t dmem_end;
        if (!dmem_end) dmem_end = (int64_t)sceKernelGetDirectMemorySize();
        if (sceKernelAllocateDirectMemory(0, dmem_end, len, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &phys)) { r = -1; break; }
        void *at = (void *)(uintptr_t)(res_base + u * UNIT);
        if (sceKernelMapDirectMemory(&at, len, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE | PS5_KERNEL_PROT_GPU_READ |
                                     PS5_KERNEL_PROT_GPU_WRITE, PS5_KERNEL_MAP_FIXED, phys, UNIT)) { r = -1; break; }
        memset(at, 0, len);
        for (uint64_t k = u; k < v; k++) unit_mark(k);
        u = v;
    }
    pthread_mutex_unlock(&commit_lock);
    return r;
}

uint64_t host_ticks_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* ---- files ---- */
void *host_read_file(const char *path, size_t *size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st)) { close(fd); return NULL; }
    void *p = malloc((size_t)st.st_size ? (size_t)st.st_size : 1);
    size_t got = 0;
    while (p && got < (size_t)st.st_size) {
        ssize_t r = read(fd, (char *)p + got, (size_t)st.st_size - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got != (size_t)st.st_size) { free(p); return NULL; }
    *size = got;
    return p;
}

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

/* ---- synchronisation ---- */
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

int host_sync_wait(uint64_t deadline_ns) {
    if (deadline_ns == ~0ull) { pthread_cond_wait(&sync_cond, &sync_lock); return 0; }
    uint64_t now = host_ticks_ns();
    if (now >= deadline_ns) return 1;
    uint64_t rel = deadline_ns - now;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(rel / 1000000000ull);
    ts.tv_nsec += (long)(rel % 1000000000ull);
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(&sync_cond, &sync_lock, &ts);
    return host_ticks_ns() >= deadline_ns;
}

static pthread_mutex_t map_lock_m;
static pthread_once_t map_once = PTHREAD_ONCE_INIT;
static void map_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&map_lock_m, &a);
}
void host_map_lock(void) { pthread_once(&map_once, map_lock_init); pthread_mutex_lock(&map_lock_m); }
void host_map_unlock(void) { pthread_mutex_unlock(&map_lock_m); }

/* ---- input, crashes, diagnostics ---- */
void host_input(HostInput *out) { memset(out, 0, sizeof *out); }  /* the DualSense comes later (scePad) */

/* Audio (D-047): one main-port output of the system audio, 48 kHz 16-bit stereo, 256-frame grains
 * (sceAudioOutOutput blocks until the previous grain has been taken, which paces the mixer).
 * Signatures and constants as in the PS4/PS5 SDKs and public homebrew (UNVERIFIED on this console):
 * port type 0 = main, format 1 = S16 stereo; user: the initial user, else 255 (the system user).
 * /app0/game/noaudio.txt turns the output off (the mixer then paces itself). */
int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int *user);
int sceAudioOutInit(void);
int sceAudioOutOpen(int user, int type, int index, unsigned len, unsigned freq, unsigned param);
int sceAudioOutOutput(int handle, const void *ptr);
static int audio_handle = -1;
unsigned host_audio_open(void) {
    if (access("/app0/game/noaudio.txt", F_OK) == 0) { rt_log("host: audio output off (noaudio.txt)"); return 0; }
    int r = sceUserServiceInitialize(0);
    int user = -1;
    int g = sceUserServiceGetInitialUser(&user);
    int i = sceAudioOutInit();
    rt_log("host: sceUserServiceInitialize 0x%x, initial user %d (0x%x), sceAudioOutInit 0x%x", r, user, g, i);
    int h = g == 0 ? sceAudioOutOpen(user, 0, 0, 256, 48000, 1) : -1;
    if (h < 0) {
        rt_log("host: sceAudioOutOpen for the initial user: 0x%x; trying the system user", h);
        h = sceAudioOutOpen(255, 0, 0, 256, 48000, 1);
    }
    rt_log("host: sceAudioOutOpen -> 0x%x", h);
    if (h < 0) return 0;
    audio_handle = h;
    return 256;
}
void host_audio_output(const int16_t *frames) {
    static int errors;
    int r = audio_handle >= 0 ? sceAudioOutOutput(audio_handle, frames) : -1;
    if (r < 0) {
        if (errors++ < 5) rt_log("host: sceAudioOutOutput -> 0x%x", r);
        host_sleep_ns(256ull * 1000000000ull / 48000);   /* keep the 48 kHz pace without the device */
    }
}

static void on_crash(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    rt_crash(sig, (uint64_t)(uintptr_t)si->si_addr);
    _exit(128 + sig);
}
void host_install_crash_handler(void) {
    static __thread char alt[64 * 1024];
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
void host_watch_arm(void) {}  /* page-protection watchpoints: Mac only */

/* Thread stacks: the threads library takes them from the title's flexible memory (about 420 MiB,
 * HARDWARE.md), which the game's 60-odd threads exhaust. They come from direct memory instead
 * (12 GiB), mapped wherever the kernel chooses: 4 MiB each. */
size_t host_thread_stack_size(void) { return 4u << 20; }
void *host_thread_stack(size_t size) {
    static int64_t dmem_end;
    if (!dmem_end) dmem_end = (int64_t)sceKernelGetDirectMemorySize();
    int64_t phys = 0;
    if (sceKernelAllocateDirectMemory(0, dmem_end, size, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &phys)) return NULL;
    void *at = NULL;
    if (sceKernelMapDirectMemory(&at, size, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE, 0, phys, UNIT)) return NULL;
    return at;
}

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
/* The interrupted pc; when it is in a system library (at or above 0x800000000, e.g. libkernel's
 * system-call stubs), the first return address on the stack that lies in the title instead, so
 * a profile names our caller. The walk reads the leaf's return slot, then the rbp chain (the
 * runtime is built with frame pointers), only inside the next MiB of stack. */
uint64_t host_signal_pc(const void *uc) {
    const mcontext_t *m = &((const ucontext_t *)uc)->uc_mcontext;
    uint64_t pc = (uint64_t)m->mc_rip;
    if (pc < 0x800000000ull) return pc;
    uint64_t sp = (uint64_t)m->mc_rsp, bp = (uint64_t)m->mc_rbp;
    uint64_t r = *(const uint64_t *)(uintptr_t)sp;
    if (r >= 0x400000 && r < 0x800000000ull) return r | 1;  /* odd: "called from" */
    for (int i = 0; i < 12 && bp > sp && bp < sp + (1u << 20) && !(bp & 7); i++) {
        r = ((const uint64_t *)(uintptr_t)bp)[1];
        if (r >= 0x400000 && r < 0x800000000ull) return r | 1;
        bp = ((const uint64_t *)(uintptr_t)bp)[0];
    }
    return pc;
}

/* Vulkan on the PS5: RADV is linked into the title (tools/ps5/build-mkw.sh); its loader-less entry
 * point is the ICD one. */
void *vk_icdGetInstanceProcAddr(void *instance, const char *name);
void *host_vk_get_instance_proc_addr(void) { return (void *)vk_icdGetInstanceProcAddr; }

/* Thread placement: log a new host thread's CPU mask and widen it to every CPU the title may use.
 * The FreeBSD affinity calls answer nothing in a title; the console's own scePthread calls take a
 * 64-bit CPU mask (signatures as in the PS4/PS5 SDKs, UNVERIFIED). The usable set is probed once:
 * each CPU 0-15 the call accepts on its own. */
int scePthreadGetaffinity(pthread_t thread, uint64_t *mask);
int scePthreadSetaffinity(pthread_t thread, uint64_t mask);
static uint64_t usable;
static int probed;
void host_thread_started(void) {
    static int logged;
    pthread_t self = pthread_self();
    uint64_t before = 0;
    int g = scePthreadGetaffinity(self, &before);
    if (!probed) {
        probed = 1;
        for (int i = 0; i < 16; i++)
            if (scePthreadSetaffinity(self, 1ull << i) == 0) usable |= 1ull << i;
        rt_log("host: CPUs a title thread may run on: mask 0x%llx (get returned 0x%x, mask 0x%llx)",
               (unsigned long long)usable, g, (unsigned long long)before);
    }
    int r = usable ? scePthreadSetaffinity(self, usable) : -1;
    if (logged++ < 6) rt_log("host: thread started with CPU mask 0x%llx; widened to 0x%llx: %s", (unsigned long long)before,
                             (unsigned long long)usable, r == 0 ? "yes" : "no");
}
