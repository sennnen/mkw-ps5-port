/* capdump: Vulkan capability dump of the PS5's RADV driver, as a homebrew title (GPU access needs a
 * title process). Writes /app0/capdump.json (pulled back over FTP and decoded on the Mac by
 * tools/ps5/capdump_decode.py) and progress lines to klog tagged [capdump].
 *
 * Feature structs are dumped as raw VkBool32 arrays and named on the Mac from vulkan_core.h, so
 * nothing here has to list every field. Limits and properties that matter for the NVN2 mapping
 * are printed by name. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

/* RADV is linked into the title without a loader: entry points come from its ICD interface. */
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);
#define GLOBAL_FNS(X) X(EnumerateInstanceVersion) X(EnumerateInstanceExtensionProperties) X(CreateInstance)
#define INSTANCE_FNS(X) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties2) X(GetPhysicalDeviceFeatures2) \
    X(EnumerateDeviceExtensionProperties) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties2) \
    X(GetPhysicalDeviceFormatProperties2) X(DestroyInstance)
#define DECLARE(n) static PFN_vk##n vk##n;
GLOBAL_FNS(DECLARE)
INSTANCE_FNS(DECLARE)

int sceKernelDebugOutText(int channel, const char *text);
int ps5_klog_capture_stderr(const char *prefix);

static FILE *J;  /* JSON output */

static void say(const char *fmt, ...) {
    char line[512], out[560];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    snprintf(out, sizeof out, "[capdump] %s\n", line);
    sceKernelDebugOutText(0, out);
}

static void json_bools(const char *name, const void *s, size_t size) {
    /* Skip sType and pNext (16 bytes) for chained structs; VkPhysicalDeviceFeatures has neither. */
    const VkBool32 *b = (const VkBool32 *)s;
    size_t n = size / sizeof(VkBool32);
    fprintf(J, "  \"%s\": [", name);
    for (size_t i = 0; i < n; i++) fprintf(J, "%s%u", i ? "," : "", b[i]);
    fprintf(J, "],\n");
}

/* Extension feature structs worth knowing for the NVN2 -> Vulkan mapping. */
#define EXT_FEATURES(X)                                                                                           \
    X(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, VkPhysicalDeviceExtendedDynamicStateFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT) \
    X(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME, VkPhysicalDeviceExtendedDynamicState2FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT) \
    X(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME, VkPhysicalDeviceExtendedDynamicState3FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT) \
    X(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT) \
    X(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME, VkPhysicalDeviceCustomBorderColorFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT) \
    X(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME, VkPhysicalDeviceTransformFeedbackFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT) \
    X(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, VkPhysicalDeviceRobustness2FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) \
    X(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, VkPhysicalDeviceProvokingVertexFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT) \
    X(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME, VkPhysicalDeviceDepthClipEnableFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT) \
    X(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME, VkPhysicalDeviceDepthClipControlFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT) \
    X(VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME, VkPhysicalDeviceConditionalRenderingFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT) \
    X(VK_EXT_MESH_SHADER_EXTENSION_NAME, VkPhysicalDeviceMeshShaderFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT) \
    X(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME, VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT) \
    X(VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME, VkPhysicalDeviceColorWriteEnableFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COLOR_WRITE_ENABLE_FEATURES_EXT) \
    X(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME, VkPhysicalDeviceShaderAtomicFloatFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT) \
    X(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME, VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT) \
    X(VK_EXT_IMAGE_2D_VIEW_OF_3D_EXTENSION_NAME, VkPhysicalDeviceImage2DViewOf3DFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_2D_VIEW_OF_3D_FEATURES_EXT) \
    X(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME, VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT) \
    X(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME, VkPhysicalDeviceDescriptorBufferFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT) \
    X(VK_EXT_MULTI_DRAW_EXTENSION_NAME, VkPhysicalDeviceMultiDrawFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT) \
    X(VK_EXT_SHADER_OBJECT_EXTENSION_NAME, VkPhysicalDeviceShaderObjectFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT) \
    X(VK_EXT_LEGACY_VERTEX_ATTRIBUTES_EXTENSION_NAME, VkPhysicalDeviceLegacyVertexAttributesFeaturesEXT, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LEGACY_VERTEX_ATTRIBUTES_FEATURES_EXT) \
    X(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME, VkPhysicalDeviceFragmentShadingRateFeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR) \
    X(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME, VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR) \
    X(VK_KHR_SHADER_FLOAT_CONTROLS_2_EXTENSION_NAME, VkPhysicalDeviceShaderFloatControls2FeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT_CONTROLS_2_FEATURES_KHR) \
    X(VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME, VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR)

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

