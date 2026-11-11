// DualSense pictures in place of the game's controller guide (ui/glyphs/pad_art.c), swapped in as the texture is uploaded.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A texture's level 0 as linear blocks (tight block rows `row` bytes apart), as the upload path has it before decoding:
// w x h texels in bw x bh blocks of bpb bytes. When it is one of the game's controller guide pictures (GuideController,
// ASTC 4x4) and MKW_PS5_PAD_ART is on, its blocks are replaced by our DualSense picture; returns 1 when it replaced them.
int pad_art_apply(uint64_t addr, uint32_t w, uint32_t h, int bw, int bh, int bpb, uint8_t *blocks, uint32_t row);

// 1 when a texture of this size and block could be one of those pictures (and the switch is on): the upload path keeps
// it off the precomputed-BC7 shortcut (vk_texpre.c), which would skip pad_art_apply.
int pad_art_candidate(uint32_t w, uint32_t h, int bw, int bh, int bpb);

#ifdef __cplusplus
}
#endif
