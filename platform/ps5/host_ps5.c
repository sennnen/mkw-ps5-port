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
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

/* The range must end at or below GUEST_ADDR_LIMIT (2^39, D-048): no hint at or above it, and a
 * range the kernel placed elsewhere than the hint is given back when it does not fit (releasing a
 * reserved range with munmap: UNVERIFIED on the PS5). */
void *host_reserve(size_t size) {
    static const uint64_t hints[] = {0x1000000000ull, 0x2000000000ull, 0x3000000000ull, 0x4000000000ull,
                                     0x5000000000ull, 0x6000000000ull};
    for (size_t i = 0; i < sizeof hints / sizeof hints[0]; i++) {
        void *p = (void *)(uintptr_t)hints[i];
        if (sceKernelReserveVirtualRange(&p, size, 0, UNIT) == 0) {
            if ((uint64_t)(uintptr_t)p + size > GUEST_ADDR_LIMIT) {
                munmap(p, size);
                continue;
            }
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

/* Lazy commit (D-050): a range registered here gets its direct memory when it is first touched.
 * A touch from our own code faults (SIGSEGV/SIGBUS on the reserved range) and on_crash commits
 * the 2 MiB around the address; memory handed to the kernel (file reads) or to the GPU (pool
 * imports) must be made real first with host_touch, because the kernel reports EFAULT instead of
 * faulting. One contiguous range (the heap, which only grows at its end); anything else is
 * committed at once. Behaviour of faults on a reserved range: UNVERIFIED until run on the console
 * (game/eagerheap.txt switches this off). */
#define LAZY_CHUNK 0x200000ull
static uint64_t lazy_lo, lazy_hi, lazy_bytes;
int host_commit_lazy(void *addr, size_t size) {
    uint64_t a = (uint64_t)(uintptr_t)addr;
    if (a < res_base || a + size > res_base + res_size || (a | size) & (UNIT - 1)) return host_commit(addr, size);
    pthread_mutex_lock(&commit_lock);
    int ok = 1;
    if (!lazy_hi) { lazy_lo = a; lazy_hi = a + size; }
    else if (a == lazy_hi) lazy_hi = a + size;
    else ok = 0;
    pthread_mutex_unlock(&commit_lock);
    if (!ok) return host_commit(addr, size);
    char line[160];
    snprintf(line, sizeof line, "host: %llu MiB at 0x%llx committed on first touch", (unsigned long long)(size >> 20), (unsigned long long)a);
    host_log(line);
    return 0;
}
/* Commit what [a, a + size) covers of the lazy range. Returns 1 when everything it covers is real. */
static int lazy_commit(uint64_t a, uint64_t size) {
    uint64_t lo = a < lazy_lo ? lazy_lo : a, hi = a + size > lazy_hi ? lazy_hi : a + size;
    if (lo >= hi) return 1;
    lo &= ~(UNIT - 1);
    hi = (hi + UNIT - 1) & ~(UNIT - 1);
    uint64_t before = 0, after = 0;
    for (uint64_t u = (lo - res_base) / UNIT; u < (hi - res_base) / UNIT; u++) before += unit_done(u);
    if (host_commit((void *)(uintptr_t)lo, hi - lo)) return 0;
    after = (hi - lo) / UNIT;
    uint64_t was = __atomic_fetch_add(&lazy_bytes, (after - before) * UNIT, __ATOMIC_RELAXED), now = was + (after - before) * UNIT;
    if (now >> 29 != was >> 29) {  /* every 512 MiB */
        char line[160];
        snprintf(line, sizeof line, "host: heap memory touched so far: %llu MiB of %llu", (unsigned long long)(now >> 20),
                 (unsigned long long)((lazy_hi - lazy_lo) >> 20));
        host_log(line);
    }
    return 1;
}
void host_touch(void *addr, size_t size) {
    if (lazy_hi && size) lazy_commit((uint64_t)(uintptr_t)addr, size);
}
/* A fault at `a`: 1 when it was a first touch of lazy memory and the access can be retried. A
 * second fault at the same address by the same thread with the memory already real is a true
 * fault (another thread may have committed it between the fault and the first look). */
static int lazy_fault(uint64_t a) {
    static __thread uint64_t seen_real;
    if (a < lazy_lo || a >= lazy_hi) return 0;
    if (unit_done((a - res_base) / UNIT)) {
        if (seen_real == a) return 0;
        seen_real = a;
        return 1;
    }
    seen_real = 0;
    uint64_t lo = a & ~(LAZY_CHUNK - 1);
    if (!lazy_commit(lo, LAZY_CHUNK)) {
        host_log("host: no direct memory left for the heap");
        return 0;
    }
    return 1;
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
    host_touch(buf, n);  /* the kernel writes here: EFAULT on memory not yet committed */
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

/* ---- controllers, system language, user name (D-044) ----
 * Prototypes, the pad data layout and constants are written from public PS4/PS5 homebrew knowledge
 * (docs/REFERENCES.md); the payload SDK ships the libraries (libScePad, libSceUserService,
 * libSceSystemService) but no headers. All of it UNVERIFIED until run on the console: the first
 * reads are logged raw so the layout can be checked.
 *
 * Slot 0 (player 1) is the pad of the user who launched the title (sceUserServiceGetInitialUser);
 * other logged-in users' pads take the next free slots, re-checked once a second. Buttons by
 * meaning (Cross = A, Circle = B, Square = Y, Triangle = X), unless the system's confirm button is
 * Circle or MKW_BUTTON_LAYOUT says otherwise ("meaning": Cross = A; "position": the Nintendo
 * positions, Circle = A, Cross = B). Create usually stays with the system, so the touchpad click
 * is Minus as well. */
int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t type, int32_t index, const void *param);
int scePadClose(int32_t handle);
int scePadReadState(int32_t handle, void *data);
int scePadSetVibration(int32_t handle, const void *param);  /* {u8 large motor, u8 small motor} */
int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int32_t *user_id);
int sceUserServiceGetLoginUserIdList(int32_t *list);       /* SceUserServiceLoginUserIdList: int32 ids[4] */
int sceUserServiceGetUserName(int32_t user_id, char *name, size_t size);
int sceSystemServiceParamGetInt(int32_t id, int32_t *value);

enum { PAD_L3 = 0x2, PAD_R3 = 0x4, PAD_OPTIONS = 0x8, PAD_UP = 0x10, PAD_RIGHT = 0x20, PAD_DOWN = 0x40, PAD_LEFT = 0x80,
       PAD_L2 = 0x100, PAD_R2 = 0x200, PAD_L1 = 0x400, PAD_R1 = 0x800, PAD_TRIANGLE = 0x1000, PAD_CIRCLE = 0x2000,
       PAD_CROSS = 0x4000, PAD_SQUARE = 0x8000, PAD_TOUCHPAD = 0x100000, PAD_CREATE = 0x1 /* if it ever arrives */ };
#define PARAM_LANG 1
#define PARAM_ENTER_BUTTON 1000   /* 0 = Circle confirms, 1 = Cross */
#define STICK_DEAD_ZONE 0.10f

/* ScePadData offsets (PS4 layout): u32 buttons; u8 lx, ly, rx, ry; u8 l2, r2, pad[2];
 * float orientation x, y, z, w (+12); acceleration x, y, z in G (+28); angular velocity x, y, z
 * in rad/s (+40); touch data (24 bytes, +52); bool connected (+76); u64 timestamp; ... The
 * buffer is larger than any known layout. */
typedef struct { uint8_t raw[512]; } PadData;

static struct { int32_t user, handle; int reads; } slot_pad[HOST_MAX_PADS];
static pthread_mutex_t pad_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t pad_scan_ns;
static int pad_ready, circle_confirms;

static void pad_init(void) {
    pad_ready = 1;
    for (int i = 0; i < HOST_MAX_PADS; i++) slot_pad[i].user = -1, slot_pad[i].handle = -1;
    int u = sceUserServiceInitialize(NULL);
    int p = scePadInit();
    int32_t enter = 1;
    int e = sceSystemServiceParamGetInt(PARAM_ENTER_BUTTON, &enter);
    const char *layout = getenv("MKW_BUTTON_LAYOUT");
    if (layout && strcmp(layout, "position") == 0) circle_confirms = 1;
    else if (layout && strcmp(layout, "meaning") == 0) circle_confirms = 0;
    else circle_confirms = e == 0 && enter == 0;
    rt_log("pad: sceUserServiceInitialize 0x%x, scePadInit 0x%x, confirm button %s (system setting 0x%x/%d, layout %s)", u, p,
           circle_confirms ? "Circle = A" : "Cross = A", e, enter, layout ? layout : "system");
}

static void pad_open(int slot, int32_t user) {
    int32_t h = scePadOpen(user, 0, 0, NULL);
    char name[64] = "";
    sceUserServiceGetUserName(user, name, sizeof name);
    rt_log("pad: player %d = user 0x%x (%s): scePadOpen -> 0x%x", slot + 1, user, name, h);
    if (h < 0) return;
    slot_pad[slot].user = user;
    slot_pad[slot].handle = h;
    slot_pad[slot].reads = 0;
}

/* Lock held: keep each logged-in user's pad in its slot; the initial user gets slot 0, others the
 * lowest free slot from 1. */
static void pad_scan(void) {
    int32_t initial = -1, list[16];
    for (int i = 0; i < 16; i++) list[i] = -1;
    sceUserServiceGetInitialUser(&initial);
    sceUserServiceGetLoginUserIdList(list);
    int32_t users[HOST_MAX_PADS];
    int n = 0;
    if (initial != -1) users[n++] = initial;
    for (int i = 0; i < 4; i++)
        if (list[i] != -1 && list[i] != initial && n < HOST_MAX_PADS) users[n++] = list[i];
    for (int s = 0; s < HOST_MAX_PADS; s++) {  /* close the pads of users who logged out */
        if (slot_pad[s].handle < 0) continue;
        int found = 0;
        for (int k = 0; k < n; k++) found |= users[k] == slot_pad[s].user;
        if (!found) {
            rt_log("pad: player %d (user 0x%x) logged out", s + 1, slot_pad[s].user);
            scePadClose(slot_pad[s].handle);
            slot_pad[s].handle = slot_pad[s].user = -1;
        }
    }
    for (int k = 0; k < n; k++) {
        int have = 0;
        for (int s = 0; s < HOST_MAX_PADS; s++) have |= slot_pad[s].handle >= 0 && slot_pad[s].user == users[k];
        if (have) continue;
        int s = users[k] == initial ? 0 : 1;
        if (s == 0 && slot_pad[0].handle >= 0) continue;
        while (s > 0 && s < HOST_MAX_PADS && slot_pad[s].handle >= 0) s++;
        if (s < HOST_MAX_PADS) pad_open(s, users[k]);
    }
}

static int32_t stick_axis(float v) { return (int32_t)lrintf(v * 32767.0f); }
/* Raw 0..255 (centre ~128, down = 255) to -32767..32767 (up = +), with a radial dead zone and the
 * rest of the range rescaled so values start at 0 at its edge. */
static void stick(uint8_t rx, uint8_t ry, int32_t *out) {
    float x = ((float)rx - 127.5f) / 127.5f, y = (127.5f - (float)ry) / 127.5f;
    float m = sqrtf(x * x + y * y);
    if (m < STICK_DEAD_ZONE) { out[0] = out[1] = 0; return; }
    float scale = (m > 1.0f ? 1.0f : (m - STICK_DEAD_ZONE) / (1.0f - STICK_DEAD_ZONE)) / m;
    out[0] = stick_axis(x * scale);
    out[1] = stick_axis(y * scale);
}

/* Sensor axes: Sony (assumed: x right, y up out of the face, z toward the player; acceleration as
 * the push against gravity, lying flat y = +1 G) to Switch (x right, y toward the top edge, z out
 * of the face; acceleration as gravity reads, lying flat z = -1 G) is (x, -z, y), a proper
 * rotation; the acceleration is also negated. Angular velocity rad/s -> revolutions/s. The Switch
 * frame is as documented by public homebrew; the Sony one is UNVERIFIED: check on the console (the
 * raw values are logged) before relying on gyro steering. */
static void axes(const float *ps, float *sw, float scale) { sw[0] = ps[0] * scale; sw[1] = -ps[2] * scale; sw[2] = ps[1] * scale; }

static void pad_convert(const uint8_t *d, HostPad *p) {
    uint32_t b;
    memcpy(&b, d, 4);
    uint64_t o = 0;
    uint32_t a_bit = circle_confirms ? PAD_CIRCLE : PAD_CROSS, b_bit = circle_confirms ? PAD_CROSS : PAD_CIRCLE;
    if (b & a_bit) o |= NPAD_A;
    if (b & b_bit) o |= NPAD_B;
    if (b & PAD_TRIANGLE) o |= NPAD_X;
    if (b & PAD_SQUARE) o |= NPAD_Y;
    if (b & PAD_L1) o |= NPAD_L;
    if (b & PAD_R1) o |= NPAD_R;
    if ((b & PAD_L2) || d[8] > 64) o |= NPAD_ZL;
    if ((b & PAD_R2) || d[9] > 64) o |= NPAD_ZR;
    if (b & PAD_OPTIONS) o |= NPAD_PLUS;
    if (b & (PAD_TOUCHPAD | PAD_CREATE)) o |= NPAD_MINUS;
    if (b & PAD_L3) o |= NPAD_LS;
    if (b & PAD_R3) o |= NPAD_RS;
    if (b & PAD_UP) o |= NPAD_UP;
    if (b & PAD_DOWN) o |= NPAD_DOWN;
    if (b & PAD_LEFT) o |= NPAD_LEFT;
    if (b & PAD_RIGHT) o |= NPAD_RIGHT;
    p->buttons = o;
    stick(d[4], d[5], p->sticks);
    stick(d[6], d[7], p->sticks + 2);
    float q[4], acc[3], gyr[3];
    memcpy(q, d + 12, 16);
    memcpy(acc, d + 28, 12);
    memcpy(gyr, d + 40, 12);
    axes(acc, p->accel, -1.0f);
    axes(gyr, p->gyro, 1.0f / 6.2831853f);
    /* Orientation matrix from the quaternion (controller -> reference), into Switch axes
     * (R_sw = P R P^T), stored as the Switch DirectionState: row i = controller axis i in the
     * reference frame, i.e. column i of R_sw. */
    float x = q[0], y = q[1], z = q[2], w = q[3], r[9] = {
        1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w),
        2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
        2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)};
    static const int perm[3] = {0, 2, 1};
    static const float sign[3] = {1, -1, 1};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) p->rot[3 * j + i] = sign[i] * sign[j] * r[3 * perm[i] + perm[j]];
    p->has_motion = 1;
}