static void address_space(void) {
    for (int shift = 40; shift >= 30; shift--) {
        size_t size = (size_t)1 << shift;
        void *p = mmap(NULL, size, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p != MAP_FAILED) {
            size_t commit = 64u << 20;
            int ok = mprotect(p, commit, PROT_READ | PROT_WRITE) == 0;
            if (ok) for (size_t i = 0; i < commit; i += 16384) ((volatile char *)p)[i] = 1;
            say("vm: largest PROT_NONE reservation 2^%d bytes at %p; commit 64 MiB inside: %s", shift, p, ok ? "ok" : strerror(errno));
            fprintf(J, "  \"title_vm_reserve_log2\": %d,\n  \"title_vm_commit_64mib\": %s,\n", shift, ok ? "true" : "false");
            munmap(p, size);
            return;
        }
    }
    say("vm: no reservation of 1 GiB or more granted");
    fprintf(J, "  \"title_vm_reserve_log2\": 0,\n");
}

static void dump_formats(VkPhysicalDevice pd) {
    static const uint32_t ranges[][2] = {
        {0, 184},                       /* core 1.0 formats */
        {1000156000, 1000156033},       /* YCbCr (1.1) */
        {1000330000, 1000330003},       /* 4:4:4 two-plane (1.3) */
        {1000340000, 1000340001},       /* A4R4G4B4 / A4B4G4R4 (1.3) */
        {1000066000, 1000066013},       /* ASTC HDR (1.3) */
        {1000470000, 1000470001},       /* A1B5G5R5, A8 (1.4) */
        {1000054000, 1000054007},       /* PVRTC (expected absent) */
    };
    fprintf(J, "  \"formats\": {");
    int first = 1;
    for (size_t r = 0; r < sizeof ranges / sizeof ranges[0]; r++) {
        for (uint32_t f = ranges[r][0]; f <= ranges[r][1]; f++) {
            VkFormatProperties3 p3 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
            VkFormatProperties2 p = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &p3};
            vkGetPhysicalDeviceFormatProperties2(pd, (VkFormat)f, &p);
            if (!p3.linearTilingFeatures && !p3.optimalTilingFeatures && !p3.bufferFeatures) continue;
            fprintf(J, "%s\n    \"%u\": [%llu, %llu, %llu]", first ? "" : ",", f, (unsigned long long)p3.linearTilingFeatures,
                    (unsigned long long)p3.optimalTilingFeatures, (unsigned long long)p3.bufferFeatures);
            first = 0;
        }
    }
    fprintf(J, "\n  },\n");
}

int main(void) {
    ps5_klog_capture_stderr("[capdump:stderr] ");
    say("start");
    J = fopen("/app0/capdump.json", "w");
    if (!J) { say("cannot write /app0/capdump.json: %s", strerror(errno)); return 1; }
    fprintf(J, "{\n");
    address_space();

#define LOAD_GLOBAL(n) vk##n = (PFN_vk##n)vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vk" #n);
    GLOBAL_FNS(LOAD_GLOBAL)
    if (!vkCreateInstance || !vkEnumerateInstanceVersion) { say("no global entry points from the ICD"); fprintf(J, "  \"error\": \"icd\"\n}\n"); fclose(J); return 1; }
    uint32_t api = 0;
    vkEnumerateInstanceVersion(&api);
    say("instance version %u.%u.%u", VK_VERSION_MAJOR(api), VK_VERSION_MINOR(api), VK_VERSION_PATCH(api));
    fprintf(J, "  \"instance_version\": %u,\n", api);
    uint32_t nie = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &nie, NULL);
    VkExtensionProperties *ie = calloc(nie, sizeof *ie);
    vkEnumerateInstanceExtensionProperties(NULL, &nie, ie);
    fprintf(J, "  \"instance_extensions\": {");
    for (uint32_t i = 0; i < nie; i++) fprintf(J, "%s\"%s\": %u", i ? ", " : "", ie[i].extensionName, ie[i].specVersion);
    fprintf(J, "},\n");

    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "capdump", .apiVersion = VK_API_VERSION_1_4};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance inst;
    VkResult vr = vkCreateInstance(&ici, NULL, &inst);
    if (vr != VK_SUCCESS) { say("vkCreateInstance failed: %d", vr); fprintf(J, "  \"error\": \"vkCreateInstance %d\"\n}\n", vr); fclose(J); return 1; }
