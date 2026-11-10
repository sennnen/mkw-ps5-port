/* Vulkan core for the graphics backend (D-029): one instance, device and graphics queue, and on
 * the PS5 a swapchain on the TV (VK_KHR_display on VideoOut, the RADV driver linked into the
 * title). On the Mac the same code runs headless on MoltenVK, for development: frames are
 * rendered and can be checked by reading them back, nothing is shown.
 *
 * Vulkan is loaded through host_vk_get_instance_proc_addr (platform layer) with VK_NO_PROTOTYPES;
 * every function used is listed in VK_FNS. Queue submission and presentation are serialised by
 * vk_lock (NVN work arrives from several game threads). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vk.h"

#define X(n) PFN_vk##n vk##n;
VK_FNS(X)
#undef X

Vk vk;
static int vk_state;  /* 0 not tried, 1 ready, -1 failed */

#include <pthread.h>
static pthread_mutex_t lock_m = PTHREAD_MUTEX_INITIALIZER;
void vk_lock(void) { pthread_mutex_lock(&lock_m); }
void vk_unlock(void) { pthread_mutex_unlock(&lock_m); }

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

static int load(VkInstance inst) {
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)host_vk_get_instance_proc_addr();
    if (!gipa) return 0;
    int ok = 1;
    /* Global commands come back only for a null instance, instance commands only for a real one;
     * keep what each query gives. Display/swapchain commands are optional (headless). */
#define X(n) { PFN_vk##n f = (PFN_vk##n)gipa(inst, "vk" #n); if (f) vk##n = f; }
    VK_FNS(X)
#undef X
    if (inst) {
#define REQ(n) if (!vk##n) { rt_log("vk: missing vk" #n); ok = 0; }
        REQ(CreateDevice) REQ(GetDeviceQueue) REQ(QueueSubmit) REQ(CreateImage) REQ(CmdBlitImage) REQ(CmdClearColorImage)
#undef REQ
    }
    return inst ? ok : vkCreateInstance != 0;
}

static int create_display_swapchain(void) {
    uint32_t n = 1;
    VkDisplayPropertiesKHR disp;
    if (vkGetPhysicalDeviceDisplayPropertiesKHR(vk.phys, &n, &disp) < 0 || n < 1) { rt_log("vk: no display"); return 0; }
    VkDisplayModePropertiesKHR modes[8];
    uint32_t nm = 8;
    vkGetDisplayModePropertiesKHR(vk.phys, disp.display, &nm, modes);
    if (!nm) { rt_log("vk: display has no modes"); return 0; }
    rt_log("vk: display %s %ux%u, mode %ux%u at %.2f Hz", disp.displayName ? disp.displayName : "?",
           disp.physicalResolution.width, disp.physicalResolution.height, modes[0].parameters.visibleRegion.width,
           modes[0].parameters.visibleRegion.height, modes[0].parameters.refreshRate / 1000.0);
    VkDisplaySurfaceCreateInfoKHR si = {.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR,
                                        .displayMode = modes[0].displayMode,
                                        .transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                        .alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
                                        .imageExtent = modes[0].parameters.visibleRegion};
    if (vkCreateDisplayPlaneSurfaceKHR(vk.inst, &si, NULL, &vk.surface)) { rt_log("vk: no display surface"); return 0; }
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.phys, vk.surface, &caps);
    vk.extent = caps.currentExtent.width ? caps.currentExtent : modes[0].parameters.visibleRegion;
    uint32_t images = caps.minImageCount + 1;
    if (caps.maxImageCount && images > caps.maxImageCount) images = caps.maxImageCount;
    VkSwapchainCreateInfoKHR sc = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
                                   .surface = vk.surface,
                                   .minImageCount = images,
                                   .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
                                   .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                                   .imageExtent = vk.extent,
                                   .imageArrayLayers = 1,
                                   .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                   .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                   .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                   .presentMode = VK_PRESENT_MODE_FIFO_KHR,
                                   .clipped = VK_TRUE};
    if (vkCreateSwapchainKHR(vk.dev, &sc, NULL, &vk.swapchain)) { rt_log("vk: vkCreateSwapchainKHR failed"); return 0; }
    vk.nswap = 8;
    vkGetSwapchainImagesKHR(vk.dev, vk.swapchain, &vk.nswap, vk.swap);
    VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(vk.dev, &semi, NULL, &vk.acquired);
    vkCreateSemaphore(vk.dev, &semi, NULL, &vk.rendered);
    for (uint32_t i = 0; i < vk.nswap && i < 8; i++) vkCreateSemaphore(vk.dev, &semi, NULL, &vk.rendered_img[i]);
    rt_log("vk: swapchain %ux%u, %u images", vk.extent.width, vk.extent.height, vk.nswap);
    return 1;
}

