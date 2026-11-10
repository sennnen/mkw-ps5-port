/* boot: start the game on a POSIX host (the Mac) the way Horizon starts it, with every module
 * lifted: place rtld, main, subsdk0 and sdk contiguously, call rtld's entry, and let it run. The
 * runtime aborts at the first thing it does not implement, naming it; that is the work list.
 *
 *   boot <exefs dir>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "nvn_sparse.h"
#include "rt.h"
#include "shaders.h"

/* Time limit (MKW_SECONDS, default 60): report what every thread is doing, then exit. A game that
 * runs or waits forever would otherwise never return. */
static unsigned watchdog_seconds = 60;
static void *watchdog(void *p) {
    (void)p;
    unsigned s = watchdog_seconds;
    for (unsigned t = 10; t < s; t += 10) {
        host_sleep_ns(10ull * 1000000000ull);
        GuestThread *m = thread_at(0);
        rt_log("watchdog %u s: %llu SVCs, %llu IPC requests, RomFS %llu reads / %llu MB; main thread near %s", t,
               (unsigned long long)rt_stat_svcs, (unsigned long long)rt_stat_ipc, (unsigned long long)rt_stat_romfs_reads,
               (unsigned long long)(rt_stat_romfs_bytes >> 20), m && m->c ? module_symbolize(m->c->x[30]) : "?");
        if (rt_profile && t % 60 == 0) sched_profile_report();  /* cumulative; a run may end before the last report */
        nvnvk_hang_check();
        if (t >= 40) sched_sample_running();  /* where each thread holding a core is (a thread stuck in a driver call shows here) */
        char top[256] = "";
        for (int k = 0, n = 0; k < 256; k++)
            if (rt_stat_svc_by_number[k] > 100) n += snprintf(top + n, sizeof top - (size_t)n, " 0x%02x:%llu", k, (unsigned long long)rt_stat_svc_by_number[k]);
        rt_log("  SVCs by number:%s", top);
        thread_dump(1);
        for (int k = 0; k < 16 && rt_sleep_stats[k].lr; k++)
            if (rt_sleep_stats[k].count > 100)
                rt_log("  SleepThread from %s: %llu calls, last %lld ns", module_symbolize(rt_sleep_stats[k].lr),
                       (unsigned long long)rt_sleep_stats[k].count, (long long)rt_sleep_stats[k].last_ns);
    }
    host_sleep_ns((uint64_t)(s % 10 ? s % 10 : 10) * 1000000000ull);
    sched_sample_running();
    sched_profile_report();
    rt_log("watchdog: native calls:");
    native_dump_counts();
    nvn_report_conditional();
    ft_dump_stats();
    shaders_report();
    rt_log("watchdog: %u s elapsed; thread states:", s);
    thread_dump_all();
    rt_log("watchdog: exiting");
    host_exit(0);
}

uintptr_t rt_mem_offset = 0;
uint64_t rt_image_base = 0;

#define MODULES(X) X(rtld) X(main) X(subsdk0) X(sdk)
#define DECL(m) extern const RtFunction mkw_functable_##m[]; extern const unsigned long mkw_functable_##m##_count; extern uint64_t mkw_base_##m;
MODULES(DECL)

static void *read_or_die(const char *dir, const char *name, size_t *len) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    void *f = host_read_file(path, len);
    if (!f) rt_fatal("cannot read %s", path);
    return f;
}

/* Boot the game from an exefs directory (rtld, main, subsdk0, sdk, main.npdm; the RomFS is the
 * sibling "romfs" directory). Stops after `seconds` with a report of every thread (0: no limit). */
