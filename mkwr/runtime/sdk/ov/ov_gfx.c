// Adapted from MacNativeGames games/totk/runtime/frontend.m (nn::vi, lines 345-359) and gfx_bridge.c (nv, lines
// 74-86) @ b75be8cf (MIT, Copyright (c) 2026 MacNativeGames contributors). The nvnBootstrapLoader stop takes the place
// of MacNativeGames' NVN entry (third_party/d2r_gfx/gfx/nvn/hle_nvn.c:115-118); no code of it is copied.
// Graphics bring-up:
//   nv::*        record the game's allocator callbacks and graphics work memory (guest addresses) for the NVN layer
//   nn::vi::*    display, layer and native window identities; the vsync event is bound here
//   nvnBootstrapLoader   the end of --boot (rt_boot_event "nvn"); otherwise the synthetic address of an NVN proc (nvn_procs.c)
#include <stdint.h>
#include <stdlib.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "ov.h"
#include "platform/platform.h"

#define VI_R_INVALID 0xf601u   // MacNativeGames' result for a call on an unknown display or layer

static OvNvState nv;
static PlatMutex lock = PLAT_MUTEX_INIT;

const OvNvState *ov_nv_state(void) { return &nv; }

static void set_allocator(Cpu *c, OvNvAllocator *a) {
    plat_mutex_lock(&lock);
    *a = (OvNvAllocator){arg_x(c, 0), arg_x(c, 1), arg_x(c, 2), arg_x(c, 3)};
    plat_mutex_unlock(&lock);
}

// void nv::SetGraphicsAllocator(AllocateFunction, FreeFunction, ReallocateFunction, void *user)
static void ov_graphics_allocator(Cpu *c) { set_allocator(c, &nv.graphics); }
// void nv::SetGraphicsDevtoolsAllocator(AllocateFunction, FreeFunction, ReallocateFunction, void *user)
static void ov_devtools_allocator(Cpu *c) { set_allocator(c, &nv.devtools); }

// void nv::InitializeGraphics(void *memory, size_t size)
static void ov_initialize_graphics(Cpu *c) {
    uint64_t mem = arg_x(c, 0), size = arg_x(c, 1);
    // Switch 2 titles pass (0, 0): graphics memory comes from the allocator set by nv::SetGraphicsAllocator (MKW
    // main+0xcf3a00). Only a block without a size, or a size without a block, is wrong.
    if (!mem != !size) rt_fatal("nv::InitializeGraphics: work memory %#llx with size %#llx", (unsigned long long)mem,
                                (unsigned long long)size);
    plat_mutex_lock(&lock);
    nv.memory = mem;
    nv.memory_size = size;
    nv.initialized = 1;
    plat_mutex_unlock(&lock);
    rt_log("nv: graphics work memory %#llx+%#llx recorded", (unsigned long long)mem,
           (unsigned long long)size);
}

// void nv::InitCheck(): the SDK's aborts unless its own nv::InitializeGraphics ran, which ov_initialize_graphics
// replaces. MKW calls it before nn::codec::video::Initialize (main+0x19e5748), when the world loads its ad-board movies
// (run-race1 aborted there at frame 1134).
static void ov_init_check(Cpu *c) {
    (void)c;
    plat_mutex_lock(&lock);
    int ok = nv.initialized;
    plat_mutex_unlock(&lock);
    if (!ok) rt_fatal("nv::InitCheck before nv::InitializeGraphics");
}

// ---- nn::vi: the identities are small zeroed blocks in the guest-visible kernel region, in case SDK code reads them
static int vi_ready;
static void *display, *layer, *window;

// void nn::vi::Initialize()
static void ov_vi_initialize(Cpu *c) {
    (void)c;
    plat_mutex_lock(&lock);
    if (!display) {
        display = mem_kernel_alloc(64, 16);
        layer = mem_kernel_alloc(64, 16);
        window = mem_kernel_alloc(64, 16);
    }
    vi_ready = 1;
    plat_mutex_unlock(&lock);
}