/* ---- frames in flight (D-043) ----
 * Work is recorded into the current frame's command buffers and submitted without waiting: the
 * CPU runs ahead of the GPU by up to `nframes - 1` frames. Each frame has its own command pool,
 * fence and acquire semaphore; a frame's slot is reused only after its fence has signalled, and
 * objects released while frames are in flight (images, buffers, memory, views) are destroyed then.
 * vk_kick() submits what was recorded so far (no fence) so the GPU starts early; vk_frame_end()
 * submits the rest with the frame's fence and moves to the next slot. With MKW_FRAMES_IN_FLIGHT=1
 * every kick and frame end waits for the GPU (the behaviour before D-043, for diagnostics). */
#define VK_MAX_FRAMES 4
typedef struct { int kind; uint64_t h; } VkDead;
typedef struct {
    VkCommandPool pool;
    VkCommandBuffer *cbs;
    uint32_t ncb, used;
    VkCommandBuffer cur;   /* open command buffer, or 0 */
    VkFence fence;
    VkSemaphore acquired;  /* swapchain acquire (display) */
    int open, pending;
    int work;              /* something was recorded in it (a command buffer was opened) */
    uint64_t seq;
    VkDead *dead;
    uint32_t ndead, capdead;
} VkFrame;
static VkFrame frames[VK_MAX_FRAMES];
static uint32_t nframes = 1, fcur;
static uint64_t seq_submitted, seq_done;
static void (*frame_hook)(int slot);

static void frames_init(void) {
    const char *e = getenv("MKW_FRAMES_IN_FLIGHT");
#ifdef __APPLE__
    uint32_t dflt = 3;
#else
    uint32_t dflt = 2;  /* PS5: each frame in flight holds its own staging buffer (64 MB or more); memory is short there */
#endif
    nframes = e && atoi(e) >= 1 ? (uint32_t)atoi(e) : dflt;
    if (nframes > VK_MAX_FRAMES) nframes = VK_MAX_FRAMES;
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                   .queueFamilyIndex = vk.family};
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < nframes; i++) {
        vkCreateCommandPool(vk.dev, &pci, NULL, &frames[i].pool);
        vkCreateFence(vk.dev, &fci, NULL, &frames[i].fence);
        if (vk.display) vkCreateSemaphore(vk.dev, &semi, NULL, &frames[i].acquired);
    }
    rt_log("vk: %u frames in flight", nframes);
}
void vk_set_frame_hook(void (*hook)(int slot)) { frame_hook = hook; }
int vk_frames_in_flight(void) { return (int)nframes; }

