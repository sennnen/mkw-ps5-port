// nvshader: decoder for the Switch 2 GPU's shader machine code (as shipped by the game for NVN2)
// and a translator to SPIR-V for Vulkan.
//
// A program is a 0x80-byte shader program header (SPH) followed by 16-byte instructions, ending
// with a branch to itself after the last EXIT and NOP padding. Field layouts and what is verified
// are in docs/SHADER_ISA.md.
//
// C++ API in namespace nvsh. The plain C interface for the runtime is nvsh.h.
#pragma once

#include <cstddef>
#include <cstdint>

#ifdef __cplusplus
#include <string>
#include <vector>

namespace nvsh {

enum class Stage { Unknown, Vertex, TessControl, TessEval, Geometry, Fragment, Compute, Task, Mesh };
const char *stage_name(Stage s);

// Shader program header (0x80 bytes, little-endian bit numbering: bit n is bit n%8 of byte n/8).
struct Sph {
    uint8_t raw[0x80] = {};

    uint32_t word(unsigned i) const;
    unsigned bit(unsigned n) const { return (raw[n / 8] >> (n % 8)) & 1; }
    unsigned sph_type() const { return word(0) & 0x1f; }           // 1 = vertex/tess/geometry, 2 = pixel
    unsigned version() const { return (word(0) >> 5) & 0x1f; }
    unsigned shader_type() const { return (word(0) >> 10) & 0xf; } // 1 vertex .. 5 pixel
    unsigned sass_version() const { return (word(0) >> 17) & 0xf; }
    Stage stage() const;
    bool plausible() const; // the values seen on every header in the game (SHADER_ISA.md)

    // Vertex/tess/geometry: one bit per 32-bit attribute word, input map from bit 160 and output
    // map from bit 400, indexed by attribute address / 4.
    bool vtg_input(unsigned addr) const;
    bool vtg_output(unsigned addr) const;
    // Pixel: system values one bit per word from bit 160 (addresses below 0x80); generic vectors
    // 2 bits per component from byte 0x18 (0 unused, 1 constant, 2 perspective, 3 linear).
    unsigned ps_input_mode(unsigned addr) const;
    // Pixel: render target t's component mask (4 bits per target from byte 0x48).
    unsigned ps_target_mask(unsigned t) const { return (raw[0x48 + t / 2] >> (4 * (t % 2))) & 0xf; }
};

// One instruction. Bits 0..63 are `lo`, 64..127 are `hi`.
struct Insn {
    uint64_t lo = 0, hi = 0;
    uint64_t bits(unsigned first, unsigned count) const;
    bool bit(unsigned n) const { return bits(n, 1) != 0; }

    unsigned op() const { return unsigned(lo & 0x1ff); }        // bits 0..8
    unsigned form() const { return unsigned((lo >> 9) & 7); }   // bits 9..11
    unsigned opform() const { return unsigned(lo & 0xfff); }    // bits 0..11
    unsigned pred() const { return unsigned((lo >> 12) & 7); }  // 7 = PT
    bool pred_neg() const { return (lo >> 15) & 1; }
    unsigned rd() const { return unsigned(bits(16, 8)); }
    unsigned ra() const { return unsigned(bits(24, 8)); }
    unsigned rb() const { return unsigned(bits(32, 8)); }
    unsigned rc() const { return unsigned(bits(64, 8)); }
    uint32_t imm32() const { return uint32_t(bits(32, 32)); }
    unsigned cbuf_bank() const { return unsigned(bits(54, 5)); }
    unsigned cbuf_offset() const { return unsigned(bits(40, 14)) * 4; }

