// Translator from decoded programs to SPIR-V.
//
// Model: every general register R0..R254 is a Function-storage uint variable (RZ reads as 0,
// writes to it are dropped); values are bitcast to float where an instruction needs floats.
// Constant buffer bank n (n >= 3) becomes a Uniform block { uvec4 c[N]; } at set 0, binding n-3.
// Vertex inputs/outputs and fragment inputs follow the program header and the attribute
// addresses; fragment colour outputs are read from registers at EXIT.
//
// This first version handles straight-line programs (one unconditional EXIT). Anything it does
// not understand fails with a message naming the instruction; it never guesses silently.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

#include "internal.h"
#include "spirv.h"

namespace nvsh {

namespace {

enum class Status { Ok, Unverified, Unsupported };

struct Checker {
    const Insn &in;
    uint64_t used_lo = 0, used_hi = 0;
    Status st = Status::Ok;
    std::string why;

    explicit Checker(const Insn &i) : in(i) { use(0, 16); use(105, 21); }
    void use(unsigned first, unsigned count) {
        for (unsigned n = first; n < first + count; n++) {
            if (n < 64) used_lo |= 1ull << n;
            else used_hi |= 1ull << (n - 64);
        }
    }
    void fail(const std::string &w) {
        if (st != Status::Unsupported) why = w;
        st = Status::Unsupported;
    }
    void unverified(const std::string &w) {
        if (st == Status::Ok) {
            st = Status::Unverified;
            why = w;
        }
    }
    void require(unsigned first, unsigned count, uint64_t value, const char *what) {
        use(first, count);
        if (in.bits(first, count) != value) fail(std::string("unexpected ") + what);
    }
    void finish() {
        uint64_t lo = in.lo & ~used_lo, hi = in.hi & ~used_hi;
        if (lo || hi) {
            char b[96];
            std::snprintf(b, sizeof b, "unknown bits set: %016llx%016llx",
                          (unsigned long long)hi, (unsigned long long)lo);
            fail(b);
        }
    }
};

void check_slot32(Checker &c, unsigned form, bool modifiers, bool &verified_mods) {
    switch (form) {
    case 1:
        c.use(32, 8);
        break;
    case 2:
    case 4:
        c.use(32, 32);
        break;
    case 3:
    case 5:
        c.use(40, 19); // offset 40..53, bank 54..58
        if (c.in.cbuf_bank() < 3) c.fail("constant buffer bank below 3 (driver banks)");
        break;
    }
    if (modifiers && form != 2 && form != 4) {
        c.use(62, 2);
        if (c.in.bits(62, 2)) verified_mods = false;
    }
}

Status check(const Insn &in, Stage stage, std::string &why) {
    Checker c(in);
    const unsigned op = in.op(), form = in.form();
    if (in.pred() != PT || in.pred_neg()) c.fail("predicated instruction (control flow not yet)");
    switch (op) {
    case 0x002: { // MOV
        if (form != 1 && form != 4 && form != 5) { c.fail("MOV form"); break; }
        if (form != 5) c.unverified("MOV form other than constant buffer");
        c.use(16, 8);
        bool v = true;
        check_slot32(c, form, false, v);
        c.require(72, 4, 0xf, "MOV lane mask");
        break;
    }
    case 0x020:
    case 0x021:
    case 0x023: { // FMUL FADD FFMA
        const char *n = op == 0x020 ? "FMUL" : op == 0x021 ? "FADD" : "FFMA";
        bool ok_form = op == 0x020 ? (form == 1 || form == 4 || form == 5)
                     : op == 0x021 ? (form >= 1 && form <= 3)
                                   : (form >= 1 && form <= 5);
        if (!ok_form) { c.fail(std::string(n) + " form"); break; }
        bool verified_form = op == 0x020 ? (form == 1 || form == 5)
                           : op == 0x021 ? (form == 2 || form == 3)
                                         : form == 5;
        if (!verified_form) c.unverified(std::string(n) + " form not seen in a reference pair");
        c.use(16, 16); // rd, ra
        bool mods_ok = true;
        check_slot32(c, form, true, mods_ok);
        if (op == 0x023) {
            c.use(64, 8);
            c.use(74, 2);
            if (in.bits(74, 2)) mods_ok = false;
        }
        c.use(72, 2);
        if (in.bit(73) || (in.bit(72) && op != 0x021)) mods_ok = false;
        if (!mods_ok) c.unverified("operand negate/abs bits (layout unverified)");
        if (in.bit(77)) { c.use(77, 1); c.unverified("saturate (bit 77, unverified)"); }
        c.use(78, 3); // rounding / denormal bits: no effect on the value checked (SHADER_ISA.md)
        unsigned m = unsigned(in.bits(78, 2));
        if (!(m == 0 || (op == 0x020 && m == 3)) || !in.bit(80))
            c.unverified("bits 78..80 with values not seen in a reference pair");
        if (op == 0x020) c.require(84, 3, 4, "FMUL bits 84..86 (scale?)");
        break;
    }
    case 0x108: { // MUFU
        if (form != 1) { c.fail("MUFU form"); break; }
        c.use(16, 8);
        c.require(24, 8, 0, "MUFU bits 24..31");
        c.use(32, 8);
        c.use(62, 2);
        if (in.bits(62, 2)) c.unverified("MUFU operand negate/abs (unverified)");
        c.use(74, 4);
        if (in.bits(74, 4) != 4) c.fail("MUFU function other than RCP (codes unverified)");
        break;
    }
    case 0x118: // NOP
        break;
    case 0x121: // ALD
    case 0x122: // AST
        if (stage != Stage::Vertex) { c.fail("attribute load/store outside vertex shaders"); break; }
        if (op == 0x121) c.use(16, 8);
        c.require(24, 8, RZ, "attribute base register");
        if (op == 0x121) c.require(32, 8, RZ, "ALD vertex register");
        else c.use(32, 8);
        c.use(40, 10);
        if (in.bits(40, 2)) c.fail("unaligned attribute address");
        if (op == 0x122) c.require(64, 8, RZ, "AST vertex register");
        c.use(74, 2);
        break;
    case 0x126: // IPA
        if (stage != Stage::Fragment) { c.fail("IPA outside fragment shaders"); break; }
        c.use(16, 8);
        c.require(32, 8, RZ, "IPA multiplier register (only the plain form is known)");
        c.use(64, 8);
        c.require(81, 3, 7, "IPA bits 81..83");
        break;
    case 0x14d: // EXIT
        if (form != 4) { c.fail("EXIT form"); break; }
        c.require(87, 3, 7, "EXIT predicate");
        break;
    case 0x147:
        c.fail("branch (control flow not yet)");
        break;
    default:
        c.fail(mnemonic(in) + " not implemented");
        break;
    }
    if (c.st != Status::Unsupported) c.finish();
    why = c.why;
    return c.st;
}

class Translator {
public:
    Translator(const Program &p, const TranslateOptions &o) : prog(p), opt(o) {}
    TranslateResult run();

private:
    const Program &prog;
    const TranslateOptions &opt;
    spv::Builder b;
    TranslateResult res;
    Stage stage = Stage::Unknown;
    std::vector<uint32_t> locals;
    std::map<unsigned, uint32_t> regs;
    std::vector<uint32_t> interface_ids;
    uint32_t glsl = 0;