static int vi_up(void) {
    plat_mutex_lock_shared(&lock);
    int r = vi_ready;
    plat_mutex_unlock_shared(&lock);
    return r;
}

// Result nn::vi::OpenDefaultDisplay(Display **out)
static void ov_open_display(Cpu *c) {
    void **out = arg_p(c, 0);
    if (!out || !vi_up()) { ret_x(c, VI_R_INVALID); return; }
    *out = display;
    ret_x(c, 0);
}

// Result nn::vi::CreateLayer(Layer **out, Display *display)
static void ov_create_layer(Cpu *c) {
    void **out = arg_p(c, 0);
    if (!out || !vi_up() || arg_p(c, 1) != display) { ret_x(c, VI_R_INVALID); return; }
    *out = layer;
    ret_x(c, 0);
}

// Result nn::vi::GetNativeWindow(void **out, Layer *layer): a placeholder the NVN layer recognises
static void ov_native_window(Cpu *c) {
    void **out = arg_p(c, 0);
    if (!out || !vi_up() || arg_p(c, 1) != layer) { ret_x(c, VI_R_INVALID); return; }
    *out = window;
    ret_x(c, 0);
}

// Result nn::vi::GetDisplayVsyncEvent(os::SystemEventType *event, Display *display): auto-clear system event
static void ov_vsync_event(Cpu *c) {
    uint64_t ev = arg_x(c, 0);
    if (!ev || !vi_up() || arg_p(c, 1) != display) { ret_x(c, VI_R_INVALID); return; }
    kern_bind_system_event(c, ev, 1);
    gfx_vsync_bind(ev);
    ret_x(c, 0);
}

// ---- HDR (D-130): the game's frame manager asks every frame (main 0x700226ce40): QueryDisplayHdrStatus fills its "HDR
// on" byte and a peak luminance (u16, nits; it keeps the smaller of that and its own cap), QueryDisplayHdrPaperWhite
// the paper white (u16 nits, scaled by its float). MKW_HDR=1 answers on; MKW_HDR_PEAK_NITS (1000) and
// MKW_HDR_PAPER_WHITE (203, BT.2408's graphics white) the levels. On exactly when the swapchain is HDR10 (D-131).
static int hdr_cfg(const char *k, int def) {
    const char *e = cfg_get(k);
    return e && *e ? atoi(e) : def;
}
int gfx_hdr_active(void);   // gfx_present.c: the swapchain is HDR10 (MKW_HDR decided it)
static int hdr_on(void) { return gfx_hdr_active(); }

// D-131: the peak the user calibrated (Settings > Screen and Video > Adjust HDR): sceSystemServiceGetHdrToneMapLuminance
// fills three floats (the PS4 layout: full-frame peak, peak, black level; 100/100/0 without HDR, AnyPS5's notes).
// The larger of the first two, when it is a plausible peak; MKW_HDR_PEAK_NITS wins.
#ifdef __PROSPERO__
int sceSystemServiceGetHdrToneMapLuminance(void *out);
#endif
static int hdr_peak_nits(void) {
    static int peak;
    if (peak) return peak;
    const char *e = cfg_get("MKW_HDR_PEAK_NITS");
    if (e && *e && atoi(e) > 0) return peak = atoi(e);
    peak = 1000;
#ifdef __PROSPERO__
    float f[16] = {0};
    int r = sceSystemServiceGetHdrToneMapLuminance(f);
    float m = f[0] > f[1] ? f[0] : f[1];
    if (r == 0 && m >= 200 && m <= 10000) peak = (int)(m + 0.5f);
    rt_log("vi: the console's HDR calibration (%d): %.1f, %.1f, %.3f nits: peak %d (MKW_HDR_PEAK_NITS overrides)", r,
           f[0], f[1], f[2], peak);
#endif
    return peak;
}

