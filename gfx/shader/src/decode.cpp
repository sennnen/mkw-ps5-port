// Instruction decoding, opcode table, disassembly, program parsing, program header.
// Every layout here is described (with what is verified) in docs/SHADER_ISA.md.
#include <cstdio>
#include <cstring>

#include "internal.h"

namespace nvsh {

const char *stage_name(Stage s) {
    switch (s) {
    case Stage::Vertex: return "vertex";
    case Stage::TessControl: return "tess-control";
    case Stage::TessEval: return "tess-eval";
    case Stage::Geometry: return "geometry";
    case Stage::Fragment: return "fragment";
    case Stage::Compute: return "compute";
    case Stage::Task: return "task";
    case Stage::Mesh: return "mesh";
    default: return "unknown";
    }
}

uint32_t Sph::word(unsigned i) const {
    uint32_t w;
    std::memcpy(&w, raw + 4 * i, 4);
    return w;
}

Stage Sph::stage() const {
    switch (shader_type()) {
    case 1: return Stage::Vertex;
    case 2: return Stage::TessControl;
    case 3: return Stage::TessEval;
    case 4: return Stage::Geometry;
    case 5: return Stage::Fragment;
    default: return Stage::Unknown;
    }
}

bool Sph::plausible() const {
    unsigned t = sph_type();
    if (t != 1 && t != 2) return false;
    if (version() != 4 || sass_version() != 6) return false;
    Stage s = stage();
    if (s == Stage::Unknown) return false;
    return (t == 2) == (s == Stage::Fragment);
}

bool Sph::vtg_input(unsigned addr) const {
    unsigned b = 160 + addr / 4;
    return b < 400 && bit(b);
}

bool Sph::vtg_output(unsigned addr) const {
    unsigned b = 400 + addr / 4;
    return b < 640 && bit(b);
}

unsigned Sph::ps_input_mode(unsigned addr) const {
    if (addr < 0x80) return bit(160 + addr / 4) ? 2 : 0; // system values: present = interpolated
    unsigned comp = (addr - 0x80) / 4;
    if (comp >= 128) return 0;
    return (raw[0x18 + comp / 4] >> (2 * (comp % 4))) & 3;
}

uint64_t Insn::bits(unsigned first, unsigned count) const {
    uint64_t v = 0;
    for (unsigned i = 0; i < count; i++) {
        unsigned n = first + i;
        uint64_t b = n < 64 ? (lo >> n) & 1 : (hi >> (n - 64)) & 1;
        v |= b << i;
    }
    return v;
}

Insn decode(const uint8_t *p) {
    Insn in;
    std::memcpy(&in.lo, p, 8);
    std::memcpy(&in.hi, p + 8, 8);
    return in;
}

// verified = established from the SPIR-V twins (sead primitive renderer and font shaders);
// the rest are working labels (Volta-family numbering from prior knowledge, unverified).
static const std::vector<OpInfo> kOps = {
    {0x002, 0x32, "MOV", true},
    {0x020, 0x32, "FMUL", true},
    {0x021, 0x0e, "FADD", true},
    {0x023, 0x3e, "FFMA", true},
    {0x108, 0x02, "MUFU", true},
    {0x118, 0x10, "NOP", true},
    {0x121, 0x02, "ALD", true},
    {0x122, 0x02, "AST", true},
    {0x126, 0x02, "IPA", true},
    {0x147, 0x10, "BRA", true},
    {0x14d, 0x10, "EXIT", true},
    {0x160, 0x20, "TEX", true}, // sampling verified from the font pair; fields not decoded
    {0x15b, 0x10, "KILL", true}, // verified by correlation with the header's kills-pixels bit
    // Unverified labels:
    {0x007, 0, "SEL", false},
    {0x008, 0, "FSEL", false},
    {0x009, 0, "FMNMX", false},
    {0x00a, 0, "FSET", false},
    {0x00b, 0, "FSETP", false},
    {0x00c, 0, "ISETP", false},
    {0x010, 0, "IADD3", false},
    {0x011, 0, "LEA", false},
    {0x012, 0, "LOP3", false},
    {0x019, 0, "SHF", false},
    {0x024, 0, "IMAD", false},
    {0x025, 0, "IMAD.WIDE", false},
    {0x105, 0, "F2I", false},
    {0x106, 0, "I2F", false},
    {0x107, 0, "FRND", false},
    {0x109, 0, "POPC", false},
    {0x110, 0, "F2F", false},
    {0x119, 0, "S2R", false},
    {0x141, 0, "BSYNC", false},
    {0x145, 0, "BSSY", false},
    {0x181, 0, "LDG", false},
    {0x182, 0, "LDC", false},
    {0x186, 0, "STG", false},
    {0x0b9, 0, "ULDC", false},
    {0x082, 0, "UMOV", false},
    {0x08c, 0, "UISETP", false},
    {0x090, 0, "UIADD3", false},
    {0x092, 0, "ULOP3", false},
    {0x099, 0, "USHF", false},
    {0x0a4, 0, "UIMAD", false},
    {0x087, 0, "USEL", false},
    {0x1c2, 0, "R2UR", false},
    {0x003, 0, "P2R", false},
    {0x004, 0, "R2P", false},
    {0x005, 0, "CS2R", false},
    {0x013, 0, "IABS", false},
    {0x016, 0, "PRMT", false},
    {0x017, 0, "IMNMX", false},
    {0x01a, 0, "SGXT", false},
    {0x01c, 0, "PLOP3", false},
    {0x045, 0, "I2FP", false},
    {0x100, 0, "FLO", false},
    {0x11a, 0, "DEPBAR", false},
    {0x144, 0, "CALL", false},
    {0x149, 0, "BRX", false},
    {0x150, 0, "RET", false},
    {0x184, 0, "LDS", false},
    {0x188, 0, "STS", false},
    {0x189, 0, "SHFL", false},
    {0x18e, 0, "RED", false},
    {0x192, 0, "MEMBAR", false},
    {0x197, 0, "SULD", false},
    {0x19b, 0, "SUST", false},
    {0x1a8, 0, "ATOMG", false},
    {0x1ab, 0, "ERRBAR", false},
    {0x11d, 0, "BAR", false},
    {0x086, 0, "VOTEU", false},
    {0x006, 0, "VOTE", false},
};

const std::vector<OpInfo> &op_table() { return kOps; }

const OpInfo *op_info(unsigned op) {
    for (const auto &o : kOps)
        if (o.op == op) return &o;
    return nullptr;
}

std::string mnemonic(const Insn &in) {
    const OpInfo *oi = op_info(in.op());
    char buf[32];
    if (oi) {
        std::snprintf(buf, sizeof buf, "%s%s", oi->name, oi->verified ? "" : "?");
        return buf;
    }
    std::snprintf(buf, sizeof buf, "op_%03x", in.opform());
    return buf;
}

bool is_branch_to_self(const Insn &in) {
    if (in.op() != 0x147 || in.form() != 4 || in.pred() != PT || in.pred_neg()) return false;
    int64_t off = int64_t(in.bits(32, 48) << 16) >> 16; // signed byte offset from the next insn
    return off == -16;
}

bool is_nop(const Insn &in) { return in.op() == 0x118; }

static std::string reg(unsigned r) {
    if (r == RZ) return "RZ";
    return "R" + std::to_string(r);
}

static std::string hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)v);
    return b;
}

