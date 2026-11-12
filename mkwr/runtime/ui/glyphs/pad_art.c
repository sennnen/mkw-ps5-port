// DualSense pictures for the game's controller guide (pad_art.h). Ours (PS5 port, D-068).
//
// The pause menu (and the other places that explain the controls) shows a picture of the controller in use with its
// steering controls called out: romfs Layout/GuideController_00..09.bntx, one 1263x660 ASTC 4x4 sRGB texture each
// (00/01 handheld, 02/03 two Joy-Con in the grip, 04-07 one Joy-Con sideways, 08/09 Pro Controller; the even ones for
// stick steering, the odd ones for tilt steering). On the PS5 the game believes a Pro Controller is in hand, so it showed
// one. Its textures have no names by the time they reach the GPU, so they are known by the FNV-1a hash of their level 0
// as linear ASTC blocks (computed from the 1.0.0 romfs; numbers only), and as one is uploaded its blocks are replaced by
// ours before the decoder sees them: every path after that (GPU decode, BC7/BC1 re-encode, the CPU decoder) is the same.
//
// Ours are drawn by tools/ps5/pad_art.swift (Core Graphics; D-073) from our own geometry in the game's style (no Sony or
// Nintendo art) and encoded to ASTC 4x4 at build time; the title carries them in game/padart/ (<exe dir>/padart). Four pictures: stick or tilt
// steering, each with A on Cross or on Circle (the face button A is bound to: MKW_PS5_ENTER_BUTTON, the system setting
// or the remapping). The one-Joy-Con pictures (04-07) stay the game's: the PS5 never reports that style.
//
// MKW_PS5_PAD_ART=0|1: off / on (default: off until the redrawn art, D-073, is approved).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "glyphs.h"
#include "input.h"
#include "input_map.h"
#include "pad_art.h"
#include "platform/platform.h"
#ifdef __PROSPERO__
#include "platform/ps5_system.h"
#endif

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define ART_W 1263
#define ART_H 660
#define ART_COLS ((ART_W + 3) / 4)
#define ART_ROWS ((ART_H + 3) / 4)
#define ART_BYTES ((size_t)ART_COLS * ART_ROWS * 16)

enum { ART_KEEP, ART_STICK, ART_TILT };
static const struct { uint64_t hash; uint8_t kind; const char *name; } k_guides[] = {
    {0xa5b173a5afc27ee0ull, ART_STICK, "GuideController_00 (handheld, stick)"},
    {0xe4720cc945c8a94bull, ART_TILT, "GuideController_01 (handheld, tilt)"},
    {0x03fc31f286fdff93ull, ART_STICK, "GuideController_02 (Joy-Con grip, stick)"},
    {0xa22853ddaac6009dull, ART_TILT, "GuideController_03 (Joy-Con grip, tilt)"},
    {0x915d12620f4c1c61ull, ART_KEEP, "GuideController_04 (one Joy-Con)"},
    {0xf8f43590de5bccfeull, ART_KEEP, "GuideController_05 (one Joy-Con)"},
    {0xa7dbd692f75d6448ull, ART_KEEP, "GuideController_06 (one Joy-Con)"},
    {0x2749d4a656aa9ae2ull, ART_KEEP, "GuideController_07 (one Joy-Con)"},
    {0x13b836c22d724440ull, ART_STICK, "GuideController_08 (Pro Controller, stick)"},
    {0x06e3923bc1fc4ea2ull, ART_TILT, "GuideController_09 (Pro Controller, tilt)"},
};

static int enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("MKW_PS5_PAD_ART");
#ifdef __PROSPERO__
        on = !(e && *e && !atoi(e));   // on on the PS5 since the user approved the v4 art in the game's grey (2026-11-12)
#else
        on = e && *e && atoi(e) > 0;
#endif
    }
    return on;
}

int pad_art_candidate(uint32_t w, uint32_t h, int bw, int bh, int bpb) {
    return w == ART_W && h == ART_H && bw == 4 && bh == 4 && bpb == 16 && enabled();
}

