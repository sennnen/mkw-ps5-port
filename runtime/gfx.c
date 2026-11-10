/* Graphics and display boundary (D-012, D-023): the game reaches the GPU through `nv::` (driver
 * set-up), `nn::vi::` (display, layer, vsync) and the NVN API (`nvnBootstrapLoader` and the
 * function pointers it hands out). The runtime replaces these natively instead of lifting the
 * SDK's NVN driver and its Switch 2 graphics-server protocol (`nn::gsv`, am's graphics supervisor).
 *
 * This file is the skeleton: it records what the game passes, gives the display objects and the
 * vsync event, and hands out a native address for every NVN function the game asks for. NVN
 * functions not implemented yet are fatal on first call, naming themselves; the log of requested
 * names is the exact NVN surface the game uses. The Vulkan-backed implementation follows. */
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "rt.h"


static struct {
    uint64_t alloc_fn, free_fn, realloc_fn, alloc_user;   /* nv::SetGraphicsAllocator */
    uint64_t dt_alloc_fn, dt_free_fn, dt_realloc_fn, dt_user;
    uint64_t mem, mem_size;                                /* nv::InitializeGraphics */
    uint64_t display, layer, native_window;
    KEvent *vsync;
    int nvn_requested;
} g;

static uint64_t guest_object(uint64_t size) { return guest_alloc(size); }

/* ---- nv:: ---- */
static void nv_set_allocator(CpuState *c) {
    g.alloc_fn = c->x[0]; g.free_fn = c->x[1]; g.realloc_fn = c->x[2]; g.alloc_user = c->x[3];
    rt_log("gfx: nv::SetGraphicsAllocator(%s, ...)", module_symbolize(g.alloc_fn));
}
static void nv_set_devtools_allocator(CpuState *c) {
    g.dt_alloc_fn = c->x[0]; g.dt_free_fn = c->x[1]; g.dt_realloc_fn = c->x[2]; g.dt_user = c->x[3];
}
static void nv_initialize(CpuState *c) {
    g.mem = c->x[0]; g.mem_size = c->x[1];
    rt_log("gfx: nv::InitializeGraphics(0x%llx, 0x%llx)", (unsigned long long)g.mem, (unsigned long long)g.mem_size);
}
/* nv::InitCheck(): the SDK aborts when its own driver was never brought up; ours is native. */
static void nv_init_check(CpuState *c) { (void)c; }
/* nv::GetGraphicsMemoryInfo(nv::MemoryInfo*): 64 bytes; the SDK copies four ints of the driver's
 * status into the first four 64-bit fields and zeroes the rest (read from its code). Taken to be
 * free, allocatable, minimum free, minimum allocatable bytes of the memory given to
 * nv::InitializeGraphics (the names of nns::nvdrv::NvDrvStatus on Switch 1: UNVERIFIED here). We
 * use none of that memory, so most of it is reported free. */
static void nv_memory_info(CpuState *c) {
    uint64_t *m = (uint64_t *)(uintptr_t)c->x[0];
    uint64_t size = g.mem_size > 0x7fffffffull ? 0x7fffffffull : g.mem_size;  /* the SDK's fields are ints */
    memset(m, 0, 64);
    m[0] = size / 8 * 7;
    m[1] = size / 4 * 3;
    m[2] = size / 4 * 3;
    m[3] = size / 2;
    static int logged;
    if (!logged++) rt_log("gfx: nv::GetGraphicsMemoryInfo: %llu MiB free reported", (unsigned long long)(m[0] >> 20));
}
/* nn::codec::video::Initialize / Finalize: the SDK's versions open the video codec service (its
 * IPC shim crashed on a null session here). The game calls Initialize on the title screen after
 * nv::InitCheck; what it does with video afterwards is not known yet (these are the only two
 * functions of nn::codec::video it imports). Answered as success (w0 = 0; return type UNVERIFIED). */
static void codec_video_initialize(CpuState *c) { rt_log("gfx: nn::codec::video::Initialize (accepted, no decoder yet)"); c->x[0] = 0; }
static void codec_video_finalize(CpuState *c) { rt_log("gfx: nn::codec::video::Finalize"); c->x[0] = 0; }

/* ---- nn::vi:: (results are nn::Result in w0) ---- */
static void vi_initialize(CpuState *c) { c->x[0] = 0; }
static void vi_open_default_display(CpuState *c) {  /* (Display** out) */
    if (!g.display) g.display = guest_object(0x100);
    *(uint64_t *)(uintptr_t)c->x[0] = g.display;
    c->x[0] = 0;
}
static void vi_create_layer(CpuState *c) {  /* (Layer** out, Display*) */
    if (!g.layer) g.layer = guest_object(0x100);
    *(uint64_t *)(uintptr_t)c->x[0] = g.layer;
    c->x[0] = 0;
}
static void vi_get_native_window(CpuState *c) {  /* (void** out, Layer*) */
    if (!g.native_window) g.native_window = guest_object(0x100);
    *(uint64_t *)(uintptr_t)c->x[0] = g.native_window;
    c->x[0] = 0;
}

/* The display's vsync: a host thread signals the event at 60 Hz (the Switch 2 TV refresh assumed;
 * unverified, VRR is queried separately). */
static void *vsync_thread(void *p) {
    (void)p;
    uint64_t next = host_ticks_ns();
    for (;;) {
        next += 16666667;
        uint64_t now = host_ticks_ns();
        if (next > now) host_sleep_ns(next - now);
        kevent_signal(g.vsync);
    }
    return 0;
}

static void vi_get_vsync_event(CpuState *c) {  /* (os::SystemEventType*, Display*) */
    if (!g.vsync) {
        g.vsync = kevent_new("vi:Vsync");
        pthread_t t;
        pthread_create(&t, 0, vsync_thread, 0);
        pthread_detach(t);
    }
    /* Attach a readable handle with the SDK's own nn::os code, so the event object is laid out
     * exactly as the SDK expects: AttachReadableHandleToSystemEvent(event, handle, managed,
     * clear mode 1 = auto). */
    uint64_t attach = rt_export("sdk", "_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE");
    if (!attach) rt_fatal("gfx: sdk has no nn::os::AttachReadableHandleToSystemEvent");
    GCALL(c, attach, c->x[0], kevent_readable_handle(g.vsync), 1, 1);
    c->x[0] = 0;
}

void gfx_install(void) {
    native_override("sdk", "_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_set_allocator);
    native_override("sdk", "_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_set_devtools_allocator);
    native_override("sdk", "_ZN2nv18InitializeGraphicsEPvm", nv_initialize);
    native_override("sdk", "_ZN2nv9InitCheckEv", nv_init_check);
    native_override("sdk", "_ZN2nn5codec5video10InitializeEv", codec_video_initialize);
    native_override("sdk", "_ZN2nn5codec5video8FinalizeEv", codec_video_finalize);
    native_override("sdk", "_ZN2nv21GetGraphicsMemoryInfoEPNS_10MemoryInfoE", nv_memory_info);
    native_override("sdk", "_ZN2nn2vi10InitializeEv", vi_initialize);
    native_override("sdk", "_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", vi_open_default_display);
    native_override("sdk", "_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", vi_create_layer);
    native_override("sdk", "_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", vi_get_native_window);
    native_override("sdk", "_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE", vi_get_vsync_event);
    nvn_install();
}