static void lost(VkResult r, const char *what) {
    if (r && !vk.lost) {
        vk.lost = r;
        rt_log("vk: %s failed (%d; device lost = -4)", what, (int)r);
    }
}
static void destroy_dead(VkFrame *f) {
    for (uint32_t i = 0; i < f->ndead; i++) {
        VkDead *d = &f->dead[i];
        switch (d->kind) {
        case VK_DEAD_IMAGE: vkDestroyImage(vk.dev, (VkImage)d->h, NULL); break;
        case VK_DEAD_VIEW: vkDestroyImageView(vk.dev, (VkImageView)d->h, NULL); break;
        case VK_DEAD_BUFFER: vkDestroyBuffer(vk.dev, (VkBuffer)d->h, NULL); break;
        case VK_DEAD_MEMORY: vkFreeMemory(vk.dev, (VkDeviceMemory)d->h, NULL); break;
        }
    }
    f->ndead = 0;
}
/* Wait for a submitted frame's fence (vk_lock held). */
volatile uint64_t vk_submit_since;  /* when the vkQueueSubmit now running was entered, 0 outside one */
uint64_t vk_wait_ns;   /* time the CPU spent waiting for the GPU (diagnostics) */
uint64_t vk_queue_ns;  /* in vkQueueSubmit of frame work (MoltenVK encodes there) */
uint64_t vk_flip_ns;   /* acquiring a swapchain image and queueing its present */
static void frame_wait(VkFrame *f) {
    if (!f->pending) return;
    uint64_t t0 = host_ticks_ns();
    /* A frame the GPU does not finish in 10 s is a hang (seen on the PS5: the console kills its
     * system UI after 1 s of it and never signals the fence). The fence is polled: the PS5
     * driver's vkWaitForFences does not come back at its timeout while the GPU is stuck (the
     * render thread spun in it for good). The hang is reported as a lost device, so the failure
     * report with the GPU's progress marks is printed. */
    VkResult r;
    for (unsigned n = 0;; n++) {
        r = vkGetFenceStatus(vk.dev, f->fence);
        if (r != VK_NOT_READY) break;
        if (n < 2000) {
#if defined(__x86_64__)
            __builtin_ia32_pause();
#endif
            continue;
        }
        if (host_ticks_ns() - t0 > 10000000000ull) {
            rt_log("vk: the GPU did not finish a frame within 10 s: treated as a lost device");
            r = VK_ERROR_DEVICE_LOST;
            break;
        }
        host_sleep_ns(n < 4000 ? 20000 : 200000);
    }
    vk_wait_ns += host_ticks_ns() - t0;
    lost(r, "vkWaitForFences");
    vkResetFences(vk.dev, 1, &f->fence);
    f->pending = 0;
    if (f->seq > seq_done) seq_done = f->seq;
    destroy_dead(f);  /* nothing submitted up to this frame uses them any more, and nothing later does */
}
/* Open the current slot for recording: its previous submission has finished, its objects released. */
static VkFrame *frame_open(void) {
    VkFrame *f = &frames[fcur];
    if (f->open) return f;
    frame_wait(f);
    destroy_dead(f);  /* (a frame whose submit failed) */
    vkResetCommandPool(vk.dev, f->pool, 0);
    f->used = 0;
    f->cur = VK_NULL_HANDLE;
    f->open = 1;
    f->work = 0;
    if (frame_hook) frame_hook((int)fcur);
    return f;
}
int vk_frame_slot(void) { frame_open(); return (int)fcur; }

VkCommandBuffer vk_cmd(void) {
    VkFrame *f = frame_open();
    if (f->cur) return f->cur;
    if (f->used == f->ncb) {
        uint32_t n = f->ncb ? f->ncb * 2 : 16;
        f->cbs = realloc(f->cbs, n * sizeof *f->cbs);
        VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = f->pool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = n - f->ncb};
        vkAllocateCommandBuffers(vk.dev, &cai, f->cbs + f->ncb);
        f->ncb = n;
    }
    f->cur = f->cbs[f->used++];
    f->work = 1;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(f->cur, &bi);
    return f->cur;
}

static VkResult submit(VkCommandBuffer cb, VkSemaphore wait, VkPipelineStageFlags stage, VkSemaphore signal, VkFence fence) {
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = wait ? 1 : 0, .pWaitSemaphores = &wait,
                       .pWaitDstStageMask = &stage, .commandBufferCount = cb ? 1 : 0, .pCommandBuffers = &cb,
                       .signalSemaphoreCount = signal ? 1 : 0, .pSignalSemaphores = &signal};
    uint64_t t0 = host_ticks_ns();
    vk_submit_since = t0;  /* the PS5 driver's submit spins for ever when the GPU is stuck in earlier work (nvnvk_hang_check) */
    VkResult r = vkQueueSubmit(vk.queue, 1, &si, fence);
    vk_submit_since = 0;
    vk_queue_ns += host_ticks_ns() - t0;
    lost(r, "vkQueueSubmit");
    return r;
}

void vk_kick(void) {
    VkFrame *f = &frames[fcur];
    if (!f->open || !f->cur) return;
    vkEndCommandBuffer(f->cur);
    submit(f->cur, VK_NULL_HANDLE, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_NULL_HANDLE, VK_NULL_HANDLE);
    f->cur = VK_NULL_HANDLE;
    if (nframes == 1) vk_queue_idle();
}

/* The fence goes with the frame's last command buffer (an empty one if everything was kicked): a
 * queue runs its submissions in order, so that one completing means the kicked ones have (what
 * every driver does; the specification only promises it for the batch the fence is given with). */
uint64_t vk_frame_end(VkSemaphore wait, VkPipelineStageFlags wait_stage, VkSemaphore signal) {
    VkFrame *f = frame_open();
    VkCommandBuffer last = vk_cmd();
    vkEndCommandBuffer(last);
    VkResult r = submit(last, wait, wait_stage, signal, f->fence);
    f->cur = VK_NULL_HANDLE;
    f->open = 0;
    f->seq = ++seq_submitted;
    f->pending = r == VK_SUCCESS;
    if (!f->pending) { vkQueueWaitIdle(vk.queue); seq_done = f->seq; }  /* nothing will signal the fence */
    fcur = (fcur + 1) % nframes;
    if (nframes == 1) frame_wait(f);
    return f->seq;
}