    std::map<unsigned, uint32_t> inputs;  // generic location (or 1000 + builtin) -> variable
    std::map<unsigned, uint32_t> outputs;
    struct Bank { uint32_t var, struct_t; unsigned max_vec4 = 0; };
    std::map<unsigned, Bank> banks;

    bool fail(int idx, const std::string &m) {
        if (res.error.empty()) {
            res.error = m;
            res.error_index = idx;
        }
        return false;
    }

    uint32_t f32() { return b.t_float(); }
    uint32_t u32() { return b.t_uint(); }
    uint32_t vec4f() { return b.t_vec(f32(), 4); }

    uint32_t reg_var(unsigned r) {
        auto it = regs.find(r);
        if (it != regs.end()) return it->second;
        uint32_t v = b.id();
        spv::Builder::emit(locals, spv::OpVariable,
                           {b.t_ptr(spv::Function, u32()), v, spv::Function, b.c_uint(0)});
        if (opt.debug_names) b.name(v, "R" + std::to_string(r));
        regs[r] = v;
        return v;
    }
    uint32_t load_u(unsigned r) {
        if (r == RZ) return b.c_uint(0);
        return b.op(spv::OpLoad, u32(), {reg_var(r)});
    }
    uint32_t load_f(unsigned r) {
        if (r == RZ) return b.c_float(0.0f);
        return b.op(spv::OpBitcast, f32(), {load_u(r)});
    }
    void store_u(unsigned r, uint32_t v) {
        if (r == RZ) return;
        b.op_void(spv::OpStore, {reg_var(r), v});
    }
    void store_f(unsigned r, uint32_t v) {
        if (r == RZ) return;
        store_u(r, b.op(spv::OpBitcast, u32(), {v}));
    }

