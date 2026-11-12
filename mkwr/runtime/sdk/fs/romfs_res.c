// The internal render resolution (MKW_RESOLUTION, Screen tab): a RomFS overlay written at start, in place of
// tools/romfs/resolution.py, so the player picks it in the settings instead of in the setup (Adrià 06/11/2026).
//
// Default "original": the console's own. 720 is the development machine's (a Radeon 660M; the run scripts set it with
// build/romfs-res).
//
// MKW picks its 3D and screen resolutions from System/GymlArchive/general_format.Product_100.sarc.zs ->
// Gyml/GamePerformanceGraphicsConfigGParam/30_Extendted...bgyml (BYML v7: Resolution{Low,Middle}{For3D,Screen}
// [ForDiv,ForDiv4], 1080/900/1440; it renders at 2560x1440). The integers are patched where they are: every *For3D*
// field to LINES / 0.65 (the scene renders at 65 % of For3D lines whatever the GPU load: 720 -> 1108, measured in races
// 31/10/2026) and every *Screen* field to LINES. The archive is compressed again and written with its manifest.tsv to
// <exe dir>/cache/resolution-<LINES>/, which romfs.c loads as an overlay (MKW_ROMFS_PATCHES, when that is unset). A
// directory already written for the same original is reused.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#include "cfg.h"
#include "fs.h"
#include "host.h"
#include "platform/platform.h"
#include "sha256.h"

#define ARCHIVE "System/GymlArchive/general_format.Product_100.sarc.zs"
#define MEMBER "Gyml/GamePerformanceGraphicsConfigGParam/30_Extendted.game__GamePerformanceGraphicsConfigGParam.bgyml"
#define SCENE_SCALE 0.65
// The 65 % above is the game's dynamic resolution at its floor: it was measured when the counter reports carried the
// fence's host time, so the game's GPU meter read a GPU always over budget (D-082). With MKW_GPU_TIMESTAMPS the meter
// reads the GPU's real time and the scale moves between that floor and 1.0, so For3D is the requested lines (the top of
// the range) instead of lines / 0.65, which would let the 3D scene grow to 1.54 times the setting.
static double scene_scale(void) {
#ifdef __PROSPERO__
    int gts = rt_knob("GPU_TIMESTAMPS", "1");
#else
    int gts = rt_knob("GPU_TIMESTAMPS", "0");
#endif
    return gts == 1 ? 1.0 : SCENE_SCALE;
}

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t u24(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16; }

// The member's bytes in a SARC (tools/shaders/extract.py sarc_members): offset into s, 0 when absent.
static size_t sarc_find(const uint8_t *s, size_t n, const char *name, size_t *len) {
    if (n < 0x20 || memcmp(s, "SARC", 4)) return 0;
    uint32_t header = u16(s + 4), data_start = u32(s + 12);
    if (header + 12 > n) return 0;
    uint32_t count = u16(s + header + 6), names = header + 12 + count * 16 + 8;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = s + header + 12 + i * 16;
        if (header + 12 + (i + 1) * 16 > n) return 0;
        uint32_t attr = u32(e + 4), lo = u32(e + 8), hi = u32(e + 12), off = names + (attr & 0xffffff) * 4;
        if (off >= n || data_start + hi > n) return 0;
        if (!strncmp((const char *)s + off, name, n - off)) {
            *len = hi - lo;
            return data_start + lo;
        }
    }
    return 0;
}

// Every integer field of the BYML at b whose dotted name contains For3D or Screen (the root dictionary and the
// dictionaries in it, as resolution.py byml_root_fields): set to r3d or screen (0: kept). The float LODDistanceRatio
// (2.0 in 1.0.0: the distance at which objects switch to their simpler models) to lod when lod > 0. Returns how many
// changed.
static int patch_dict(uint8_t *b, size_t n, uint32_t keys_off, uint32_t node, const char *prefix, uint32_t r3d,
                      uint32_t screen, float lod, int depth) {
    if (node + 4 > n || depth > 4) return 0;
    uint32_t count = u24(b + node + 1), nkeys = u24(b + keys_off + 1), changed = 0;
    for (uint32_t k = 0; k < count && node + 4 + 8 * (k + 1) <= n; k++) {
        uint8_t *e = b + node + 4 + 8 * k;
        uint32_t ki = u24(e), type = e[3];
        if (ki >= nkeys) continue;
        const char *key = (const char *)b + keys_off + u32(b + keys_off + 4 + 4 * ki);
        char name[160];
        snprintf(name, sizeof name, "%s%s", prefix, key);
        if (type == 0xC1) {
            char sub[160];
            snprintf(sub, sizeof sub, "%s.", name);
            changed += patch_dict(b, n, keys_off, u32(e + 4), sub, r3d, screen, lod, depth + 1);
        } else if (type == 0xD2 && lod > 0 && !strcmp(name, "LODDistanceRatio")) {   // float
            memcpy(e + 4, &lod, 4);   // little-endian, as the BYML
            changed++;
        } else if (type == 0xD1 || type == 0xD3) {   // int, uint
            uint32_t v = strstr(name, "For3D") ? r3d : strstr(name, "Screen") ? screen : 0;
            if (v) e[4] = (uint8_t)v, e[5] = (uint8_t)(v >> 8), e[6] = (uint8_t)(v >> 16), e[7] = (uint8_t)(v >> 24), changed++;
        }
    }
    return (int)changed;
}