#define LOAD_INSTANCE(n) vk##n = (PFN_vk##n)vk_icdGetInstanceProcAddr(inst, "vk" #n); if (!vk##n) say("missing vk" #n);
    INSTANCE_FNS(LOAD_INSTANCE)
    uint32_t npd = 0;
    vkEnumeratePhysicalDevices(inst, &npd, NULL);
    VkPhysicalDevice pds[4];
    if (npd > 4) npd = 4;
    vkEnumeratePhysicalDevices(inst, &npd, pds);
    say("%u physical device(s)", npd);
    if (!npd) { fprintf(J, "  \"error\": \"no physical device\"\n}\n"); fclose(J); return 1; }
    VkPhysicalDevice pd = pds[0];

    /* ---- properties ---- */
    VkPhysicalDeviceDriverProperties drv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceVulkan14Properties p14 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES, .pNext = &drv};
    VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES, .pNext = &p14};
    VkPhysicalDeviceVulkan12Properties p12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, .pNext = &p13};
    VkPhysicalDeviceVulkan11Properties p11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, .pNext = &p12};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p11};
    vkGetPhysicalDeviceProperties2(pd, &props);
    const VkPhysicalDeviceProperties *P = &props.properties;
    const VkPhysicalDeviceLimits *L = &P->limits;
    say("device: %s, API %u.%u.%u, driver %s %s, vendor 0x%x device 0x%x", P->deviceName, VK_VERSION_MAJOR(P->apiVersion),
        VK_VERSION_MINOR(P->apiVersion), VK_VERSION_PATCH(P->apiVersion), drv.driverName, drv.driverInfo, P->vendorID, P->deviceID);
    fprintf(J, "  \"device_name\": \"%s\",\n  \"api_version\": %u,\n  \"driver_version\": %u,\n  \"vendor_id\": %u,\n  \"device_id\": %u,\n",
            P->deviceName, P->apiVersion, P->driverVersion, P->vendorID, P->deviceID);
    fprintf(J, "  \"driver_id\": %u,\n  \"driver_name\": \"%s\",\n  \"driver_info\": \"%s\",\n  \"conformance\": \"%u.%u.%u.%u\",\n",
            drv.driverID, drv.driverName, drv.driverInfo, drv.conformanceVersion.major, drv.conformanceVersion.minor,
            drv.conformanceVersion.subminor, drv.conformanceVersion.patch);

