// The prepared shaders as one file, spirv.pak (gfx_spirv_pack.c, tools/ps5/pack-spirv.py; ours, D-106).
#pragma once
#include <stdint.h>

enum { GFX_PACK_SPV = 0, GFX_PACK_RES_JSON = 1, GFX_PACK_CS_SPV = 2 };

int gfx_spirv_pack_open(const char *path);   // 1 when path is a version 1 pack (its index then serves every read)
int gfx_spirv_pack_active(void);
// The entry's bytes in a malloc'd buffer with a NUL after them, its length in *size; NULL when it is not in the pack,
// cannot be read or fails its checksum.
uint8_t *gfx_spirv_pack_read(const uint8_t key[32], int kind, uint64_t *size);