    uint32_t global_var(uint32_t sc, uint32_t type, const std::string &name) {
        uint32_t v = b.id();
        spv::Builder::emit(b.vars, spv::OpVariable, {b.t_ptr(sc, type), v, sc});
        if (opt.debug_names) b.name(v, name);
        if (sc == spv::Input || sc == spv::Output || opt.spirv_version >= 0x00010400)
            interface_ids.push_back(v);
        return v;
    }

    uint32_t cbuf_load_u(unsigned bank, unsigned offset) {
        auto it = banks.find(bank);
        if (it == banks.end()) {
            Bank bk;
            bk.struct_t = b.id(); // defined in finish_banks once the size is known
            bk.var = b.id();
            it = banks.emplace(bank, bk).first;
        }
        it->second.max_vec4 = std::max(it->second.max_vec4, offset / 16);
        uint32_t p = b.op(spv::OpAccessChain, b.t_ptr(spv::Uniform, u32()),
                          {it->second.var, b.c_int(0), b.c_int(int(offset / 16)),
                           b.c_int(int(offset % 16 / 4))});
        return b.op(spv::OpLoad, u32(), {p});
    }
    void finish_banks() {
        for (auto &[bank, bk] : banks) {
            uint32_t uvec4 = b.t_vec(u32(), 4);
            uint32_t len = b.c_uint(bk.max_vec4 + 1);
            uint32_t arr = b.id();
            spv::Builder::emit(b.types, spv::OpTypeArray, {arr, uvec4, len});
            b.decorate(arr, spv::ArrayStride, {16});
            spv::Builder::emit(b.types, spv::OpTypeStruct, {bk.struct_t, arr});
            b.decorate(bk.struct_t, spv::Block);
            b.member_decorate(bk.struct_t, 0, spv::Offset, {0});
            uint32_t ptr = b.id();
            spv::Builder::emit(b.types, spv::OpTypePointer, {ptr, spv::Uniform, bk.struct_t});
            spv::Builder::emit(b.vars, spv::OpVariable, {ptr, bk.var, spv::Uniform});
            b.decorate(bk.var, spv::DescriptorSet, {0});
            b.decorate(bk.var, spv::Binding, {bank - 3});
            if (opt.debug_names) {
                b.name(bk.struct_t, "Cbuf" + std::to_string(bank));
                b.name(bk.var, "c" + std::to_string(bank));
            }
            if (opt.spirv_version >= 0x00010400) interface_ids.push_back(bk.var);
        }
    }

    uint32_t operand_f(const Operand &o) {
        uint32_t v = 0;
        switch (o.kind) {
        case Operand::Reg: v = load_f(o.reg); break;
        case Operand::Imm: v = b.c_float_bits(o.imm); break;
        case Operand::Cbuf: v = b.op(spv::OpBitcast, f32(), {cbuf_load_u(o.bank, o.offset)}); break;
        default: return 0;
        }
        if (o.abs) v = b.op(spv::OpExtInst, f32(), {glsl, spv::FAbs, v});
        if (o.neg) v = b.op(spv::OpFNegate, f32(), {v});
        return v;
    }
    uint32_t operand_u(const Operand &o) {
        switch (o.kind) {
        case Operand::Reg: return load_u(o.reg);
        case Operand::Imm: return b.c_uint(o.imm);
        case Operand::Cbuf: return cbuf_load_u(o.bank, o.offset);
        default: return 0;
        }
    }