void host_pads(HostPad pads[HOST_MAX_PADS]) {
    memset(pads, 0, sizeof(HostPad) * HOST_MAX_PADS);
    pthread_mutex_lock(&pad_lock);
    if (!pad_ready) pad_init();
    uint64_t now = host_ticks_ns();
    if (!pad_scan_ns || now - pad_scan_ns > 1000000000ull) { pad_scan_ns = now; pad_scan(); }
    for (int s = 0; s < HOST_MAX_PADS; s++) {
        if (slot_pad[s].handle < 0) continue;
        static PadData data;
        memset(&data, 0, sizeof data);
        int r = scePadReadState(slot_pad[s].handle, &data);
        const uint8_t *d = data.raw;
        int conn = r == 0 && (d[76] || d[4] || d[5] || d[6] || d[7]);
        /* The first reads of each pad and the first failure are logged raw (layout check). */
        if (slot_pad[s].reads < 3 || (r != 0 && slot_pad[s].reads < 1000000)) {
            char hex[3 * 96 + 1];
            for (int k = 0; k < 96; k++) snprintf(hex + 3 * k, 4, "%02x ", d[k]);
            rt_log("pad: player %d read %d -> 0x%x, connected %d: %s", s + 1, slot_pad[s].reads, r, conn, hex);
            if (r != 0) slot_pad[s].reads = 1000000;
        }
        slot_pad[s].reads++;
        if (!conn) continue;
        pads[s].connected = 1;
        pad_convert(d, &pads[s]);
    }
    pthread_mutex_unlock(&pad_lock);
}

