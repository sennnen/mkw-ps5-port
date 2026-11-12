// PS5 implementation of platform.h, the process, time, environment and the system's state (linux_sys.c's part), and
// the console log. A title has no /proc, no other processes, no desktop and no dynamic libraries of its own: those
// answer "unknown". Ours (D-054).
#include <dlfcn.h>
#include <errno.h>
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

// One line to the kernel log (tools/ps5/klog.sh shows it on the Mac), tagged [mkw]; long lines are cut.
void ps5_log(const char *line) {
    char buf[1100];
    size_t n = strlen(line);
    while (n && line[n - 1] == '\n') n--;
    snprintf(buf, sizeof buf, "[mkw] %.*s\n", (int)(n < 1080 ? n : 1080), line);
    sceKernelDebugOutText(0, buf);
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
        snprintf(out, sizeof out, "[mkw] %s\n", line);
        sceKernelDebugOutText(0, out);
        have = 0;
    }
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
// console runs well with. The menu's own rows (FPS 30, RESOLUTION 1440, ASYNC_PREEMPT 2, PIPE_PREBUILD 0) get their PS5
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
// image, maybe read-only and replaced whole by an update, so what the title writes (profile, mkw.ini, logs, caches,
// the resolution overlay, env.txt) goes to a folder on /data, the file's first line (default /data/mkw/game), and the
// game's files are looked for in the image first, then in that folder (romfs.img is too big for most images).
// Without the file, everything stays in /app0/game as before.
static char data_dir[256] = "/app0/game";
static int packaged = -1;

static void layout(void) {
    if (packaged >= 0) return;
    packaged = 0;
    FILE *f = fopen("/app0/game/packaged.txt", "r");
    if (!f) return;
    char line[200] = "";
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    line[strcspn(line, "\r\n")] = 0;
    snprintf(data_dir, sizeof data_dir, "%s", line[0] == '/' ? line : "/data/mkw/game");
    for (char *s = data_dir + 1; *s; s++) {   // mkdir -p
        if (*s != '/') continue;
        *s = 0;
        mkdir(data_dir, 0777);
        *s = '/';
    }
    mkdir(data_dir, 0777);
    packaged = 1;
}

// The first of /app0/game/<name> and <data dir>/<name> that exists, as the default of var.
static void packaged_default(const char *var, const char *name) {
    char p[320];
    struct stat st;
    snprintf(p, sizeof p, "/app0/game/%s", name);
    if (stat(p, &st)) snprintf(p, sizeof p, "%s/%s", data_dir, name);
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
        packaged_default("MKW_EXEFS", "exefs");
        packaged_default("MKW_ROMFS", "romfs.img");
        packaged_default("MKW_SPIRV", "spirv");
        char msg[400];
        snprintf(msg, sizeof msg, "platform: packaged title, writable files in %s", data_dir);
        ps5_log(msg);
    }
    for (size_t i = 0; i < sizeof ps5_defaults / sizeof *ps5_defaults; i++) setenv(ps5_defaults[i][0], ps5_defaults[i][1], 0);
    ps5_thread_register("main");
    ps5_sync_init();   // the batched wake's self-test (D-086)
    ps5_syscall_cost_log("start");
    ps5_stacks_start();
    ps5_stats_start();
    ps5_mem_reclaim_start();
    ps5_prof_start();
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