// The face button A is on: 1 Circle, 0 Cross (anything else: Cross, logged)
static int a_on_circle(void) {
    int l = glyphs_action_label(B_A);
    if (l == PAD_LABEL_CIRCLE) return 1;
    if (l == PAD_LABEL_CROSS) return 0;
    if (l == PAD_LABEL_NONE) {   // no pad open yet: the default binding (A south) and the console's enter button
#ifdef __PROSPERO__
        return ps5_enter_circle() != 0;
#else
        return 0;
#endif
    }
    rt_log("pad_art: A is on a face button labelled %d: the Cross picture is used", l);
    return 0;
}

static PlatMutex g_lock = PLAT_MUTEX_INIT;
static uint8_t *g_art[4];   // stick_cross, stick_circle, tilt_cross, tilt_circle; loaded on first use
static int g_tried[4];

static const uint8_t *art(int i) {
    static const char *const names[4] = {"stick_cross", "stick_circle", "tilt_cross", "tilt_circle"};
    if (g_tried[i]) return g_art[i];
    g_tried[i] = 1;
    char path[PLAT_PATH_MAX * 2];
    int n = plat_exe_path(path, sizeof path);
    char *cut = n && n < (int)sizeof path ? plat_last_sep(path) : NULL;
    if (!cut) return NULL;
    snprintf(cut, sizeof path - (size_t)(cut - path), "/padart/%s.astc", names[i]);
    uint64_t size = 0;
    uint8_t *f = plat_file_read(path, &size);
#ifdef __PROSPERO__
    if (!f) {   // a packaged title's executable folder is its writable data folder; the pictures ship in /app0/game (D-106)
        snprintf(path, sizeof path, "/app0/game/padart/%s.astc", names[i]);
        f = plat_file_read(path, &size);
    }
#endif
    // the .astc header: magic, block 4x4x1, width, height, depth (3 bytes each)
    int ok = f && size == 16 + ART_BYTES && f[0] == 0x13 && f[1] == 0xab && f[2] == 0xa1 && f[3] == 0x5c && f[4] == 4 &&
             f[5] == 4 && f[6] == 1 && (f[7] | f[8] << 8 | f[9] << 16) == ART_W && (f[10] | f[11] << 8 | f[12] << 16) == ART_H;
    if (!ok) {
        rt_log("pad_art: %s: %s", path, f ? "not a 1263x660 ASTC 4x4 picture" : "missing (tools/ps5/pad_art.swift makes it)");
        free(f);
        return NULL;
    }
    g_art[i] = f;
    return f;
}

int pad_art_apply(uint64_t addr, uint32_t w, uint32_t h, int bw, int bh, int bpb, uint8_t *blocks, uint32_t row) {
    if (!pad_art_candidate(w, h, bw, bh, bpb) || row < ART_COLS * 16) return 0;
    uint64_t hash = 0xcbf29ce484222325ull;
    for (uint32_t y = 0; y < ART_ROWS; y++) {
        const uint8_t *p = blocks + (size_t)y * row;
        for (uint32_t i = 0; i < ART_COLS * 16; i++) hash = (hash ^ p[i]) * 0x100000001b3ull;
    }
    int k = -1;
    for (int i = 0; i < (int)(sizeof k_guides / sizeof k_guides[0]); i++)
        if (k_guides[i].hash == hash) k = i;
    if (k < 0) {
        static int n;
        if (n++ < 4) rt_log("pad_art: 1263x660 4x4 texture %#llx is no controller guide picture (hash %016llx)",
                            (unsigned long long)addr, (unsigned long long)hash);
        return 0;
    }
    if (k_guides[k].kind == ART_KEEP) {
        rt_log("pad_art: %#llx is %s: kept", (unsigned long long)addr, k_guides[k].name);
        return 0;
    }
    int circle = a_on_circle(), i = (k_guides[k].kind == ART_TILT ? 2 : 0) + circle;
    plat_mutex_lock(&g_lock);
    const uint8_t *a = art(i);
    if (a)
        for (uint32_t y = 0; y < ART_ROWS; y++)
            memcpy(blocks + (size_t)y * row, a + 16 + (size_t)y * ART_COLS * 16, ART_COLS * 16);
    plat_mutex_unlock(&g_lock);
    if (a)
        rt_log("pad_art: %#llx is %s: the DualSense picture (%s steering, A on %s)", (unsigned long long)addr,
               k_guides[k].name, k_guides[k].kind == ART_TILT ? "tilt" : "stick", circle ? "Circle" : "Cross");
    return a != NULL;
}
