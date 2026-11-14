// PS5 implementation of platform.h, the process, time, environment and the system's state (linux_sys.c's part), and
// the console log. A title has no /proc, no other processes, no desktop and no dynamic libraries of its own: those
// answer "unknown". Ours (D-054).
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pthread_np.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <ps5platform/kernel.h>

#include "platform.h"
#include "ps5_int.h"

int sceKernelDebugOutText(int channel, const char *text);
void arc4random_buf(void *buf, size_t n);

// ---- The console log and the log file, written by a thread of their own (MKW_PS5_LOG_ASYNC, PS5 default 1; D-099)
// sceKernelDebugOutText returns only once the line is out, and that is slow here: a burst of N lines held the thread
// that logged it ~45 us a byte (~6-8 ms a line: perf-s1's 28 lines every 1800 frames took ~175 ms, tl1's 12 census
// lines every 5 s ~92 ms), and the console log never took more than ~12 KB/s (a serial console's pace; the mechanism
// is UNVERIFIED). Every 5 s line was a stall of that size on whatever thread printed it: the replay thread, the
// present path, the game's main thread. So the caller only copies its line into a ring (a spin lock held for a
// memcpy) and the "ps5 log" thread, below normal priority, writes the ring out: to the console log line by line, to
// the log file (main.c's mkw.log) in one write a batch. A full ring makes the caller wait for room (no line is lost);
// a line logged from inside the queue on the same thread (a signal handler) goes out at once. plat_exit, rt_fatal and
// a fatal signal flush the ring first (ps5_log_flush). "platform: log writer" every minute: what the writes cost.
// MKW_PS5_LOG_ASYNC=0: every line on its caller's thread, as before (the minute line then counts those).
#include <sched.h>

#define LQ_SIZE (1u << 20)
enum { LQ_KLOG = 1, LQ_FILE = 2, LQ_PAD = 3 };
static char lq[LQ_SIZE];
static uint64_t lq_head, lq_tail;   // byte positions (mod LQ_SIZE in the ring), under lq_lock
static volatile int lq_lock, lq_on, lq_busy;
static _Thread_local int lq_in;     // this thread is inside lq_put: a line from its signal handler goes straight out
static PlatAppend *lq_file;
static struct {   // the minute line's sums (atomics: in the synchronous mode every thread adds)
    uint64_t klog_n, klog_bytes, klog_ns, klog_max, file_n, file_bytes, file_ns, file_max;
    uint64_t peak, full_n, full_ns, direct, put_ns;
} ls;
static uint64_t ls_t0;
static _Thread_local int lq_writer;   // the writer thread: its writes are not a caller's cost
static uint64_t ls_spent;            // callers' time in log writes and queueing, in all (never reset: plat_log_spent_ns)

static void lq_acquire(void) {
    for (unsigned n = 0; __atomic_exchange_n(&lq_lock, 1, __ATOMIC_ACQUIRE); n++)
        if (n < 256) plat_pause();
        else sched_yield();
}
static void lq_release(void) { __atomic_store_n(&lq_lock, 0, __ATOMIC_RELEASE); }

