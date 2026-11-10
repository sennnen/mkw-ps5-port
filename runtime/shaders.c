/* The game's shader programs, translated offline (D-034): `nvsh cache` turns every program of the
 * RomFS into SPIR-V with reflection, in one file looked up by the hash of the program's machine
 * code (gfx/shader/include/nvsh_cache.h). Only the index is read at start-up; a program's SPIR-V
 * and reflection are read when first asked for. The file: MKW_SHADER_CACHE, or shaders.cache next
 * to the exefs (on the PS5 /app0/game/shaders.cache). Programs: nvnProgramSetShaders records the
 * hash of each stage per program object (nvn.c), and the backend asks for them at draw time. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvsh_cache.h"
#include "rt.h"
#include "shaders.h"

static char path[512];
static NvshCacheEntry *ents;
static uint32_t nents;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* Loaded programs (by entry index). */
typedef struct { NvshCacheReflect refl; uint32_t *words; int state; } Loaded;  /* state: 0 not read, 1 ok, -1 failed */
static Loaded *loaded;

void shaders_init(const char *exefs_dir) {
    const char *e = getenv("MKW_SHADER_CACHE");
    if (e && *e) snprintf(path, sizeof path, "%s", e);
    else snprintf(path, sizeof path, "%s/../shaders.cache", exefs_dir);
    NvshCacheHeader h;
    if (host_read_at(path, 0, &h, sizeof h) != (long)sizeof h || h.magic != NVSH_CACHE_MAGIC || h.version != NVSH_CACHE_VERSION) {
        rt_log("shaders: no shader cache at %s (draws will not execute)", path);
        return;
    }
    ents = malloc((size_t)h.count * sizeof *ents);
    loaded = calloc(h.count, sizeof *loaded);
    if (!ents || !loaded || host_read_at(path, sizeof h, ents, (size_t)h.count * sizeof *ents) != (long)(h.count * sizeof *ents)) {
        rt_log("shaders: %s: index unreadable", path);
        free(ents); free(loaded); ents = 0; loaded = 0;
        return;
    }
    nents = h.count;
    uint32_t tr = 0;
    for (uint32_t i = 0; i < nents; i++) tr += ents[i].spirv_words != 0;
    rt_log("shaders: cache %s: %u programs, %u translated%s", path, nents, tr, h.flags & NVSH_FLAG_STRICT ? " (strict)" : "");
}

static int find(uint64_t hash) {
    uint32_t lo = 0, hi = nents;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (ents[mid].hash < hash) lo = mid + 1; else hi = mid;
    }
    return lo < nents && ents[lo].hash == hash ? (int)lo : -1;
}

const NvshCacheReflect *shader_get(int index, const uint32_t **words, uint32_t *nwords) {
    if (index < 0 || (uint32_t)index >= nents) return 0;
    Loaded *l = &loaded[index];
    pthread_mutex_lock(&lock);
    if (!l->state) {
        const NvshCacheEntry *en = &ents[index];
        l->state = -1;
        if (host_read_at(path, en->reflect_offset, &l->refl, sizeof l->refl) == (long)sizeof l->refl) {
            if (!en->spirv_words) l->state = 1;
            else if ((l->words = malloc((size_t)en->spirv_words * 4)) &&
                     host_read_at(path, en->spirv_offset, l->words, (size_t)en->spirv_words * 4) == (long)(en->spirv_words * 4))
                l->state = 1;
        }
    }
    pthread_mutex_unlock(&lock);
    if (l->state < 0) return 0;
    if (words) *words = l->words;
    if (nwords) *nwords = ents[index].spirv_words;
    return &l->refl;
}

uint64_t shader_hash(int index) { return index >= 0 && (uint32_t)index < nents ? ents[index].hash : 0; }

/* MKW_SHADER_CAPTURE=<corpus dir> (Mac diagnostics): programs the game sets that are not in the
 * cache are written there as <hash>.prog with a line in index.tsv, the `nvsh extract` format, so
 * `nvsh cache` can translate them offline. Game-derived: the directory is outside the repository. */
