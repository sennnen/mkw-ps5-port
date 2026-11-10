/* Vulkan core (runtime/vk.c, D-029). */
#ifndef MKW_VK_H
#define MKW_VK_H
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "rt.h"

#define VK_FNS(X)                                                                                         \
    X(GetInstanceProcAddr) X(CreateInstance) X(EnumerateInstanceExtensionProperties)                      \
    X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceQueueFamilyProperties)  \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceFormatProperties)                             \
    X(EnumerateDeviceExtensionProperties) X(CreateDevice) X(GetDeviceQueue)                               \
    X(CreateCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) X(BeginCommandBuffer)            \
    X(EndCommandBuffer) X(QueueSubmit) X(QueueWaitIdle) X(CreateFence) X(WaitForFences) X(GetFenceStatus) X(ResetFences)    \
    X(CreateSemaphore) X(CmdPipelineBarrier) X(CmdClearColorImage) X(CmdClearDepthStencilImage)           \
    X(CmdBlitImage) X(CmdCopyImage) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer)                       \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory)          \
    X(BindImageMemory) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
    X(MapMemory) X(UnmapMemory)                                                                           \
    X(GetPhysicalDeviceDisplayPropertiesKHR) X(GetDisplayModePropertiesKHR)                               \
    X(CreateDisplayPlaneSurfaceKHR) X(GetPhysicalDeviceSurfaceCapabilitiesKHR) X(CreateSwapchainKHR)      \
    X(GetSwapchainImagesKHR) X(AcquireNextImageKHR) X(QueuePresentKHR)                                    \
    X(GetPhysicalDeviceFeatures2) X(GetPhysicalDeviceProperties2) X(CreateImageView) X(CreateSampler)     \
    X(CreateShaderModule) X(CreateDescriptorSetLayout) X(CreatePipelineLayout) X(CreateGraphicsPipelines)  \
    X(CreateDescriptorPool) X(ResetDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets)      \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdBindVertexBuffers) X(CmdBindIndexBuffer) X(CmdDraw)  \
    X(CmdDrawIndexed) X(CmdSetViewport) X(CmdSetScissor) X(CmdBeginRendering) X(CmdEndRendering)           \
    X(CmdSetBlendConstants) X(CmdSetStencilReference) X(CmdSetStencilCompareMask) X(CmdSetStencilWriteMask) \
    X(CmdCopyBufferToImage2) X(CmdClearAttachments) X(DestroyImageView) X(GetMemoryHostPointerPropertiesEXT) X(CmdUpdateBuffer) \
    X(CmdDrawIndexedIndirect) X(CmdDrawIndirect) X(CmdDrawIndexedIndirectCount) X(CreateComputePipelines)              \
    X(CmdDispatch) X(CmdDispatchIndirect) X(CmdCopyBuffer) X(CreatePipelineCache) X(GetPipelineCacheData) X(GetPhysicalDeviceSparseImageFormatProperties) \
    X(CmdDrawMeshTasksEXT) X(DestroyShaderModule) X(ResetCommandPool)

#define X(n) extern PFN_vk##n vk##n;
VK_FNS(X)
#undef X

typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkPhysicalDeviceMemoryProperties mem;
    VkDevice dev;
    uint32_t family;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    int display;  /* 1: presenting to a screen (PS5) */
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkExtent2D extent;
    VkImage swap[8];
    uint32_t nswap;
    VkSemaphore acquired, rendered;
    VkSemaphore rendered_img[8];        /* per swapchain image: the blit done, waited by its present (D-043) */
    VkPhysicalDeviceFeatures features;  /* enabled */
    VkPhysicalDeviceProperties props;
    int depth_clip_control;             /* VK_EXT_depth_clip_control enabled */
    int portability;                    /* VK_KHR_portability_subset (MoltenVK) */
    int host_import;                    /* VK_EXT_external_memory_host enabled */
    int draw_indirect_count;            /* Vulkan 1.2 drawIndirectCount enabled */
    int subgroup32;                     /* stages (VkShaderStageFlags) that can require 32-lane subgroups (D-041), 0 none */
    uint32_t subgroup_size;             /* the default subgroup size */
    int float_preserve;                 /* shaderSignedZeroInfNanPreserveFloat32: translated shaders keep that mode (D-046) */
    int provoking_last;                 /* VK_EXT_provoking_vertex enabled: flat inputs take the last vertex (D-046) */
    int mesh;                           /* VK_EXT_mesh_shader (D-045): 1 mesh shaders, 2 also task shaders; 0 none */
    VkPhysicalDeviceMeshShaderPropertiesEXT mesh_props;
    int lost;                           /* first submit error (VkResult), 0 none */
    uint64_t host_align;                /* its minImportedHostPointerAlignment */
} Vk;
extern Vk vk;

void *host_vk_get_instance_proc_addr(void);  /* platform: PFN_vkGetInstanceProcAddr, or NULL */
int vk_init(void);                             /* once; 0 when Vulkan is unavailable */
void vk_lock(void);
void vk_unlock(void);
uint32_t vk_memory_type(uint32_t type_bits, VkMemoryPropertyFlags want);
void vk_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect);
VkCommandBuffer vk_begin(void);  /* one-shot command buffer, synchronous (diagnostics, start-up) */
void vk_submit_wait(VkCommandBuffer cb, VkSemaphore wait, VkSemaphore signal);
void vk_present_image(VkImage src, uint32_t w, uint32_t h, VkImageLayout layout);

/* Frames in flight (D-043), all with vk_lock held. */
enum { VK_DEAD_IMAGE, VK_DEAD_VIEW, VK_DEAD_BUFFER, VK_DEAD_MEMORY };
VkCommandBuffer vk_cmd(void);           /* the current frame's open command buffer (opens the frame) */
int vk_frame_slot(void);                /* the current frame's slot (opens the frame) */
void vk_kick(void);                     /* submit what is recorded so far, no wait */
uint64_t vk_frame_end(VkSemaphore wait, VkPipelineStageFlags wait_stage, VkSemaphore signal);  /* -> its sequence number */
uint64_t vk_frame_seq(void);            /* the frame that completes everything recorded so far (0: nothing ever) */
uint64_t vk_frame_next(void);           /* sequence number the frame being recorded (or the next one) will have */
uint64_t vk_frame_done(void);           /* last frame known complete */
void vk_wait_frame(uint64_t seq);       /* until frame `seq` completed (ends it if still open) */
void vk_idle(void);                     /* end the open frame, wait for everything */
void vk_queue_idle(void);               /* wait for everything submitted (the open command buffer stays open) */
void vk_defer(int kind, uint64_t handle);  /* destroy once the GPU no longer uses it */
void vk_set_frame_hook(void (*hook)(int slot));  /* called when a slot opens for a new frame */
int vk_frames_in_flight(void);
extern volatile uint64_t vk_submit_since;  /* when the vkQueueSubmit now running was entered (0: none) */
extern uint64_t vk_wait_ns;             /* CPU time spent waiting for the GPU (diagnostics) */
extern uint64_t vk_queue_ns;            /* in vkQueueSubmit of frame work */
extern uint64_t vk_flip_ns;             /* acquiring swapchain images and queueing presents */
#endif