/* The frame whose completion means "everything recorded so far is done": the open frame if it holds
 * work, else the last one ended. */
uint64_t vk_frame_seq(void) { return frames[fcur].open && frames[fcur].work ? seq_submitted + 1 : seq_submitted; }
uint64_t vk_frame_next(void) { return seq_submitted + 1; }  /* the frame being recorded, or the next one */
uint64_t vk_frame_done(void) { return seq_done; }

void vk_wait_frame(uint64_t seq) {
    if (seq > seq_submitted) vk_frame_end(VK_NULL_HANDLE, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < nframes; i++)
        if (frames[i].pending && frames[i].seq <= seq) frame_wait(&frames[i]);
    if (seq_done < seq && seq <= seq_submitted) seq_done = seq;  /* nothing older is pending */
}

void vk_idle(void) {
    if (frames[fcur].open) vk_frame_end(VK_NULL_HANDLE, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < nframes; i++) frame_wait(&frames[i]);
}

void vk_queue_idle(void) {
    uint64_t t0 = host_ticks_ns();
    lost(vkQueueWaitIdle(vk.queue), "vkQueueWaitIdle");
    vk_wait_ns += host_ticks_ns() - t0;
}

void vk_defer(int kind, uint64_t handle) {
    if (!handle) return;
    VkFrame *f = frame_open();  /* released after this frame (submitted after every user) completes */
    if (f->ndead == f->capdead) {
        f->capdead = f->capdead ? f->capdead * 2 : 256;
        f->dead = realloc(f->dead, f->capdead * sizeof *f->dead);
    }
    f->dead[f->ndead++] = (VkDead){kind, handle};
}

