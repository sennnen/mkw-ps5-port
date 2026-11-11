// The PS5 back end of the window (gfx_wsys.h): no window, the TV itself, through VK_KHR_display on the console's
// video output (RADV linked into the title), as the earlier PS5 runtime presented (D-047). The display's first mode
// is taken (the console's output resolution and rate); the game renders at its own size and gfx_present.c scales.
// Focus never changes, nothing minimises, and the settings of size and fullscreen have nothing to change. Ours
// (D-054).
//
// MKW_PS5_REFRESH=60 (default) | 120 | first: which of the display's modes to take. RADV's VideoOut swapchain lists a
// 119.88 Hz mode (first) only when the title's param.json declares high-frame-rate output (attribute3 0x80040) and the
// display takes it (PS5_Vulkan docs/HARDWARE_FINDINGS.md R92, R93; UNVERIFIED for this title); without it the one
// 59.94 Hz mode is taken whatever this says. 60 takes the mode nearest 60 Hz, 120 the fastest, first the first listed.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "gfx_wsys.h"
#include "vk.h"
#include "platform/platform.h"

static VkDisplayModeKHR g_mode;
static VkExtent2D g_extent;
static double g_hz;
static int g_open;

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
    uint32_t pick = 0;
    if (!want || !*want || !strcmp(want, "60")) {
        for (uint32_t i = 1; i < nm; i++) {
            long d = labs((long)modes[i].parameters.refreshRate - 60000), b = labs((long)modes[pick].parameters.refreshRate - 60000);
            if (d < b) pick = i;
        }
    } else if (!strcmp(want, "120")) {
        for (uint32_t i = 1; i < nm; i++)
            if (modes[i].parameters.refreshRate > modes[pick].parameters.refreshRate) pick = i;
    } else if (strcmp(want, "first"))
        rt_log("gfx: MKW_PS5_REFRESH must be 60, 120 or first, not '%s': the first mode is taken", want);
    g_mode = modes[pick].displayMode;
    g_extent = modes[pick].parameters.visibleRegion;
    g_hz = modes[pick].parameters.refreshRate / 1000.0;
    rt_log("gfx: display mode %u taken (MKW_PS5_REFRESH=%s)", pick, want && *want ? want : "60");
    rt_log("gfx: display %s %ux%u, using %ux%u at %.2f Hz", disp.displayName ? disp.displayName : "?",
           disp.physicalResolution.width, disp.physicalResolution.height, g_extent.width, g_extent.height, g_hz);
    *pd_out = pd;
    return 1;
}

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
    gfx_window_set_refresh(g_hz);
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
