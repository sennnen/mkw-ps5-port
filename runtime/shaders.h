/* Offline-translated shaders (runtime/shaders.c, D-034). */
#ifndef MKW_SHADERS_H
#define MKW_SHADERS_H
#include <stdint.h>

#include "nvsh_cache.h"

#define SHADER_MAX_STAGES 6
typedef struct {
    uint32_t count;                     /* stages given to nvnProgramSetShaders */
    uint64_t hash[SHADER_MAX_STAGES];   /* 0: no end found */
    int entry[SHADER_MAX_STAGES];       /* cache entry, -1 if not in the cache */
    int stage[SHADER_MAX_STAGES];       /* NVSH_STAGE_* from the program header, -1 unknown */
    uint64_t bank1[SHADER_MAX_STAGES];  /* CPU address of the stage's constant bank 1: the data after its code */
    uint32_t bank1_size[SHADER_MAX_STAGES];
    /* Compute stages (no program header, stage NVSH_STAGE_COMPUTE), from the NVN control section
     * (D-040): workgroup size, shared memory bytes, and the bank-0 table layout: uniform-buffer,
     * storage-buffer, texture and image counts, table size in bytes. */
    uint32_t local[SHADER_MAX_STAGES][3], shared[SHADER_MAX_STAGES];
    uint8_t nubo[SHADER_MAX_STAGES], nssbo[SHADER_MAX_STAGES], ntex[SHADER_MAX_STAGES], nimg[SHADER_MAX_STAGES];
    uint32_t bank0_size[SHADER_MAX_STAGES];
} ShaderProgram;

void shaders_init(const char *exefs_dir);
void shaders_report(void);
/* code_cpu: CPU addresses of each stage's program header (compute: its first instruction);
 * code_limit: bytes readable there; ctrl_cpu: CPU addresses of the NVN control sections (0 = none). */
void shader_program_set(uint64_t prog, uint32_t n, const uint64_t *code_cpu, const uint64_t *code_limit, const uint64_t *ctrl_cpu);
int shader_program_get(uint64_t prog, ShaderProgram *out);
uint64_t shader_hash(int index);  /* the program hash of a cache entry (0 if out of range): diagnostics */
/* Reflection (and SPIR-V, NULL if not translated) of a cache entry; NULL if unreadable. */
const NvshCacheReflect *shader_get(int index, const uint32_t **words, uint32_t *nwords);
#endif