void host_rumble(int slot, float left, float right) {
    if (slot < 0 || slot >= HOST_MAX_PADS) return;
    pthread_mutex_lock(&pad_lock);
    int32_t h = slot_pad[slot].handle;
    if (h >= 0) {
        uint8_t v[2] = {(uint8_t)lrintf(left * 255.0f), (uint8_t)lrintf(right * 255.0f)};
        int r = scePadSetVibration(h, v);
        static int said;
        if (said < 3 && (r || v[0] || v[1])) { said++; rt_log("pad: player %d vibration %u/%u -> 0x%x", slot + 1, v[0], v[1], r); }
    }
    pthread_mutex_unlock(&pad_lock);
}

/* PS5 system language (SCE_SYSTEM_PARAM_LANG_* numbering as on the PS4: UNVERIFIED on the PS5) to
 * the game's languages (romfs/Mals has ja, en-US/GB, fr/fr-CA, de, it, es/es-419, nl, pt/pt-BR,
 * ru, ko, zh-Hans/Hant); languages the game does not have fall back to English. */
int host_language(char code[8]) {
    static const char *const map[] = {
        "ja", "en-US", "fr", "es", "de", "it", "nl", "pt", "ru", "ko",                     /* 0-9 */
        "zh-Hant", "zh-Hans", "en-GB", "en-GB", "en-GB", "en-GB", "en-GB", "pt-BR", "en-GB", /* 10-18 */
        "en-GB", "es-419", "en-US", "fr-CA", "en-GB", "en-GB", "en-GB", "en-GB", "en-US",    /* 19-27 */
        "en-US", "en-US", "en-GB"};                                                        /* 28-30 */
    int32_t v = -1;
    int r = sceSystemServiceParamGetInt(PARAM_LANG, &v);
    rt_log("host: system language %d (0x%x)", v, r);
    if (r || v < 0 || v >= (int32_t)(sizeof map / sizeof map[0])) return 0;
    snprintf(code, 8, "%s", map[v]);
    return 1;
}