static void hex(const uint8_t d[32], char out[65]) {
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

// The overlay directory for MKW_RESOLUTION (lines, 0: the game's) and the detail distance (lod, 0: the game's), written
// when missing; NULL when it cannot be made.
static const char *write_overlay(int lines, float lod) {
    static char dir[PLAT_PATH_MAX * 2];
    char exe[PLAT_PATH_MAX * 2], path[PLAT_PATH_MAX * 3], man[PLAT_PATH_MAX * 3];
    int k = plat_exe_path(exe, sizeof exe);
    char *cut = k ? plat_last_sep(exe) : NULL;
    if (!cut) return NULL;
    *cut = 0;
    snprintf(path, sizeof path, "%s/%s", rt_config()->romfs, ARCHIVE);
    uint64_t zn = 0;
    uint8_t *z = plat_file_read(path, &zn);
    if (!z) { rt_log("resolution: %s missing: the game's own resolution", path); return NULL; }
    uint8_t osha[32];
    char ohex[65];
    sha256(z, zn, osha);
    hex(osha, ohex);
    const char *gt = scene_scale() == 1.0 ? "-gt" : "";   // For3D = lines (MKW_GPU_TIMESTAMPS)
    if (lod > 0) snprintf(dir, sizeof dir, "%s/cache/graphics-r%d-lod%g%s", exe, lines, (double)lod, gt);
    else snprintf(dir, sizeof dir, "%s/cache/resolution-%d%s", exe, lines, gt);
    snprintf(man, sizeof man, "%s/manifest.tsv", dir);
    uint64_t mn = 0;
    char *old = (char *)plat_file_read(man, &mn);
    int fresh = old && strstr(old, ohex);   // written before from this same original
    free(old);
    if (fresh) { free(z); return dir; }
    unsigned long long rn = ZSTD_getFrameContentSize(z, zn);
    uint8_t *s = rn != ZSTD_CONTENTSIZE_ERROR && rn != ZSTD_CONTENTSIZE_UNKNOWN ? malloc(rn) : NULL;
    size_t got = s ? ZSTD_decompress(s, rn, z, zn) : 0;
    free(z);
    if (!s || ZSTD_isError(got)) { free(s); rt_log("resolution: %s does not decompress", ARCHIVE); return NULL; }
    size_t mlen = 0, at = sarc_find(s, got, MEMBER, &mlen);
    int changed = 0;
    if (at && mlen > 16 && !memcmp(s + at, "YB", 2)) {
        uint32_t keys_off = u32(s + at + 4), root = u32(s + at + 12);
        uint32_t r3d = lines > 0 ? (uint32_t)ceil(lines / scene_scale()) : 0;
        changed = patch_dict(s + at, mlen, keys_off, root, "", r3d, (uint32_t)(lines > 0 ? lines : 0), lod, 0);
    }
    if (!changed) { free(s); rt_log("resolution: no resolution fields in %s", MEMBER); return NULL; }
    size_t cap = ZSTD_compressBound(got);
    uint8_t *out = malloc(cap);
    size_t on = out ? ZSTD_compress(out, cap, s, got, 9) : 0;
    free(s);
    if (!out || ZSTD_isError(on)) { free(out); return NULL; }
    snprintf(path, sizeof path, "%s/%s", dir, ARCHIVE);
    char *slash = plat_last_sep(path);
    if (slash) { *slash = 0; plat_file_mkdir_p(path); *slash = '/'; }
    uint8_t nsha[32];
    char nhex[65], line[512];
    sha256(out, on, nsha);
    hex(nsha, nhex);
    snprintf(line, sizeof line, "%s\t%zu\t%s\t%s\n", ARCHIVE, on, nhex, ohex);
    int ok = plat_file_write_atomic(path, out, on) && plat_file_write_atomic(man, line, strlen(line));
    free(out);
    if (!ok) { rt_log("resolution: cannot write %s", dir); return NULL; }
    rt_log("resolution: %d lines (3D %u, screen %d), detail distance %g: %d fields in %s", lines,
           (unsigned)ceil(lines / scene_scale()), lines, (double)lod, changed, dir);
    return dir;
}

static int g_lines;   // romfs_resolution_lines

const char *romfs_resolution_overlay(void) {
    const char *v = cfg_value("MKW_RESOLUTION");
    int lines = strcmp(v, "original") ? atoi(v) : 0;
    if (lines < 0) lines = 0;
    // MKW_DETAIL_DISTANCE (Graphics tab): the game's LODDistanceRatio, 2 in 1.0.0; the
    // console's value writes nothing
    float lod = (float)cfg_double("MKW_DETAIL_DISTANCE");
    if (lod == 2.0f) lod = 0;
    if (!lines && lod <= 0) return NULL;
    const char *dir = write_overlay(lines, lod);
    if (dir && lines) g_lines = lines;
    return dir;
}

void romfs_resolution_external(void) { g_lines = -1; }
int romfs_resolution_lines(void) { return g_lines; }