    // Scheduling control (bits 105..125).
    unsigned stall() const { return unsigned(bits(105, 4)); }
    unsigned yield() const { return unsigned(bits(109, 1)); }
    unsigned write_barrier() const { return unsigned(bits(110, 3)); } // 7 = none
    unsigned read_barrier() const { return unsigned(bits(113, 3)); }  // 7 = none
    unsigned wait_mask() const { return unsigned(bits(116, 6)); }
    unsigned reuse() const { return unsigned(bits(122, 4)); }
};

constexpr unsigned RZ = 255;
constexpr unsigned PT = 7;

Insn decode(const uint8_t *p);

// Opcode table. `verified` = the meaning has been established from the reference pairs
// (SPIR-V twins); unverified names are working labels for surveys only.
struct OpInfo {
    unsigned op;          // bits 0..8
    unsigned forms;       // bit f set = form f seen/accepted
    const char *name;
    bool verified;
};
const OpInfo *op_info(unsigned op);
const std::vector<OpInfo> &op_table();
std::string mnemonic(const Insn &in);
std::string disassemble(const Insn &in, bool with_control = true);

struct Program {
    Sph sph;                // all zero for compute programs (they have no header)
    bool compute = false;   // no header: instructions start at byte 0
    size_t code_offset() const { return compute ? 0 : 0x80; }
    std::vector<Insn> code; // up to and including the branch-to-self that ends the program
    size_t padding = 0;     // NOPs after it (not in `code`)
};

// Parses a program starting at its header. `size` bounds the search for the end.
bool parse_program(const uint8_t *p, size_t size, Program &out, std::string &err);
// Parses a compute program: no header, instructions from byte 0 (NVN keeps the workgroup size and
// shared memory size in the control section instead).
bool parse_compute_program(const uint8_t *p, size_t size, Program &out, std::string &err);
bool is_branch_to_self(const Insn &in);
// The stage a program runs as. Task and mesh programs carry a vertex, tess-eval or geometry header
// (SPH shader type 1/3/4: the header does not say); they are recognised by their output-memory
// stores (op 0x127): per-vertex / primitive spaces = mesh, task-payload space = task (D-045,
// SHADER_ISA.md "Mesh and task programs"; UNVERIFIED). Everything else: the header's stage.
Stage program_stage(const Program &p);
bool is_nop(const Insn &in);

struct TranslateOptions {
    uint32_t spirv_version = 0x00010300; // SPIR-V 1.3 (Vulkan 1.1)
    bool debug_names = true;
    // Strict: accept only encodings whose meaning is verified (SHADER_ISA.md). Non-strict also
    // accepts the documented unverified readings and reports them (TranslateResult::unverified).
    bool strict = true;
    // Collect: do not stop at the first problem; record a status for every instruction
    // (for surveys). The module is not usable when anything failed.
    bool collect = false;
    uint32_t texture_binding_base = 64;
    uint32_t driver_cbuf_binding_base = 32;
};

enum class InsnStatus : uint8_t { Ok, Unverified, Unsupported, Unreached };

struct CbufUse {
    unsigned bank = 0, binding = 0, size = 0;
    bool dynamic = false;
};
struct TextureUse {
    unsigned binding = 0, handle_bank = 0, handle_offset = 0, dim = 0, flags = 0;
};
struct Varying {
    unsigned location = 0, mask = 0, interp = 0;
};

struct TranslateResult {
    bool ok = false;
    bool unverified = false;         // relies on encodings marked unverified
    std::string error;               // first unsupported thing (or first unverified one if ok)
    int error_index = -1;            // instruction index of `error`, -1 = header / none
    std::vector<uint32_t> words;     // the SPIR-V module
    uint32_t notes = 0;              // NVSH_NOTE_* (nvsh.h)
    std::vector<Varying> inputs, outputs;
    uint32_t builtin_inputs = 0, builtin_outputs = 0; // NVSH_BUILTIN_*
    std::vector<CbufUse> cbufs;
    std::vector<TextureUse> textures;
    std::vector<TextureUse> images;  // storage images (binding 160 + i)
    uint32_t ssbo_written = 0;       // storage-buffer slots the program stores to
    uint32_t ssbo_mask = 0;          // storage-buffer slots read (LDG through driver bank 0, D-038)
    uint32_t mesh_info = 0;          // task / mesh (D-045): NvshOutput.mesh_info
    // With TranslateOptions::collect: per instruction, and the reason when not Ok.
    std::vector<InsnStatus> status;
    std::vector<std::string> reason;
};

TranslateResult translate(const Program &prog, const TranslateOptions &opt = {});

uint64_t program_hash(const Program &prog, const uint8_t *bytes);

} // namespace nvsh
#endif