// Result nn::vi::QueryDisplayHdrStatus(bool *on, HdrOutputFormat *format, u16 *peak_nits, const Display *display)
static void ov_hdr_status(Cpu *c) {
    uint8_t *on = arg_p(c, 0);
    uint32_t *fmt = arg_p(c, 1);
    uint16_t *peak = arg_p(c, 2);
    int h = hdr_on();
    if (on) *on = (uint8_t)h;
    if (fmt) *fmt = h ? 1u : 0u;   // the enum's values are not known; the frame manager drops it
    if (peak) *peak = (uint16_t)(h ? hdr_peak_nits() : 0);
    static int logged;
    if (!logged++) rt_log("vi: QueryDisplayHdrStatus answered HDR %s, peak %u nits (MKW_HDR, D-130)", h ? "on" : "off",
                          h ? (unsigned)hdr_peak_nits() : 0u);
    ret_x(c, 0);
}

// Result nn::vi::QueryDisplayHdrPaperWhite(u16 *nits, const Display *display)
static void ov_hdr_paper_white(Cpu *c) {
    uint16_t *pw = arg_p(c, 0);
    if (pw) *pw = (uint16_t)hdr_cfg("MKW_HDR_PAPER_WHITE", 203);
    ret_x(c, 0);
}

// Result nn::vi::SetLayerNextHdr{Standard,Extended}ContentLuminanceRangeMetadata(Layer *, u16, u16): logged once
static void ov_hdr_meta_std(Cpu *c) {
    static int n;
    if (n++ < 2) rt_log("vi: HDR standard content luminance %u..%u", (unsigned)(uint16_t)arg_x(c, 1), (unsigned)(uint16_t)arg_x(c, 2));
    ret_x(c, 0);
}
static void ov_hdr_meta_ext(Cpu *c) {
    static int n;
    if (n++ < 2) rt_log("vi: HDR extended content luminance %u..%u", (unsigned)(uint16_t)arg_x(c, 1), (unsigned)(uint16_t)arg_x(c, 2));
    ret_x(c, 0);
}

// void *nvnBootstrapLoader(const char *name): the first NVN call
static void ov_nvn_bootstrap(Cpu *c) {
    const char *name = arg_p(c, 0);
    if (!name) name = "(null)";
    static int32_t first = 1;
    if (rt_config()->boot && plat_xchg32(&first, 0)) rt_boot_event("nvn", c, name);   // ends --boot; returns
                                                                                                // when --seconds goes on
    ret_x(c, nvn_proc_address(name));
}

// The NVN procs need their synthetic addresses before hostfn_seal; the loader seals at the end of rt_boot, so the
// registration runs at start-up instead of through boot.c.
__attribute__((constructor)) static void ov_nvn_procs_register(void) { nvn_procs_register(); }

HOST_OVERRIDE("_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", ov_graphics_allocator);
HOST_OVERRIDE("_ZN2nv18InitializeGraphicsEPvm", ov_initialize_graphics);
HOST_OVERRIDE("_ZN2nv9InitCheckEv", ov_init_check);
HOST_OVERRIDE("_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", ov_devtools_allocator);
HOST_OVERRIDE("_ZN2nn2vi10InitializeEv", ov_vi_initialize);
HOST_OVERRIDE("_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", ov_open_display);
HOST_OVERRIDE("_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", ov_create_layer);
HOST_OVERRIDE("_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", ov_native_window);
HOST_OVERRIDE("_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE", ov_vsync_event);
HOST_OVERRIDE("nvnBootstrapLoader", ov_nvn_bootstrap);
HOST_OVERRIDE("_ZN2nn2vi21QueryDisplayHdrStatusEPbPNS0_15HdrOutputFormatEPtPKNS0_7DisplayE", ov_hdr_status);
HOST_OVERRIDE("_ZN2nn2vi25QueryDisplayHdrPaperWhiteEPtPKNS0_7DisplayE", ov_hdr_paper_white);
HOST_OVERRIDE("_ZN2nn2vi52SetLayerNextHdrStandardContentLuminanceRangeMetadataEPNS0_5LayerEtt", ov_hdr_meta_std);
HOST_OVERRIDE("_ZN2nn2vi52SetLayerNextHdrExtendedContentLuminanceRangeMetadataEPNS0_5LayerEtt", ov_hdr_meta_ext);
