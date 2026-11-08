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

/* Call a guest function from native code on the same thread (arguments x0..x3; returns x0). */
static uint64_t guest_call_fn(CpuState *c, GuestFn f, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    uint64_t saved[31];
    memcpy(saved, c->x, sizeof saved);
    c->x[0] = a0; c->x[1] = a1; c->x[2] = a2; c->x[3] = a3;
    f(c);
    uint64_t r = c->x[0];
    memcpy(c->x, saved, sizeof saved);
    return r;
}

static uint64_t guest_call(CpuState *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    uint64_t saved[31];
    memcpy(saved, c->x, sizeof saved);
    c->x[0] = a0; c->x[1] = a1; c->x[2] = a2; c->x[3] = a3;
    GuestFn f = ft_lookup(fn);
    if (!f) rt_fatal("guest_call: no function at %s", ft_describe(fn));
    f(c);
    uint64_t r = c->x[0];
    memcpy(c->x, saved, sizeof saved);
    return r;
}

static uint64_t guest_object(uint64_t size) { return mem_alloc((size + 0xfff) & ~0xfffull, 0x1000, MS_NORMAL, MP_R | MP_W); }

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
    guest_call(c, attach, c->x[0], kevent_readable_handle(g.vsync), 1, 1);
    c->x[0] = 0;
}

/* ---- NVN (D-024) ----
 * The SDK's own loader gives the real function for each name. Functions that only fill in
 * client-side structs (builders, state objects: pure CPU code in the SDK) keep the lifted SDK
 * code; functions that reach the GPU, its memory or the driver are native (the table below).
 * Until those exist, the native entries are fatal on first call and name themselves. */
static GuestFn real_bootstrap_loader;
static uint64_t real_get_proc_address;

typedef struct { const char *name; GuestFn fn; } NvnNative;
static void nvn_unimplemented(CpuState *c);
static const NvnNative nvn_native[] = {
    {"nvnDeviceInitialize", nvn_unimplemented},
    {0, 0},
};

/* Struct-only families: the lifted SDK implementation is used. Decided per prefix from reading
 * their SDK code (setters and getters on the caller's struct); anything else is native. */
static const char *const nvn_lifted_prefixes[] = {
    "nvnDeviceBuilder", "nvnQueueBuilder", "nvnTextureBuilder", "nvnSamplerBuilder", "nvnBufferBuilder",
    "nvnMemoryPoolBuilder", "nvnWindowBuilder", "nvnBlendState", "nvnChannelMaskState", "nvnColorState",
    "nvnDepthStencilState", "nvnMultisampleState", "nvnPolygonState", "nvnVertexAttribState",
    "nvnVertexStreamState", 0,
};

static void nvn_unimplemented(CpuState *c) {
    const char *name = native_name(c->pc);
    rt_backtrace(c);
    rt_fatal("NVN function %s not implemented (from %s)", name ? name : "?", ft_describe(c->x[30]));
}

static int nvn_is_lifted(const char *name) {
    for (int i = 0; nvn_lifted_prefixes[i]; i++)
        if (strncmp(name, nvn_lifted_prefixes[i], strlen(nvn_lifted_prefixes[i])) == 0) return 1;
    return 0;
}

static uint64_t nvn_resolve(CpuState *c, const char *name, uint64_t name_addr) {
    for (int i = 0; nvn_native[i].name; i++)
        if (strcmp(nvn_native[i].name, name) == 0) return native_function(name, nvn_native[i].fn);
    if (nvn_is_lifted(name)) {
        uint64_t real = guest_call(c, real_get_proc_address, 0, name_addr, 0, 0);
        if (real) return real;
    }
    return native_function(name, nvn_unimplemented);
}

static void nvn_get_proc_address(CpuState *c) {  /* (NVNdevice*, const char* name) -> function pointer */
    const char *name = (const char *)(uintptr_t)c->x[1];
    g.nvn_requested++;
    uint64_t f = nvn_resolve(c, name, c->x[1]);
    uint64_t real = guest_call(c, real_get_proc_address, 0, c->x[1], 0, 0);
    rt_log("gfx: nvn %s -> %s (sdk %s)", name, module_symbolize(f), ft_describe(real));
    c->x[0] = f;
}

static void nvn_bootstrap_loader(CpuState *c) {  /* (const char* name) -> function pointer */
    const char *name = (const char *)(uintptr_t)c->x[0];
    if (!real_get_proc_address) {
        static const char gpa[] = "nvnDeviceGetProcAddress";
        uint64_t s = mem_alloc(0x1000, 0x1000, MS_NORMAL, MP_R | MP_W);
        memcpy((void *)(uintptr_t)s, gpa, sizeof gpa);
        real_get_proc_address = guest_call_fn(c, real_bootstrap_loader, s, 0, 0, 0);
        rt_log("gfx: the SDK's nvnDeviceGetProcAddress is %s", module_symbolize(real_get_proc_address));
    }
    rt_log("gfx: nvnBootstrapLoader(\"%s\")", name);
    if (strcmp(name, "nvnDeviceGetProcAddress") == 0) c->x[0] = native_function(name, nvn_get_proc_address);
    else c->x[0] = nvn_resolve(c, name, c->x[0]);
}

void gfx_install(void) {
    native_override("sdk", "_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_set_allocator);
    native_override("sdk", "_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", nv_set_devtools_allocator);
    native_override("sdk", "_ZN2nv18InitializeGraphicsEPvm", nv_initialize);
    native_override("sdk", "_ZN2nn2vi10InitializeEv", vi_initialize);
    native_override("sdk", "_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", vi_open_default_display);
    native_override("sdk", "_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", vi_create_layer);
    native_override("sdk", "_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", vi_get_native_window);
    native_override("sdk", "_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE", vi_get_vsync_event);
    real_bootstrap_loader = ft_lookup(rt_export("sdk", "nvnBootstrapLoader"));
    native_override("sdk", "nvnBootstrapLoader", nvn_bootstrap_loader);
}