int vk_init(void) {
    vk_lock();
    if (vk_state) { vk_unlock(); return vk_state > 0; }
    vk_state = -1;
    if (!load(VK_NULL_HANDLE)) { rt_log("vk: no Vulkan loader"); vk_unlock(); return 0; }
    uint32_t nie = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &nie, NULL);
    VkExtensionProperties *ie = calloc(nie + 1, sizeof *ie);
    vkEnumerateInstanceExtensionProperties(NULL, &nie, ie);
    const char *iext[4];
    uint32_t ni = 0;
    VkInstanceCreateFlags iflags = 0;
    if (has_ext(ie, nie, "VK_KHR_display") && has_ext(ie, nie, "VK_KHR_surface")) {
        iext[ni++] = "VK_KHR_surface";
        iext[ni++] = "VK_KHR_display";
        vk.display = 1;
    }
    if (has_ext(ie, nie, "VK_KHR_portability_enumeration")) {  /* MoltenVK */
        iext[ni++] = "VK_KHR_portability_enumeration";
        iflags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
    free(ie);
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "mkw", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .flags = iflags, .pApplicationInfo = &app,
                                .enabledExtensionCount = ni, .ppEnabledExtensionNames = iext};
    VkResult r = vkCreateInstance(&ici, NULL, &vk.inst);
    if (r) { rt_log("vk: vkCreateInstance failed (%d)", r); vk_unlock(); return 0; }
    if (!load(vk.inst)) { vk_unlock(); return 0; }
    uint32_t npd = 1;
    vkEnumeratePhysicalDevices(vk.inst, &npd, &vk.phys);
    if (!npd) { rt_log("vk: no GPU"); vk_unlock(); return 0; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(vk.phys, &props);
    vk.props = props;
    VkQueueFamilyProperties qf[16];
    uint32_t nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(vk.phys, &nq, qf);
    vk.family = ~0u;
    for (uint32_t i = 0; i < nq; i++)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { vk.family = i; break; }
    uint32_t nde = 0;
    vkEnumerateDeviceExtensionProperties(vk.phys, NULL, &nde, NULL);
    VkExtensionProperties *de = calloc(nde + 1, sizeof *de);
    vkEnumerateDeviceExtensionProperties(vk.phys, NULL, &nde, de);
    const char *dext[14];
    uint32_t nd = 0;
    if (vk.display && has_ext(de, nde, "VK_KHR_swapchain")) dext[nd++] = "VK_KHR_swapchain";
    else vk.display = 0;
    if (has_ext(de, nde, "VK_KHR_portability_subset")) { dext[nd++] = "VK_KHR_portability_subset"; vk.portability = 1; }
    if (has_ext(de, nde, "VK_EXT_depth_clip_control")) { dext[nd++] = "VK_EXT_depth_clip_control"; vk.depth_clip_control = 1; }
    /* D-046: flat-interpolated inputs take the primitive's last vertex on the console (UNVERIFIED:
     * the other NVN 2 port's finding, and the OpenGL convention NVN follows elsewhere); Vulkan's
     * default is the first. MKW_PROVOKING_FIRST keeps Vulkan's default (diagnostics). */
    if (has_ext(de, nde, "VK_EXT_provoking_vertex") && !getenv("MKW_PROVOKING_FIRST")) { dext[nd++] = "VK_EXT_provoking_vertex"; vk.provoking_last = 1; }
    if (has_ext(de, nde, "VK_EXT_external_memory_host") && !getenv("MKW_NO_HOST_IMPORT")) {
        dext[nd++] = "VK_EXT_external_memory_host";
        vk.host_import = 1;
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp};
        vkGetPhysicalDeviceProperties2(vk.phys, &p2);
        vk.host_align = hp.minImportedHostPointerAlignment ? hp.minImportedHostPointerAlignment : 4096;
        rt_log("vk: host memory import, alignment %llu", (unsigned long long)vk.host_align);
    }
    int has_mesh = has_ext(de, nde, "VK_EXT_mesh_shader") && !getenv("MKW_NO_MESH");
    if (has_mesh) dext[nd++] = "VK_EXT_mesh_shader";
    free(de);
    {   /* Subgroups: the game's cross-lane code assumes NVIDIA's 32-lane warps (D-041). */
        VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
        VkPhysicalDeviceSubgroupProperties sp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, .pNext = &p13};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sp};
        vkGetPhysicalDeviceProperties2(vk.phys, &p2);
        vk.subgroup_size = sp.subgroupSize;
        if (p13.minSubgroupSize <= 32 && p13.maxSubgroupSize >= 32) vk.subgroup32 = (int)p13.requiredSubgroupSizeStages;
        rt_log("vk: subgroup size %u (range %u..%u, required-size stages 0x%x, operations 0x%x in stages 0x%x)", sp.subgroupSize,
               p13.minSubgroupSize, p13.maxSubgroupSize, p13.requiredSubgroupSizeStages, sp.supportedOperations, sp.supportedStages);
    }
    {   /* Float controls (D-046): translated shaders ask for NaN / infinity / signed zero to be
         * preserved; where the device cannot promise it the mode is removed from each module
         * (nvn_vk.c shader_module). MKW_NO_FLOAT_PRESERVE removes it everywhere (diagnostics). */
        VkPhysicalDeviceVulkan12Properties p12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12};
        vkGetPhysicalDeviceProperties2(vk.phys, &p2);
        vk.float_preserve = p12.shaderSignedZeroInfNanPreserveFloat32 && !getenv("MKW_NO_FLOAT_PRESERVE");
        rt_log("vk: float controls: signed zero / inf / NaN preserve (float32) %u%s", p12.shaderSignedZeroInfNanPreserveFloat32,
               vk.float_preserve ? "" : ": mode removed from shaders");
    }
    /* Features the NVN replay uses (nvn_vk.c), each where the device has it; dynamic rendering is
     * required (Vulkan 1.3). */
    /* VK_KHR_portability_subset (MoltenVK) features, declared here to avoid the beta headers: what
     * Metal can do of image-view swizzles, triangle fans and the rest must be enabled to be used. */
    struct { VkStructureType sType; void *pNext; VkBool32 f[15]; } port = {.sType = (VkStructureType)1000163000};
    VkPhysicalDeviceDepthClipControlFeaturesEXT dcc = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT,
                                                       .pNext = vk.portability ? (void *)&port : NULL};
    VkPhysicalDeviceProvokingVertexFeaturesEXT pvf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT,
                                                      .pNext = vk.depth_clip_control ? (void *)&dcc : vk.portability ? (void *)&port : NULL};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .pNext = vk.provoking_last ? (void *)&pvf : pvf.pNext};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13};
    /* Mesh and task shaders (D-045), first in the chain when the device has the extension. */
    VkPhysicalDeviceMeshShaderFeaturesEXT msf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT, .pNext = &f12};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = has_mesh ? (void *)&msf : (void *)&f12};
    vkGetPhysicalDeviceFeatures2(vk.phys, &f2);
    VkPhysicalDeviceFeatures have = f2.features, want = {0};
    want.independentBlend = have.independentBlend;
    want.dualSrcBlend = have.dualSrcBlend;
    want.logicOp = have.logicOp;
    want.fillModeNonSolid = have.fillModeNonSolid;
    want.depthClamp = have.depthClamp;
    want.depthBiasClamp = have.depthBiasClamp;
    want.samplerAnisotropy = have.samplerAnisotropy;
    want.imageCubeArray = have.imageCubeArray;
    want.shaderClipDistance = have.shaderClipDistance;
    want.multiDrawIndirect = have.multiDrawIndirect;
    want.wideLines = have.wideLines;
    want.largePoints = have.largePoints;
    want.textureCompressionBC = have.textureCompressionBC;          /* BC1-7 textures (the game's DXT/RGTC/BPTC) */
    want.textureCompressionASTC_LDR = have.textureCompressionASTC_LDR;
    want.textureCompressionETC2 = have.textureCompressionETC2;
    /* Out-of-range buffer and image accesses read zero and drop writes instead of faulting: the
     * translated shaders' addresses are partly inferred, and the PS5 lost the device without it. */
    want.robustBufferAccess = have.robustBufferAccess;
    want.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;    /* compute images (D-040) */
    want.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
    want.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
    want.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics;
    /* Sparse images (D-051): what the device offers, for the record. Nothing is enabled: the
     * runtime keeps sparse textures in ordinary images (nvn_sparse.c); binding memory to sparse
     * images is UNVERIFIED on the PS5's driver and would be the next step. */
    {
        int qsparse = vk.family < nq && (qf[vk.family].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0;
        const VkPhysicalDeviceSparseProperties *sp = &vk.props.sparseProperties;
        rt_log("vk: sparse (not used): binding %u, residency buffer %u, image2D %u, image3D %u, aliased %u; queue family %u sparse %d; address space "
               "%llu MB; standard 2D block shape %u, aligned mip size %u, non-resident strict %u",
               have.sparseBinding, have.sparseResidencyBuffer, have.sparseResidencyImage2D, have.sparseResidencyImage3D, have.sparseResidencyAliased,
               vk.family, qsparse, (unsigned long long)(vk.props.limits.sparseAddressSpaceSize >> 20), sp->residencyStandard2DBlockShape,
               sp->residencyAlignedMipSize, sp->residencyNonResidentStrict);
        /* Block sizes of the formats the game's sparse textures become: BC3 (from ASTC), BC6H, RGBA8 SNORM, RG16, R16, R8. */
        static const struct { VkFormat f; const char *n; } sf[] = {{VK_FORMAT_BC3_SRGB_BLOCK, "BC3 sRGB"}, {VK_FORMAT_BC6H_UFLOAT_BLOCK, "BC6H"},
                                                                   {VK_FORMAT_R8G8B8A8_SNORM, "RGBA8 SNORM"}, {VK_FORMAT_R16G16_UNORM, "RG16"},
                                                                   {VK_FORMAT_R16_UNORM, "R16"}, {VK_FORMAT_R8_UNORM, "R8"}};
        for (size_t i = 0; have.sparseResidencyImage2D && vkGetPhysicalDeviceSparseImageFormatProperties && i < sizeof sf / sizeof sf[0]; i++) {
            uint32_t np = 1;
            VkSparseImageFormatProperties fp = {0};
            vkGetPhysicalDeviceSparseImageFormatProperties(vk.phys, sf[i].f, VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT,
                                                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                           VK_IMAGE_TILING_OPTIMAL, &np, &fp);
            if (np) rt_log("vk: sparse (not used): %s 2D image block %ux%ux%u texels, flags 0x%x", sf[i].n, fp.imageGranularity.width,
                           fp.imageGranularity.height, fp.imageGranularity.depth, fp.flags);
            else rt_log("vk: sparse (not used): %s 2D: no sparse images", sf[i].n);
        }
    }
    vk.features = want;
    port.pNext = NULL;  /* enable every portability feature the device reports */
    if (vk.portability) rt_log("vk: portability features: view swizzle %u, triangle fans %u, 2D views of 3D %u", port.f[3], port.f[13], port.f[4]);
    VkPhysicalDeviceDepthClipControlFeaturesEXT dcc_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT,
                                                          .pNext = vk.portability ? (void *)&port : NULL,
                                                          .depthClipControl = dcc.depthClipControl};
    if (!dcc.depthClipControl) vk.depth_clip_control = 0;
    if (!pvf.provokingVertexLast) vk.provoking_last = 0;
    VkPhysicalDeviceProvokingVertexFeaturesEXT pvf_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT,
                                                         .pNext = vk.depth_clip_control ? (void *)&dcc_on : vk.portability ? (void *)&port : NULL,
                                                         .provokingVertexLast = VK_TRUE};
    rt_log("vk: provoking vertex: %s", vk.provoking_last ? "last (VK_EXT_provoking_vertex)" : "first (no VK_EXT_provoking_vertex: flat inputs may differ from the console)");
    VkPhysicalDeviceVulkan13Features f13_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                               .pNext = vk.provoking_last ? (void *)&pvf_on : pvf_on.pNext,
                                               .dynamicRendering = f13.dynamicRendering,
                                               .subgroupSizeControl = f13.subgroupSizeControl,
                                               .robustImageAccess = f13.robustImageAccess,
                                               .computeFullSubgroups = f13.computeFullSubgroups};
    if (!f13.subgroupSizeControl) vk.subgroup32 = 0;
    rt_log("vk: robust buffer access %u, robust image access %u", have.robustBufferAccess, f13.robustImageAccess);
    if (!f13.dynamicRendering) rt_log("vk: no dynamic rendering: draws will not execute");
    VkPhysicalDeviceVulkan12Features f12_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13_on,
                                               .drawIndirectCount = f12.drawIndirectCount};
    vk.draw_indirect_count = f12.drawIndirectCount;
    VkPhysicalDeviceMeshShaderFeaturesEXT msf_on = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT, .pNext = &f12_on,
                                                    .taskShader = msf.taskShader && msf.meshShader, .meshShader = msf.meshShader};
    if (has_mesh && msf.meshShader) {
        vk.mesh = msf.taskShader ? 2 : 1;
        vk.mesh_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &vk.mesh_props};
        vkGetPhysicalDeviceProperties2(vk.phys, &p2);
        vk.mesh_props.pNext = NULL;
        const VkPhysicalDeviceMeshShaderPropertiesEXT *mp = &vk.mesh_props;
        rt_log("vk: mesh shaders%s: up to %u vertices, %u primitives, %u output components, %u invocations; shared %u, payload %u, "
               "payload+shared %u, output memory %u bytes", vk.mesh == 2 ? " and task shaders" : "", mp->maxMeshOutputVertices,
               mp->maxMeshOutputPrimitives, mp->maxMeshOutputComponents, mp->maxMeshWorkGroupInvocations, mp->maxMeshSharedMemorySize,
               mp->maxTaskPayloadSize, mp->maxMeshPayloadAndSharedMemorySize, mp->maxMeshOutputMemorySize);
    } else {
        rt_log("vk: no mesh shaders (VK_EXT_mesh_shader %s): mesh-shader draws will not execute", has_mesh ? "without the feature" : "absent");
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = vk.family,
                                   .queueCount = 1, .pQueuePriorities = &prio};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = vk.mesh ? (void *)&msf_on : (void *)&f12_on, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = nd, .ppEnabledExtensionNames = dext,
                              .pEnabledFeatures = &want};
    r = vkCreateDevice(vk.phys, &dci, NULL, &vk.dev);
    if (r) { rt_log("vk: vkCreateDevice failed (%d)", r); vk_unlock(); return 0; }
    vkGetDeviceQueue(vk.dev, vk.family, 0, &vk.queue);
    vkGetPhysicalDeviceMemoryProperties(vk.phys, &vk.mem);
    for (uint32_t h = 0; h < vk.mem.memoryHeapCount; h++)
        rt_log("vk: memory heap %u: %llu MB%s", h, (unsigned long long)(vk.mem.memoryHeaps[h].size >> 20),
               vk.mem.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? " (device local)" : "");
    VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk.family};
    vkCreateCommandPool(vk.dev, &pci, NULL, &vk.pool);
    VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = vk.pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    vkAllocateCommandBuffers(vk.dev, &cai, &vk.cmd);
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(vk.dev, &fci, NULL, &vk.fence);
    rt_log("vk: %s, Vulkan %u.%u, queue family %u%s", props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
           VK_VERSION_MINOR(props.apiVersion), vk.family, vk.display ? ", display" : ", headless");
    if (vk.display && !create_display_swapchain()) vk.display = 0;
    frames_init();
    vk_state = 1;
    vk_unlock();
    return 1;
}

