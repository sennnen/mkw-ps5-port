// The PS5 back end of the window (gfx_wsys.h): no window, the TV itself, through VK_KHR_display on the console's
// video output (RADV linked into the title), as the earlier PS5 runtime presented (D-047). The display's first mode
// is taken (the console's output resolution and rate); the game renders at its own size and gfx_present.c scales.
// Focus never changes, nothing minimises, and the settings of size and fullscreen have nothing to change. Ours
// (D-054).
//
// MKW_PS5_REFRESH=60 (default) | 120 | vrr | first: which of the display's modes to take. RADV's VideoOut swapchain
// (PS5_Mesa wsi_common_videoout.c, 47e9eb61ee7) lists a 119.88 Hz mode before each 59.94 Hz one only when the title's
// /app0/sce_sys/param.json has attribute3 bit 0x40, sceVideoOutIsOutputSupported(15) answers > 0, the configure of
// mode 15 returns 0 and the vblank then measures <= 12.5 ms; it configures the output when the modes are first listed,
// so with such a mode listed the output IS at 119.88 Hz whichever mode is taken. 60 takes the mode nearest 60 Hz,
// 120 and vrr the fastest, first the first listed. vrr also makes the present pace by the game's content clock
// (game.c frame_step_pace_content, docs/OUTPUT_MODES.md). MKW_PS5_FLIP_RATE=0|1|2 (sceVideoOutSetFlipRate: a flip
// shows for at least rate + 1 vblanks): default 1 on a 119.88 Hz output (a frame of the game's 60 Hz steps never shows
// for one 8.3 ms vblank), 0 otherwise and under vrr. Ours (D-089).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "gfx_wsys.h"
#include "host.h"
#include "vk.h"
#include "platform/platform.h"

static VkDisplayModeKHR g_mode;
static VkExtent2D g_extent;
static double g_hz;
static int g_open;
static double g_out_hz;          // the output's refresh: 119.88 when RADV listed that mode (it configured it), else 59.94
static int g_flip_rate = -1;     // the sceVideoOutSetFlipRate rate asked for, -1 none
static char g_out_note[96];      // for the present thread's minute line (vk_backend.c)

// PS5_Mesa wsi_common_videoout.c (aa44fa40bc5, in our 0f86253f674): weak, so an archive without it links and says so
int wsi_videoout_set_flip_rate(int rate) __attribute__((weak));

void gfx_window_apply_settings(void) {}
void gfx_window_request_close(void) { gfx_window_closed(); }

// The display's mode, from the first physical device (there is one GPU).
static int display_mode(VkInstance inst, VkPhysicalDevice *pd_out) {
    uint32_t n = 1;
    VkPhysicalDevice pd;
    if (vkEnumeratePhysicalDevices(inst, &n, &pd) < 0 || !n) return 0;
    uint32_t nd = 1;
    VkDisplayPropertiesKHR disp;
    if (vkGetPhysicalDeviceDisplayPropertiesKHR(pd, &nd, &disp) < 0 || !nd) {
        rt_log("gfx: no display");
        return 0;
    }
    VkDisplayModePropertiesKHR modes[16];
    uint32_t nm = 16;
    vkGetDisplayModePropertiesKHR(pd, disp.display, &nm, modes);
    if (!nm) {
        rt_log("gfx: the display has no modes");
        return 0;
    }
    for (uint32_t i = 0; i < nm; i++)
        rt_log("gfx: display mode %u: %ux%u at %.2f Hz", i, modes[i].parameters.visibleRegion.width,
               modes[i].parameters.visibleRegion.height, modes[i].parameters.refreshRate / 1000.0);
    const char *want = cfg_get("MKW_PS5_REFRESH");
    int vrr = want && !strcmp(want, "vrr");
    uint32_t pick = 0, fast = 0;
    for (uint32_t i = 1; i < nm; i++)
        if (modes[i].parameters.refreshRate > modes[fast].parameters.refreshRate) fast = i;
    if (!want || !*want || !strcmp(want, "60")) {
        for (uint32_t i = 1; i < nm; i++) {
            long d = labs((long)modes[i].parameters.refreshRate - 60000), b = labs((long)modes[pick].parameters.refreshRate - 60000);
            if (d < b) pick = i;
        }
    } else if (!strcmp(want, "120") || vrr) {
        pick = fast;
    } else if (strcmp(want, "first"))
        rt_log("gfx: MKW_PS5_REFRESH must be 60, 120, vrr or first, not '%s': the first mode is taken", want);
    g_mode = modes[pick].displayMode;
    g_extent = modes[pick].parameters.visibleRegion;
    g_hz = modes[pick].parameters.refreshRate / 1000.0;
    g_out_hz = modes[fast].parameters.refreshRate / 1000.0;
    int high = g_out_hz > 100;
    rt_log("gfx: display mode %u taken (MKW_PS5_REFRESH=%s)", pick, want && *want ? want : "60");
    rt_log("gfx: display %s %ux%u, using %ux%u at %.2f Hz", disp.displayName ? disp.displayName : "?",
           disp.physicalResolution.width, disp.physicalResolution.height, g_extent.width, g_extent.height, g_hz);
    // The output's rate and how frames are paced on it: one line that says which of docs/OUTPUT_MODES.md's cases ran.
    int content = frame_step_pace_content(vrr);   // MKW_PRESENT_PACE=grid|content overrides
    const char *fr = cfg_get("MKW_PS5_FLIP_RATE");
    g_flip_rate = fr && *fr ? atoi(fr) : high && !vrr ? 1 : 0;
    if (g_flip_rate < 0 || g_flip_rate > 2) g_flip_rate = 0;
    if (high)
        rt_log("gfx: output 119.88 Hz (RADV took VideoOut mode 15: param.json attribute3 0x40 and the TV takes 120 Hz)%s",
               g_hz < 100 ? "; the 59.94 Hz mode taken still flips on the 119.88 Hz output" : "");
    else
        rt_log("gfx: output 59.94 Hz (no 119.88 Hz mode listed: param.json attribute3 without 0x40, or the console's "
               "output or the TV does not take 120 Hz)%s", want && (!strcmp(want, "120") || vrr) ? ": MKW_PS5_REFRESH="
               "120/vrr cannot take one" : "");
    rt_log("gfx: output mode %s: %.2f Hz output, flip rate %d (each frame shown >= %d vblanks = %.1f ms), present paced "
           "by %s", vrr ? "VRR" : high ? "120 Hz FIFO" : "60 Hz FIFO", g_out_hz, g_flip_rate, g_flip_rate + 1,
           (g_flip_rate + 1) * 1000.0 / g_out_hz, content ? "the game's content clock (each frame held for its steps)" :
           "the 60 Hz grid (an early frame waits for its slot, a late one goes at once)");
    if (vrr)
        rt_log("gfx: VRR is the system's (Screen and Video > VRR); whether it applies to this title shows only on the "
               "TV's own refresh readout (UNVERIFIED)");
    snprintf(g_out_note, sizeof g_out_note, "output %.2f Hz %s, flip rate %d, pace %s", g_out_hz,
             vrr ? "VRR" : "FIFO", g_flip_rate, content ? "content" : "grid");
    *pd_out = pd;
    return 1;
}