int boot_main(const char *dir, unsigned seconds) {
    watchdog_seconds = seconds;
    const uint64_t span = 16ull << 30;
    uint8_t *res = host_reserve(span);
    if (!res) rt_fatal("cannot reserve 16 GiB below 2^39");
    mem_init((uint64_t)(uintptr_t)res, span);

    const char *names[4] = {"rtld", "main", "subsdk0", "sdk"};
    void *files[4];
    size_t lens[4];
    uint64_t total = 0;
    for (int i = 0; i < 4; i++) {
        files[i] = read_or_die(dir, names[i], &lens[i]);
        total += nso_image_size(files[i], lens[i]);
    }
    uint64_t at = mem_alloc(total, 0x200000, MS_FREE, MP_NONE);
    Module mods[4];
    for (int i = 0; i < 4; i++) {
        if (nso_load(files[i], lens[i], at, names[i], &mods[i])) rt_fatal("cannot load %s", names[i]);
        free(files[i]);
        rt_log("loaded %-8s at 0x%llx size 0x%llx", names[i], (unsigned long long)mods[i].base, (unsigned long long)mods[i].size);
        at += mods[i].size;
    }
    mkw_base_rtld = mods[0].base;
    mkw_base_main = mods[1].base;
    mkw_base_subsdk0 = mods[2].base;
    mkw_base_sdk = mods[3].base;
    for (int i = 0; i < 4; i++) ft_module(names[i], mods[i].base, mods[i].size);
    ft_register("rtld", mods[0].base, mkw_functable_rtld, mkw_functable_rtld_count);
    ft_register("main", mods[1].base, mkw_functable_main, mkw_functable_main_count);
    ft_register("subsdk0", mods[2].base, mkw_functable_subsdk0, mkw_functable_subsdk0_count);
    ft_register("sdk", mods[3].base, mkw_functable_sdk, mkw_functable_sdk_count);
    gfx_install();  /* after the lifted tables: overrides replace their entries */
    hid_install();
    trace_install();
    store_watch_init();

    /* Main thread, as the NPDM describes it: priority, core, stack size; plus its thread-local
     * region (TPIDRRO_EL0). */
    size_t nlen;
    void *nf = read_or_die(dir, "main.npdm", &nlen);
    Npdm npdm;
    if (npdm_parse(nf, nlen, &npdm)) rt_fatal("main.npdm: not a META header");
    rt_npdm = npdm;
    /* RomFS: an image next to the exefs (romfs.img, as streamed to the console) or the extracted
     * directory. */
    {
        uint8_t probe;
        snprintf(rt_romfs_dir, sizeof rt_romfs_dir, "%s/../romfs.img", dir);
        if (host_read_at(rt_romfs_dir, 0, &probe, 1) != 1) snprintf(rt_romfs_dir, sizeof rt_romfs_dir, "%s/../romfs", dir);
        /* Save data: MKW_SAVE_DIR, or a "save" directory next to the exefs (outside the repo). */
        const char *sd = getenv("MKW_SAVE_DIR");
        if (sd && *sd) snprintf(rt_save_dir, sizeof rt_save_dir, "%s", sd);
        else snprintf(rt_save_dir, sizeof rt_save_dir, "%s/../save", dir);
    }
    free(nf);
    shaders_init(dir);
    rt_log("main thread: priority %d, core %d, stack 0x%x", npdm.main_priority, npdm.main_core, npdm.main_stack_size);
    const uint64_t stack_size = npdm.main_stack_size;
    uint64_t stack = mem_alloc(stack_size, 0x4000, MS_STACK, MP_R | MP_W);
    static CpuState c;
    GuestThread *t = thread_new(npdm.main_priority, npdm.main_core, &c);
    t->started = 1;
    c.x[0] = 0;
    c.x[1] = t->handle;  /* the main thread's own handle */
    c.sp = stack + stack_size;
    c.tpidrro_el0 = t->tlr = thread_tlr_alloc();
    thread_set_current(t);
    sched_acquire(t);
    host_install_crash_handler();
    host_thread_started();
    rt_thread_enter(&c);
    GuestFn entry = ft_lookup(mods[0].base);
    pthread_t wd;
    if (watchdog_seconds) pthread_create(&wd, 0, watchdog, 0);
    /* Profiler: MKW_PROFILE=1, or a file "profile.txt" next to the exefs (how the PS5 title is told). */
    {
        char flag[512];
        /* env.txt (the PS5 has no environment): KEY=value lines, set before anything reads them;
         * a variable already set wins. For diagnostics without a rebuild. */
        snprintf(flag, sizeof flag, "%s/../env.txt", dir);
        {
            size_t n;
            char *e = host_read_file(flag, &n);
            for (size_t i = 0; e && i < n;) {
                size_t j = i;
                while (j < n && e[j] != '\n' && e[j] != '\r') j++;
                char line[256];
                size_t len = j - i < sizeof line - 1 ? j - i : sizeof line - 1;
                memcpy(line, e + i, len);
                line[len] = 0;
                char *eq = strchr(line, '=');
                if (eq && line[0] != '#') {
                    *eq = 0;
                    if (!getenv(line)) { setenv(line, eq + 1, 1); rt_log("env.txt: %s=%s", line, eq + 1); }
                }
                i = j + 1;
            }
            free(e);
        }
        snprintf(flag, sizeof flag, "%s/../profile.txt", dir);
        char probe;
        rt_profile = (getenv("MKW_PROFILE") && *getenv("MKW_PROFILE") == '1') || host_read_at(flag, 0, &probe, 1) >= 0;
        snprintf(flag, sizeof flag, "%s/../eagerheap.txt", dir);
        rt_eager_heap = (getenv("MKW_EAGER_HEAP") && *getenv("MKW_EAGER_HEAP") == '1') || host_read_at(flag, 0, &probe, 1) >= 0;
        snprintf(flag, sizeof flag, "%s/../draws.txt", dir);
        rt_draws = (getenv("MKW_DRAWS") && *getenv("MKW_DRAWS") == '1') || host_read_at(flag, 0, &probe, 1) >= 0;
        if (rt_draws) rt_log("draws: executed (draw path v1, D-035)");
        /* framedump.txt (the PS5 has no environment): presented frames written to <game>/frames. */
        snprintf(flag, sizeof flag, "%s/../framedump.txt", dir);
        if (!getenv("MKW_FRAME_DUMP") && host_read_at(flag, 0, &probe, 1) >= 0) {
            static char fd[512];
            snprintf(fd, sizeof fd, "%s/../frames", dir);
            setenv("MKW_FRAME_DUMP", fd, 1);
            setenv("MKW_FRAME_DUMP_EVERY", "600", 0);  /* env.txt may choose another */
            rt_log("frames: dumping every 600th presented frame to %s", fd);
            /* framedumptargets.txt: every render target drawn into as well (large: a few frames only). */
            snprintf(flag, sizeof flag, "%s/../framedumptargets.txt", dir);
            if (host_read_at(flag, 0, &probe, 1) >= 0) setenv("MKW_FRAME_DUMP_TARGETS", "1", 1);
        }
        /* skipcs.txt (diagnostics on the PS5): compute cache entries not to run, as MKW_SKIP_CS. */
        snprintf(flag, sizeof flag, "%s/../skipcs.txt", dir);
        if (!getenv("MKW_SKIP_CS")) {
            static char sk[512];
            long n = host_read_at(flag, 0, sk, sizeof sk - 1);
            if (n > 0) {
                sk[n] = 0;
                for (long i = 0; i < n; i++) if (sk[i] == '\n' || sk[i] == '\r' || sk[i] == ' ') sk[i] = ',';
                setenv("MKW_SKIP_CS", sk, 1);
                rt_log("compute entries skipped: %s", sk);
            }
        }
        /* Renderer speed switches (D-043). frames.txt: frames in flight, as MKW_FRAMES_IN_FLIGHT (1 waits
         * for the GPU at every submit: the renderer before D-043, and exact GPU-failure reports).
         * uboinplace.txt: uniform buffers bound where the game wrote them instead of copied when the
         * submit is replayed, as MKW_UBO_IN_PLACE=1. */
        snprintf(flag, sizeof flag, "%s/../frames.txt", dir);
        if (!getenv("MKW_FRAMES_IN_FLIGHT")) {
            static char fr[8];
            long n = host_read_at(flag, 0, fr, sizeof fr - 1);
            if (n > 0 && fr[0] >= '1' && fr[0] <= '9') {
                fr[1] = 0;
                setenv("MKW_FRAMES_IN_FLIGHT", fr, 1);
                rt_log("frames in flight: %s (frames.txt)", fr);
            }
        }
        /* gpumarks.txt: how finely the GPU marks its progress for the failure report, as MKW_GPU_MARKS
         * (0 none, 1 submits, 2 and dispatches, 3 and mesh draws: slow). */
        snprintf(flag, sizeof flag, "%s/../gpumarks.txt", dir);
        if (!getenv("MKW_GPU_MARKS")) {
            static char gm[8];
            long n = host_read_at(flag, 0, gm, sizeof gm - 1);
            if (n > 0 && gm[0] >= '0' && gm[0] <= '3') {
                gm[1] = 0;
                setenv("MKW_GPU_MARKS", gm, 1);
                rt_log("GPU progress marks: level %s (gpumarks.txt)", gm);
            }
        }
        snprintf(flag, sizeof flag, "%s/../uboinplace.txt", dir);
        if (!getenv("MKW_UBO_IN_PLACE") && host_read_at(flag, 0, &probe, 1) >= 0) {
            setenv("MKW_UBO_IN_PLACE", "1", 1);
            rt_log("uniform buffers bound in place (uboinplace.txt)");
        }
        /* nomesh.txt: mesh-shader draws off, VK_EXT_mesh_shader not enabled (MKW_NO_MESH, D-045);
         * meshlog.txt: MKW_MESH_LOG=20; skipmesh.txt: mesh cache entries not to draw (MKW_SKIP_MESH;
         * -1 = all, the extension stays on). */
        /* norcond.txt: conditional rendering not evaluated (everything drawn, as before D-053). */
        snprintf(flag, sizeof flag, "%s/../norcond.txt", dir);
        if (!getenv("MKW_NO_RCOND") && host_read_at(flag, 0, &probe, 1) >= 0) setenv("MKW_NO_RCOND", "1", 1);
        snprintf(flag, sizeof flag, "%s/../meshdebug.txt", dir);
        if (!getenv("MKW_MESH_DEBUG")) {
            char md[8] = "";
            long n = host_read_at(flag, 0, md, sizeof md - 1);
            if (n > 0) { md[n] = 0; setenv("MKW_MESH_DEBUG", md, 1); rt_log("mesh debug mode %s (meshdebug.txt)", md); }
        }
        snprintf(flag, sizeof flag, "%s/../meshno32.txt", dir);
        if (!getenv("MKW_MESH_NO32") && host_read_at(flag, 0, &probe, 1) >= 0) setenv("MKW_MESH_NO32", "1", 1);
        snprintf(flag, sizeof flag, "%s/../nomesh.txt", dir);
        if (!getenv("MKW_NO_MESH") && host_read_at(flag, 0, &probe, 1) >= 0) {
            setenv("MKW_NO_MESH", "1", 1);
            rt_log("mesh-shader draws: off (nomesh.txt)");
        }
        /* D-046 switches, for telling the two new modes apart on the console: provokingfirst.txt
         * (MKW_PROVOKING_FIRST: flat inputs from the first vertex, Vulkan's default) and
         * nofloatpreserve.txt (MKW_NO_FLOAT_PRESERVE: shaders without SignedZeroInfNanPreserve). */
        snprintf(flag, sizeof flag, "%s/../provokingfirst.txt", dir);
        if (!getenv("MKW_PROVOKING_FIRST") && host_read_at(flag, 0, &probe, 1) >= 0) {
            setenv("MKW_PROVOKING_FIRST", "1", 1);
            rt_log("provoking vertex: first (provokingfirst.txt)");
        }
        snprintf(flag, sizeof flag, "%s/../nofloatpreserve.txt", dir);
        if (!getenv("MKW_NO_FLOAT_PRESERVE") && host_read_at(flag, 0, &probe, 1) >= 0) {
            setenv("MKW_NO_FLOAT_PRESERVE", "1", 1);
            rt_log("float controls: removed from shaders (nofloatpreserve.txt)");
        }
        snprintf(flag, sizeof flag, "%s/../meshlog.txt", dir);  /* the first 20 mesh program combinations described (MKW_MESH_LOG) */
        if (!getenv("MKW_MESH_LOG") && host_read_at(flag, 0, &probe, 1) >= 0) setenv("MKW_MESH_LOG", "20", 1);
        snprintf(flag, sizeof flag, "%s/../skipmesh.txt", dir);
        if (!getenv("MKW_SKIP_MESH")) {
            static char sk[512];
            long n = host_read_at(flag, 0, sk, sizeof sk - 1);
            if (n > 0) {
                sk[n] = 0;
                for (long i = 0; i < n; i++) if (sk[i] == '\n' || sk[i] == '\r' || sk[i] == ' ') sk[i] = ',';
                setenv("MKW_SKIP_MESH", sk, 1);
                rt_log("mesh entries skipped: %s", sk);
            }
        }
        if (!getenv("MKW_PIPELINE_CACHE")) {  /* compiled pipelines kept between runs (nvn_vk.c) */
            static char pc[512];
            snprintf(pc, sizeof pc, "%s/../pipelines.bin", dir);
            setenv("MKW_PIPELINE_CACHE", pc, 1);
        }
        /* input.txt: a scripted input for player 1 (runtime/hid.c), for runs without a controller. */
        snprintf(flag, sizeof flag, "%s/../input.txt", dir);
        if (!getenv("MKW_INPUT_SCRIPT")) {
            size_t n;
            char *script = host_read_file(flag, &n);
            if (script) {
                static char buf[4096];
                snprintf(buf, sizeof buf, "%.*s", (int)n, script);
                free(script);
                setenv("MKW_INPUT_SCRIPT", buf, 1);
            }
        }
        /* Sparse textures (D-051, runtime/nvn_sparse.c): nosparse.txt / MKW_NO_SPARSE=1 switch the path
         * off (as before D-051); sparse.txt holds MKW_SPARSE_BUDGET ("<MB in all>[,<MB per image>[,<ms per frame>]]"). */
        snprintf(flag, sizeof flag, "%s/../nosparse.txt", dir);
        if ((getenv("MKW_NO_SPARSE") && *getenv("MKW_NO_SPARSE") == '1') || host_read_at(flag, 0, &probe, 1) >= 0) {
            nvnsp_set_enabled(0);
            rt_log("sparse textures: path off (nosparse)");
        }
        snprintf(flag, sizeof flag, "%s/../sparse.txt", dir);
        if (!getenv("MKW_SPARSE_BUDGET")) {
            static char sb[64];
            long n = host_read_at(flag, 0, sb, sizeof sb - 1);
            if (n > 0) {
                sb[n] = 0;
                for (long i = 0; i < n; i++) if (sb[i] == '\n' || sb[i] == '\r' || sb[i] == ' ') sb[i] = i + 1 < n && sb[i + 1] > ' ' ? ',' : 0;
                setenv("MKW_SPARSE_BUDGET", sb, 1);
                rt_log("sparse textures: budget %s (sparse.txt)", sb);
            }
        }
        /* nullaudio.txt: RequestUpdate answered as before D-047 (nothing mixed, no voice progress). */
        snprintf(flag, sizeof flag, "%s/../nullaudio.txt", dir);
        rt_null_audio = (getenv("MKW_NULL_AUDIO") && *getenv("MKW_NULL_AUDIO") == '1') || host_read_at(flag, 0, &probe, 1) >= 0;
        if (rt_null_audio) rt_log("audio: null renderer (nullaudio.txt)");
        /* noaudio.txt: the system audio output stays closed (runtime/audio_renderer.c, D-047). */
        snprintf(flag, sizeof flag, "%s/../noaudio.txt", dir);
        if (!getenv("MKW_NO_AUDIO") && host_read_at(flag, 0, &probe, 1) >= 0) setenv("MKW_NO_AUDIO", "1", 1);
        snprintf(flag, sizeof flag, "%s/../verbose.txt", dir);
        rt_verbose = (getenv("MKW_VERBOSE") && *getenv("MKW_VERBOSE") == '1') || host_read_at(flag, 0, &probe, 1) >= 0;
        sched_profile_start();
    }
    rt_log("calling rtld entry");
    entry(&c);
    rt_fatal("rtld returned");
}

#ifndef MKW_BOOT_NO_MAIN
int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: boot <exefs dir>\n"); return 2; }
    const char *e = getenv("MKW_SECONDS");
    return boot_main(argv[1], e && *e ? (unsigned)atoi(e) : 60);
}
#endif