static void capture(const void *code, size_t size, uint64_t hash, int stage) {
    static const char *dir;
    static int init;
    if (!init) { init = 1; dir = getenv("MKW_SHADER_CAPTURE"); }
    if (!dir || !*dir) return;
    static uint64_t seen[4096];
    static int nseen;
    pthread_mutex_lock(&lock);
    for (int k = 0; k < nseen; k++)
        if (seen[k] == hash) { pthread_mutex_unlock(&lock); return; }
    if (nseen < 4096) seen[nseen++] = hash;
    char path[600];
    snprintf(path, sizeof path, "%s/%016llx.prog", dir, (unsigned long long)hash);
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); pthread_mutex_unlock(&lock); return; }  /* captured in an earlier run */
    f = fopen(path, "wb");
    if (f) {
        fwrite(code, 1, size, f);
        fclose(f);
        static const char *names[] = {"vertex", "tess-control", "tess-eval", "geometry", "fragment", "unknown", "task", "mesh"};
        snprintf(path, sizeof path, "%s/index.tsv", dir);
        FILE *x = fopen(path, "a");
        if (x) {
            fprintf(x, "%016llx\t%s\truntime\t%zu\t1\truntime\t0\n", (unsigned long long)hash, stage >= 0 && stage < 8 ? names[stage] : "unknown",
                    (size - 0x80) / 16);
            fclose(x);
        }
        rt_log("shaders: captured %016llx (%zu bytes)", (unsigned long long)hash, size);
    }
    pthread_mutex_unlock(&lock);
}

/* ---- programs ---- */
typedef struct { uint64_t prog; ShaderProgram p; } Slot;
#define PROG_CAP (1u << 16)  /* open addressing, never more than half full */
static Slot *progs;
static uint32_t nprogs;
static uint64_t st_sets, st_stages, st_found, st_translated, st_unknown;

static uint32_t slot_of(uint64_t a) { return (uint32_t)(((a >> 3) * 0x9e3779b97f4a7c15ull) >> 48); }

/* A program header's first word: the values every header in the game has (SHADER_ISA.md). */
static int header_plausible(uint32_t w0) {
    uint32_t t = w0 & 0x1f, st = w0 >> 10 & 15;
    return (t == 1 || t == 2) && (w0 >> 5 & 0x1f) == 4 && st >= 1 && st <= 5 && (w0 >> 17 & 15) == 6;
}