uint32_t vk_memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < vk.mem.memoryTypeCount; i++)
        if ((bits >> i & 1) && (vk.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    return ~0u;
}

void vk_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect) {
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                              .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                              .oldLayout = from, .newLayout = to,
                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .image = img,
                              .subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* One-shot command buffer: begin, (caller records), submit and wait. Called with vk_lock held. */
VkCommandBuffer vk_begin(void) {
    vkResetCommandBuffer(vk.cmd, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(vk.cmd, &bi);
    return vk.cmd;
}

void vk_submit_wait(VkCommandBuffer cb, VkSemaphore wait, VkSemaphore signal) {
    vkEndCommandBuffer(cb);
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = wait ? 1 : 0, .pWaitSemaphores = &wait,
                       .pWaitDstStageMask = &stage, .commandBufferCount = 1, .pCommandBuffers = &cb,
                       .signalSemaphoreCount = signal ? 1 : 0, .pSignalSemaphores = &signal};
    uint64_t t0 = host_ticks_ns();
    VkResult r = vkQueueSubmit(vk.queue, 1, &si, vk.fence);
    VkResult w = r ? r : vkWaitForFences(vk.dev, 1, &vk.fence, VK_TRUE, UINT64_MAX);
    vk_wait_ns += host_ticks_ns() - t0;
    vkResetFences(vk.dev, 1, &vk.fence);
    if ((r || w) && !vk.lost) {
        vk.lost = r ? r : w;
        rt_log("vk: submit failed: vkQueueSubmit %d, vkWaitForFences %d (device lost = -4)", (int)r, (int)w);
    }
}

/* Show an image (colour, in TRANSFER_SRC_OPTIMAL layout or `layout`) on the display, scaled to
 * the screen, and end the frame (D-043; headless: only the frame ends). Called with vk_lock held,
 * with no rendering open in the frame's command buffer. */
void vk_present_image(VkImage src, uint32_t w, uint32_t h, VkImageLayout layout) {
    static uint64_t presents;
    presents++;
    if (!vk.display) { vk_frame_end(VK_NULL_HANDLE, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_NULL_HANDLE); return; }
    vk_kick();  /* the frame's work starts before the wait for a swapchain image */
    VkFrame *f = frame_open();
    uint32_t index;
    uint64_t t0 = host_ticks_ns();
    VkResult r = vkAcquireNextImageKHR(vk.dev, vk.swapchain, UINT64_MAX, f->acquired, VK_NULL_HANDLE, &index);
    vk_flip_ns += host_ticks_ns() - t0;
    if (r < 0) {
        if (presents < 5) rt_log("vk: acquire failed (%d)", r);
        vk_frame_end(VK_NULL_HANDLE, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_NULL_HANDLE);
        return;
    }
    VkSemaphore rendered = vk.rendered_img[index < 8 ? index : 0];
    VkCommandBuffer cb = vk_cmd();
    VkImage dst = vk.swap[index];
    vk_barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    VkClearColorValue black = {{0, 0, 0, 1}};
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    if (src) {
        if (layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) vk_barrier(cb, src, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        /* Fit, keeping the aspect ratio. */
        uint32_t W = vk.extent.width, H = vk.extent.height, dw = W, dh = (uint32_t)((uint64_t)W * h / w);
        if (dh > H) { dh = H; dw = (uint32_t)((uint64_t)H * w / h); }
        int32_t x0 = (int32_t)(W - dw) / 2, y0 = (int32_t)(H - dh) / 2;
        VkImageBlit blit = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .srcOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}},
                            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .dstOffsets = {{x0, y0, 0}, {x0 + (int32_t)dw, y0 + (int32_t)dh, 1}}};
        vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       VK_FILTER_LINEAR);
        if (layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) vk_barrier(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    vk_barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_ASPECT_COLOR_BIT);
    vk_frame_end(f->acquired, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, rendered);  /* not waited for (D-043) */
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &rendered,
                           .swapchainCount = 1, .pSwapchains = &vk.swapchain, .pImageIndices = &index};
    t0 = host_ticks_ns();
    r = vkQueuePresentKHR(vk.queue, &pi);
    vk_flip_ns += host_ticks_ns() - t0;
    if (r < 0 && presents < 5) rt_log("vk: present failed (%d)", r);
}
