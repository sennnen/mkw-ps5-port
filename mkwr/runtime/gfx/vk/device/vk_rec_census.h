// MKW_REUSE_CENSUS=1 (vk_rec_census.c; a measurement, default 0; ours, PS5 port): how much of a race frame's replay
// repeats the frames before it, at the NVN op level and at the level of the Vulkan state each draw is made with; which
// commands repeat what the command buffer holds already; what the driver takes per command; where prepare_draw's time
// goes on the MKW_REPLAY_PAR chunk threads. docs/PERF_60.md section (n).
#pragma once
#include <stdint.h>

#include "vk.h"

extern int rcn_on;   // read by vk_exec_record at the first submission

// The recorder (vk_rec.c): a packet published (ring or local), a call made without one, a command buffer begun.
void rcn_packet(uint32_t op, const uint64_t *p, uint32_t words);
void rcn_fallback(void);
void rcn_cb_begin(void);
void rcn_driver_time(uint32_t op, uint64_t ticks);   // a local packet's call into the driver, timed
// A chunk thread records its command buffer through local packets (vk_rec.c) between these.
void rec_local_begin(VkCommandBuffer cb);
void rec_local_end(void);

// The replay (vk_exec.c, vk_exec_par.c, vk_exec_bind.c).
void rcn_init(void);
void rcn_sub_begin(void);              // vk_exec_record, a submission with ops (replay thread)
void rcn_sub_end(void);                // and its end
void rcn_par(int nch);                 // the submission went in nch chunks (vk_exec_par, after the join)
void rcn_chunk_begin(int k);           // chunk k's recording begins on this thread (its segments replace earlier ones)
void rcn_chunk_end(void);
void rcn_op(const void *hdr);          // an op (op_hdr) about to be replayed
void rcn_op_end(int drew);             // and replayed; drew: a draw or dispatch op
// The descriptors bind_resources made for set s of a pipeline (n packed VkDescSlot): what the draw is made with.
void rcn_desc(const VkPipeInfo *info, uint32_t s, const VkDescSlot *d, uint32_t n, uint32_t i0, uint32_t i1);