#define LIM_U(f) fprintf(J, "    \"" #f "\": %llu,\n", (unsigned long long)L->f)
#define LIM_F(f) fprintf(J, "    \"" #f "\": %g,\n", (double)L->f)
#define LIM_A(f, n) do { fprintf(J, "    \"" #f "\": ["); for (int i_ = 0; i_ < n; i_++) fprintf(J, "%s%g", i_ ? "," : "", (double)L->f[i_]); fprintf(J, "],\n"); } while (0)
    fprintf(J, "  \"limits\": {\n");
    LIM_U(maxImageDimension1D); LIM_U(maxImageDimension2D); LIM_U(maxImageDimension3D); LIM_U(maxImageDimensionCube);
    LIM_U(maxImageArrayLayers); LIM_U(maxTexelBufferElements); LIM_U(maxUniformBufferRange); LIM_U(maxStorageBufferRange);
    LIM_U(maxPushConstantsSize); LIM_U(maxMemoryAllocationCount); LIM_U(maxSamplerAllocationCount); LIM_U(bufferImageGranularity);
    LIM_U(sparseAddressSpaceSize); LIM_U(maxBoundDescriptorSets); LIM_U(maxPerStageDescriptorSamplers);
    LIM_U(maxPerStageDescriptorUniformBuffers); LIM_U(maxPerStageDescriptorStorageBuffers); LIM_U(maxPerStageDescriptorSampledImages);
    LIM_U(maxPerStageDescriptorStorageImages); LIM_U(maxPerStageResources); LIM_U(maxDescriptorSetUniformBuffersDynamic);
    LIM_U(maxVertexInputAttributes); LIM_U(maxVertexInputBindings); LIM_U(maxVertexInputAttributeOffset);
    LIM_U(maxVertexInputBindingStride); LIM_U(maxVertexOutputComponents); LIM_U(maxTessellationGenerationLevel);
    LIM_U(maxGeometryOutputVertices); LIM_U(maxFragmentInputComponents); LIM_U(maxFragmentOutputAttachments);
    LIM_U(maxFragmentDualSrcAttachments); LIM_U(maxComputeSharedMemorySize); LIM_U(maxComputeWorkGroupInvocations);
    LIM_A(maxComputeWorkGroupCount, 3); LIM_A(maxComputeWorkGroupSize, 3);
    LIM_U(subPixelPrecisionBits); LIM_U(subTexelPrecisionBits); LIM_U(mipmapPrecisionBits); LIM_U(maxDrawIndexedIndexValue);
    LIM_U(maxDrawIndirectCount); LIM_F(maxSamplerLodBias); LIM_F(maxSamplerAnisotropy); LIM_U(maxViewports);
    LIM_A(maxViewportDimensions, 2); LIM_A(viewportBoundsRange, 2); LIM_U(viewportSubPixelBits); LIM_U(minMemoryMapAlignment);
    LIM_U(minTexelBufferOffsetAlignment); LIM_U(minUniformBufferOffsetAlignment); LIM_U(minStorageBufferOffsetAlignment);
    LIM_U(maxTexelGatherOffset); LIM_U(subPixelInterpolationOffsetBits); LIM_U(maxFramebufferWidth);
    LIM_U(maxFramebufferHeight); LIM_U(maxFramebufferLayers); LIM_U(framebufferColorSampleCounts);
    LIM_U(framebufferDepthSampleCounts); LIM_U(maxColorAttachments); LIM_U(sampledImageColorSampleCounts);
    LIM_U(storageImageSampleCounts); LIM_U(maxSampleMaskWords); LIM_U(timestampComputeAndGraphics); LIM_F(timestampPeriod);
    LIM_U(maxClipDistances); LIM_U(maxCullDistances); LIM_U(discreteQueuePriorities); LIM_A(pointSizeRange, 2);
    LIM_A(lineWidthRange, 2); LIM_U(strictLines); LIM_U(standardSampleLocations); LIM_U(optimalBufferCopyOffsetAlignment);
    LIM_U(optimalBufferCopyRowPitchAlignment); LIM_U(nonCoherentAtomSize);
    fprintf(J, "    \"_end\": 0\n  },\n");

    /* Float controls: decides how GPU denormal and rounding behaviour of the Switch 2 can be matched. */
    fprintf(J, "  \"float_controls\": {\"denormBehaviorIndependence\": %u, \"roundingModeIndependence\": %u, "
               "\"shaderSignedZeroInfNanPreserveFloat16\": %u, \"shaderSignedZeroInfNanPreserveFloat32\": %u, "
               "\"shaderDenormPreserveFloat16\": %u, \"shaderDenormPreserveFloat32\": %u, \"shaderDenormFlushToZeroFloat16\": %u, "
               "\"shaderDenormFlushToZeroFloat32\": %u, \"shaderRoundingModeRTEFloat32\": %u, \"shaderRoundingModeRTZFloat32\": %u, "
               "\"shaderRoundingModeRTZFloat16\": %u},\n",
            p12.denormBehaviorIndependence, p12.roundingModeIndependence, p12.shaderSignedZeroInfNanPreserveFloat16,
            p12.shaderSignedZeroInfNanPreserveFloat32, p12.shaderDenormPreserveFloat16, p12.shaderDenormPreserveFloat32,
            p12.shaderDenormFlushToZeroFloat16, p12.shaderDenormFlushToZeroFloat32, p12.shaderRoundingModeRTEFloat32,
            p12.shaderRoundingModeRTZFloat32, p12.shaderRoundingModeRTZFloat16);
    fprintf(J, "  \"subgroup\": {\"size\": %u, \"stages\": %u, \"ops\": %u, \"quadAllStages\": %u, \"minSize\": %u, \"maxSize\": %u},\n",
            p11.subgroupSize, p11.subgroupSupportedStages, p11.subgroupSupportedOperations, p11.subgroupQuadOperationsInAllStages,
            p13.minSubgroupSize, p13.maxSubgroupSize);
    fprintf(J, "  \"descriptor_indexing\": {\"maxUpdateAfterBindDescriptorsInAllPools\": %u, \"maxPerStageUpdateAfterBindResources\": %u},\n",
            p12.maxUpdateAfterBindDescriptorsInAllPools, p12.maxPerStageUpdateAfterBindResources);
    fprintf(J, "  \"misc_properties\": {\"maxMemoryAllocationSize\": %llu, \"maxPerSetDescriptors\": %u, "
               "\"maxBufferSize\": %llu, \"storageTexelBufferOffsetAlignmentBytes\": %llu, \"uniformTexelBufferOffsetAlignmentBytes\": %llu, "
               "\"maxPushDescriptors\": %u, \"maxVertexAttribDivisor\": %u},\n",
            (unsigned long long)p11.maxMemoryAllocationSize, p11.maxPerSetDescriptors, (unsigned long long)p13.maxBufferSize,
            (unsigned long long)p13.storageTexelBufferOffsetAlignmentBytes, (unsigned long long)p13.uniformTexelBufferOffsetAlignmentBytes,
            p14.maxPushDescriptors, p14.maxVertexAttribDivisor);

    /* ---- extensions ---- */
    uint32_t nde = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &nde, NULL);
    VkExtensionProperties *de = calloc(nde, sizeof *de);
    vkEnumerateDeviceExtensionProperties(pd, NULL, &nde, de);
    say("%u device extensions", nde);
    fprintf(J, "  \"device_extensions\": {");
    for (uint32_t i = 0; i < nde; i++) fprintf(J, "%s\"%s\": %u", i ? ", " : "", de[i].extensionName, de[i].specVersion);
    fprintf(J, "},\n");

    /* ---- features: core structs plus supported extension structs, chained ---- */
    VkPhysicalDeviceVulkan14Features f14 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f14};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11};
    void **tail = &f14.pNext;
