// MKW_VIDEO (vk_video.c): the presented picture recorded as a stream of JPEG frames (and the mixed audio), sent to a
// TCP listener or kept in memory and written to a file at the end. Ours (D-078).
#pragma once
#include <stdint.h>

void vk_video_phase(const char *node);                              // seqwatch.c: a sequence phase started
void vk_video_audio(const float *buf, int nch, unsigned frames);    // the audio thread: a grain the mixer made

#ifdef VK_VERSION_1_0
// gfx_present.c, present thread, under its lock. fence_done: the submission of fence slot `slot` has completed (its
// fence was waited for). record: after the swapchain image img (w x h, fmt) is complete in cb; *layout, *stage and
// *write describe its last use and are updated when the capture reads it.
void vk_video_fence_done(unsigned slot);
void vk_video_record(VkCommandBuffer cb, VkImage img, VkFormat fmt, uint32_t w, uint32_t h, unsigned slot, uint64_t frame,
                     VkImageLayout *layout, VkPipelineStageFlags2 *stage, VkAccessFlags2 *write);
#endif
