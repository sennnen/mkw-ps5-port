// The offline pipeline bake (D-107): the title's own pipeline code (mkwr/runtime/gfx/vk/pipe, gfx_shader.c,
// vk_device.c, cfg.c: compiled from the same files, as on the PS5: -D__PROSPERO__ selects the console's defaults)
// run on Linux against RADV's PS5 host model (tools/ps5/build-radv-host.sh: the console's GPU description, the same
// build id), headless, with MKW_PIPE_WARM=bake: every recorded pipeline is created once, so the VkPipelineCache holds
// what the console would compile, keyed as the console keys it. Written: pipeline-cache.bin (the cache),
// pipeline-vsouts.bin (the unions it was made with), pipeline-keys.bin. tools/ps5/bake-pipelines.sh packs them into
// the seed. Ours.
//
//   pipebake --spirv DIR --keys DIR --out DIR
//     --keys DIR: pipeline-cache.seed.keys (and .use, .vsouts) from tools/ps5/harvest-pipelines.sh
//   pipebake --spirv DIR --test-keys DIR [--n N]
//     a key file of N made-up pipelines (the first N vertex and fragment programs paired, one RGBA8 target): to try
//     the bake without a console's keys (game-derived like the SPIR-V: outside the repository)
//
// What is not the title's: pipebake_stubs.c, for the parts of the runtime a headless bake does not run (window,
// texture pool, memory, diagnostics) and the log, which goes to stderr.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "vk.h"
#include "platform/platform.h"
#include "vk_pipe_internal.h"
#include <dirent.h>

#include "pipebake_ps5_defaults.h"   // generated from platform/ps5_sys.c's ps5_defaults (bake-pipelines.sh)

int vk_pipeline_warm_wait(uint32_t *baked, uint32_t *failed, uint32_t *dropped, uint32_t *known);

static int stage_of(const char *dir, const char *name, char *stage) {
    char p[4096];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    char buf[256] = "";
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *q = strstr(buf, "\"stage\": \"");
    return q && sscanf(q + 10, "%7[a-z]", stage) == 1;
}

static int hexkey(const char *name, uint8_t out[32]) {
    for (int i = 0; i < 32; i++)
        if (sscanf(name + 2 * i, "%2hhx", &out[i]) != 1) return 0;
    return name[64] == '.';
}

static int test_keys(const char *spirv, const char *dir, int n) {
    DIR *d = opendir(spirv);
    if (!d) return 1;
    static uint8_t vs[4096][32], fs[4096][32];
    int nv = 0, nf = 0;
    struct dirent *e;
    while ((e = readdir(d)) && (nv < n || nf < n)) {
        size_t l = strlen(e->d_name);
        char st[8];
        if (l != 64 + 9 || strcmp(e->d_name + 64, ".res.json") || !stage_of(spirv, e->d_name, st)) continue;
        if (!strcmp(st, "vs") && nv < n && nv < 4096) nv += hexkey(e->d_name, vs[nv]);
        else if (!strcmp(st, "ps") && nf < n && nf < 4096) nf += hexkey(e->d_name, fs[nf]);
    }
    closedir(d);
    char p[4096];
    snprintf(p, sizeof p, "%s/pipeline-cache.seed.keys", dir);
    FILE *f = fopen(p, "wb");
    if (!f) return 1;
    KeysHeader h = {{'M', 'K', 'W', '_', 'P', 'K', 'E', 'Y'}, KEYS_VERSION, sizeof(KeyRec)};
    fwrite(&h, sizeof h, 1, f);
    int m = nv < nf ? nv : nf;
    for (int i = 0; i < m; i++) {
        KeyRec r;
        memset(&r, 0, sizeof r);
        memcpy(r.vs, vs[i], 32), memcpy(r.fs, fs[i], 32), r.has_fs = 1;
        vk_pipe_state_defaults(&r.s);
        r.s.color_fmt[0] = 0x25;   // NVN_FORMAT_RGBA8
        fwrite(&r, sizeof r, 1, f);
    }
    fclose(f);
    fprintf(stderr, "pipebake: %d test records in %s\n", m, p);
    return m ? 0 : 1;
}

static void need(const char *what, const char *v) {
    if (!v) {
        fprintf(stderr, "pipebake: %s missing\nusage: pipebake --spirv DIR --keys DIR --out DIR\n", what);
        exit(2);
    }
}

int main(int argc, char **argv) {
    const char *spirv = NULL, *keys = NULL, *out = NULL, *test = NULL;
    int n = 200;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--spirv")) spirv = argv[i + 1];
        else if (!strcmp(argv[i], "--keys")) keys = argv[i + 1];
        else if (!strcmp(argv[i], "--out")) out = argv[i + 1];
        else if (!strcmp(argv[i], "--test-keys")) test = argv[i + 1];
        else if (!strcmp(argv[i], "--n")) n = atoi(argv[i + 1]);
    }
    if (test) return need("--spirv", spirv), test_keys(spirv, test, n);
    need("--spirv", spirv), need("--keys", keys), need("--out", out);
    char cache[4096];
    snprintf(cache, sizeof cache, "%s/pipeline-cache.bin", out);
    // The console's environment: ps5_sys.c's defaults, then what this run is
    for (size_t i = 0; i < sizeof pipebake_ps5_defaults / sizeof *pipebake_ps5_defaults; i++)
        setenv(pipebake_ps5_defaults[i][0], pipebake_ps5_defaults[i][1], 0);
    setenv("MKW_SPIRV", spirv, 1);
    setenv("MKW_PIPELINE_CACHE", cache, 1);
    setenv("MKW_PIPE_SEED", keys, 1);   // its .keys, .use and .vsouts are taken: this folder has none of its own
    setenv("MKW_PIPE_PREBUILD", "0", 1);
    setenv("MKW_PIPE_WARM", "bake", 1);
    setenv("MKW_PIPE_WARM_MS", "1000000", 1);
    setenv("MKW_PIPE_DELTA", "0", 1);    // the cache is written whole at the end
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);   // RADV's own disk cache: not wanted, not shipped
    cfg_init();
    vk_pipeline_async_enable();
    vk_pipeline_prewarm();   // the device (vk_device.c, as on the console), the keys, the bake's thread
    uint32_t baked, failed, dropped, known;
    if (!vk_ctx() || !vk_pipeline_warm_wait(&baked, &failed, &dropped, &known)) {
        fprintf(stderr, "pipebake: nothing baked (no device or no records)\n");
        return 1;
    }
    vk_pipeline_save();
    fprintf(stderr, "pipebake: %u pipelines baked, %u failed, %u dropped (shader missing), %u already built; %s\n", baked,
            failed, dropped, known, cache);
    fflush(stderr);
    _Exit(baked ? 0 : 1);   // the driver's threads and the device are left to the process's end
}