#define DECL(ext, T, ST) T s_##T = {.sType = ST}; int on_##T = has_ext(de, nde, ext); if (on_##T) { *tail = &s_##T; tail = &s_##T.pNext; }
    EXT_FEATURES(DECL)
    vkGetPhysicalDeviceFeatures2(pd, &f);
    fprintf(J, "  \"features\": {\n");
    json_bools("VkPhysicalDeviceFeatures", &f.features, sizeof f.features);
    json_bools("VkPhysicalDeviceVulkan11Features", (const char *)&f11 + 16, sizeof f11 - 16);
    json_bools("VkPhysicalDeviceVulkan12Features", (const char *)&f12 + 16, sizeof f12 - 16);
    json_bools("VkPhysicalDeviceVulkan13Features", (const char *)&f13 + 16, sizeof f13 - 16);
    json_bools("VkPhysicalDeviceVulkan14Features", (const char *)&f14 + 16, sizeof f14 - 16);
#define DUMP(ext, T, ST) if (on_##T) json_bools(#T, (const char *)&s_##T + 16, sizeof s_##T - 16);
    EXT_FEATURES(DUMP)
    fprintf(J, "  \"_end\": []\n  },\n");

    /* ---- queues and memory ---- */
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qf[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    fprintf(J, "  \"queue_families\": [");
    for (uint32_t i = 0; i < nq; i++)
        fprintf(J, "%s{\"flags\": %u, \"count\": %u, \"timestampValidBits\": %u}", i ? ", " : "", qf[i].queueFlags, qf[i].queueCount, qf[i].timestampValidBits);
    fprintf(J, "],\n");
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    int has_budget = has_ext(de, nde, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    VkPhysicalDeviceMemoryProperties2 mp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = has_budget ? &budget : NULL};
    vkGetPhysicalDeviceMemoryProperties2(pd, &mp);
    const VkPhysicalDeviceMemoryProperties *M = &mp.memoryProperties;
    fprintf(J, "  \"memory_heaps\": [");
    for (uint32_t i = 0; i < M->memoryHeapCount; i++) {
        fprintf(J, "%s{\"size\": %llu, \"flags\": %u, \"budget\": %llu, \"usage\": %llu}", i ? ", " : "",
                (unsigned long long)M->memoryHeaps[i].size, M->memoryHeaps[i].flags,
                (unsigned long long)(has_budget ? budget.heapBudget[i] : 0), (unsigned long long)(has_budget ? budget.heapUsage[i] : 0));
        say("heap %u: %llu MiB flags %u", i, (unsigned long long)(M->memoryHeaps[i].size >> 20), M->memoryHeaps[i].flags);
    }
    fprintf(J, "],\n  \"memory_types\": [");
    for (uint32_t i = 0; i < M->memoryTypeCount; i++)
        fprintf(J, "%s{\"flags\": %u, \"heap\": %u}", i ? ", " : "", M->memoryTypes[i].propertyFlags, M->memoryTypes[i].heapIndex);
    fprintf(J, "],\n");

    dump_formats(pd);
    fprintf(J, "  \"complete\": true\n}\n");
    fclose(J);
    vkDestroyInstance(inst, NULL);
    say("wrote /app0/capdump.json");
    say("done");
    return 0;
}
