// PS5 build (D-054): every <vulkan/vulkan.h> of the runtime becomes volk's header, which declares each Vulkan
// function as a pointer of the same name that volk fills from RADV's ICD entry point (gfx/vk/device/vk_device.c).
// volk.h itself includes the real vulkan_core.h, so this file does not recurse. Ours.
#pragma once
#include "volk.h"