const char *gfx_window_output_note(void) { return g_out_note; }

int gfx_window_monitor_size(int *w, int *h) {
    if (!g_extent.width) return 0;
    *w = (int)g_extent.width, *h = (int)g_extent.height;
    return 1;
}

// Before the display is known (patches.c asks early): the console's usual 1080 lines unless MKW_WINDOW_SIZE says.
int gfx_window_lines(void) {
    if (g_extent.height) return (int)g_extent.height;
    int w, h;
    gfx_cfg_window_size(&w, &h);
    return cfg_get("MKW_WINDOW_SIZE") ? h : 1080;
}

int gfx_window_vk_extensions(const char **out, int max) {
    int k = 0;
    if (k < max) out[k++] = "VK_KHR_surface";
    if (k < max) out[k++] = "VK_KHR_display";
    return k;
}

int gfx_window_vk_presentable(VkInstance inst, VkPhysicalDevice pd, uint32_t family) {
    (void)inst, (void)pd;
    return family == 0;   // the graphics queue family presents to the display (RADV on the PS5)
}

int wsys_open(void) {
    g_open = 1;
    return 1;
}

VkSurfaceKHR wsys_surface(VkInstance inst) {
    VkPhysicalDevice pd;
    if (!g_mode && !display_mode(inst, &pd)) return VK_NULL_HANDLE;
    VkDisplaySurfaceCreateInfoKHR si = {.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR,
                                        .displayMode = g_mode,
                                        .transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                        .alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
                                        .imageExtent = g_extent};
    VkSurfaceKHR s = VK_NULL_HANDLE;
    VkResult r = vkCreateDisplayPlaneSurfaceKHR(inst, &si, NULL, &s);
    if (r != VK_SUCCESS) {
        rt_log("gfx: vkCreateDisplayPlaneSurfaceKHR failed (%d)", (int)r);
        return VK_NULL_HANDLE;
    }
    gfx_window_set_refresh(g_out_hz > 0 ? g_out_hz : g_hz);
    const char *fr = cfg_get("MKW_PS5_FLIP_RATE");
    if (g_flip_rate > 0 || (fr && *fr)) {   // before the swapchain registers its buffers (RADV applies it there or at once); 0 is RADV's own default
        if (!wsi_videoout_set_flip_rate)
            rt_log("gfx: this RADV has no wsi_videoout_set_flip_rate: flip rate %d not set", g_flip_rate);
        else {
            int r = wsi_videoout_set_flip_rate(g_flip_rate);
            rt_log("gfx: flip rate %d (MKW_PS5_FLIP_RATE): %s %#x", g_flip_rate, r ? "VideoOut answered" : "taken,", (unsigned)r);
        }
    }
    gfx_window_focus_changed(1);
    return s;
}

void wsys_client_size(int *w, int *h) {
    *w = (int)g_extent.width, *h = (int)g_extent.height;
}

int wsys_minimized(void) { return !g_open; }
void wsys_resize(int w, int h) { (void)w, (void)h; }
void wsys_probe_focus(int in) { gfx_window_focus_changed(in); }
void wsys_probe_escape(void) {}
int wsys_probe_click(int where) { (void)where; return 0; }