    bool declare_interface();
    uint32_t attr_ptr(uint32_t var, unsigned comp, uint32_t sc) {
        return b.op(spv::OpAccessChain, b.t_ptr(sc, f32()), {var, b.c_int(int(comp))});
    }
    bool emit_insn(int idx, const Insn &in, bool &ended);
    bool emit_fs_outputs(int idx);
};

bool Translator::declare_interface() {
    const Sph &h = prog.sph;
    if (stage == Stage::Vertex) {
        for (unsigned addr = 0; addr < 0x80; addr += 4) {
            if (h.vtg_input(addr)) {
                char m[64];
                std::snprintf(m, sizeof m, "vertex input system value at 0x%x", addr);
                return fail(-1, m);
            }
            bool pos = addr >= 0x70;
            if (h.vtg_output(addr) && !pos) {
                char m[64];
                std::snprintf(m, sizeof m, "vertex output system value at 0x%x", addr);
                return fail(-1, m);
            }
        }
        for (unsigned g = 0; g < 32; g++) {
            unsigned base = 0x80 + 16 * g;
            bool in = false, out = false;
            for (unsigned k = 0; k < 4; k++) {
                in |= h.vtg_input(base + 4 * k);
                out |= h.vtg_output(base + 4 * k);
            }
            if (in) {
                uint32_t v = global_var(spv::Input, vec4f(), "in" + std::to_string(g));
                b.decorate(v, spv::Location, {g});
                inputs[g] = v;
            }
            if (out) {
                uint32_t v = global_var(spv::Output, vec4f(), "out" + std::to_string(g));
                b.decorate(v, spv::Location, {g});
                outputs[g] = v;
            }
        }
        for (unsigned addr = 0x280; addr < 4 * 240; addr += 4)
            if (h.vtg_input(addr) || h.vtg_output(addr)) return fail(-1, "vertex attributes beyond the generic vectors");
        uint32_t pos = global_var(spv::Output, vec4f(), "position");
        b.decorate(pos, spv::BuiltIn, {spv::Position});
        outputs[1000] = pos;
        return true;
    }
    // Fragment.
    for (unsigned addr = 0; addr < 0x80; addr += 4) {
        if (h.ps_input_mode(addr) && addr != 0x7c) {
            char m[64];
            std::snprintf(m, sizeof m, "fragment input system value at 0x%x", addr);
            return fail(-1, m);
        }
    }
    uint32_t fc = global_var(spv::Input, vec4f(), "fragcoord");
    b.decorate(fc, spv::BuiltIn, {spv::FragCoord});
    inputs[1000] = fc;
    for (unsigned g = 0; g < 32; g++) {
        unsigned modes = 0;
        for (unsigned k = 0; k < 4; k++) {
            unsigned m = h.ps_input_mode(0x80 + 16 * g + 4 * k);
            if (m) modes |= 1u << m;
        }
        if (!modes) continue;
        if (modes != (1u << 2) && (opt.strict || (modes & (modes - 1))))
            return fail(-1, "fragment input " + std::to_string(g) +
                                " with non-perspective or mixed interpolation (unverified)");
        uint32_t v = global_var(spv::Input, vec4f(), "in" + std::to_string(g));
        b.decorate(v, spv::Location, {g});
        if (modes == (1u << 1)) b.decorate(v, spv::Flat);
        if (modes == (1u << 3)) b.decorate(v, spv::NoPerspective);
        inputs[g] = v;
    }
    for (unsigned i = 0x38; i < 0x48; i++)
        if (h.raw[i]) return fail(-1, "fragment inputs beyond the generic vectors (colour, texture coordinates)");
    for (unsigned i = 0x4c; i < 0x80; i++)
        if (h.raw[i]) return fail(-1, "fragment sample mask / depth output or unknown header bytes");
    for (unsigned t = 0; t < 8; t++) {
        unsigned m = h.ps_target_mask(t);
        if (!m) continue;
        if (opt.strict && !(t == 0 && m == 0xf)) return fail(-1, "render target other than RT0.rgba (register order unverified)");
        uint32_t v = global_var(spv::Output, vec4f(), "target" + std::to_string(t));
        b.decorate(v, spv::Location, {t});
        outputs[t] = v;
    }
    return true;
}

bool Translator::emit_fs_outputs(int idx) {
    unsigned r = 0;
    for (auto &[t, var] : outputs) {
        unsigned m = prog.sph.ps_target_mask(t);
        for (unsigned k = 0; k < 4; k++) {
            if (!(m >> k & 1)) continue;
            if (r >= RZ) return fail(idx, "too many output registers");
            b.op_void(spv::OpStore, {attr_ptr(var, k, spv::Output), load_f(r++)});
        }
    }
    return true;
}

bool Translator::emit_insn(int idx, const Insn &in, bool &ended) {
    char m[128];
    switch (in.op()) {
    case 0x118: return true;
    case 0x002: {
        FpOperands f;
        fp_operands(in, f);
        store_u(in.rd(), operand_u(f.b));
        return true;
    }
    case 0x020:
    case 0x021:
    case 0x023: {
        FpOperands f;
        fp_operands(in, f);
        uint32_t a = operand_f(f.a), bb = operand_f(f.b), r;
        if (in.op() == 0x020) r = b.op(spv::OpFMul, f32(), {a, bb});
        else if (in.op() == 0x021) r = b.op(spv::OpFAdd, f32(), {a, bb});
        else r = b.op(spv::OpExtInst, f32(), {glsl, spv::Fma, a, bb, operand_f(f.c)});
        if (in.bit(77)) r = b.op(spv::OpExtInst, f32(), {glsl, spv::FClamp, r, b.c_float(0), b.c_float(1)});
        store_f(in.rd(), r);
        return true;
    }
    case 0x108: { // MUFU.RCP
        Operand o{Operand::Reg, in.rb(), 0, 0, 0, in.bit(63), in.bit(62)};
        store_f(in.rd(), b.op(spv::OpFDiv, f32(), {b.c_float(1.0f), operand_f(o)}));
        return true;
    }
    case 0x121:
    case 0x122: {
        unsigned n = unsigned(in.bits(74, 2)) + 1, base = unsigned(in.bits(40, 10));
        for (unsigned k = 0; k < n; k++) {
            unsigned addr = base + 4 * k;
            uint32_t var;
            unsigned comp = addr % 16 / 4;
            bool load = in.op() == 0x121;
            if (load) {
                auto it = addr >= 0x80 ? inputs.find((addr - 0x80) / 16) : inputs.end();
                if (it == inputs.end() || !prog.sph.vtg_input(addr)) {
                    std::snprintf(m, sizeof m, "ALD from attribute 0x%x not in the header", addr);
                    return fail(idx, m);
                }
                var = it->second;
                unsigned r = in.rd() + k;
                if (r >= RZ) return fail(idx, "ALD past R254");
                store_f(r, b.op(spv::OpLoad, f32(), {attr_ptr(var, comp, spv::Input)}));
            } else {
                auto it = addr >= 0x80 ? outputs.find((addr - 0x80) / 16)
                        : addr >= 0x70 ? outputs.find(1000) : outputs.end();
                if (it == outputs.end() || !prog.sph.vtg_output(addr)) {
                    std::snprintf(m, sizeof m, "AST to attribute 0x%x not in the header", addr);
                    return fail(idx, m);
                }
                var = it->second;
                unsigned r = in.rb() + k;
                if (in.rb() == RZ) r = RZ;
                b.op_void(spv::OpStore, {attr_ptr(var, comp, spv::Output), load_f(r)});
            }
        }
        return true;
    }
    case 0x126: {
        unsigned addr = unsigned(in.bits(64, 8)) * 4;
        uint32_t fcw = b.op(spv::OpLoad, f32(), {attr_ptr(inputs[1000], 3, spv::Input)});
        if (addr == 0x7c) {
            store_f(in.rd(), fcw);
            return true;
        }
        auto it = addr >= 0x80 ? inputs.find((addr - 0x80) / 16) : inputs.end();
        unsigned mode = prog.sph.ps_input_mode(addr);
        if (it == inputs.end() || !mode) {
            std::snprintf(m, sizeof m, "IPA from attribute 0x%x not in the header", addr);
            return fail(idx, m);
        }
        uint32_t v = b.op(spv::OpLoad, f32(), {attr_ptr(it->second, addr % 16 / 4, spv::Input)});
        // Plain IPA of a perspective attribute yields attribute * (1/w), i.e. value * FragCoord.w
        // (verified with the reference pair: the shader multiplies by RCP(IPA a[0x7c])).
        if (mode == 2) v = b.op(spv::OpFMul, f32(), {v, fcw});
        store_f(in.rd(), v);
        return true;
    }
    case 0x14d:
        if (stage == Stage::Fragment && !emit_fs_outputs(idx)) return false;
        b.op_void(spv::OpReturn, {});
        ended = true;
        return true;
    }
    return fail(idx, "internal: unhandled " + mnemonic(in));
}

TranslateResult Translator::run() {
    stage = prog.sph.stage();
    if (stage != Stage::Vertex && stage != Stage::Fragment) {
        fail(-1, std::string(stage_name(stage)) + " shaders not supported yet");
        return res;
    }
    // Check every instruction up front.
    size_t n = prog.code.size();
    for (size_t i = 0; i < n; i++) {
        const Insn &in = prog.code[i];
        if (i + 1 == n && is_branch_to_self(in)) break;
        std::string why;
        Status s = check(in, stage, why);
        if (s == Status::Unsupported || (s == Status::Unverified && opt.strict)) {
            fail(int(i), mnemonic(in) + ": " + why + (s == Status::Unverified ? " [unverified]" : ""));
            return res;
        }
    }

    b.emit(b.caps, spv::OpCapability, {1}); // Shader
    glsl = b.id();
    b.emit(b.imports, spv::OpExtInstImport, b.cat({glsl}, spv::Builder::str("GLSL.std.450")));
    b.emit(b.imports, spv::OpMemoryModel, {0, 1}); // Logical, GLSL450
    if (!declare_interface()) return res;

    bool ended = false;
    for (size_t i = 0; i + 1 < n; i++) {
        const Insn &in = prog.code[i];
        if (ended) {
            if (!is_nop(in)) {
                fail(int(i), "code after EXIT (control flow not yet)");
                return res;
            }
            continue;
        }
        if (!emit_insn(int(i), in, ended)) return res;
    }
    if (!ended) {
        fail(int(n - 1), "program does not end with EXIT");
        return res;
    }
    finish_banks();

    uint32_t fn = b.id(), label = b.id();
    std::vector<uint32_t> func;
    spv::Builder::emit(func, spv::OpFunction, {b.t_void(), fn, 0, b.t_fn(b.t_void())});
    spv::Builder::emit(func, spv::OpLabel, {label});
    func.insert(func.end(), locals.begin(), locals.end());
    func.insert(func.end(), b.body.begin(), b.body.end());
    spv::Builder::emit(func, spv::OpFunctionEnd, {});
    b.body = std::move(func);

    uint32_t model = stage == Stage::Vertex ? spv::Vertex : spv::Fragment;
    b.emit(b.entry, spv::OpEntryPoint,
           b.cat(b.cat({model, fn}, spv::Builder::str("main")), interface_ids));
    if (stage == Stage::Fragment) b.emit(b.exec, spv::OpExecutionMode, {fn, 7}); // OriginUpperLeft
    if (opt.debug_names) b.name(fn, "main");
    res.words = b.finish(opt.spirv_version);
    res.ok = true;
    return res;
}

} // namespace

bool translatable(const Insn &in, Stage stage, bool strict, std::string *why) {
    std::string w;
    Status s = check(in, stage, w);
    if (why) *why = w;
    return s == Status::Ok || (s == Status::Unverified && !strict);
}

TranslateResult translate(const Program &prog, const TranslateOptions &opt) {
    Translator t(prog, opt);
    return t.run();
}

} // namespace nvsh

extern "C" int nvsh_translate(const void *prog, size_t size, uint32_t **words, size_t *nwords,
                              char *err, size_t err_size) {
    nvsh::Program p;
    std::string e;
    if (!nvsh::parse_program(static_cast<const uint8_t *>(prog), size, p, e)) {
        if (err && err_size) std::snprintf(err, err_size, "%s", e.c_str());
        return -1;
    }
    nvsh::TranslateResult r = nvsh::translate(p);
    if (!r.ok) {
        if (err && err_size) std::snprintf(err, err_size, "insn %d: %s", r.error_index, r.error.c_str());
        return -1;
    }
    *words = static_cast<uint32_t *>(std::malloc(r.words.size() * 4));
    if (!*words) return -1;
    std::memcpy(*words, r.words.data(), r.words.size() * 4);
    *nwords = r.words.size();
    return 0;
}

extern "C" void nvsh_free(void *p) { std::free(p); }
