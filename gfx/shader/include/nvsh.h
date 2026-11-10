/* nvsh: translate the game's NVN2 shader machine code to SPIR-V (plain C interface).
 *
 * The runtime calls nvsh_translate() when the game sets a program (nvnProgramSetShaders) and
 * caches the result by code_hash. Every layout the translator relies on, and whether it is
 * verified, is in docs/SHADER_ISA.md.
 *
 * Descriptor layout of the generated SPIR-V (all in descriptor set 0):
 *   - constant bank b >= 3 (NVN uniform binding b - 3): uniform block at binding b - 3, the
 *     bank's raw bytes as an array of uvec4;
 *   - driver banks b = 0..2: uniform block at binding driver_cbuf_binding_base + b;
 *   - each texture source: combined image sampler at texture_binding_base + i, described in
 *     textures[i] (where the shader reads the bindless handle);
 *   - storage-buffer slot i (bound with nvnCommandBufferBindStorageBuffer; the shader reads its
 *     address from driver bank 0 at 0x510 + 16 i and loads with LDG): a storage buffer of uints at
 *     binding 96 + i (ssbo_mask). Compute programs: entry i of the bank-0 buffer table at
 *     0x10 + 16 i (uniform buffers, then storage buffers; D-040);
 *   - storage images (SULD / SUST): binding 160 + i, described in images[i];
 *   - compute: workgroup size = specialization constants 0, 1, 2; shared memory length in 32-bit
 *     words = specialization constant 3.
 * Vertex inputs: vec4 float at location = generic attribute index; the runtime retypes those fed
 * by integer formats to uvec4 / ivec4, and makes those without an attribute the constant
 * (0, 0, 0, 1), with nvsh_vinput.h (D-046). Every module declares SignedZeroInfNanPreserve for
 * 32-bit floats; nvsh_float_controls.h removes it for devices without it. Fragment outputs: vec4 at
 * location = render target. Vertex outputs / fragment inputs: vec4 at location = generic index.
 *
 * Task and mesh programs (D-045, SPIR-V 1.4, VK_EXT_mesh_shader). Specialization constants: 0, 1,
 * 2 workgroup size (the WorkgroupSize built-in, as for compute); 4 maximum vertices, 5 maximum
 * primitives (the runtime also patches the OutputVertices / OutputPrimitivesEXT literals to the
 * same values); 6 task payload words; 7 words of the mesh output memory (ceil(V / 32) * vertex
 * slots * 32 for vertices, then ceil(P / 32) * per-primitive slots * 32); 8 per-primitive slots in
 * use; 9 primitive index bytes (3 * P). Mesh outputs: Position, vec4 per generic at location =
 * generic index, and NVSH_MESH_PERPRIM scalar float PerPrimitiveEXT outputs (slot j at location
 * mesh_pp_base + j / 4, component j % 4) whose Location / Component decorations the runtime
 * rewrites to the generic components the program's per-primitive header names (the header is not
 * part of the translated code: runtime/shaders.h, runtime/mesh_link.c). Storage-buffer slot i
 * (bank-0 table at 0x670 + 16 i for task, 0x770 + 16 i for mesh) is binding 96 + i, as for the
 * other graphics stages.
 */
#ifndef NVSH_H
#define NVSH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NVSH_STAGE_VERTEX = 0,
    NVSH_STAGE_TESS_CONTROL = 1,
    NVSH_STAGE_TESS_EVAL = 2,
    NVSH_STAGE_GEOMETRY = 3,
    NVSH_STAGE_FRAGMENT = 4,
    NVSH_STAGE_COMPUTE = 5, /* no program header: code from byte 0 (D-040) */
    NVSH_STAGE_TASK = 6,    /* VK_EXT_mesh_shader task / mesh (D-045); the values are NVN's stage numbers */
    NVSH_STAGE_MESH = 7,
    NVSH_STAGE_ANY = 0xff
};

enum {
    NVSH_FLAG_STRICT = 1u << 0,         /* refuse encodings whose meaning is unverified */
    NVSH_FLAG_NO_DEBUG_NAMES = 1u << 1, /* omit OpName (smaller modules) */
};

/* Result status. */
enum {
    NVSH_OK = 0,            /* translated using only verified encodings */
    NVSH_OK_UNVERIFIED = 1, /* translated, but relies on unverified encodings (see message) */
    NVSH_UNSUPPORTED = 2,   /* not translated: an instruction or header feature is not handled */
    NVSH_BAD_INPUT = 3,     /* not a program (header or end not found), or stage mismatch */
};

/* Notes: things the runtime may want to know or log. */
enum {
    NVSH_NOTE_DISCARD = 1u << 0,        /* fragment shader may discard */
    NVSH_NOTE_DROPPED_OUTPUT = 1u << 1, /* wrote an attribute that is dropped (e.g. 0x5c) */
    NVSH_NOTE_IGNORED_BITS = 1u << 2,   /* modifier bits ignored (rounding, interpolation hints) */
    NVSH_NOTE_DISPATCH_LOOP = 1u << 3,  /* has branches: emitted as a dispatcher loop */
    NVSH_NOTE_DRIVER_CBUF = 1u << 4,    /* reads driver constant banks 0..2 */
    NVSH_NOTE_DEPTH_OUTPUT = 1u << 5,   /* fragment shader writes depth */
    NVSH_NOTE_SUBGROUP = 1u << 6,       /* uses subgroup operations (lane id / masks, SHFL, VOTE,
                                           MATCH): needs a subgroup size of exactly 32 */
};

