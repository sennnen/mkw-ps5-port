// Internal helpers shared by the decoder and the translator.
#pragma once

#include "nvshader/nvshader.h"

namespace nvsh {

struct Operand {
    enum Kind { None, Reg, Imm, Cbuf, UReg } kind = None;
    unsigned reg = 0;
    uint32_t imm = 0;
    unsigned bank = 0, offset = 0;
    bool neg = false, abs = false;
};

struct FpOperands {
    Operand a, b, c;
};

// Source operands of MOV / FMUL / FADD / FFMA by form (SHADER_ISA.md, "Operand slots").
bool fp_operands(const Insn &in, FpOperands &f);
std::string fmt_operand(const Operand &o);

} // namespace nvsh