int host_user_name(char *out, size_t size) {
    pthread_mutex_lock(&pad_lock);
    if (!pad_ready) pad_init();
    pthread_mutex_unlock(&pad_lock);
    int32_t user = -1;
    int r = sceUserServiceGetInitialUser(&user);
    int n = r == 0 ? sceUserServiceGetUserName(user, out, size) : r;
    rt_log("host: initial user 0x%x (0x%x), name \"%s\" (0x%x)", user, r, n == 0 ? out : "", n);
    return r == 0 && n == 0 && out[0];
}

/* ---- crashes, diagnostics ---- */

/* Audio (D-047): one port of the system audio output (libSceAudioOut), 48 kHz, 16-bit stereo,
 * 256-frame grains. sceAudioOutOutput blocks until the previous grain has been taken, which paces
 * the mixer (runtime/audio_renderer.c). The payload SDK has the library's stubs but no headers:
 * signatures and constants are the PS4 ones as public homebrew uses them (port type 0 = main,
 * format 1 = S16 stereo, grain sizes multiples of 256, user 255 = the system user, which the main
 * port is opened with). All of it UNVERIFIED on this console, so every first call is logged.
 * Turned off without a rebuild by game/noaudio.txt (MKW_NO_AUDIO, checked by the mixer). */
int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int sceAudioOutOutput(int32_t handle, const void *ptr);
int scePthreadGetprio(pthread_t thread, int *prio);
int scePthreadSetprio(pthread_t thread, int prio);
#define AUDIO_GRAIN 256u
#define AUDIO_GRAIN_NS (AUDIO_GRAIN * 1000000000ull / 48000)
static int audio_handle = -1;