static void ls_max(uint64_t *m, uint64_t v) {
    uint64_t c = __atomic_load_n(m, __ATOMIC_RELAXED);
    while (v > c && !__atomic_compare_exchange_n(m, &c, v, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

static void klog_out(const char *z, size_t n) {   // z: NUL-terminated, n its length
    uint64_t t0 = plat_now_ns();
    sceKernelDebugOutText(0, z);
    uint64_t d = plat_now_ns() - t0;
    __atomic_add_fetch(&ls.klog_n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ls.klog_bytes, n, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ls.klog_ns, d, __ATOMIC_RELAXED);
    if (!lq_writer) __atomic_add_fetch(&ls_spent, d, __ATOMIC_RELAXED);
    ls_max(&ls.klog_max, d);
}

static void file_out(PlatAppend *f, const char *p, size_t n) {
    uint64_t t0 = plat_now_ns();
    plat_append_write(f, p, n);
    uint64_t d = plat_now_ns() - t0;
    __atomic_add_fetch(&ls.file_n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ls.file_bytes, n, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ls.file_ns, d, __ATOMIC_RELAXED);
    if (!lq_writer) __atomic_add_fetch(&ls_spent, d, __ATOMIC_RELAXED);
    ls_max(&ls.file_max, d);
}

// 1 when the line is queued; 0: the caller writes it itself (the writer is not taking lines, or this is a re-entry).
static int lq_put(int sink, const char *p, size_t n) {
    if (!__atomic_load_n(&lq_on, __ATOMIC_ACQUIRE) || lq_in || !n || n > (16u << 10)) return 0;
    lq_in = 1;
    uint64_t t0 = plat_now_ns(), waited = 0;
    uint32_t need = 4 + (uint32_t)((n + 3) & ~(size_t)3);
    for (;;) {
        lq_acquire();
        uint64_t h = lq_head;
        uint32_t at = (uint32_t)(h % LQ_SIZE), to_end = LQ_SIZE - at, pad = to_end < need ? to_end : 0;
        if (h - lq_tail + pad + need <= LQ_SIZE) {
            if (pad) {   // the entry stays in one piece: the end of the ring is skipped
                *(uint32_t *)(void *)(lq + at) = (uint32_t)LQ_PAD << 24 | (pad - 4);
                h += pad, at = 0;
            }
            *(uint32_t *)(void *)(lq + at) = (uint32_t)sink << 24 | (uint32_t)n;
            memcpy(lq + at + 4, p, n);
            h += need;
            __atomic_store_n(&lq_head, h, __ATOMIC_RELEASE);
            if (h - lq_tail > ls.peak) ls.peak = h - lq_tail;
            lq_release();
            break;
        }
        lq_release();
        if (!__atomic_load_n(&lq_on, __ATOMIC_ACQUIRE)) {   // flushed meanwhile: written by the caller
            lq_in = 0;
            return 0;
        }
        if (!waited++) __atomic_add_fetch(&ls.full_n, 1, __ATOMIC_RELAXED);
        struct timespec d = {0, 1000000};
        nanosleep(&d, NULL);
    }
    uint64_t d = plat_now_ns() - t0;
    if (waited) __atomic_add_fetch(&ls.full_ns, d, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ls.put_ns, d, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ls_spent, d, __ATOMIC_RELAXED);
    lq_in = 0;
    return 1;
}

// Takes the queued entries (up to cap bytes) into buf and writes them out; returns the bytes taken, 0 when empty.
static size_t lq_drain(char *buf, size_t cap, char *fbuf, size_t fcap) {
    lq_in = 1;   // a signal handler's line on this thread while it holds the lock: written at once
    lq_acquire();
    uint64_t t = lq_tail, h = lq_head;
    size_t got = 0;
    while (t != h) {
        uint32_t at = (uint32_t)(t % LQ_SIZE), hd = *(const uint32_t *)(const void *)(lq + at), len = hd & 0xffffff;
        uint32_t sz = 4 + ((len + 3) & ~3u);
        if (hd >> 24 != LQ_PAD) {
            if (got + sz > cap) break;
            memcpy(buf + got, lq + at, sz);
            got += sz;
        }
        t += sz;
    }
    if (got) __atomic_store_n(&lq_busy, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&lq_tail, t, __ATOMIC_RELEASE);
    lq_release();
    lq_in = 0;
    size_t fn = 0;
    for (size_t o = 0; o < got;) {
        uint32_t hd = *(const uint32_t *)(const void *)(buf + o), len = hd & 0xffffff, sz = 4 + ((len + 3) & ~3u);
        const char *p = buf + o + 4;
        if (hd >> 24 == LQ_KLOG) {
            char z[1200];
            size_t k = len < sizeof z - 1 ? len : sizeof z - 1;
            memcpy(z, p, k), z[k] = 0;
            klog_out(z, k);
        } else if (hd >> 24 == LQ_FILE && lq_file) {   // the file's lines go out together, in one write
            if (fn + len > fcap) file_out(lq_file, fbuf, fn), fn = 0;
            if (len > fcap) file_out(lq_file, p, len);
            else memcpy(fbuf + fn, p, len), fn += len;
        }
        o += sz;
    }
    if (fn) file_out(lq_file, fbuf, fn);
    if (got) __atomic_store_n(&lq_busy, 0, __ATOMIC_RELEASE);
    return got;
}

uint64_t plat_log_spent_ns(void);   // perf.c (weak there): what logging cost the threads that logged, so far
uint64_t plat_log_spent_ns(void) { return __atomic_load_n(&ls_spent, __ATOMIC_RELAXED); }

static void ls_report(void) {   // once a minute, by the writer (or, synchronous, by whichever thread logs then)
    uint64_t now = plat_now_ns(), t = __atomic_load_n(&ls_t0, __ATOMIC_RELAXED);
    if (!t) {
        __atomic_compare_exchange_n(&ls_t0, &t, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return;
    }
    if (now - t < 60000000000ull || !__atomic_compare_exchange_n(&ls_t0, &t, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    uint64_t kn = __atomic_exchange_n(&ls.klog_n, 0, __ATOMIC_RELAXED), kb = __atomic_exchange_n(&ls.klog_bytes, 0, __ATOMIC_RELAXED);
    uint64_t kt = __atomic_exchange_n(&ls.klog_ns, 0, __ATOMIC_RELAXED), km = __atomic_exchange_n(&ls.klog_max, 0, __ATOMIC_RELAXED);
    uint64_t fn = __atomic_exchange_n(&ls.file_n, 0, __ATOMIC_RELAXED), fb = __atomic_exchange_n(&ls.file_bytes, 0, __ATOMIC_RELAXED);
    uint64_t ft = __atomic_exchange_n(&ls.file_ns, 0, __ATOMIC_RELAXED), fm = __atomic_exchange_n(&ls.file_max, 0, __ATOMIC_RELAXED);
    uint64_t wn = __atomic_exchange_n(&ls.full_n, 0, __ATOMIC_RELAXED), wt = __atomic_exchange_n(&ls.full_ns, 0, __ATOMIC_RELAXED);
    uint64_t dn = __atomic_exchange_n(&ls.direct, 0, __ATOMIC_RELAXED), pk = __atomic_exchange_n(&ls.peak, 0, __ATOMIC_RELAXED);
    char line[480];
    snprintf(line, sizeof line,
             "platform: log writer in %.0f s (MKW_PS5_LOG_ASYNC %d): console log %llu lines, %.1f KiB in %.0f ms (%.1f us a "
             "byte, longest %.1f ms); log file %llu writes, %.1f KiB in %.1f ms (longest %.2f ms); ring peak %.1f KiB, %llu "
             "waits for room (%.1f ms), %llu lines written by their own thread",
             (now - t) / 1e9, __atomic_load_n(&lq_on, __ATOMIC_RELAXED), (unsigned long long)kn, kb / 1024.0, kt / 1e6,
             kb ? kt / 1e3 / (double)kb : 0.0, km / 1e6, (unsigned long long)fn, fb / 1024.0, ft / 1e6, fm / 1e6,
             pk / 1024.0, (unsigned long long)wn, wt / 1e6, (unsigned long long)dn);
    ps5_log(line);
}

static void lq_main(void *arg) {
    (void)arg;
    lq_writer = 1;
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    static char buf[128u << 10], fbuf[64u << 10];
    for (;;) {
        if (!lq_drain(buf, sizeof buf, fbuf, sizeof fbuf)) {
            struct timespec d = {0, 5000000};   // a poll every 5 ms: the callers never pay a wake
            nanosleep(&d, NULL);
        }
        ls_report();
    }
}

static int log_quiet;   // below: MKW_LOG, read at the first line
static void ps5_log_start(void) {
    log_quiet = -1;   // the first line ("PS5 title start") set it before env.txt was read: MKW_LOG again, now set
    const char *e = getenv("MKW_PS5_LOG_ASYNC");
    const char *lv = getenv("MKW_LOG");
    if (!(lv && !strcmp(lv, "verbose")))
        ps5_log("platform: log level quiet: periodic diagnostics are not written (MKW_LOG=verbose writes every line)");
    if (e && !strcmp(e, "0")) return;
    __atomic_store_n(&lq_on, 1, __ATOMIC_RELEASE);   // lines queue from here; the thread writes them once it runs
    if (!plat_thread_spawn(lq_main, NULL, "ps5 log", 256u << 10)) {
        __atomic_store_n(&lq_on, 0, __ATOMIC_RELEASE);
        ps5_log("platform: the log writer thread did not start: lines are written by their own threads");
    }
}

// Everything queued written out, then every later line on its caller's thread (the process is ending). Waits for the
// writer up to 2 s, then writes what is left itself.
void ps5_log_flush(void) {
    if (!__atomic_load_n(&lq_on, __ATOMIC_ACQUIRE)) return;
    if (lq_in) {   // a fatal signal inside lq_put on this thread: the ring's lock may be ours
        __atomic_store_n(&lq_on, 0, __ATOMIC_RELEASE);
        return;
    }
    uint64_t t0 = plat_now_ns();
    while ((__atomic_load_n(&lq_head, __ATOMIC_ACQUIRE) != __atomic_load_n(&lq_tail, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&lq_busy, __ATOMIC_ACQUIRE)) && plat_now_ns() - t0 < 2000000000ull) {
        struct timespec d = {0, 1000000};
        nanosleep(&d, NULL);
    }
    __atomic_store_n(&lq_on, 0, __ATOMIC_RELEASE);
    static volatile int flushing;
    static char buf[64u << 10], fbuf[16u << 10];
    if (!__atomic_exchange_n(&flushing, 1, __ATOMIC_ACQUIRE))
        while (lq_drain(buf, sizeof buf, fbuf, sizeof fbuf)) {}
}

// ---- How much is logged (MKW_LOG, PS5 default quiet; D-100). The console log costs ~25 us a byte even on the writer's
// thread (1.7-2 s of a thread a race minute at the verbose level, lg1) and a system call a line. quiet: the periodic
// diagnostics below are not written (errors, warnings, one-off events and the "frametime: 60 s" line a minute are);
// verbose: every line, as before (tools/ps5/harness.sh asks for it: its summaries read the periodic lines).
static const char *const quiet_drop[] = {
    "vk: ASTC", "vk: GPU memory in", "vk: GPU fence waits", "vk: texture hash", "vk: census", "vk: timeline",
    "vk: replay queue at frame", "vk: depth clears", "vk: textures:", "vk: MapVirtual", "vk: memory short",
    "vk: sparse: page", "vk_exec: pipeline waits", "vk_exec: frame ", "vk_pipeline: gpl:", "vk_pipeline: cache piece",
    "vk_usnap:", "nvn: submits since", "nvn: queue order", "nvn: asynchronous replay", "nvn: acquires since",
    "nvn: DrawMeshTasks", "nvn: CPU-visible", "platform: system calls", "platform: cond waits", "platform: sched_yield",
    "platform: mem stalls", "platform: mprotect,", "platform: log writer", "platform: futex calls",
    "platform: runtime yields", "platform: a system call costs", "platform: CPU over", "platform: mem: pool",
    "kernel: wakes a second", "kernel: guest yields", "kernel: frame ", "dynres:", "game: speed",
    "game: frame step host:", "game: frame step game:", "frametime:   ", "present:", "sdl: audio minute",
    "audio: minute", "input: script", "mem: census", "mem: traffic", "mem:   ", "mem: vram", "mem: write-watch",
    "perf: "};
static int log_quiet = -1;
static uint64_t quiet_n;
static int quiet_drops(const char *p, size_t n) {
    if (log_quiet < 0) {
        const char *e = getenv("MKW_LOG");
        log_quiet = !(e && !strcmp(e, "verbose"));
    }
    if (!log_quiet) return 0;
    if (n >= 6 && !memcmp(p, "[mkw] ", 6)) p += 6, n -= 6;
    if (n >= 7 && !memcmp(p, "[host] ", 7)) p += 7, n -= 7;
    if (n > 10 && !memcmp(p, "display: ", 9) && p[9] >= '0' && p[9] <= '9') goto drop;   // the minute histogram
    for (size_t i = 0; i < sizeof quiet_drop / sizeof *quiet_drop; i++) {
        size_t k = strlen(quiet_drop[i]);
        if (n >= k && !memcmp(p, quiet_drop[i], k)) goto drop;
    }
    return 0;
drop:
    __atomic_add_fetch(&quiet_n, 1, __ATOMIC_RELAXED);
    return 1;
}

// One line to the kernel log (tools/ps5/klog.sh shows it on the Mac), tagged [mkw]; long lines are cut.
void ps5_log(const char *line) {
    char buf[1100];
    size_t n = strlen(line);
    while (n && line[n - 1] == '\n') n--;
    int k = snprintf(buf, sizeof buf, "[mkw] %.*s\n", (int)(n < 1080 ? n : 1080), line);
    if (k <= 0) return;
    if (k >= (int)sizeof buf) k = sizeof buf - 1;
    if (quiet_drops(buf, (size_t)k)) return;
    if (lq_put(LQ_KLOG, buf, (size_t)k)) return;
    __atomic_add_fetch(&ls.direct, 1, __ATOMIC_RELAXED);
    klog_out(buf, (size_t)k);
    if (!lq_in) ls_report();
}

// The log's own lines ("[host] ..."), each tagged [mkw] like ours, so tools/ps5/run-title.py --tag mkw follows them all.
// A partial line (rt_logf without its newline) is held until its end comes.
void ps5_log_raw(const char *p, size_t n) {
    static _Thread_local char line[1100];
    static _Thread_local size_t have;
    for (size_t i = 0; i < n; i++) {
        if (p[i] != '\n' && have < sizeof line - 8) {
            line[have++] = p[i];
            continue;
        }
        if (p[i] != '\n') continue;   // an overlong line: the rest is dropped up to its end
        line[have] = 0;
        char out[1120];
        int k = snprintf(out, sizeof out, "[mkw] %s\n", line);
        have = 0;
        if (k <= 0) continue;
        if (k >= (int)sizeof out) k = sizeof out - 1;
        if (quiet_drops(out, (size_t)k)) continue;
        if (lq_put(LQ_KLOG, out, (size_t)k)) continue;
        __atomic_add_fetch(&ls.direct, 1, __ATOMIC_RELAXED);
        klog_out(out, (size_t)k);
        if (!lq_in) ls_report();
    }
}

// main.c's log file (mkw.log): the same queue, so a line costs its caller a copy.
void ps5_log_file(PlatAppend *f, const char *p, size_t n) {
    if (!lq_file) lq_file = f;
    if (quiet_drops(p, n)) return;
    if (f == lq_file && lq_put(LQ_FILE, p, n)) return;
    file_out(f, p, n);
}

// Before main: the fault handler (lazy direct memory works from the first allocation), and the save folder in the
// title's own directory, where the game's files are (/app0 = /data/homebrew/<title id>: exefs/, romfs.img).
#include <sys/stat.h>
// /app0/game/env.txt: one KEY=value per line (# starts a comment), set before main as a shell would, so runs change
// settings (MKW_SHOTS, MKW_TRACE, ...) without a rebuild; a title gets no environment of its own.
static void env_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq || eq == line) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        char msg[1100];
        snprintf(msg, sizeof msg, "platform: env.txt sets %s=%s", line, eq + 1);
        ps5_log(msg);
    }
    fclose(f);
}

// The console's defaults (D-056) for keys the settings menu does not show, below env.txt (which sets first): what the
// console runs well with. The menu's own rows (FPS 60, RESOLUTION 2160, FRAME_STEP 1, ASYNC_PREEMPT 2, PIPE_PREBUILD 0; D-134) get their PS5
// defaults in cfg.c's table, so the menu keeps them editable and mkw.ini overrides them.
static const char *const ps5_defaults[][2] = {
    {"MKW_MESH_COMPUTE", "1"},     // native mesh shaders stop the GPU (empty workgroups, D-045)
    {"MKW_VRAM_HEADROOM", "0"},    // no look-ahead VMA blocks: memory is shared with the game
    {"MKW_SPARSE_MIB", "1536"},    // world texture tiles (768 left tiles non-resident: blocky terrain)
    {"MKW_GPU_MEM_LIMIT", "4608"},   // the guest grows to 6+ GiB in long Free Roam sessions and the 12 GiB direct pool runs
                                     // dry (run 94 at ~17 min with 5120); 4608 ran Knockout Tour at 0.97x (run 74)
    {"MKW_PIPE_WORKERS", "3"},     // D-070: three pipeline workers, one of them at most on an optimised build
    {"MKW_PIPE_LOW_MAX", "1"},     // (RADV holds a build's memory), so two stay free for what draws wait for
    {"MKW_PIPE_DELTA", "1"},       // D-070: the pipeline cache saved in pieces (the whole-cache save every 20 s
                                   // stopped the game 0.3-1.9 s once memory was short; vk_pipe_delta.c)
    {"MKW_TEX_HASH", "8"},         // hash untracked texture storage at every 8th check: at 1 the replay thread hashed
                                   // ~30 GiB a stats interval and the title idled at 0.3-0.6x (run 88)
    {"MKW_PS5_CRAM", "1"},         // D-077: idle and cold guest memory packed in memory while the pool is short (a Grand
                                   // Prix ran the pool dry in race 4 without it; cr3, gq4-gq7 lasted); "0" turns it off
};

// A packaged title (tools/ps5/make-pkg.sh, docs/PS5_PKG.md) has /app0/game/packaged.txt: /app0 is then a mounted
// image or an installed package, read-only and replaced whole by an update, so what the title writes (profile, mkw.ini,
// logs, caches, the resolution overlay, env.txt) goes to a folder outside it, the file's first line (default
// /data/mkw/game), and the game's files are looked for in the package first, then in that folder (the split layout
// keeps romfs.img there). Without the file, everything stays in /app0/game as before.
// D-106: the folder is made and a file written to it at the start. An installed package's sandbox may differ from a
// folder title's (UNVERIFIED that it sees /data): when the folder cannot be written, /download0/mkw/game (the title's
// download data, downloadDataSize in param.json, 256 MiB) is tried; when neither can, ps5_data_gate says so on the
// screen. The working directory becomes the folder (relative paths: MKW_SHOTS_DIR ".", video.mkwv), TMPDIR its tmp/.
static char data_dir[256] = "/app0/game";
static int packaged = -1;
static int data_errno;   // packaged: 0 when data_dir can be written, else why not (the first candidate's errno)

static void mkdir_p(char *dir) {
    for (char *s = dir + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        mkdir(dir, 0777);
        *s = '/';
    }
    mkdir(dir, 0777);
}

// 0 when a file can be made, written and removed in dir, else errno.
static int dir_writable(const char *dir) {
    char p[300];
    snprintf(p, sizeof p, "%s/.write-probe", dir);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return errno ? errno : EACCES;
    int e = write(fd, "ok\n", 3) == 3 ? 0 : errno ? errno : EIO;
    close(fd);
    unlink(p);
    return e;
}

static void layout(void) {
    if (packaged >= 0) return;
    packaged = 0;
    FILE *f = fopen("/app0/game/packaged.txt", "r");
    if (!f) return;
    char line[200] = "";
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    line[strcspn(line, "\r\n")] = 0;
    char cand[2][256];
    snprintf(cand[0], sizeof cand[0], "%s", line[0] == '/' ? line : "/data/mkw/game");
    snprintf(cand[1], sizeof cand[1], "/download0/mkw/game");
    char msg[600];
    for (int i = 0; i < 2; i++) {
        mkdir_p(cand[i]);
        int e = dir_writable(cand[i]);
        if (!i) data_errno = e;
        if (e) {
            snprintf(msg, sizeof msg, "platform: %s cannot be written (errno %d)", cand[i], e);
            ps5_log(msg);
            continue;
        }
        snprintf(data_dir, sizeof data_dir, "%s", cand[i]);
        data_errno = 0;
        break;
    }
    if (data_errno) snprintf(data_dir, sizeof data_dir, "%s", cand[0]);   // ps5_data_gate tells the player
    else {
        char tmp[300];
        snprintf(tmp, sizeof tmp, "%s/tmp", data_dir);
        mkdir(tmp, 0777);
        setenv("TMPDIR", tmp, 0);
        if (chdir(data_dir)) {
            snprintf(msg, sizeof msg, "platform: chdir %s failed (errno %d)", data_dir, errno);
            ps5_log(msg);
        }
    }
    packaged = 1;
}

// The first of /app0/game/<name> and <data dir>/<name> that exists, as the default of var; with two names (the shader
// pack, then the folder) each is looked for in the package first.
static void packaged_default(const char *var, const char *name, const char *alt) {
    char p[320];
    struct stat st;
    const char *names[2] = {name, alt};
    for (int i = 0; i < 2 * (alt ? 2 : 1); i++) {
        snprintf(p, sizeof p, "%s/%s", i % 2 ? data_dir : "/app0/game", names[i / 2]);
        if (!stat(p, &st)) break;
        snprintf(p, sizeof p, "%s/%s", data_dir, name);   // none: the first name in the data folder (the log names it)
    }
    setenv(var, p, 0);
}

__attribute__((constructor)) static void ps5_start(void) {
    ps5_mem_init();
    layout();
    char profile[320], env[320];
    snprintf(profile, sizeof profile, "%s/profile", data_dir);
    mkdir(profile, 0777);
    setenv("MKW_PROFILE_DIR", profile, 0);
    ps5_log("platform: PS5 title start");
    env_file("/app0/game/env.txt");
    if (packaged) {
        snprintf(env, sizeof env, "%s/env.txt", data_dir);
        env_file(env);   // the console's own settings beat the image's
        packaged_default("MKW_EXEFS", "exefs", NULL);
        packaged_default("MKW_ROMFS", "romfs.img", NULL);
        packaged_default("MKW_SPIRV", "spirv.pak", "spirv");
        char msg[400];
        snprintf(msg, sizeof msg, "platform: packaged title, writable files in %s", data_dir);
        ps5_log(msg);
    }
    for (size_t i = 0; i < sizeof ps5_defaults / sizeof *ps5_defaults; i++) setenv(ps5_defaults[i][0], ps5_defaults[i][1], 0);
    ps5_thread_register("main");
    ps5_log_start();   // the log writer (D-099)
    ps5_sync_init();   // the batched wake's self-test (D-086)
    ps5_syscall_cost_log("start");
    ps5_stacks_start();
    ps5_stats_start();
    ps5_mem_reclaim_start();
    ps5_prof_start();
}

// The packaged title's first start (D-106): before the game starts (main.c), what it needs is checked: the game's
// exefs (main, main.npdm), romfs.img, the prepared shaders (spirv.pak or spirv/) and a folder it can write. Anything
// missing is said on the screen (a panel on black, menu_banner over gfx_window_early's frame) and in a system
// notification, instead of a crash in the boot; the check is made again every two seconds and the game starts as
// soon as everything is there (the split layout's data copied in while it waits). A folder title is not checked.
void menu_banner(const char *text);
void gfx_window_early(void);
void ps5_notify(const char *text);

static size_t gate_line(char *out, size_t cap, size_t n, const char *fmt, const char *a, const char *b) {
    if (n >= cap) return n;
    int k = snprintf(out + n, cap - n, fmt, a, b);
    return k < 0 ? n : n + (size_t)k;
}

static size_t gate_missing(char *out, size_t cap, const char *exefs, const char *romfs) {
    size_t n = 0;
    struct stat st;
    char p[400];
    snprintf(p, sizeof p, "%s/main.npdm", exefs);
    int ex = !stat(p, &st);
    snprintf(p, sizeof p, "%s/main", exefs);
    if (!ex || stat(p, &st)) n = gate_line(out, cap, n, "  - the game's program: %s/main and main.npdm%s\n", exefs, "");
    if (stat(romfs, &st) || !S_ISREG(st.st_mode) || st.st_size < 0x50)
        n = gate_line(out, cap, n, "  - the game's files: %s%s\n", romfs, "");
    const char *sp = getenv("MKW_SPIRV");
    size_t sl = sp ? strlen(sp) : 0;
    if (sl > 4 && !strcmp(sp + sl - 4, ".pak") && stat(sp, &st)) {   // copied in while the title waits: either form
        snprintf(p, sizeof p, "%.*s", (int)(sl - 4), sp);
        if (!stat(p, &st) && S_ISDIR(st.st_mode)) setenv("MKW_SPIRV", p, 1), sp = getenv("MKW_SPIRV");
    }
    if (sp && *sp && stat(sp, &st))
        n = gate_line(out, cap, n, "  - the prepared shaders: %s%s\n", sp, "");
    if (data_errno) {
        char e[32];
        snprintf(e, sizeof e, " (error %d)", data_errno);
        n = gate_line(out, cap, n, "  - a folder for saves and settings: %s cannot be written%s\n", data_dir, e);
    }
    return n;
}

void ps5_data_gate(const char *exefs, const char *romfs) {
    layout();
    if (!packaged) return;
    char what[1400], text[2000];
    for (unsigned round = 0;; round++) {
        size_t n = gate_missing(what, sizeof what, exefs, romfs);
        if (!n) {
            if (round) {
                menu_banner(NULL);
                ps5_log("platform: the title's files are there now; the game starts");
            }
            return;
        }
        snprintf(text, sizeof text,
                 "The game cannot start: files are missing.\n\n%s\n"
                 "Reinstall the full package (build-ps5-pkg.sh --layout full), or for the small package copy\n"
                 "romfs.img and spirv.pak (or spirv/) into %s on the console.\n"
                 "The game starts by itself once they are there. Press the PS button to leave.",
                 what, data_dir);
        menu_banner(text);
        if (!round) {
            ps5_log("platform: the title cannot start, missing:");
            ps5_log(what);
            ps5_notify("The game cannot start: its files are missing (see the screen)");
        }
        for (int i = 0; i < 8; i++) {   // a frame every 250 ms keeps the screen up; the check every 2 s
            gfx_window_early();
            usleep(250000);
        }
    }
}

uintptr_t plat_exe_base(void) {
    Dl_info d;
    return dladdr((void *)plat_exe_base, &d) ? (uintptr_t)d.dli_fbase : 0;
}

int plat_module_of(uintptr_t addr, char *name, size_t cap, uintptr_t *base) {
    Dl_info d;
    if (!dladdr((void *)addr, &d) || !d.dli_fname) return 0;
    const char *n = strrchr(d.dli_fname, '/');
    *base = (uintptr_t)d.dli_fbase;
    return snprintf(name, cap, "%s", n ? n + 1 : d.dli_fname) < (int)cap;
}

// The executable as the runtime sees it: in /app0/game, so exefs/, the log, mkw.ini and the caches sit beside the game's
// files there (the eboot itself is /app0/eboot.bin); in a packaged title, in the writable data folder (layout()).
int plat_exe_path(char *out, size_t cap) {
    layout();
    return snprintf(out, cap, "%s/mkw", data_dir) < (int)cap;
}

size_t plat_getenv(const char *name, char *out, size_t cap) {
    const char *v = getenv(name);
    size_t n = v ? strlen(v) : 0;
    if (!n || n >= cap) return 0;
    memcpy(out, v, n + 1);
    return n;
}

uint32_t plat_thread_id(void) {
    static _Thread_local uint32_t id;
    if (!id) id = (uint32_t)pthread_getthreadid_np();
    return id;
}

int plat_time_zone(char *out, size_t cap) { (void)out, (void)cap; return 0; }
// The system language (SCE_SYSTEM_PARAM_LANG_*, numbered as on the PS4: UNVERIFIED on the PS5) as a BCP-47 tag;
// ov_system.c turns it into the game's language, English for the ones the game lacks.
int sceSystemServiceParamGetInt(int32_t id, int32_t *value);
static const char *system_tag(void) {
    static const char *const map[] = {
        "ja-JP", "en-US", "fr-FR", "es-ES", "de-DE", "it-IT", "nl-NL", "pt-PT", "ru-RU", "ko-KR",      // 0-9
        "zh-TW", "zh-CN", "fi-FI", "sv-SE", "da-DK", "nb-NO", "pl-PL", "pt-BR", "en-GB", "tr-TR",      // 10-19
        "es-419", "ar-AE", "fr-CA", "cs-CZ", "hu-HU", "el-GR", "ro-RO", "th-TH", "vi-VN", "id-ID",     // 20-29
        "uk-UA"};
    static const char *tag;
    if (!tag) {
        int32_t v = -1;
        int r = sceSystemServiceParamGetInt(1, &v);
        tag = !r && v >= 0 && v < (int32_t)(sizeof map / sizeof map[0]) ? map[v] : "en-US";
        char line[80];
        snprintf(line, sizeof line, "platform: system language %d (%#x): %s", v, r, tag);
        ps5_log(line);
    }
    return tag;
}
const char *plat_ui_language(void) { return system_tag(); }
const char *plat_user_locale(void) { return system_tag(); }
int plat_font_path(const char *lang, char *out, size_t cap) { (void)lang, (void)out, (void)cap; return 0; }

int plat_os_version(char *out, size_t cap) {
    struct ps5_kernel_sw_version v = {.size = sizeof v};
    if (sceKernelGetSystemSwVersion(&v)) return snprintf(out, cap, "PS5") < (int)cap;
    return snprintf(out, cap, "PS5 (system software %.*s)", (int)sizeof v.text, v.text) < (int)cap;
}

int plat_stderr_path(char *out, size_t cap) { (void)out, (void)cap; return 0; }

// ---- process

// A title that calls exit() is killed with SIGSYS, which the console records as a crash (report, notification). So
// the title stops here and logs "done"; tools/ps5/run-title.py then ends it through the control service.
_Noreturn void plat_exit(int code) {
    ps5_log_flush();   // what the writer still holds goes out before "done"
    fflush(stdout);
    fflush(stderr);
    char line[64];
    snprintf(line, sizeof line, "exit %d", code);
    ps5_log(line);
    ps5_log("done");
    for (;;) sleep(3600);
}

int plat_setenv(const char *name, const char *value) {
    return (value && *value ? setenv(name, value, 1) : unsetenv(name)) == 0;
}

uint32_t plat_process_id(void) { return (uint32_t)getpid(); }

int plat_process_alive(uint32_t pid) { return pid == (uint32_t)getpid(); }

uint64_t plat_process_cpu_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// From the first call (main's start, nearly: boot asks early).
uint64_t plat_process_uptime_ns(void) {
    static uint64_t start;
    uint64_t now = plat_now_ns();
    if (!start) start = now;
    return now - start;
}

uint64_t plat_unix_time_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

void plat_local_time(struct tm *out) {
    time_t t = time(NULL);
    localtime_r(&t, out);
}

#define PLAT_TIME_MAX 32535215999ll

int plat_localtime(int64_t unix_s, struct tm *out) {
    time_t t = (time_t)unix_s;
    return unix_s >= 0 && unix_s <= PLAT_TIME_MAX && localtime_r(&t, out) != NULL;
}

int plat_gmtime(int64_t unix_s, struct tm *out) {
    time_t t = (time_t)unix_s;
    return unix_s >= 0 && unix_s <= PLAT_TIME_MAX && gmtime_r(&t, out) != NULL;
}

// The local zone's offset from what localtime_r says about now (the console keeps its zone in its settings).
long plat_tz_west(void) {
    time_t t = time(NULL);
    struct tm l;
    if (!localtime_r(&t, &l)) return 0;
    return -(long)l.tm_gmtoff + (l.tm_isdst > 0 ? 3600 : 0);
}

int plat_run_self(const char *env_name, const char *env_value, char *out, size_t cap, uint32_t timeout_ms) {
    (void)env_name, (void)env_value, (void)timeout_ms;
    if (cap) out[0] = 0;
    return -1;
}

int plat_random(void *out, size_t n) {
    arc4random_buf(out, n);
    return 1;
}

// ---- desktop, libraries: none in a title.
int plat_clipboard_set(const char *utf8) { (void)utf8; return 0; }
int plat_open_folder(const char *path) { (void)path; return 0; }
int plat_desktop_shortcut(const char *name, const char *exe, const char *dir, char *out, size_t cap) {
    (void)name, (void)exe, (void)dir, (void)out, (void)cap;
    return 0;
}
void *plat_lib_open(const char *name) { (void)name; return NULL; }
void *plat_lib_sym(void *lib, const char *name) { (void)lib, (void)name; return NULL; }

// ---- machine load: the process's CPU time over wall time, direct memory backed so far.
struct PlatLoad {
    uint64_t wall, proc;
};

PlatLoad *plat_load_open(const uint8_t *gpu_luid) {
    (void)gpu_luid;
    return calloc(1, sizeof(PlatLoad));
}

void plat_load_close(PlatLoad *l) { free(l); }

void plat_cpu_load(PlatLoad *l, float *total_pct, float *proc_pct, float *temp_c) {
    *total_pct = *proc_pct = *temp_c = -1;
    if (!l) return;
    uint64_t w = plat_now_ns(), p = plat_process_cpu_ns(), n = plat_cpu_count();
    if (l->wall && w > l->wall) *proc_pct = *total_pct = (float)(100.0 * (double)(p - l->proc) / ((double)(w - l->wall) * (double)n));
    l->wall = w, l->proc = p;
}

// The GPU's own memory: none apart (unified memory; vk_mem's budget comes from the pool, D-054). 0: unknown.
uint64_t plat_gpu_vram_mib(uint32_t vendor, uint32_t device, const uint8_t *luid) {
    (void)vendor, (void)device, (void)luid;
    return 0;
}

void plat_gpu_load(PlatLoad *l, float *load_pct, float *vram_used_mb) {
    (void)l;
    *load_pct = *vram_used_mb = -1;
}

void plat_mem_info(float *used_mb, float *total_mb, float *proc_mb) {
    *total_mb = (float)(sceKernelGetDirectMemorySize() >> 20);
    *used_mb = *proc_mb = (float)(ps5_mem_backed() >> 20);
}

void plat_process_memory(uint64_t *resident, uint64_t *private_bytes) {
    size_t flex = 0, avail = 0;
    sceKernelConfiguredFlexibleMemorySize(&flex);
    sceKernelAvailableFlexibleMemorySize(&avail);
    *private_bytes = (uint64_t)ps5_mem_backed();
    *resident = *private_bytes + (flex > avail ? flex - avail : 0);
}

int64_t plat_threads_cpu_ns_named(const char *name) { (void)name; return -1; }