void shader_program_set(uint64_t prog, uint32_t n, const uint64_t *code_cpu, const uint64_t *code_limit, const uint64_t *ctrl_cpu) {
    ShaderProgram p;
    memset(&p, 0, sizeof p);
    for (uint32_t i = 0; i < n && i < SHADER_MAX_STAGES; i++) {
        p.entry[i] = -1;
        p.stage[i] = -1;
        if (!code_cpu[i]) continue;
        uint32_t w0;
        memcpy(&w0, (const void *)(uintptr_t)code_cpu[i], 4);
        if (header_plausible(w0)) p.stage[i] = (int)(w0 >> 10 & 15) - 1;  /* header: 1 vertex .. 5 pixel */
        const uint8_t *ctl = ctrl_cpu && ctrl_cpu[i] ? (const uint8_t *)(uintptr_t)ctrl_cpu[i] : NULL;
        uint32_t magic = 0;
        if (ctl) memcpy(&magic, ctl, 4);
        if (magic != 0x98761234u) ctl = NULL;
        if (ctl && header_plausible(w0)) {
            /* Task and mesh programs carry ordinary-looking headers; their stage is in the control
             * section (D-045, UNVERIFIED: read from the programs the game binds for DrawMeshTasks). */
            if (ctl[0x56] == NVSH_STAGE_TASK || ctl[0x56] == NVSH_STAGE_MESH) {
                uint16_t wg, pay, lim[2];
                memcpy(&wg, ctl + 0x58, 2);
                memcpy(&pay, ctl + 0x5a, 2);
                memcpy(lim, ctl + 0x60, 4);
                p.stage[i] = ctl[0x56];
                p.local[i][0] = wg ? wg : 1;
                p.local[i][1] = p.local[i][2] = 1;
                p.ms_payload[i] = pay;
                p.ms_has_task[i] = ctl[0x5e];
                p.ms_topology[i] = ctl[0x5f];
                p.ms_vertices[i] = lim[0];
                p.ms_primitives[i] = lim[1];
                uint32_t pp[2];
                memcpy(pp, ctl + 0x64, 8);
                if (ctl[0x56] == NVSH_STAGE_MESH && pp[1]) {
                    /* The per-primitive header: as a program header (type 1), output map only:
                     * generic vectors from byte 0x36, a nibble each. System values (bytes 0x34,
                     * 0x35, 0x48, 0x49) are in none of the game's: such a mesh is not drawn. */
                    const uint8_t *h = (const uint8_t *)(uintptr_t)code_cpu[i] + pp[0];
                    p.ms_npp[i] = 0xff;
                    if (pp[1] == 0x80 && (uint64_t)pp[0] + 0x80 <= code_limit[i] && (h[0] & 0x1f) == 1 && !h[0x34] && !h[0x35] && !h[0x48] && !h[0x49]) {
                        uint32_t n = 0;
                        for (uint32_t g = 0; g < 32; g++)
                            for (uint32_t k = 0; k < 4; k++)
                                if (h[0x36 + g / 2] >> (4 * (g & 1) + k) & 1) {
                                    if (n < NVSH_MESH_PERPRIM) p.ms_pp[i][n] = (uint8_t)(g * 4 + k);
                                    n++;
                                }
                        if (n <= NVSH_MESH_PERPRIM) p.ms_npp[i] = (uint8_t)n;
                    }
                }
            }
        } else if (ctl) {
            /* Compute: the control section (magic 0x98761234) holds what a header would (D-040):
             * +0x58 workgroup size x, y, z; +0x64 shared memory bytes; bytes +0xb1 uniform buffers,
             * +0xb2 storage buffers, +0xb3 textures, +0xb6 images; +0xba bank-0 table size. */
            uint32_t cw[64];
            memcpy(cw, ctl, sizeof cw);
            p.stage[i] = NVSH_STAGE_COMPUTE;
            for (int k = 0; k < 3; k++) p.local[i][k] = cw[0x58 / 4 + k] ? cw[0x58 / 4 + k] : 1;
            p.shared[i] = cw[0x64 / 4];
            p.nubo[i] = ctl[0xb1];
            p.nssbo[i] = ctl[0xb2];
            p.ntex[i] = ctl[0xb3];
            p.nimg[i] = ctl[0xb6];
            p.bank0_size[i] = cw[0xb8 / 4] >> 16;
        }
        size_t size = nvsh_cache_program_size((const void *)(uintptr_t)code_cpu[i], (size_t)code_limit[i]);
        if (!size) continue;
        p.hash[i] = nvsh_cache_hash((const void *)(uintptr_t)code_cpu[i], size);
        /* Constant bank 1 (compiler constants such as BRX jump tables) follows the code, aligned to
         * 256 bytes: seen in the game's UI vertex shader, whose jump table there holds the code
         * offsets of the BRX cases (D-035). */
        uint64_t b1 = (size + 255) & ~255ull;
        if (b1 < code_limit[i]) {
            p.bank1[i] = code_cpu[i] + b1;
            uint64_t n = code_limit[i] - b1;
            p.bank1_size[i] = (uint32_t)(n > 65536 ? 65536 : n);
        }
        p.entry[i] = ents ? find(p.hash[i]) : -1;
        __atomic_add_fetch(&st_stages, 1, __ATOMIC_RELAXED);
        if (p.entry[i] >= 0) {
            __atomic_add_fetch(&st_found, 1, __ATOMIC_RELAXED);
            if (ents[p.entry[i]].spirv_words) __atomic_add_fetch(&st_translated, 1, __ATOMIC_RELAXED);
        } else {
            capture((const void *)(uintptr_t)code_cpu[i], size, p.hash[i], p.stage[i] == NVSH_STAGE_COMPUTE ? -1 : p.stage[i]);
        }
        if (p.entry[i] >= 0) {
        } else if (__atomic_add_fetch(&st_unknown, 1, __ATOMIC_RELAXED) <= 8) {
            rt_log("shaders: program stage with hash %016llx (%zu bytes at 0x%llx) is not in the cache", (unsigned long long)p.hash[i],
                   size, (unsigned long long)code_cpu[i]);
        }
    }
    p.count = n > SHADER_MAX_STAGES ? SHADER_MAX_STAGES : n;
    pthread_mutex_lock(&lock);
    if (!progs) progs = calloc(PROG_CAP, sizeof *progs);
    uint32_t h = slot_of(prog);
    while (progs[h].prog && progs[h].prog != prog) h = (h + 1) & (PROG_CAP - 1);
    if (!progs[h].prog) {
        if (nprogs >= PROG_CAP / 2) { pthread_mutex_unlock(&lock); rt_log("shaders: program table full"); return; }
        nprogs++;
    }
    progs[h].prog = prog;
    progs[h].p = p;
    pthread_mutex_unlock(&lock);
    if (__atomic_add_fetch(&st_sets, 1, __ATOMIC_RELAXED) % 500 == 0) shaders_report();
}

int shader_program_get(uint64_t prog, ShaderProgram *out) {
    int r = 0;
    pthread_mutex_lock(&lock);
    if (progs) {
        uint32_t h = slot_of(prog);
        while (progs[h].prog && progs[h].prog != prog) h = (h + 1) & (PROG_CAP - 1);
        if (progs[h].prog) { *out = progs[h].p; r = 1; }
    }
    pthread_mutex_unlock(&lock);
    return r;
}

void shaders_report(void) {
    rt_log("shaders: %llu programs set, %llu stages: %llu in the cache, %llu translated, %llu unknown",
           (unsigned long long)st_sets, (unsigned long long)st_stages, (unsigned long long)st_found,
           (unsigned long long)st_translated, (unsigned long long)st_unknown);
}