unsigned host_audio_open(void) {
    int u = sceUserServiceInitialize(NULL);   /* the pads may have done it already (an error code then) */
    int32_t user = -1;
    int g = sceUserServiceGetInitialUser(&user);
    int i = sceAudioOutInit();
    rt_log("audio out: sceUserServiceInitialize 0x%x, initial user 0x%x (0x%x), sceAudioOutInit 0x%x", u, user, g, i);
    int h = sceAudioOutOpen(255, 0, 0, AUDIO_GRAIN, 48000, 1);
    rt_log("audio out: sceAudioOutOpen(system user, main port, %u frames, 48000 Hz, 16-bit stereo) -> 0x%x", AUDIO_GRAIN, h);
    if (h < 0 && g == 0) {
        h = sceAudioOutOpen(user, 0, 0, AUDIO_GRAIN, 48000, 1);
        rt_log("audio out: sceAudioOutOpen(initial user 0x%x, ...) -> 0x%x", user, h);
    }
    if (h < 0) { rt_log("audio out: no port: the game runs without sound"); return 0; }
    audio_handle = h;
    /* This is the mixer's thread: the game keeps every core busy, so it runs above the game's
     * threads. PS4 scale (256 highest .. 767 lowest, 700 default; UNVERIFIED here): only applied
     * when the current value reads as being on that scale. */
    int prio = -1;
    int gp = scePthreadGetprio(pthread_self(), &prio);
    int sp = gp == 0 && prio > 256 && prio <= 767 ? scePthreadSetprio(pthread_self(), 256) : -1;
    rt_log("audio out: mixer thread priority %d (0x%x)%s", prio, gp, sp == 0 ? ", raised to 256" : ", left alone");
    return AUDIO_GRAIN;
}