/* Built-in inputs/outputs (bitmasks in NvshOutput). */
enum {
    NVSH_BUILTIN_VERTEX_ID = 1u << 0,
    NVSH_BUILTIN_INSTANCE_ID = 1u << 1,
    NVSH_BUILTIN_POSITION = 1u << 2,
    NVSH_BUILTIN_POINT_SIZE = 1u << 3,
    NVSH_BUILTIN_FRAG_COORD = 1u << 4,
    NVSH_BUILTIN_FRONT_FACING = 1u << 5,
    NVSH_BUILTIN_POINT_COORD = 1u << 6,
    NVSH_BUILTIN_FRAG_DEPTH = 1u << 7,
};

enum { NVSH_INTERP_PERSPECTIVE = 0, NVSH_INTERP_FLAT = 1, NVSH_INTERP_LINEAR = 2 };

enum { NVSH_TEX_1D = 1, NVSH_TEX_2D = 2, NVSH_TEX_3D = 3, NVSH_TEX_CUBE = 4 };
enum {
    NVSH_TEXF_ARRAY = 1u << 0,
    NVSH_TEXF_SHADOW = 1u << 1,  /* depth comparison */
    NVSH_TEXF_FETCH = 1u << 2,   /* texel fetch (integer coordinates, no sampler state) */
    NVSH_TEXF_MULTISAMPLE = 1u << 3, /* multisampled image (fetch of one sample, D-046) */
    NVSH_TEXF_ATOMIC = 1u << 4,  /* storage image used with atomics: declared R32ui, needs an R32_UINT view (D-046) */
};

#define NVSH_MAX_CBUFS 32
#define NVSH_MAX_TEXTURES 64
#define NVSH_MAX_VARYINGS 32
#define NVSH_MAX_IMAGES 16
#define NVSH_MESH_PERPRIM 16  /* per-primitive output slots a mesh module declares */

typedef struct NvshInput {
    uint32_t stage;                    /* expected stage, or NVSH_STAGE_ANY */
    const void *code;                  /* program header (0x80 bytes) then the instructions; compute: instructions */
    size_t code_size;                  /* bytes readable at code (an upper bound is fine) */
    const void *control;               /* NVN control section (optional; not used yet) */
    size_t control_size;
    uint32_t flags;                    /* NVSH_FLAG_* */
    uint32_t spirv_version;            /* 0 = 0x00010300 (SPIR-V 1.3, Vulkan 1.1) */
    uint32_t texture_binding_base;     /* 0 = 64 */
    uint32_t driver_cbuf_binding_base; /* 0 = 32 */
} NvshInput;

typedef struct NvshCbuf {
    uint32_t bank;    /* hardware constant bank as used in the code */
    uint32_t binding; /* descriptor binding (set 0) */
    uint32_t size;    /* bytes of the declared uniform block */
    uint32_t dynamic; /* 1 if indexed by a register (then size = 65536) */
} NvshCbuf;

typedef struct NvshTexture {
    uint32_t binding;       /* combined image sampler binding (set 0) */
    uint32_t handle_bank;   /* bindless handle: the 32-bit word at c[handle_bank][handle_offset] */
    uint32_t handle_offset;
    uint32_t dim;           /* NVSH_TEX_* */
    uint32_t flags;         /* NVSH_TEXF_* */
} NvshTexture;

typedef struct NvshVarying {
    uint32_t location;
    uint32_t component_mask; /* xyzw = bits 0..3 */
    uint32_t interp;         /* fragment inputs: NVSH_INTERP_* */
} NvshVarying;

typedef struct NvshOutput {
    uint32_t status; /* NVSH_* status */
    uint32_t notes;  /* NVSH_NOTE_* */
    uint32_t stage;  /* from the program header */
    uint32_t *words; /* SPIR-V module (free with nvsh_output_free) */
    size_t word_count;
    uint64_t code_hash; /* FNV-1a 64 of header + instructions (cache key) */
    size_t code_bytes;  /* header + instructions up to and including the closing branch */

    uint32_t input_count;
    NvshVarying inputs[NVSH_MAX_VARYINGS];
    uint32_t output_count;
    NvshVarying outputs[NVSH_MAX_VARYINGS];
    uint32_t builtin_inputs;  /* NVSH_BUILTIN_* */
    uint32_t builtin_outputs; /* NVSH_BUILTIN_* */
    uint32_t cbuf_count;
    NvshCbuf cbufs[NVSH_MAX_CBUFS];
    uint32_t texture_count;
    NvshTexture textures[NVSH_MAX_TEXTURES];
    uint32_t ssbo_mask; /* storage-buffer slot i read: storage buffer at binding storage_binding_base + i */
    uint32_t ssbo_written; /* slots the program stores to */
    uint32_t image_count;  /* storage images: handle location, dimension, binding 160 + i */
    NvshTexture images[NVSH_MAX_IMAGES];
    /* Mesh / task (D-045): bits 0..7 per-vertex output slots, bit 8 reads / writes the task payload,
     * bits 16..23 location of the first per-primitive placeholder output. */
    uint32_t mesh_info;

    int32_t error_index; /* instruction index the message refers to; -1 = header / none */
    char message[256];   /* why UNSUPPORTED, or the first unverified encoding used */
} NvshOutput;

/* Returns out->status. out is fully written (zeroed first). */
uint32_t nvsh_translate(const NvshInput *in, NvshOutput *out);
void nvsh_output_free(NvshOutput *out);

#ifdef __cplusplus
}
#endif

#endif /* NVSH_H */
