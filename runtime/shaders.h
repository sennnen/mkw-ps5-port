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
    /* Task and mesh stages (D-045, SHADER_ISA.md "Mesh and task programs"; their program headers
     * look like vertex or tess-eval headers), from the NVN control section: byte +0x56 the stage
     * (6 task, 7 mesh); +0x58 (u16) the workgroup size (kept in local[i][0]); +0x5a (u16) the bytes
     * of the task payload area, its 16-byte header included (0x100, 0x580 in the game: 256-byte units
     * in its high byte); mesh: +0x5e set when a task stage feeds it, +0x5f the output topology (3 in
     * every mesh of the game: triangles), +0x60 / +0x62 (u16) the maximum vertices / primitives,
     * +0x64 / +0x68 the offset (from the program header) and size (0x80) of a second header whose
     * output map names the per-primitive outputs. ms_pp: those outputs in map order, generic index
     * * 4 + component each; ms_npp their number, 0xff when the header is not one we can use. */
    uint32_t ms_payload[SHADER_MAX_STAGES], ms_vertices[SHADER_MAX_STAGES], ms_primitives[SHADER_MAX_STAGES];
    uint8_t ms_topology[SHADER_MAX_STAGES], ms_has_task[SHADER_MAX_STAGES], ms_npp[SHADER_MAX_STAGES];
    uint8_t ms_pp[SHADER_MAX_STAGES][NVSH_MESH_PERPRIM];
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