/* One grain to the device. The first calls and every 1000 grains' timing are logged: 1000 grains
 * are 5333 ms of sound, and take that long when the device paces the calls. If the calls fail or
 * return early (more than 200 ms ahead of the clock within such a window), this sleeps instead,
 * so that the mixer never runs faster than real time. */
void host_audio_output(const int16_t *frames) {
    static uint64_t calls, errors, window_start, window_calls, reports;
    uint64_t t0 = host_ticks_ns();
    if (!window_calls) window_start = t0;
    int r = sceAudioOutOutput(audio_handle, frames);
    uint64_t t1 = host_ticks_ns();
    calls++;
    window_calls++;
    if (calls <= 3) rt_log("audio out: sceAudioOutOutput call %llu -> 0x%x after %.2f ms", (unsigned long long)calls, r, (double)(t1 - t0) / 1e6);
    if (r < 0 && errors++ < 5) rt_log("audio out: sceAudioOutOutput -> 0x%x (call %llu)", r, (unsigned long long)calls);
    uint64_t due = window_start + window_calls * AUDIO_GRAIN_NS;
    if (due > t1 + 200000000ull || (r < 0 && due > t1)) {
        static int said;
        if (r >= 0 && !said++) rt_log("audio out: the device takes grains faster than real time; pacing by the clock");
        host_sleep_ns(due - t1 - (r < 0 ? 0 : 200000000ull));
    }
    if (window_calls == 1000) {
        if (reports++ < 3)
            rt_log("audio out: 1000 grains in %.0f ms (5333 ms of sound), %llu errors so far", (double)(host_ticks_ns() - window_start) / 1e6,
                   (unsigned long long)errors);
        window_calls = 0;
    }
}

static void on_crash(int sig, siginfo_t *si, void *uc) {
    if ((sig == SIGSEGV || sig == SIGBUS) && lazy_fault((uint64_t)(uintptr_t)si->si_addr)) return;
    {   /* where in the host program (resolve offline: the ELF is loaded at 0x400000, see the profile line) */
        const mcontext_t *m = &((const ucontext_t *)uc)->uc_mcontext;
        char line[200];
        uint64_t sp = (uint64_t)m->mc_rsp, bp = (uint64_t)m->mc_rbp, r[6] = {0};
        for (int i = 0; i < 6 && bp > sp && bp < sp + (1u << 20) && !(bp & 7); i++) {
            r[i] = ((const uint64_t *)(uintptr_t)bp)[1];
            bp = ((const uint64_t *)(uintptr_t)bp)[0];
        }
        snprintf(line, sizeof line, "host: fault at rip 0x%llx (frames 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx)", (unsigned long long)m->mc_rip,
                 (unsigned long long)r[0], (unsigned long long)r[1], (unsigned long long)r[2], (unsigned long long)r[3],
                 (unsigned long long)r[4], (unsigned long long)r[5]);
        host_log(line);
    }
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
