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
} ShaderProgram;

void shaders_init(const char *exefs_dir);
void shaders_report(void);
/* code_cpu: CPU addresses of each stage's program header; code_limit: bytes readable there. */
void shader_program_set(uint64_t prog, uint32_t n, const uint64_t *code_cpu, const uint64_t *code_limit);
int shader_program_get(uint64_t prog, ShaderProgram *out);
/* Reflection (and SPIR-V, NULL if not translated) of a cache entry; NULL if unreadable. */
const NvshCacheReflect *shader_get(int index, const uint32_t **words, uint32_t *nwords);
#endif