std::string fmt_operand(const Operand &o) {
    std::string s;
    switch (o.kind) {
    case Operand::Reg: s = reg(o.reg); break;
    case Operand::Imm: {
        float f;
        std::memcpy(&f, &o.imm, 4);
        char b[48];
        std::snprintf(b, sizeof b, "%s(%g)", hex(o.imm).c_str(), f);
        s = b;
        break;
    }
    case Operand::Cbuf: s = "c[" + hex(o.bank) + "][" + hex(o.offset) + "]"; break;
    case Operand::UReg: s = o.reg == 63 ? "URZ" : "UR" + std::to_string(o.reg); break;
    default: return "?";
    }
    if (o.abs) s = "|" + s + "|";
    if (o.neg) s = "-" + s;
    return s;
}

static std::string control(const Insn &in) {
    char b[96];
    std::string wb = in.write_barrier() == 7 ? "-" : std::to_string(in.write_barrier());
    std::string rb = in.read_barrier() == 7 ? "-" : std::to_string(in.read_barrier());
    std::snprintf(b, sizeof b, "  {s%u%s wb=%s rb=%s wait=%02x reuse=%x}", in.stall(),
                  in.yield() ? " Y" : "", wb.c_str(), rb.c_str(), in.wait_mask(), in.reuse());
    return b;
}

std::string disassemble(const Insn &in, bool with_control) {
    std::string s;
    if (in.pred() != PT || in.pred_neg())
        s += std::string("@") + (in.pred_neg() ? "!" : "") + "P" + std::to_string(in.pred()) + " ";
    s += mnemonic(in);
    std::vector<std::string> ops;
    switch (in.op()) {
    case 0x020:
    case 0x021:
    case 0x023:
    case 0x002: {
        FpOperands f;
        if (fp_operands(in, f)) {
            ops.push_back(reg(in.rd()));
            if (in.op() != 0x002) ops.push_back(fmt_operand(f.a));
            ops.push_back(fmt_operand(f.b));
            if (in.op() == 0x023) ops.push_back(fmt_operand(f.c));
        }
        break;
    }
    case 0x108: {
        static const char *fn[16] = {"COS?", "SIN?", "EX2?", "LG2?", "RCP", "RSQ?", "RCP64H?",
                                     "RSQ64H?", "SQRT?", "TANH?", "f10", "f11", "f12", "f13",
                                     "f14", "f15"};
        s += std::string(".") + fn[in.bits(74, 4)];
        Operand b{Operand::Reg, in.rb(), 0, 0, 0, in.bit(63), in.bit(62)};
        ops = {reg(in.rd()), fmt_operand(b)};
        break;
    }
    case 0x121:
    case 0x122: {
        static const char *sz[4] = {".32", ".64", ".96", ".128"};
        s += sz[in.bits(74, 2)];
        std::string a = "a[" + (in.ra() != RZ ? reg(in.ra()) + "+" : "") + hex(in.bits(40, 10)) + "]";
        if (in.op() == 0x121) {
            ops = {reg(in.rd()), a};
            if (in.rb() != RZ) ops.push_back(reg(in.rb()));
        } else {
            ops = {a, reg(in.rb())};
            if (in.rc() != RZ) ops.push_back(reg(in.rc()));
        }
        break;
    }
    case 0x126:
        ops = {reg(in.rd()), "a[" + hex(in.bits(64, 8) * 4) + "]"};
        if (in.rb() != RZ) ops.push_back(reg(in.rb()));
        break;
    case 0x147: {
        int64_t off = int64_t(in.bits(32, 48) << 16) >> 16;
        ops = {std::string("pc") + (off + 16 >= 0 ? "+" : "") + std::to_string(off + 16)};
        break;
    }
    default:
        if (in.op() < 0x100 && in.form() >= 1) { // generic: Rd, Ra, slot, Rc
            FpOperands f;
            Insn t = in;
            t.lo = (t.lo & ~0x1ffull) | 0x023; // read the operands as FFMA lays them out
            if (fp_operands(t, f)) {
                f.a.neg = f.a.abs = f.b.neg = f.b.abs = f.c.neg = f.c.abs = false;
                ops = {reg(in.rd()), fmt_operand(f.a), fmt_operand(f.b), fmt_operand(f.c)};
            }
        }
        break;
    }
    for (size_t i = 0; i < ops.size(); i++) s += (i ? ", " : " ") + ops[i];
    if (with_control) {
        char raw[48];
        std::snprintf(raw, sizeof raw, "  ; %016llx%016llx", (unsigned long long)in.hi,
                      (unsigned long long)in.lo);
        s += control(in);
        s += raw;
    }
    return s;
}

bool fp_operands(const Insn &in, FpOperands &f) {
    unsigned form = in.form();
    Operand slot32, slot64;
    switch (form) {
    case 1: slot32 = {Operand::Reg, in.rb(), 0, 0, 0, in.bit(63), in.bit(62)}; break;
    case 2:
    case 4: slot32 = {Operand::Imm, 0, in.imm32(), 0, 0, false, false}; break;
    case 3:
    case 5:
        slot32 = {Operand::Cbuf, 0, 0, in.cbuf_bank(), in.cbuf_offset(), in.bit(63), in.bit(62)};
        break;
    case 6:
    case 7: slot32 = {Operand::UReg, unsigned(in.bits(32, 6)), 0, 0, 0, in.bit(63), in.bit(62)}; break;
    default: return false;
    }
    slot64 = {Operand::Reg, in.rc(), 0, 0, 0, in.bit(75), in.bit(74)};
    f.a = {Operand::Reg, in.ra(), 0, 0, 0, in.bit(72), in.bit(73)};
    switch (in.op()) {
    case 0x002: // MOV: forms 1, 4, 5, 6; no modifiers
        if (form == 2 || form == 3 || form == 7) return false;
        f.b = slot32;
        f.b.neg = f.b.abs = false;
        return true;
    case 0x020: // FMUL: second source in the 32-bit slot (forms 1, 4, 5, 6)
        if (form == 2 || form == 3 || form == 7) return false;
        f.b = slot32;
        return true;
    case 0x021: // FADD: second source in the 32-bit slot (forms 1, 2, 3, 7)
        if (form == 4 || form == 5 || form == 6) return false;
        f.b = slot32;
        return true;
    case 0x023: // FFMA: forms 1/4/5/6 put B in the 32-bit slot, 2/3/7 put C there
        if (form == 1 || form == 4 || form == 5 || form == 6) {
            f.b = slot32;
            f.c = slot64;
        } else {
            f.b = slot64;
            f.c = slot32;
        }
        return true;
    default: return false;
    }
}

static bool parse_code(const uint8_t *p, size_t size, size_t off, Program &out, std::string &err) {
    out.code.clear();
    out.padding = 0;
    for (; off + 16 <= size; off += 16) {
        Insn in = decode(p + off);
        out.code.push_back(in);
        if (is_branch_to_self(in)) break;
    }
    if (out.code.empty() || !is_branch_to_self(out.code.back())) {
        err = "no branch-to-self found at the end of the program";
        return false;
    }
    for (off += 16; off + 16 <= size && is_nop(decode(p + off)); off += 16) out.padding++;
    return true;
}

bool parse_program(const uint8_t *p, size_t size, Program &out, std::string &err) {
    if (size < 0x80 + 16) {
        err = "too small for a program header";
        return false;
    }
    std::memcpy(out.sph.raw, p, 0x80);
    out.compute = false;
    if (!out.sph.plausible()) {
        char b[64];
        std::snprintf(b, sizeof b, "unrecognised program header word 0x%08x", out.sph.word(0));
        err = b;
        return false;
    }
    return parse_code(p, size, 0x80, out, err);
}

bool parse_compute_program(const uint8_t *p, size_t size, Program &out, std::string &err) {
    out.sph = Sph{};
    out.compute = true;
    return parse_code(p, size, 0, out, err);
}

} // namespace nvsh

namespace nvsh {
Stage program_stage(const Program &p) {
    if (p.compute) return Stage::Compute;
    Stage s = p.sph.stage();
    if (s != Stage::Vertex && s != Stage::TessEval && s != Stage::Geometry) return s;
    // Ops 0x123 / 0x127 (form 4): loads / stores of the mesh pipeline's on-chip memory, space in bits
    // 72..79 (D-045): 0xf8 per-vertex/per-primitive attributes, 0x80 primitive index bytes, 0x88 the
    // primitive count, 0xb8 the task payload (stores); 0x78 own workgroup id, 0x38 the task's
    // payload as the mesh sees it (loads).
    bool mesh = false, task = false, any = false;
    for (const Insn &x : p.code) {
        unsigned o = x.op(), sp = unsigned(x.bits(72, 8));
        if (o != 0x123 && o != 0x127) continue;
        any = true;
        if (o == 0x127 && (sp == 0xf8 || sp == 0x80 || sp == 0x88)) mesh = true;
        if (o == 0x127 && sp == 0xb8) task = true;
        if (o == 0x123 && sp == 0x38) mesh = true;
    }
    if (mesh && !task) return Stage::Mesh;
    if (task && !mesh) return Stage::Task;
    if (any) return Stage::Unknown;  // both, or loads only: not a shape seen in the game
    return s;
}
} // namespace nvsh
