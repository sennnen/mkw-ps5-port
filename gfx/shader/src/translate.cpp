// Translator from decoded programs to SPIR-V.
//
// Model: general registers R0..R254, predicates P0..P6, uniform registers UR0..UR62 and uniform
// predicates UP0..UP6 are Function-storage variables (RZ/URZ read as 0, PT/UPT as true; writes
// to them are dropped). Values are uint and bitcast to float where needed.
// Constant bank n >= 3 is a Uniform block { uvec4 c[N]; } at set 0, binding n - 3; driver banks
// 0..2 sit at driver_cbuf_binding_base + n.
//
// Control flow: a program without branches is emitted straight. A program with branches becomes
// a dispatcher loop: `loop { switch (pc) { case block: ...; pc = next; } }`, which is always
// structured SPIR-V. Predicated instructions become if-blocks. BSSY/BSYNC (reconvergence) only
// matter for cross-lane operations, which are not translated, so they are no-ops.
//
// Every instruction handler reads its fields through F(), which records the bits it consumed;
// a set bit nobody consumed makes the instruction unsupported. Handlers mark readings that are
// not verified (SHADER_ISA.md) with guess(); strict mode refuses them.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

#include "internal.h"
#include "nvsh.h"
#include "spirv.h"

namespace nvsh {

namespace {

using spv::Builder;
constexpr unsigned URZ = 63;

struct Base { int slot = -2; int64_t off = 0; };  // storage-buffer base: slot -2 no information yet, -1 not a base

class Tr {
public:
    Tr(const Program &p, const TranslateOptions &o) : prog(p), opt(o) {}
    TranslateResult run();

private:
    const Program &prog;
    TranslateOptions opt;
    TranslateResult res;
    Stage stage = Stage::Unknown;
    Builder b;
    uint32_t glsl = 0;

    // Storage.
    std::vector<uint32_t> locals;
    std::map<unsigned, uint32_t> varR, varP, varUR, varUP;
    uint32_t pc_var = 0;

    // Interface.
    std::vector<uint32_t> iface;
    std::map<unsigned, uint32_t> in_generic, out_generic, out_target;
    uint32_t v_pos = 0, v_psize = 0, v_fragcoord = 0, v_front = 0, v_pointcoord = 0;
    uint32_t v_vid = 0, v_iid = 0, v_depth = 0;
    unsigned depth_reg = 0;

    struct Bank { uint32_t var = 0, st = 0; unsigned max_vec4 = 0; bool dyn = false; };
    // Storage buffers (D-038): uniform registers holding a storage-buffer address (loaded only by
    // ULDC.64 from driver bank 0 at 0x510 + 16 i) -> slot i; one StorageBuffer variable per slot.
    std::vector<std::vector<Base>> base_in;  // per block: uniform register -> base
    std::vector<size_t> block_start;
    void base_step(const Insn &x, Base *st) const;
    uint32_t ssbo_var[32] = {0}, ssbo_struct[32] = {0};
    uint32_t ssbo_written = 0;
    void scan_ssbo_bases();
    uint32_t ssbo(unsigned slot);
    int table_slot(unsigned bank, unsigned off, unsigned size) const;
    int ssbo_slot_of(unsigned ub, int64_t &add);
    uint32_t ssbo_word_ptr(unsigned slot, uint32_t word);
    // Register facts (rfact_step): per block, general register -> fact; -2 no information, -1 none.
    enum { RF_BASE, RF_CONST, RF_KINDS };
    std::vector<std::vector<int64_t>> rfact_in[RF_KINDS];
    void rfact_step(int kind, const Insn &x, int64_t *st) const;
    void scan_reg_facts();
    int64_t reg_fact(int kind, unsigned r);
    int reg_address(unsigned ra, int32_t imm, uint32_t &byte);
    // Compute (D-040): workgroup size and shared memory size are specialization constants 0..2
    // and 3 (in 32-bit words), set by the runtime from the program's NVN control section.
    uint32_t v_lid = 0, v_wgid = 0, v_lane = 0, v_ltmask = 0;
    uint32_t shared_var = 0;
    uint32_t shared_ptr(uint32_t word);
    struct Img { unsigned bank, offset, dim; uint32_t var, type; };
    std::vector<Img> images;
    uint32_t image_var(unsigned bank, unsigned offset, unsigned dim, uint32_t &type);
    struct Tex { unsigned bank, offset, dim, flags; uint32_t var, type, img_type; };
    std::vector<Tex> textures;
    std::map<unsigned, Bank> banks;

    // Current instruction.
    const Insn *in = nullptr;
    int idx = -1;
    uint64_t ulo = 0, uhi = 0;
    InsnStatus st = InsnStatus::Ok;
    std::string why;
    bool term = false; // the current SPIR-V block is terminated

    // Control flow.
    bool dispatch = false;
    std::vector<int> block_of; // instruction -> block index (leaders only), -1 otherwise
    std::vector<uint32_t> case_label;
    uint32_t l_header = 0, l_cont = 0, l_merge = 0, l_swmerge = 0;
    bool global_fail = false;

    // ---- types and helpers ----
    uint32_t tU() { return b.t_uint(); }
    uint32_t tI() { return b.t_int(); }
    uint32_t tF() { return b.t_float(); }
    uint32_t tB() { return b.t_bool(); }
    uint32_t tV4F() { return b.t_vec(tF(), 4); }
    uint32_t cu(uint32_t v) { return b.c_uint(v); }
    uint32_t cf(float v) { return b.c_float(v); }
    uint32_t op(uint16_t o, uint32_t t, std::vector<uint32_t> a) { return b.op(o, t, std::move(a)); }
    uint32_t ext(uint32_t t, uint32_t inst, std::vector<uint32_t> a) {
        a.insert(a.begin(), {glsl, inst});
        return b.op(spv::OpExtInst, t, a);
    }
    uint32_t asF(uint32_t u) { return op(spv::OpBitcast, tF(), {u}); }
    uint32_t asU(uint32_t f) { return op(spv::OpBitcast, tU(), {f}); }
    uint32_t asI(uint32_t u) { return op(spv::OpBitcast, tI(), {u}); }
    uint32_t sel(uint32_t t, uint32_t c, uint32_t x, uint32_t y) { return op(spv::OpSelect, t, {c, x, y}); }
    uint32_t bnot(uint32_t v) { return op(spv::OpLogicalNot, tB(), {v}); }

    // ---- fields and status ----
    uint64_t F(unsigned first, unsigned count) {
        for (unsigned n = first; n < first + count; n++) {
            if (n < 64) ulo |= 1ull << n;
            else uhi |= 1ull << (n - 64);
        }
        return in->bits(first, count);
    }
    bool Bt(unsigned n) { return F(n, 1) != 0; }
    void unsup(const std::string &w) {
        if (st != InsnStatus::Unsupported) why = w;
        st = InsnStatus::Unsupported;
    }
    void guess(const std::string &w) {
        if (st == InsnStatus::Ok) {
            st = InsnStatus::Unverified;
            why = w + " (unverified)";
        }
    }
    void require(unsigned first, unsigned count, uint64_t v, const char *what) {
        if (F(first, count) != v) unsup(std::string("unexpected ") + what);
    }
    void note(uint32_t n) { res.notes |= n; }

    // ---- variables ----
    uint32_t local(std::map<unsigned, uint32_t> &m, unsigned i, uint32_t type, uint32_t init, const char *pfx) {
        auto it = m.find(i);
        if (it != m.end()) return it->second;
        uint32_t v = b.id();
        Builder::emit(locals, spv::OpVariable, {b.t_ptr(spv::Function, type), v, spv::Function, init});
        if (opt.debug_names) b.name(v, pfx + std::to_string(i));
        m[i] = v;
        return v;
    }
    uint32_t R(unsigned r) {
        if (r == RZ) return cu(0);
        return op(spv::OpLoad, tU(), {local(varR, r, tU(), cu(0), "R")});
    }
    uint32_t Rf(unsigned r) { return r == RZ ? cf(0) : asF(R(r)); }
    void setR(unsigned r, uint32_t v) {
        if (r != RZ) b.op_void(spv::OpStore, {local(varR, r, tU(), cu(0), "R"), v});
    }
    void setRf(unsigned r, uint32_t f) {
        if (r != RZ) setR(r, asU(f));
    }
    uint32_t UR(unsigned r) {
        if (r == URZ) return cu(0);
        return op(spv::OpLoad, tU(), {local(varUR, r, tU(), cu(0), "UR")});
    }
    void setUR(unsigned r, uint32_t v) {
        if (r != URZ) b.op_void(spv::OpStore, {local(varUR, r, tU(), cu(0), "UR"), v});
    }
    uint32_t P(unsigned p, bool neg = false, bool uni = false) {
        if (p == PT) return b.c_bool(!neg);
        uint32_t v = op(spv::OpLoad, tB(), {local(uni ? varUP : varP, p, tB(), b.c_bool(false), uni ? "UP" : "P")});
        return neg ? bnot(v) : v;
    }
    void setP(unsigned p, uint32_t v, bool uni = false) {
        if (p != PT) b.op_void(spv::OpStore, {local(uni ? varUP : varP, p, tB(), b.c_bool(false), uni ? "UP" : "P"), v});
    }

    // ---- constant banks ----
    Bank &bank(unsigned n) {
        auto it = banks.find(n);
        if (it == banks.end()) {
            Bank bk;
            bk.st = b.id();
            bk.var = b.id();
            it = banks.emplace(n, bk).first;
            if (n < 3) note(NVSH_NOTE_DRIVER_CBUF);
        }
        return it->second;
    }
    uint32_t cbuf(unsigned n, unsigned offset) {
        Bank &bk = bank(n);
        bk.max_vec4 = std::max(bk.max_vec4, offset / 16);
        uint32_t p = op(spv::OpAccessChain, b.t_ptr(spv::Uniform, tU()),
                        {bk.var, b.c_int(0), b.c_int(int(offset / 16)), b.c_int(int(offset % 16 / 4))});
        return op(spv::OpLoad, tU(), {p});
    }
    uint32_t cbuf_dyn(unsigned n, uint32_t byte_offset) {
        Bank &bk = bank(n);
        bk.dyn = true;
        uint32_t v4 = op(spv::OpShiftRightLogical, tU(), {byte_offset, cu(4)});
        uint32_t c = op(spv::OpBitwiseAnd, tU(), {op(spv::OpShiftRightLogical, tU(), {byte_offset, cu(2)}), cu(3)});
        uint32_t p = op(spv::OpAccessChain, b.t_ptr(spv::Uniform, tU()), {bk.var, b.c_int(0), v4, c});
        return op(spv::OpLoad, tU(), {p});
    }
    void finish_banks();

    // ---- operands ----
    // The 32-bit slot (bits 32..63) by form: 1 register, 2/4 immediate, 3/5 constant buffer,
    // 6/7 uniform register.
    uint32_t slot32(bool uniform_regs = false) {
        switch (in->form()) {
        case 1:
            return uniform_regs ? UR(unsigned(F(32, 6))) : R(unsigned(F(32, 8)));
        case 2:
        case 4:
            return cu(uint32_t(F(32, 32)));
        case 3:
        case 5: {
            unsigned bk = unsigned(F(54, 5)), off = unsigned(F(40, 14)) * 4;
            return cbuf(bk, off);
        }
        case 6:
        case 7:
            if (uniform_regs) { unsup("uniform op with form 6/7"); return cu(0); }
            F(91, 1);
            return UR(unsigned(F(32, 6)));
        }
        unsup("form");
        return cu(0);
    }
    bool slot32_has_mods() const { return in->form() != 2 && in->form() != 4; }
    uint32_t fmod(uint32_t v, bool neg, bool abs) {
        if (abs) v = ext(tF(), spv::FAbs, {v});
        if (neg) v = op(spv::OpFNegate, tF(), {v});
        return v;
    }
    // Float operands of the FFMA family: A = Ra, and B / C from the 32-bit slot or bits 64..71.
    uint32_t fA() {
        uint32_t v = Rf(unsigned(F(24, 8)));
        bool neg = Bt(72), abs = Bt(73);
        if (abs) guess("abs on Ra (bit 73)");
        return fmod(v, neg, abs);
    }
    uint32_t fS32() {
        uint32_t v = asF(slot32());
        if (slot32_has_mods()) {
            bool neg = Bt(63), abs = Bt(62);
            if (neg || abs) guess("negate/abs on the 32-bit-slot operand (bits 63/62)");
            v = fmod(v, neg, abs);
        }
        return v;
    }
    uint32_t fS64() {
        uint32_t v = Rf(unsigned(F(64, 8)));
        bool neg = Bt(75), abs = Bt(74);
        if (neg || abs) guess("negate/abs on the bits 64..71 operand (bits 75/74)");
        return fmod(v, neg, abs);
    }
    bool c_in_slot32() const { unsigned f = in->form(); return f == 2 || f == 3 || f == 7; }
    void fp_round_bits(bool allow_three) {
        unsigned m = unsigned(F(78, 2));
        bool ftz = Bt(80);
        if (m && !(allow_three && m == 3)) { guess("rounding mode bits 78..79"); note(NVSH_NOTE_IGNORED_BITS); }
        (void)ftz;
    }

    // Integer comparisons and boolean combination.
    uint32_t icmp(unsigned code, bool sgn, uint32_t a, uint32_t bb) {
        static const uint16_t u[] = {0, spv::OpULessThan, spv::OpIEqual, spv::OpULessThanEqual,
                                     spv::OpUGreaterThan, spv::OpINotEqual, spv::OpUGreaterThanEqual, 0};
        static const uint16_t s[] = {0, spv::OpSLessThan, spv::OpIEqual, spv::OpSLessThanEqual,
                                     spv::OpSGreaterThan, spv::OpINotEqual, spv::OpSGreaterThanEqual, 0};
        if (code == 0) return b.c_bool(false);
        if (code == 7) return b.c_bool(true);
        return op(sgn ? s[code] : u[code], tB(), {a, bb});
    }
    uint32_t fcmp(unsigned code, uint32_t a, uint32_t bb) {
        static const uint16_t o[] = {0, spv::OpFOrdLessThan, spv::OpFOrdEqual, spv::OpFOrdLessThanEqual,
                                     spv::OpFOrdGreaterThan, spv::OpFOrdNotEqual, spv::OpFOrdGreaterThanEqual, 0,
                                     0, spv::OpFUnordLessThan, spv::OpFUnordEqual, spv::OpFUnordLessThanEqual,
                                     spv::OpFUnordGreaterThan, spv::OpFUnordNotEqual, spv::OpFUnordGreaterThanEqual, 0};
        switch (code) {
        case 0: return b.c_bool(false);
        case 15: return b.c_bool(true);
        case 7: // NUM: neither is NaN
            return bnot(op(spv::OpLogicalOr, tB(), {op(spv::OpIsNan, tB(), {a}), op(spv::OpIsNan, tB(), {bb})}));
        case 8: // NAN: either is NaN
            return op(spv::OpLogicalOr, tB(), {op(spv::OpIsNan, tB(), {a}), op(spv::OpIsNan, tB(), {bb})});
        default: return op(o[code], tB(), {a, bb});
        }
    }
    uint32_t bop(unsigned code, uint32_t x, uint32_t y) {
        switch (code) {
        case 0: return op(spv::OpLogicalAnd, tB(), {x, y});
        case 1: return op(spv::OpLogicalOr, tB(), {x, y});
        case 2: return op(spv::OpLogicalNotEqual, tB(), {x, y});
        }
        unsup("boolean operation 3");
        return x;
    }
    // Predicate operand in bits 87..89 with negate at 90.
    uint32_t Pp(bool uni = false) {
        unsigned p = unsigned(F(87, 3));
        bool n = Bt(90);
        return P(p, n, uni);
    }
    uint32_t lut3(uint32_t lut, uint32_t a, uint32_t bb, uint32_t c);

    // ---- interface ----
    bool declare_interface();
    uint32_t attr_ptr(uint32_t var, unsigned comp, uint32_t sc) {
        return op(spv::OpAccessChain, b.t_ptr(sc, tF()), {var, b.c_int(int(comp))});
    }
    uint32_t global(uint32_t sc, uint32_t type, const std::string &name) {
        uint32_t v = b.id();
        Builder::emit(b.vars, spv::OpVariable, {b.t_ptr(sc, type), v, sc});
        if (opt.debug_names) b.name(v, name);
        if (sc == spv::Input || sc == spv::Output || opt.spirv_version >= 0x00010400) iface.push_back(v);
        return v;
    }
    uint32_t builtin(uint32_t sc, uint32_t type, uint32_t bi, const char *name) {
        uint32_t v = global(sc, type, name);
        b.decorate(v, spv::BuiltIn, {bi});
        return v;
    }

    // ---- control flow and emission ----
    void analyse_cfg();
    void emit_code();
    void emit_one(size_t i);
    void begin_insn(size_t i);
    void end_insn();
    void handle();
    void emit_fs_outputs();
    void ret_or_kill(bool kill);
    void jump_to(uint32_t target_index_value); // dispatcher: set pc and leave the block
    uint32_t next_pc_value(size_t i);

    // Handlers.
    void h_mov(bool uni);
    void h_fp3();
    void h_mufu();
    void h_fsetp(bool set_reg);
    void h_isetp(bool uni);
    void h_fsel();
    void h_sel(bool uni);
    void h_fmnmx();
    void h_imnmx();
    void h_lop3(bool uni);
    void h_iadd3(bool uni);
    void h_imad(bool uni);
    void h_lea(bool uni);
    void h_shf(bool uni);
    void h_iabs();
    void h_popc();
    void h_flo();
    void h_prmt();
    void h_sgxt();
    void h_i2fp();
    void h_i2f();
    void h_f2i();
    void h_frnd();
    void h_cs2r();
    void h_p2r(bool uni);
    void h_ldg();
    void h_r2p();
    void h_ldc(bool uni);
    void h_r2ur();
    void h_ald_ast(bool load);
    void h_ipa();
    void h_tex(unsigned kind);
    void h_txq();
    void h_s2r();
    void h_plop3(bool uni);
    void h_lds_sts(bool load);
    void h_stg();
    void h_suld_sust(bool load);
    void h_bar();
    void h_membar();
    void h_atom_global(bool ret);
    void h_f2fp();
    void h_hadd2_f32();
    void h_imad_hi();
    void h_uimad_wide();
    void h_uldc_indexed();
    void h_s2ur();
    void h_atom_aggregate_test();
    void h_ldl_stl(bool load);
    uint32_t local_mem = 0;
    unsigned local_words = 0;
    uint32_t texture_var(unsigned bank, unsigned offset, unsigned dim, unsigned flags, uint32_t &si_type);
};

uint32_t Tr::lut3(uint32_t lut, uint32_t a, uint32_t bb, uint32_t c) {
    // NVIDIA convention: lut = f(0xF0, 0xCC, 0xAA) for (a, b, c).
    lut &= 0xff;
    if (lut == 0) return cu(0);
    if (lut == 0xff) return cu(0xffffffffu);
    switch (lut) {
    case 0xc0: return op(spv::OpBitwiseAnd, tU(), {a, bb});
    case 0xa0: return op(spv::OpBitwiseAnd, tU(), {a, c});
    case 0x88: return op(spv::OpBitwiseAnd, tU(), {bb, c});
    case 0xfc: return op(spv::OpBitwiseOr, tU(), {a, bb});
    case 0xfa: return op(spv::OpBitwiseOr, tU(), {a, c});
    case 0xee: return op(spv::OpBitwiseOr, tU(), {bb, c});
    case 0x3c: return op(spv::OpBitwiseXor, tU(), {a, bb});
    case 0x5a: return op(spv::OpBitwiseXor, tU(), {a, c});
    case 0x66: return op(spv::OpBitwiseXor, tU(), {bb, c});
    case 0xf0: return a;
    case 0xcc: return bb;
    case 0xaa: return c;
    case 0x0f: return op(spv::OpNot, tU(), {a});
    case 0x33: return op(spv::OpNot, tU(), {bb});
    case 0x55: return op(spv::OpNot, tU(), {c});
    case 0xfe: return op(spv::OpBitwiseOr, tU(), {op(spv::OpBitwiseOr, tU(), {a, bb}), c});
    case 0x80: return op(spv::OpBitwiseAnd, tU(), {op(spv::OpBitwiseAnd, tU(), {a, bb}), c});
    case 0x96: return op(spv::OpBitwiseXor, tU(), {op(spv::OpBitwiseXor, tU(), {a, bb}), c});
    }
    uint32_t na = op(spv::OpNot, tU(), {a}), nb = op(spv::OpNot, tU(), {bb}), nc = op(spv::OpNot, tU(), {c});
    uint32_t r = 0;
    for (unsigned i = 0; i < 8; i++) {
        if (!(lut >> i & 1)) continue;
        uint32_t t = op(spv::OpBitwiseAnd, tU(), {(i & 4) ? a : na, (i & 2) ? bb : nb});
        t = op(spv::OpBitwiseAnd, tU(), {t, (i & 1) ? c : nc});
        r = r ? op(spv::OpBitwiseOr, tU(), {r, t}) : t;
    }
    return r;
}

void Tr::finish_banks() {
    for (auto &[n, bk] : banks) {
        uint32_t uvec4 = b.t_vec(tU(), 4);
        unsigned count = bk.dyn ? 4096 : bk.max_vec4 + 1;
        uint32_t len = cu(count);
        uint32_t arr = b.id();
        Builder::emit(b.types, spv::OpTypeArray, {arr, uvec4, len});
        b.decorate(arr, spv::ArrayStride, {16});
        Builder::emit(b.types, spv::OpTypeStruct, {bk.st, arr});
        b.decorate(bk.st, spv::Block);
        b.member_decorate(bk.st, 0, spv::Offset, {0});
        uint32_t ptr = b.id();
        Builder::emit(b.types, spv::OpTypePointer, {ptr, spv::Uniform, bk.st});
        Builder::emit(b.vars, spv::OpVariable, {ptr, bk.var, spv::Uniform});
        unsigned binding = n >= 3 ? n - 3 : opt.driver_cbuf_binding_base + n;
        b.decorate(bk.var, spv::DescriptorSet, {0});
        b.decorate(bk.var, spv::Binding, {binding});
        if (opt.debug_names) {
            b.name(bk.st, "Cbuf" + std::to_string(n));
            b.name(bk.var, "c" + std::to_string(n));
        }
        if (opt.spirv_version >= 0x00010400) iface.push_back(bk.var);
        CbufUse u;
        u.bank = n;
        u.binding = binding;
        u.size = count * 16;
        u.dynamic = bk.dyn;
        res.cbufs.push_back(u);
    }
}

// ---------------------------------------------------------------------------------------------
// Interface from the program header.

bool Tr::declare_interface() {
    const Sph &h = prog.sph;
    auto header_fail = [&](const std::string &m) {
        res.error = m;
        res.error_index = -1;
        global_fail = true;
        return false;
    };
    char m[96];
    if (stage == Stage::Vertex) {
        for (unsigned addr = 0; addr < 0x80; addr += 4) {
            if (h.vtg_input(addr)) {
                std::snprintf(m, sizeof m, "vertex input system value at 0x%x", addr);
                return header_fail(m);
            }
        }
        for (unsigned g = 0; g < 32; g++) {
            unsigned base = 0x80 + 16 * g, imask = 0, omask = 0;
            for (unsigned k = 0; k < 4; k++) {
                imask |= unsigned(h.vtg_input(base + 4 * k)) << k;
                omask |= unsigned(h.vtg_output(base + 4 * k)) << k;
            }
            if (imask) {
                uint32_t v = global(spv::Input, tV4F(), "in" + std::to_string(g));
                b.decorate(v, spv::Location, {g});
                in_generic[g] = v;
                res.inputs.push_back({g, imask, 0});
            }
            if (omask) {
                uint32_t v = global(spv::Output, tV4F(), "out" + std::to_string(g));
                b.decorate(v, spv::Location, {g});
                out_generic[g] = v;
                res.outputs.push_back({g, omask, 0});
            }
        }
        for (unsigned addr = 0x280; addr < 4 * 240; addr += 4) {
            if (addr == 0x2f8 || addr == 0x2fc) continue;
            if (h.vtg_input(addr)) {
                std::snprintf(m, sizeof m, "vertex input at 0x%x", addr);
                return header_fail(m);
            }
            if (h.vtg_output(addr)) {
                std::snprintf(m, sizeof m, "vertex output at 0x%x", addr);
                return header_fail(m);
            }
        }
        if (h.vtg_input(0x2fc)) {
            v_vid = builtin(spv::Input, tI(), spv::VertexIndex, "vertex_index");
            res.builtin_inputs |= NVSH_BUILTIN_VERTEX_ID;
        }
        if (h.vtg_input(0x2f8)) {
            v_iid = builtin(spv::Input, tI(), spv::InstanceIndex, "instance_index");
            res.builtin_inputs |= NVSH_BUILTIN_INSTANCE_ID;
        }
        v_pos = builtin(spv::Output, tV4F(), spv::Position, "position");
        res.builtin_outputs |= NVSH_BUILTIN_POSITION;
        if (h.vtg_output(0x6c)) {
            v_psize = builtin(spv::Output, tF(), spv::PointSize, "point_size");
            res.builtin_outputs |= NVSH_BUILTIN_POINT_SIZE;
        }
        for (unsigned addr = 0; addr < 0x70; addr += 4) {
            if (!h.vtg_output(addr) || addr == 0x6c) continue;
            if (addr == 0x5c && !opt.strict) continue; // dropped at the store (NOTE_DROPPED_OUTPUT)
            std::snprintf(m, sizeof m, "vertex output system value at 0x%x", addr);
            return header_fail(m);
        }
        return true;
    }
    // Fragment.
    v_fragcoord = builtin(spv::Input, tV4F(), spv::FragCoord, "fragcoord");
    res.builtin_inputs |= NVSH_BUILTIN_FRAG_COORD;
    for (unsigned addr = 0; addr < 0x70; addr += 4) {
        if (h.ps_input_mode(addr)) {
            std::snprintf(m, sizeof m, "fragment input system value at 0x%x", addr);
            return header_fail(m);
        }
    }
    for (unsigned g = 0; g < 32; g++) {
        unsigned modes = 0, mask = 0;
        for (unsigned k = 0; k < 4; k++) {
            unsigned md = h.ps_input_mode(0x80 + 16 * g + 4 * k);
            if (md) {
                modes |= 1u << md;
                mask |= 1u << k;
            }
        }
        if (!modes) continue;
        if (modes & (modes - 1)) return header_fail("fragment input " + std::to_string(g) + " with mixed interpolation");
        if (modes != (1u << 2) && opt.strict)
            return header_fail("fragment input " + std::to_string(g) + " flat or screen-linear (unverified)");
        uint32_t v = global(spv::Input, tV4F(), "in" + std::to_string(g));
        b.decorate(v, spv::Location, {g});
        unsigned interp = NVSH_INTERP_PERSPECTIVE;
        if (modes == (1u << 1)) { b.decorate(v, spv::Flat); interp = NVSH_INTERP_FLAT; }
        if (modes == (1u << 3)) { b.decorate(v, spv::NoPerspective); interp = NVSH_INTERP_LINEAR; }
        in_generic[g] = v;
        res.inputs.push_back({g, mask, interp});
    }
    // Colour, fixed-function texture coordinates (bytes 0x38..0x47): not used by the game.
    // Bytes 0x3a..0x3b: one bit per system value word from 0x2c0 (clip distances, then point sprite
    // S/T at 0x2e0/0x2e4 = byte 0x3b bits 0..1). The 8 programs that set byte 0x3b (always 0x03)
    // read a[0x2e0]/a[0x2e4] with IPA, which becomes PointCoord.
    for (unsigned i = 0x38; i < 0x48; i++)
        if (h.raw[i] & (i == 0x3b ? ~3u : ~0u)) return header_fail("fragment colour / fixed-function texture inputs");
    unsigned slots = 0;
    for (unsigned t = 0; t < 8; t++) {
        unsigned mk = h.ps_target_mask(t);
        if (!mk) continue;
        uint32_t v = global(spv::Output, tV4F(), "target" + std::to_string(t));
        b.decorate(v, spv::Location, {t});
        out_target[t] = v;
        res.outputs.push_back({t, mk, 0});
        slots++;
    }
    if (slots > 1 || (slots == 1 && !(out_target.count(0) && h.ps_target_mask(0) == 0xf))) {
        if (opt.strict) return header_fail("render targets other than RT0.rgba (register slots verified only from corpus patterns)");
    }
    unsigned omisc = h.raw[0x4c];
    if (omisc & ~2u) return header_fail("fragment sample-mask output or unknown header byte 0x4c");
    for (unsigned i = 0x4d; i < 0x80; i++)
        if (h.raw[i]) return header_fail("unknown fragment header bytes");
    if (omisc & 2) {
        if (opt.strict) return header_fail("depth output (register unverified)");
        v_depth = builtin(spv::Output, tF(), spv::FragDepth, "frag_depth");
        depth_reg = 4 * slots + 1;
        res.builtin_outputs |= NVSH_BUILTIN_FRAG_DEPTH;
        note(NVSH_NOTE_DEPTH_OUTPUT);
    }
    return true;
}

void Tr::emit_fs_outputs() {
    unsigned slot = 0;
    for (auto &[t, var] : out_target) {
        unsigned mk = prog.sph.ps_target_mask(t);
        for (unsigned k = 0; k < 4; k++)
            if (mk >> k & 1) b.op_void(spv::OpStore, {attr_ptr(var, k, spv::Output), Rf(4 * slot + k)});
        slot++;
    }
    if (v_depth) b.op_void(spv::OpStore, {v_depth, Rf(depth_reg)});
}

void Tr::ret_or_kill(bool kill) {
    if (kill) {
        b.op_void(spv::OpKill, {});
    } else {
        if (stage == Stage::Fragment) emit_fs_outputs();
        b.op_void(spv::OpReturn, {});
    }
    term = true;
}

// ---------------------------------------------------------------------------------------------
// Handlers. Each reads its fields through F() and emits SPIR-V for one instruction.

void Tr::h_mov(bool uni) {
    unsigned form = in->form();
    if (uni) {
        if (form == 6) {  // UMOV URd, URb (32..37), bit 91 (87 in the game, mostly URb = URZ)
            guess("UMOV from a uniform register");
            require(91, 1, 1, "UMOV without bit 91");
            setUR(unsigned(F(16, 6)), UR(unsigned(F(32, 6))));
            return;
        }
        if (form != 4) { unsup("UMOV form"); return; }
        guess("UMOV");
        setUR(unsigned(F(16, 6)), slot32(true));
        return;
    }
    if (form == 2 || form == 3 || form == 7) { unsup("MOV form"); return; }
    if (form != 5) guess("MOV form other than constant buffer");
    unsigned rd = unsigned(F(16, 8));
    uint32_t v = slot32();
    if (F(72, 4) != 0xf) unsup("MOV lane mask other than 0xf");
    setR(rd, v);
}

void Tr::h_fp3() {
    unsigned o = in->op(), form = in->form();
    const char *n = o == 0x020 ? "FMUL" : o == 0x021 ? "FADD" : "FFMA";
    bool ok_form = o == 0x020 ? (form == 1 || form == 4 || form == 5 || form == 6)
                 : o == 0x021 ? (form == 1 || form == 2 || form == 3 || form == 7)
                              : true;
    if (!ok_form) { unsup(std::string(n) + " form"); return; }
    bool verified_form = o == 0x020 ? (form == 1 || form == 5) : o == 0x021 ? (form == 2 || form == 3) : form == 5;
    if (!verified_form) guess(std::string(n) + " form not in a reference pair");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = fA(), r;
    if (o == 0x020 || o == 0x021) {
        if (o == 0x020 && Bt(72)) guess("FMUL negate Ra");
        uint32_t s = fS32();
        r = op(o == 0x020 ? spv::OpFMul : spv::OpFAdd, tF(), {a, s});
    } else {
        uint32_t bb, c;
        if (c_in_slot32()) { bb = fS64(); c = fS32(); }
        else { bb = fS32(); c = fS64(); }
        if (Bt(72)) guess("FFMA negate Ra");
        r = ext(tF(), spv::Fma, {a, bb, c});
    }
    if (Bt(77)) {
        guess("saturate (bit 77)");
        r = ext(tF(), spv::FClamp, {r, cf(0), cf(1)});
    }
    fp_round_bits(o == 0x020);
    if (!in->bit(80)) guess("bit 80 clear on an FP op");
    if (o == 0x020) {
        unsigned sc = unsigned(F(84, 3));
        if (sc != 4) {
            if (sc == 0) { unsup("FMUL bits 84..86 = 0"); return; }
            guess("FMUL scale 2^(bits 84..86 - 4)");
            r = op(spv::OpFMul, tF(), {r, cf(float(1 << 3) / float(1 << (7 - sc)))});
        }
    }
    setRf(rd, r);
}

void Tr::h_mufu() {
    unsigned form = in->form();
    if (form != 1 && form != 5 && form != 6) { unsup("MUFU form"); return; }
    if (form != 1) guess("MUFU with a constant / uniform operand");
    unsigned rd = unsigned(F(16, 8));
    require(24, 8, 0, "MUFU bits 24..31");
    uint32_t x = asF(slot32());
    bool neg = Bt(63), abs = Bt(62);
    if (neg || abs) guess("MUFU operand negate/abs");
    x = fmod(x, neg, abs);
    unsigned fn = unsigned(F(74, 4));
    if (F(72, 2)) unsup("MUFU bits 72..73");
    uint32_t r = 0;
    const float two_pi = 6.28318530717958647692f;
    switch (fn) {
    case 0: guess("MUFU.COS"); r = ext(tF(), spv::Cos, {op(spv::OpFMul, tF(), {x, cf(two_pi)})}); break;
    case 1: guess("MUFU.SIN"); r = ext(tF(), spv::Sin, {op(spv::OpFMul, tF(), {x, cf(two_pi)})}); break;
    case 2: guess("MUFU.EX2"); r = ext(tF(), spv::Exp2, {x}); break;
    case 3: guess("MUFU.LG2"); r = ext(tF(), spv::Log2, {x}); break;
    case 4: r = op(spv::OpFDiv, tF(), {cf(1.0f), x}); break;
    case 5: guess("MUFU.RSQ"); r = ext(tF(), spv::InverseSqrt, {x}); break;
    case 8: guess("MUFU.SQRT"); r = ext(tF(), spv::Sqrt, {x}); break;
    default: unsup("MUFU function " + std::to_string(fn)); return;
    }
    setRf(rd, r);
}

void Tr::h_fsetp(bool set_reg) {
    unsigned form = in->form();
    if (form != 1 && form != 4 && form != 5 && form != 6) { unsup("FSETP/FSET form"); return; }
    guess(set_reg ? "FSET" : "FSETP");
    unsigned rd = set_reg ? unsigned(F(16, 8)) : 0;
    uint32_t a = Rf(unsigned(F(24, 8)));
    a = fmod(a, Bt(72), Bt(73));
    uint32_t bb = asF(slot32());
    if (slot32_has_mods()) bb = fmod(bb, Bt(63), Bt(62));
    unsigned bo = unsigned(F(74, 2)), code = unsigned(F(76, 4));
    F(80, 1); // flush-to-zero: ignored
    uint32_t c = fcmp(code, a, bb);
    uint32_t pp = Pp();
    uint32_t r = bop(bo, c, pp);
    if (set_reg) {
        // Result is 1.0f / 0.0f (assumed .BF; see SHADER_ISA.md).
        setRf(rd, sel(tF(), r, cf(1.0f), cf(0.0f)));
        return;
    }
    unsigned pd = unsigned(F(81, 3)), pq = unsigned(F(84, 3));
    setP(pd, r);
    if (pq != PT) setP(pq, bop(bo, bnot(c), pp));
}

void Tr::h_isetp(bool uni) {
    unsigned form = in->form();
    if (uni ? (form != 1 && form != 4) : (form != 1 && form != 4 && form != 5 && form != 6)) { unsup("ISETP form"); return; }
    guess(uni ? "UISETP" : "ISETP");
    if (uni) require(91, 1, 1, "UISETP without bit 91");  // set on every uniform ALU op in the game
    uint32_t a = uni ? UR(unsigned(F(24, 6))) : R(unsigned(F(24, 8)));
    uint32_t bb = slot32(uni);
    if (Bt(72)) { unsup("ISETP.EX (64-bit compare)"); return; }
    bool sgn = Bt(73);
    unsigned bo = unsigned(F(74, 2)), code = unsigned(F(76, 3));
    if (F(68, 4) != 7) { unsup("ISETP second predicate input (bits 68..71) other than PT"); return; }
    uint32_t c = icmp(code, sgn, a, bb);
    uint32_t pp = Pp(uni);
    uint32_t r = bop(bo, c, pp);
    unsigned pd = unsigned(F(81, 3)), pq = unsigned(F(84, 3));
    setP(pd, r, uni);
    if (pq != PT) setP(pq, bop(bo, bnot(c), pp), uni);
}

void Tr::h_fsel() {
    unsigned form = in->form();
    if (form != 1 && form != 4 && form != 5 && form != 6) { unsup("FSEL form"); return; }
    guess("FSEL");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = fmod(Rf(unsigned(F(24, 8))), Bt(72), Bt(73));
    uint32_t bb = asF(slot32());
    if (slot32_has_mods()) bb = fmod(bb, Bt(63), Bt(62));
    setRf(rd, sel(tF(), Pp(), a, bb));
}

void Tr::h_sel(bool uni) {
    unsigned form = in->form();
    if (uni ? (form != 1 && form != 4) : (form != 1 && form != 4 && form != 5 && form != 6)) { unsup("SEL form"); return; }
    guess(uni ? "USEL" : "SEL");
    if (uni) require(91, 1, 1, "USEL without bit 91");  // set on every uniform ALU op in the game
    if (uni) {
        unsigned rd = unsigned(F(16, 6));
        uint32_t a = UR(unsigned(F(24, 6)));
        uint32_t bb = slot32(true);
        setUR(rd, sel(tU(), Pp(true), a, bb));
        return;
    }
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = R(unsigned(F(24, 8)));
    uint32_t bb = slot32();
    setR(rd, sel(tU(), Pp(), a, bb));
}

void Tr::h_fmnmx() {
    unsigned form = in->form();
    if (form != 1 && form != 4 && form != 5 && form != 6) { unsup("FMNMX form"); return; }
    guess("FMNMX");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = fmod(Rf(unsigned(F(24, 8))), Bt(72), Bt(73));
    uint32_t bb = asF(slot32());
    if (slot32_has_mods()) bb = fmod(bb, Bt(63), Bt(62));
    F(80, 1);
    uint32_t mn = ext(tF(), spv::NMin, {a, bb}), mx = ext(tF(), spv::NMax, {a, bb});
    setRf(rd, sel(tF(), Pp(), mn, mx));
}

void Tr::h_imnmx() {
    unsigned form = in->form();
    if (form != 1 && form != 4 && form != 5 && form != 6) { unsup("IMNMX form"); return; }
    guess("IMNMX");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = R(unsigned(F(24, 8)));
    uint32_t bb = slot32();
    bool sgn = Bt(73);
    uint32_t mn = ext(tU(), sgn ? spv::SMin : spv::UMin, {a, bb});
    uint32_t mx = ext(tU(), sgn ? spv::SMax : spv::UMax, {a, bb});
    setR(rd, sel(tU(), Pp(), mn, mx));
}

void Tr::h_lop3(bool uni) {
    unsigned form = in->form();
    if (uni ? (form != 1 && form != 4) : (form != 1 && form != 4 && form != 5 && form != 6)) { unsup("LOP3 form"); return; }
    guess(uni ? "ULOP3" : "LOP3");
    if (uni) require(91, 1, 1, "ULOP3 without bit 91");  // set on every ULOP3/UIADD3/USHF in the game (SHADER_ISA.md)
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    uint32_t a = uni ? UR(unsigned(F(24, 6))) : R(unsigned(F(24, 8)));
    uint32_t bb = slot32(uni);
    uint32_t c = uni ? UR(unsigned(F(64, 6))) : R(unsigned(F(64, 8)));
    uint32_t lut = uint32_t(F(72, 8));
    if (Bt(80)) { unsup("LOP3 bit 80"); return; }
    unsigned pd = unsigned(F(81, 3));
    require(87, 4, 0xf, "LOP3 predicate operand");
    uint32_t r = lut3(lut, a, bb, c);
    if (uni) setUR(rd, r); else setR(rd, r);
    if (pd != PT) setP(pd, op(spv::OpINotEqual, tB(), {r, cu(0)}), uni);
}

void Tr::h_iadd3(bool uni) {
    unsigned form = in->form();
    if (uni ? (form != 1 && form != 4) : (form != 1 && form != 4 && form != 5 && form != 6)) { unsup("IADD3 form"); return; }
    guess(uni ? "UIADD3" : "IADD3");
    if (uni) require(91, 1, 1, "UIADD3 without bit 91");
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    uint32_t a = uni ? UR(unsigned(F(24, 6))) : R(unsigned(F(24, 8)));
    uint32_t bb = slot32(uni);
    uint32_t c = uni ? UR(unsigned(F(64, 6))) : R(unsigned(F(64, 8)));
    if (Bt(72)) a = op(spv::OpSNegate, tU(), {a});
    if (form != 4 && form != 2 && Bt(63)) bb = op(spv::OpSNegate, tU(), {bb});
    if (Bt(75)) c = op(spv::OpSNegate, tU(), {c});
    // .X (bit 74): add the carry-in predicates at 87..90 and 77..80 (seen: the high half of 64-bit
    // address arithmetic, carry from the low half's carry-out at 81..83).
    bool x = Bt(74);
    uint32_t cin = 0;
    if (x) {
        guess("IADD3.X carry in");
        uint32_t p1 = Pp(uni);
        unsigned p2 = unsigned(F(77, 3));
        bool n2 = Bt(80);
        cin = sel(tU(), p1, cu(1), cu(0));
        if (p2 != PT || n2) cin = op(spv::OpIAdd, tU(), {cin, sel(tU(), P(p2, n2, uni), cu(1), cu(0))});
    } else {
        require(77, 4, 0xf, "IADD3 second carry-in");
        require(87, 4, 0xf, "IADD3 carry-in");
    }
    unsigned co = unsigned(F(81, 3));
    require(84, 3, 7, "IADD3 second carry-out predicate");
    uint32_t s1 = op(spv::OpIAdd, tU(), {a, bb});
    uint32_t s2 = op(spv::OpIAdd, tU(), {s1, c});
    uint32_t r = cin ? op(spv::OpIAdd, tU(), {s2, cin}) : s2;
    if (co != PT) {
        // Carry out of the unsigned 32-bit sum (negated operands are not combined with it here).
        guess("IADD3 carry-out predicate");
        if (Bt(72) || Bt(75) || (form != 4 && form != 2 && in->bit(63))) { unsup("IADD3 carry-out with negated operands"); return; }
        uint32_t c1 = op(spv::OpULessThan, tB(), {s1, a});
        uint32_t c2 = op(spv::OpULessThan, tB(), {s2, s1});
        uint32_t carry = op(spv::OpLogicalOr, tB(), {c1, c2});
        if (cin) carry = op(spv::OpLogicalOr, tB(), {carry, op(spv::OpULessThan, tB(), {r, s2})});
        setP(co, carry, uni);
    }
    if (uni) setUR(rd, r); else setR(rd, r);
}

void Tr::h_imad(bool uni) {
    unsigned form = in->form();
    if (uni && form != 1 && form != 4) { unsup("UIMAD form"); return; }
    guess(uni ? "UIMAD" : "IMAD");
    if (uni) require(91, 1, 1, "UIMAD without bit 91");  // set on every uniform ALU op in the game
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    uint32_t a = uni ? UR(unsigned(F(24, 6))) : R(unsigned(F(24, 8)));
    uint32_t s = slot32(uni);
    uint32_t r64 = uni ? UR(unsigned(F(64, 6))) : R(unsigned(F(64, 8)));
    uint32_t bb = c_in_slot32() ? r64 : s, c = c_in_slot32() ? s : r64;
    F(73, 1); // signedness: no effect on the low 32 bits
    // .X (bit 74): add the carry-in predicate at 87..90. In the game (149, all `IMAD.X Rd, RZ, RZ,
    // c[0][table + 4], Pn`) it is the high half of a 64-bit address after LEA/IADD3 carry-outs.
    bool x = Bt(74);
    if (Bt(75)) c = op(spv::OpSNegate, tU(), {c});
    if (form != 2 && form != 4 && Bt(63)) bb = op(spv::OpSNegate, tU(), {bb});
    require(81, 3, 7, "IMAD carry-out");
    uint32_t cin = 0;
    if (x) {
        guess("IMAD.X carry in");
        cin = sel(tU(), Pp(uni), cu(1), cu(0));
    } else {
        require(87, 4, 0xf, "IMAD carry-in");
    }
    uint32_t r = op(spv::OpIAdd, tU(), {op(spv::OpIMul, tU(), {a, bb}), c});
    if (cin) r = op(spv::OpIAdd, tU(), {r, cin});
    if (uni) setUR(rd, r); else setR(rd, r);
}

// LEA Rd, Pc, Ra, Rb, Rc, sh: Rd = (Ra << sh) + Rb; .HI (bit 80): Rd = Rb + high word of
// (Rc:Ra) << sh. Fields: negate Ra 72, .SX32 73 (the high word is Ra's sign instead of Rc: seen
// only with .HI and Rc = RZ, 222 in the game, e.g. `LEA.HI.SX32 R10, R4, R4, 25` = R4 + (R4 >>s 7)
// in the alpha-dither code), .X 74 (never set in the game), shift 75..79, carry-out Pc 81..83
// (157 in the game, all without .HI: the low half of a 64-bit address, table entry + index << sh,
// whose high half is IADD3.X / IMAD.X of the entry's high word with Pc).
// ULEA (op 0x091, 37 in the game): the same on uniform registers (URd 16..21, URa 24..29, URb
// 32..37 or an immediate, URc 64..69), bit 91 set, no carries; e.g. `ULEA UR4, UR4, 0x30, 4` makes
// the index of a dynamically indexed ULDC.
void Tr::h_lea(bool uni) {
    unsigned form = in->form();
    if (uni ? (form != 1 && form != 4) : (form != 1 && form != 4 && form != 5 && form != 6)) { unsup("LEA form"); return; }
    guess(uni ? "ULEA (op 0x091)" : "LEA");
    if (uni) require(91, 1, 1, "ULEA without bit 91");
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    uint32_t a = uni ? UR(unsigned(F(24, 6))) : R(unsigned(F(24, 8)));
    uint32_t bb = slot32(uni);
    const unsigned rz = uni ? URZ : RZ;
    bool negb = form == 1 && Bt(63), nega = Bt(72);
    if (negb) bb = op(spv::OpSNegate, tU(), {bb});
    if (nega) a = op(spv::OpSNegate, tU(), {a});
    bool sx = Bt(73);
    if (Bt(74)) { unsup("LEA.X (bit 74)"); return; }
    unsigned sh = unsigned(F(75, 5));
    bool hi = Bt(80);
    unsigned co = unsigned(F(81, 3));
    require(87, 4, 0xf, "LEA carry-in");
    uint32_t r;
    if (!hi) {
        if (F(64, uni ? 6 : 8) != rz) { unsup("LEA with a high register but no .HI"); return; }
        r = op(spv::OpShiftLeftLogical, tU(), {a, cu(sh)});  // .SX32 changes only the (unused) high half
    } else {
        unsigned rc = unsigned(F(64, uni ? 6 : 8));
        if (sx && rc != rz) { unsup("LEA.HI.SX32 with a high register"); return; }
        uint32_t c = sx ? op(spv::OpShiftRightArithmetic, tU(), {a, cu(31)}) : uni ? UR(rc) : R(rc);
        if (sx) guess("LEA.HI.SX32: high word = sign of Ra");
        uint32_t t64 = b.t_uint64();
        uint32_t v = op(spv::OpBitwiseOr, t64, {op(spv::OpShiftLeftLogical, t64, {op(spv::OpUConvert, t64, {c}), b.constant64(32)}),
                                                op(spv::OpUConvert, t64, {a})});
        v = op(spv::OpShiftRightLogical, t64, {v, b.constant64(32 - sh)});
        r = op(spv::OpUConvert, tU(), {v});
    }
    uint32_t sum = op(spv::OpIAdd, tU(), {r, bb});
    if (co != PT) {
        guess("LEA carry-out predicate");
        if (hi || nega || negb || sx) { unsup("LEA carry-out with .HI, .SX32 or a negated operand"); return; }
        setP(co, op(spv::OpULessThan, tB(), {sum, r}), uni);
    }
    if (uni) setUR(rd, sum); else setR(rd, sum);
}

void Tr::h_shf(bool uni) {
    unsigned form = in->form();
    if (uni ? (form != 1 && form != 4) : (form != 1 && form != 4 && form != 5 && form != 6)) { unsup("SHF form"); return; }
    guess(uni ? "USHF" : "SHF");
    if (uni) require(91, 1, 1, "USHF without bit 91");
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    uint32_t lo = uni ? UR(unsigned(F(24, 6))) : R(unsigned(F(24, 8)));
    uint32_t s = slot32(uni);
    uint32_t hiv = uni ? UR(unsigned(F(64, 6))) : R(unsigned(F(64, 8)));
    unsigned type = unsigned(F(73, 2)); // 2 = S32, 3 = U32 (0/1 = 64-bit types)
    bool wrap = Bt(75), right = Bt(76), hi = Bt(80);
    if (Bt(72)) { unsup("SHF bit 72"); return; }
    if (type < 2) { unsup("SHF with a 64-bit type"); return; }
    uint32_t t64 = b.t_uint64();
    uint32_t sh = wrap ? op(spv::OpBitwiseAnd, tU(), {s, cu(31)}) : ext(tU(), spv::UMin, {s, cu(32)});
    uint32_t sh64 = op(spv::OpUConvert, t64, {sh});
    uint32_t v = op(spv::OpBitwiseOr, t64, {op(spv::OpShiftLeftLogical, t64, {op(spv::OpUConvert, t64, {hiv}), b.constant64(32)}),
                                            op(spv::OpUConvert, t64, {lo})});
    uint32_t r;
    if (!right) {
        r = op(spv::OpShiftLeftLogical, t64, {v, sh64});
    } else if (type == 2) {
        uint32_t ti64 = b.type({64, 1}, spv::OpTypeInt);
        uint32_t sv = op(spv::OpBitcast, ti64, {v});
        r = op(spv::OpBitcast, t64, {op(spv::OpShiftRightArithmetic, ti64, {sv, sh64})});
    } else {
        r = op(spv::OpShiftRightLogical, t64, {v, sh64});
    }
    if (hi) r = op(spv::OpShiftRightLogical, t64, {r, b.constant64(32)});
    r = op(spv::OpUConvert, tU(), {r});
    if (uni) setUR(rd, r); else setR(rd, r);
}

// IABS Rd, src: forms 1 (register 32..39), 5 (constant, 51 in the game) and 6 (uniform register,
// bit 91; 28): the operand slot as for the other ALU ops.
void Tr::h_iabs() {
    unsigned form = in->form();
    if (form != 1 && form != 5 && form != 6) { unsup("IABS form"); return; }
    guess("IABS");
    unsigned rd = unsigned(F(16, 8));
    uint32_t v = slot32();
    setR(rd, ext(tU(), spv::SAbs, {v}));
}

void Tr::h_popc() {
    if (in->form() != 1) { unsup("POPC form"); return; }
    guess("POPC");
    unsigned rd = unsigned(F(16, 8));
    uint32_t v = slot32();
    if (Bt(63)) v = op(spv::OpNot, tU(), {v});
    setR(rd, op(spv::OpBitCount, tU(), {v}));
}

void Tr::h_flo() {
    if (in->form() != 1) { unsup("FLO form"); return; }
    guess("FLO");
    unsigned rd = unsigned(F(16, 8));
    uint32_t v = slot32();
    bool sgn = Bt(73);
    require(81, 3, 7, "FLO predicate output");
    setR(rd, ext(tU(), sgn ? spv::FindSMsb : spv::FindUMsb, {v}));
}

void Tr::h_prmt() {
    unsigned form = in->form();
    if (form != 1 && form != 4 && form != 5) { unsup("PRMT form"); return; }
    guess("PRMT");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = R(unsigned(F(24, 8)));
    uint32_t s = slot32();
    uint32_t c = R(unsigned(F(64, 8)));
    if (F(72, 3)) { unsup("PRMT mode"); return; }
    uint32_t t64 = b.t_uint64();
    uint32_t v = op(spv::OpBitwiseOr, t64, {op(spv::OpShiftLeftLogical, t64, {op(spv::OpUConvert, t64, {c}), b.constant64(32)}),
                                            op(spv::OpUConvert, t64, {a})});
    uint32_t r = cu(0);
    for (unsigned k = 0; k < 4; k++) {
        uint32_t nib = op(spv::OpBitwiseAnd, tU(), {op(spv::OpShiftRightLogical, tU(), {s, cu(4 * k)}), cu(0xf)});
        uint32_t idxb = op(spv::OpBitwiseAnd, tU(), {nib, cu(7)});
        uint32_t byte = op(spv::OpUConvert, tU(), {op(spv::OpShiftRightLogical, t64, {v, op(spv::OpUConvert, t64, {op(spv::OpIMul, tU(), {idxb, cu(8)})})})});
        byte = op(spv::OpBitwiseAnd, tU(), {byte, cu(0xff)});
        uint32_t sx = op(spv::OpINotEqual, tB(), {op(spv::OpBitwiseAnd, tU(), {nib, cu(8)}), cu(0)});
        uint32_t neg = op(spv::OpINotEqual, tB(), {op(spv::OpBitwiseAnd, tU(), {byte, cu(0x80)}), cu(0)});
        byte = sel(tU(), sx, sel(tU(), neg, cu(0xff), cu(0)), byte);
        r = op(spv::OpBitwiseOr, tU(), {r, op(spv::OpShiftLeftLogical, tU(), {byte, cu(8 * k)})});
    }
    setR(rd, r);
}

void Tr::h_sgxt() {
    unsigned form = in->form();
    if (form != 1 && form != 4) { unsup("SGXT form"); return; }
    guess("SGXT");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = R(unsigned(F(24, 8)));
    uint32_t w = ext(tU(), spv::UMin, {slot32(), cu(32)});
    bool u = Bt(73);
    setR(rd, op(u ? spv::OpBitFieldUExtract : spv::OpBitFieldSExtract, tU(), {a, cu(0), w}));
}

void Tr::h_i2fp() {
    unsigned form = in->form();
    if (form != 1 && form != 5 && form != 6) { unsup("I2FP form"); return; }
    guess("I2FP");
    unsigned rd = unsigned(F(16, 8));
    uint32_t v = slot32();
    bool sgn = Bt(74);
    require(76, 1, 1, "I2FP bit 76");
    if (F(78, 2)) note(NVSH_NOTE_IGNORED_BITS);
    require(85, 1, 1, "I2FP bit 85");
    setRf(rd, sgn ? op(spv::OpConvertSToF, tF(), {asI(v)}) : op(spv::OpConvertUToF, tF(), {v}));
}

// I2F (op 0x106; 909 in the game) converts an 8- or 16-bit part of the source: 32-bit integers
// go through I2FP (op 0x045). Integer size at 84..85 (0 8-bit, 1 16-bit; I2FP and F2I always
// have 2 there, bit 85), part select 60..61 (byte 0..3, or half 0..1), signed 74 (as I2FP; never
// set). From the game's code: four I2F of one loaded register with selects 0..3, each times 1/255
// (RGBA8 colours); `I2F Rx, R33.B0` times 0.618034 and (1 - i/128) (a 256-point Fibonacci
// sphere); size 1 select 1 after `LOP3 R & 0xff0000`. Form 6: a uniform register source.
void Tr::h_i2f() {
    unsigned form = in->form();
    if (form != 1 && form != 6) { unsup("I2F form"); return; }
    guess("I2F of an 8/16-bit part (size 84..85, select 60..61)");
    unsigned rd = unsigned(F(16, 8));
    uint32_t v = slot32();
    unsigned sel = unsigned(F(60, 2)), size = unsigned(F(84, 2));
    require(76, 1, 1, "I2F bit 76");
    if (Bt(74)) { unsup("signed I2F"); return; }
    if (size > 1 || (size == 1 && sel > 1)) { unsup("I2F size " + std::to_string(size) + " select " + std::to_string(sel)); return; }
    unsigned w = size ? 16 : 8;
    v = op(spv::OpBitFieldUExtract, tU(), {v, cu(sel * w), cu(w)});
    setRf(rd, op(spv::OpConvertUToF, tF(), {v}));
}

void Tr::h_f2i() {
    unsigned form = in->form();
    if (form != 1 && form != 5 && form != 6) { unsup("F2I form"); return; }
    guess("F2I");
    unsigned rd = unsigned(F(16, 8));
    uint32_t x = asF(slot32());
    if (slot32_has_mods()) x = fmod(x, Bt(63), Bt(62));
    bool sgn = Bt(72);
    unsigned t73 = unsigned(F(73, 3)), t76 = unsigned(F(76, 2));
    if (!(t73 == 0 && t76 == 3) && !(t73 == 4 && t76 == 2)) { unsup("F2I destination type"); return; }
    if (t73 == 4) guess("F2I bits 75/77 form read as a 32-bit destination");  // 4,256 in the game; the next register is not written (SHADER_ISA.md)
    unsigned rnd = unsigned(F(78, 2));
    F(80, 1);
    require(85, 1, 1, "F2I bit 85");
    static const uint32_t rfn[] = {spv::RoundEven, spv::Floor, spv::Ceil, spv::Trunc};
    x = ext(tF(), rfn[rnd], {x});
    // Saturating conversion, NaN -> 0.
    uint32_t nan = op(spv::OpIsNan, tB(), {x});
    uint32_t r;
    if (sgn) {
        uint32_t c = ext(tF(), spv::FClamp, {x, cf(-2147483648.0f), cf(2147483520.0f)});
        uint32_t big = op(spv::OpFOrdGreaterThanEqual, tB(), {x, cf(2147483648.0f)});
        r = op(spv::OpBitcast, tU(), {op(spv::OpConvertFToS, tI(), {c})});
        r = sel(tU(), big, cu(0x7fffffff), r);
    } else {
        uint32_t c = ext(tF(), spv::FClamp, {x, cf(0.0f), cf(4294967040.0f)});
        uint32_t big = op(spv::OpFOrdGreaterThanEqual, tB(), {x, cf(4294967296.0f)});
        r = op(spv::OpConvertFToU, tU(), {c});
        r = sel(tU(), big, cu(0xffffffffu), r);
    }
    setR(rd, sel(tU(), nan, cu(0), r));
}

void Tr::h_frnd() {
    unsigned form = in->form();
    if (form != 1 && form != 5 && form != 6) { unsup("FRND form"); return; }
    guess("FRND");
    unsigned rd = unsigned(F(16, 8));
    uint32_t x = asF(slot32());
    if (slot32_has_mods()) x = fmod(x, Bt(63), Bt(62));
    require(76, 1, 1, "FRND bit 76");
    unsigned rnd = unsigned(F(78, 2));
    F(80, 1);
    require(85, 1, 1, "FRND bit 85");
    static const uint32_t rfn[] = {spv::RoundEven, spv::Floor, spv::Ceil, spv::Trunc};
    setRf(rd, ext(tF(), rfn[rnd], {x}));
}

void Tr::h_cs2r() {
    if (in->form() != 4) { unsup("CS2R form"); return; }
    guess("CS2R");
    unsigned rd = unsigned(F(16, 8));
    if (F(72, 8) != 0xff) { unsup("CS2R from a system register other than SRZ"); return; }
    bool w64 = Bt(80);
    setR(rd, cu(0));
    if (w64) setR(rd + 1, cu(0));
}

// P2R (and UP2UR, op 0x083: the uniform form, base op | 0x80 like UMOV/UIADD3; uniform predicates
// into a uniform register, bit 91 set on all 37 in the game).
void Tr::h_p2r(bool uni) {
    if (in->form() != 4) { unsup("P2R form"); return; }
    guess(uni ? "UP2UR (op 0x083)" : "P2R");
    if (uni) require(91, 1, 1, "UP2UR without bit 91");
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    uint32_t a = uni ? UR(unsigned(F(24, 6))) : R(unsigned(F(24, 8)));
    uint32_t mask = uint32_t(F(32, 32));
    uint32_t packed = cu(0);
    for (unsigned p = 0; p < 7; p++)
        if (mask >> p & 1) packed = op(spv::OpBitwiseOr, tU(), {packed, sel(tU(), P(p, false, uni), cu(1u << p), cu(0))});
    uint32_t r = op(spv::OpBitwiseOr, tU(), {op(spv::OpBitwiseAnd, tU(), {a, cu(~mask)}), packed});
    if (uni) setUR(rd, r); else setR(rd, r);
}

void Tr::h_r2p() {
    if (in->form() != 4) { unsup("R2P form"); return; }
    guess("R2P");
    uint32_t a = R(unsigned(F(24, 8)));
    uint32_t mask = uint32_t(F(32, 32));
    unsigned byte = unsigned(F(76, 2));
    for (unsigned p = 0; p < 7; p++) {
        if (!(mask >> p & 1)) continue;
        uint32_t bit = op(spv::OpBitwiseAnd, tU(), {a, cu(1u << (8 * byte + p))});
        setP(p, op(spv::OpINotEqual, tB(), {bit, cu(0)}));
    }
}

void Tr::h_ldc(bool uni) {
    if (in->form() != 5) { unsup("LDC form"); return; }
    guess(uni ? "ULDC" : "LDC");
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    unsigned ra = uni ? URZ : unsigned(F(24, 8));
    unsigned bk = unsigned(F(54, 5));
    unsigned off = unsigned(F(38, 16));
    unsigned size = unsigned(F(73, 3));
    if (size <= 3 && !uni) {
        // Sub-word LDC (48 in the game): size 0 U8, 2 U16 (1 S8, 3 S16 by the LDG numbering, not
        // seen), at any byte offset: `LDC R15, c[3][R6]` then `LDC.U8 R11, c[3][R6]` reads a
        // 32-bit value and the byte at the same address.
        guess("LDC of 8/16 bits");
        unsigned w = size < 2 ? 8 : 16;
        if (w == 16 && (off & 1)) { unsup("unaligned 16-bit LDC"); return; }
        uint32_t byte = ra == RZ ? cu(off) : op(spv::OpIAdd, tU(), {R(ra), cu(off)});
        uint32_t word = ra == RZ ? cbuf(bk, off & ~3u) : cbuf_dyn(bk, byte);
        uint32_t sh = op(spv::OpShiftLeftLogical, tU(), {op(spv::OpBitwiseAnd, tU(), {byte, cu(3)}), cu(3)});
        uint32_t v = op((size & 1) ? spv::OpBitFieldSExtract : spv::OpBitFieldUExtract, tU(), {word, sh, cu(w)});
        setR(rd, v);
        return;
    }
    if (size != 4 && size != 5) { unsup("LDC size other than 32/64 bits"); return; }
    if (off & 3) { unsup("unaligned LDC offset"); return; }
    unsigned n = size == 5 ? 2 : 1;
    for (unsigned k = 0; k < n; k++) {
        uint32_t v;
        if (ra == RZ || uni) {
            v = cbuf(bk, off + 4 * k);
        } else {
            uint32_t byte = op(spv::OpIAdd, tU(), {R(ra), cu(off + 4 * k)});
            v = cbuf_dyn(bk, byte);
        }
        if (uni) setUR(rd + k, v); else setR(rd + k, v);
    }
}

void Tr::h_r2ur() {
    if (in->form() != 1) { unsup("R2UR form"); return; }
    guess("R2UR");
    unsigned rd = unsigned(F(16, 6));
    uint32_t v = R(unsigned(F(24, 8)));
    require(81, 3, 7, "R2UR predicate output");
    setUR(rd, v);
}

void Tr::h_ald_ast(bool load) {
    if (in->form() != 1) { unsup("ALD/AST form"); return; }
    if (stage != Stage::Vertex) { unsup("attribute load/store outside vertex shaders"); return; }
    unsigned rd = load ? unsigned(F(16, 8)) : 0;
    if (F(24, 8) != RZ) { unsup("indexed attribute access"); return; }
    unsigned src = 0;
    if (load) { if (F(32, 8) != RZ) { unsup("ALD vertex register"); return; } }
    else src = unsigned(F(32, 8));
    unsigned base = unsigned(F(40, 10));
    if (base & 3) { unsup("unaligned attribute address"); return; }
    if (!load && F(64, 8) != RZ) { unsup("AST vertex register"); return; }
    unsigned n = unsigned(F(74, 2)) + 1;
    char m[96];
    for (unsigned k = 0; k < n; k++) {
        unsigned addr = base + 4 * k, comp = addr % 16 / 4;
        if (load) {
            unsigned r = rd + k;
            if (r >= RZ) { unsup("ALD past R254"); return; }
            if (addr == 0x2fc || addr == 0x2f8) {
                uint32_t var = addr == 0x2fc ? v_vid : v_iid;
                if (!var) { unsup("ALD of vertex/instance index not in the header"); return; }
                guess("vertex/instance index (0x2fc/0x2f8)");
                setR(r, op(spv::OpBitcast, tU(), {op(spv::OpLoad, tI(), {var})}));
                continue;
            }
            auto it = addr >= 0x80 && addr < 0x280 ? in_generic.find((addr - 0x80) / 16) : in_generic.end();
            if (it == in_generic.end() || !prog.sph.vtg_input(addr)) {
                std::snprintf(m, sizeof m, "ALD from attribute 0x%x not in the header", addr);
                unsup(m);
                return;
            }
            setRf(r, op(spv::OpLoad, tF(), {attr_ptr(it->second, comp, spv::Input)}));
        } else {
            unsigned r = src == RZ ? RZ : src + k;
            if (addr == 0x5c && !opt.strict) {
                guess("store to 0x5c dropped");
                note(NVSH_NOTE_DROPPED_OUTPUT);
                continue;
            }
            if (addr == 0x6c && v_psize) {
                guess("point size (0x6c)");
                b.op_void(spv::OpStore, {v_psize, Rf(r)});
                continue;
            }
            uint32_t var = 0;
            if (addr >= 0x70 && addr < 0x80) var = v_pos;
            else if (addr >= 0x80 && addr < 0x280) {
                auto it = out_generic.find((addr - 0x80) / 16);
                if (it != out_generic.end()) var = it->second;
            }
            if (!var || !prog.sph.vtg_output(addr)) {
                std::snprintf(m, sizeof m, "AST to attribute 0x%x not in the header", addr);
                unsup(m);
                return;
            }
            b.op_void(spv::OpStore, {attr_ptr(var, comp, spv::Output), Rf(r)});
        }
    }
}

void Tr::h_ipa() {
    if (in->form() != 1) { unsup("IPA form"); return; }
    if (stage != Stage::Fragment) { unsup("IPA outside fragment shaders"); return; }
    unsigned rd = unsigned(F(16, 8));
    if (F(24, 8) != 0) { unsup("indexed IPA"); return; }
    unsigned mul = unsigned(F(32, 8));
    unsigned addr = unsigned(F(64, 8)) * 4;
    if (Bt(76)) { guess("IPA bit 76"); note(NVSH_NOTE_IGNORED_BITS); }
    if (Bt(78)) { guess("IPA bit 78 (centroid/sample?)"); note(NVSH_NOTE_IGNORED_BITS); }
    require(81, 3, 7, "IPA bits 81..83");
    uint32_t fcw = op(spv::OpLoad, tF(), {attr_ptr(v_fragcoord, 3, spv::Input)});
    uint32_t v;
    if (addr >= 0x70 && addr < 0x80) {
        if (addr != 0x7c) guess("fragment position x/y/z (0x70..0x78)");
        v = addr == 0x7c ? fcw : op(spv::OpLoad, tF(), {attr_ptr(v_fragcoord, (addr - 0x70) / 4, spv::Input)});
    } else if (addr == 0x3fc) {
        guess("front facing (0x3fc)");
        if (!v_front) {
            v_front = builtin(spv::Input, tB(), spv::FrontFacing, "front_facing");
            res.builtin_inputs |= NVSH_BUILTIN_FRONT_FACING;
        }
        setR(rd, sel(tU(), op(spv::OpLoad, tB(), {v_front}), cu(0xffffffffu), cu(0)));
        return;
    } else if (addr == 0x2e0 || addr == 0x2e4) {
        guess("point coordinate (0x2e0/0x2e4)");
        if (!v_pointcoord) {
            v_pointcoord = builtin(spv::Input, b.t_vec(tF(), 2), spv::PointCoord, "point_coord");
            res.builtin_inputs |= NVSH_BUILTIN_POINT_COORD;
        }
        v = op(spv::OpLoad, tF(), {attr_ptr(v_pointcoord, (addr - 0x2e0) / 4, spv::Input)});
    } else {
        auto it = addr >= 0x80 && addr < 0x280 ? in_generic.find((addr - 0x80) / 16) : in_generic.end();
        unsigned mode = prog.sph.ps_input_mode(addr);
        if (it == in_generic.end() || !mode) {
            char m[80];
            std::snprintf(m, sizeof m, "IPA from attribute 0x%x not in the header", addr);
            unsup(m);
            return;
        }
        v = op(spv::OpLoad, tF(), {attr_ptr(it->second, addr % 16 / 4, spv::Input)});
        // Plain IPA of a perspective attribute yields attribute * (1/w) (verified, R1).
        if (mode == 2) v = op(spv::OpFMul, tF(), {v, fcw});
    }
    if (mul != RZ) {
        guess("IPA with a multiplier register");
        v = op(spv::OpFMul, tF(), {v, Rf(mul)});
    }
    setRf(rd, v);
}


// Texture sources: one combined image sampler per (handle location, dimension, flags).
uint32_t Tr::texture_var(unsigned bank, unsigned offset, unsigned dim, unsigned flags, uint32_t &si_type) {
    for (auto &t : textures)
        if (t.bank == bank && t.offset == offset && t.dim == dim && t.flags == flags) {
            si_type = t.type;
            return t.var;
        }
    static const uint32_t spv_dim[] = {0, 0, 1, 2, 3}; // NVSH_TEX_1D.. -> SPIR-V Dim 1D, 2D, 3D, Cube
    bool arr = flags & NVSH_TEXF_ARRAY, shadow = flags & NVSH_TEXF_SHADOW;
    if (dim == NVSH_TEX_1D) b.capability(43);                 // Sampled1D
    if (dim == NVSH_TEX_CUBE && arr) b.capability(45);        // SampledCubeArray
    uint32_t img = b.type({tF(), spv_dim[dim], shadow ? 1u : 0u, arr ? 1u : 0u, 0, 1, 0}, spv::OpTypeImage);
    si_type = b.type({img}, spv::OpTypeSampledImage);
    unsigned binding = opt.texture_binding_base + unsigned(textures.size());
    uint32_t v = global(spv::UniformConstant, si_type, "tex" + std::to_string(textures.size()));
    b.decorate(v, spv::DescriptorSet, {0});
    b.decorate(v, spv::Binding, {binding});
    textures.push_back({bank, offset, dim, flags, v, si_type, img});
    TextureUse u;
    u.binding = binding;
    u.handle_bank = bank;
    u.handle_offset = offset;
    u.dim = dim;
    u.flags = flags;
    res.textures.push_back(u);
    return v;
}

// TEX: Rd/Rc destination pairs, Ra/Rb coordinate pairs, bindless handle from a constant bank
// (SHADER_ISA.md, "Texture sampling").
// TEX family (form 5): TEX 0xb60 (sample), TLD4 0xb63 (gather: the 4 texels' component at bits
// 87..88), TLD 0xb66 (fetch: integer coordinates, LOD mode 1 = level 0, 3 = level from a register),
// TMML 0xb69 (LOD query: 8.8 fixed-point results, read as `I2FP; FMUL 1/256` in the game's code).
// Shared layout: Rd 16..23, Ra 24..31, Rb 32..39, handle bank 54..58 offset 40..53 (x4), bit 60
// split packing, dimension 61..62, array 63, Rc 64..71, mask 72..75, depth compare 78 (TEX/TLD4).
void Tr::h_tex(unsigned kind) {
    static const char *nm[] = {"TEX", "TLD4", "TLD", "TMML"};
    const char *name = nm[kind];
    if (in->form() != 5) { unsup(std::string(name) + " form"); return; }
    guess(std::string(name) + " field layout");
    unsigned rd = unsigned(F(16, 8)), ra = unsigned(F(24, 8)), rb = unsigned(F(32, 8));
    unsigned hbank = unsigned(F(54, 5)), hoff = unsigned(F(40, 14)) * 4;
    bool std_pack = Bt(60);
    unsigned dimf = unsigned(F(61, 2));
    bool arr = Bt(63);
    unsigned rc = unsigned(F(64, 8));
    unsigned mask = unsigned(F(72, 4));
    // Bit 76 (TEX, 703 in the game): a texel offset, one more value in the list after the
    // coordinates and LOD, packed 4 bits signed per component (x 0..3, y 4..7, z 8..11): the game
    // loads it with `MOV Rb, 0x1 / 0x10 / 0xf0 / 0xf` before a cross of four samples. Bit 77
    // (TLD4 only, 6 in the game): four per-texel offsets in a register pair; not translated.
    bool aoffi = Bt(76);
    if (Bt(77)) { unsup(std::string(name) + " per-texel offsets (bit 77)"); return; }
    if (aoffi && kind != 0) { unsup(std::string(name) + " texel offset (bit 76)"); return; }
    bool dc = Bt(78);
    if (aoffi && dc) { unsup("TEX texel offset with depth compare (value order unknown)"); return; }
    if (Bt(79)) { unsup(std::string(name) + " bit 79"); return; }
    if (kind == 3) require(80, 12, 0, "TMML bits 80..91");
    else {
        require(81, 3, 7, "TEX predicate output");
        require(84, 1, 1, "TEX bit 84");
    }
    unsigned lod = 0, comp = 0;
    if (kind == 0 || kind == 2) lod = unsigned(F(87, 3));
    if (kind == 1) { comp = unsigned(F(87, 2)); if (F(89, 1)) { unsup("TLD4 bit 89"); return; } }
    if (kind != 3) F(90, 1); // derivative / dependency hint: no effect on the result (unverified)
    if ((kind == 2 || kind == 3) && dc) { unsup(std::string(name) + " depth compare"); return; }
    if (!std_pack) guess(std::string(name) + " wide packing (bit 60 clear)");
    if (kind == 0 && lod > 3) { unsup("TEX LOD mode " + std::to_string(lod)); return; }
    if (kind == 2 && lod != 1 && lod != 3) { unsup("TLD LOD mode " + std::to_string(lod)); return; }
    if (((kind == 0 && (lod == 0 || lod == 2)) || kind == 1 || kind == 3) && stage != Stage::Fragment && kind != 1) {
        unsup(std::string("implicit-LOD ") + name + " outside fragment shaders");
        return;
    }
    static const unsigned dims[] = {NVSH_TEX_1D, NVSH_TEX_2D, NVSH_TEX_3D, NVSH_TEX_CUBE};
    unsigned dim = dims[dimf];
    if (kind == 2 && dim == NVSH_TEX_CUBE) { unsup("TLD on a cube map"); return; }
    if (kind == 1 && (dim == NVSH_TEX_1D || dim == NVSH_TEX_3D)) { unsup("TLD4 dimension"); return; }
    unsigned ncoord = dim == NVSH_TEX_1D ? 1 : dim == NVSH_TEX_2D ? 2 : 3;
    // The value list (layer, coordinates, LOD/bias, depth reference) is split between two register
    // ranges. Bit 60 set: the first ceil(n/2) values in Ra, Ra+1 and the rest in Rb, Rb+1 (from the
    // game's code: 2D x in Ra and y in Rb, 23,797 such TEX with Rb != Ra+1; 2D array layer in Ra, x
    // in Ra+1, y in Rb; 3D x, y in Ra, Ra+1 and z in Rb). Bit 60 clear: the coordinates fill
    // Ra.. and the extras follow in Rb, Rb+1 (cube-array samples; TMML 2D: x, y in Ra, Ra+1).
    unsigned ncoordregs = (arr ? 1 : 0) + ncoord;
    bool has_lod = (kind == 0 && lod >= 2) || (kind == 2 && lod == 3);
    if (aoffi && dim == NVSH_TEX_CUBE) { unsup("TEX texel offset on a cube map"); return; }
    unsigned slot = 0, total = ncoordregs + (has_lod ? 1 : 0) + (aoffi ? 1 : 0) + (dc ? 1 : 0);
    unsigned regs[6];
    unsigned nregs = 0;
    unsigned nra = std_pack ? (total + 1) / 2 : ncoordregs;
    if (nra > total) nra = total;
    if (nra > 4) { unsup(std::string(name) + " coordinate packing"); return; }
    for (unsigned k = 0; k < nra; k++) regs[nregs++] = ra == RZ ? RZ : ra + k;
    for (unsigned k = 0; nregs < total && k < 2; k++) regs[nregs++] = rb == RZ ? RZ : rb + k;
    if (total > nregs || total > 6) { unsup(std::string(name) + " coordinate packing"); return; }
    auto next = [&]() { return regs[slot++]; };
    unsigned flags = (arr ? NVSH_TEXF_ARRAY : 0) | (dc ? NVSH_TEXF_SHADOW : 0) | (kind == 2 ? NVSH_TEXF_FETCH : 0);
    uint32_t si_type = 0;
    uint32_t var = texture_var(hbank, hoff, dim, flags, si_type);
    uint32_t si = op(spv::OpLoad, si_type, {var});
    uint32_t result = 0;
    unsigned nres = 4;
    if (kind == 2) {
        // Integer coordinates (layer last in SPIR-V), level 0 or from the list.
        uint32_t layer = arr ? R(next()) : 0;
        std::vector<uint32_t> cs;
        for (unsigned k = 0; k < ncoord; k++) cs.push_back(asI(R(next())));
        if (arr) cs.push_back(asI(layer));
        uint32_t coord = cs.size() == 1 ? cs[0] : op(spv::OpCompositeConstruct, b.t_vec(tI(), unsigned(cs.size())), cs);
        uint32_t lv = lod == 3 ? asI(R(next())) : b.c_int(0);
        uint32_t img_t = 0;
        for (auto &t : textures) if (t.var == var) img_t = t.img_type;
        uint32_t img = op(spv::OpImage, img_t, {si});
        result = op(spv::OpImageFetch, tV4F(), {img, coord, 2, lv});
    } else {
        uint32_t layer = 0;
        if (arr) layer = op(spv::OpConvertSToF, tF(), {asI(R(next()))});
        std::vector<uint32_t> cs;
        for (unsigned k = 0; k < ncoord; k++) cs.push_back(Rf(next()));
        if (arr) cs.push_back(layer);
        uint32_t lodv = has_lod ? Rf(next()) : 0;
        uint32_t offv = 0;  // ConstOffset: SPIR-V sampling needs the offset as a constant
        if (aoffi) {
            guess("TEX texel offset (bit 76)");
            unsigned ro = next();
            int64_t packed = ro == RZ ? 0 : reg_fact(RF_CONST, ro);
            if (packed < 0) { unsup("TEX texel offset not a constant"); return; }
            std::vector<uint32_t> oc;
            for (unsigned k = 0; k < ncoord; k++) oc.push_back(b.c_int(int32_t(uint32_t(packed >> (4 * k)) << 28) >> 28));
            if (ncoord == 1) offv = oc[0];
            else {
                offv = b.id();
                std::vector<uint32_t> args = {b.t_vec(tI(), ncoord), offv};
                args.insert(args.end(), oc.begin(), oc.end());
                Builder::emit(b.types, 44, args);  // OpConstantComposite
            }
        }
        uint32_t dref = dc ? Rf(next()) : 0;
        uint32_t coord = cs.size() == 1 ? cs[0] : op(spv::OpCompositeConstruct, b.t_vec(tF(), unsigned(cs.size())), cs);
        if (kind == 3) {
            b.capability(spv::CapImageQuery);
            std::vector<uint32_t> qc(cs.begin(), cs.begin() + ncoord);  // no layer for the LOD query
            uint32_t qcoord = qc.size() == 1 ? qc[0] : op(spv::OpCompositeConstruct, b.t_vec(tF(), unsigned(qc.size())), qc);
            uint32_t q = op(spv::OpImageQueryLod, b.t_vec(tF(), 2), {si, qcoord});
            // Component 0: the level accessed, 1: the computed LOD; as 8.8 fixed point.
            unsigned out = 0;
            for (unsigned k = 0; k < 2; k++) {
                if (!(mask >> k & 1)) continue;
                uint32_t v = op(spv::OpCompositeExtract, tF(), {q, k});
                uint32_t fx = op(spv::OpBitcast, tU(), {op(spv::OpConvertFToS, tI(), {op(spv::OpFMul, tF(), {v, cf(256.0f)})})});
                unsigned dst[2] = {rd, rd == RZ ? RZ : rd + 1};
                setR(dst[out++], fx);
            }
            if (mask & 0xc) unsup("TMML mask bits 2..3");
            return;
        }
        uint32_t rtype = dc && kind == 0 ? tF() : tV4F();
        if (kind == 1) {
            result = dc ? op(spv::OpImageDrefGather, tV4F(), {si, coord, dref}) : op(spv::OpImageGather, tV4F(), {si, coord, b.c_int(int(comp))});
        } else if (dc) {
            if (lod == 0) result = op(spv::OpImageSampleDrefImplicitLod, rtype, {si, coord, dref});
            else if (lod == 2) result = op(spv::OpImageSampleDrefImplicitLod, rtype, {si, coord, dref, 1, lodv});
            else result = op(spv::OpImageSampleDrefExplicitLod, rtype, {si, coord, dref, 2, lod == 1 ? cf(0) : lodv});
            nres = 1;
        } else if (offv) {
            if (lod == 0) result = op(spv::OpImageSampleImplicitLod, rtype, {si, coord, 8, offv});
            else if (lod == 2) result = op(spv::OpImageSampleImplicitLod, rtype, {si, coord, 1 | 8, lodv, offv});
            else result = op(spv::OpImageSampleExplicitLod, rtype, {si, coord, 2 | 8, lod == 1 ? cf(0) : lodv, offv});
        } else {
            if (lod == 0) result = op(spv::OpImageSampleImplicitLod, rtype, {si, coord});
            else if (lod == 2) result = op(spv::OpImageSampleImplicitLod, rtype, {si, coord, 1, lodv});
            else result = op(spv::OpImageSampleExplicitLod, rtype, {si, coord, 2, lod == 1 ? cf(0) : lodv});
        }
    }
    // Enabled components go to Rd, Rd+1, Rc, Rc+1 in order.
    unsigned dst[4] = {rd, rd == RZ ? RZ : rd + 1, rc, rc == RZ ? RZ : rc + 1};
    unsigned out = 0;
    for (unsigned k = 0; k < 4; k++) {
        if (!(mask >> k & 1)) continue;
        uint32_t v = nres == 1 ? (k == 0 ? result : cf(0)) : op(spv::OpCompositeExtract, tF(), {result, k});
        setRf(dst[out++], v);
    }
}

// TXQ Rd, Ra (level), handle, query (bits 32..39; 0 = size): width, height, depth / layers, level
// count to the enabled components (mask 72..75) in Rd, Rd+1, Rc, Rc+1. The instruction does not
// name the texture's dimension: the size is queried through a 2D view (from the game's code: the
// results become texel sizes of 2D textures).
void Tr::h_txq() {
    if (in->form() != 5) { unsup("TXQ form"); return; }
    guess("TXQ field layout");
    unsigned rd = unsigned(F(16, 8)), ra = unsigned(F(24, 8)), q = unsigned(F(32, 8));
    unsigned hbank = unsigned(F(54, 5)), hoff = unsigned(F(40, 14)) * 4;
    unsigned rc = unsigned(F(64, 8)), mask = unsigned(F(72, 4));
    if (q != 0) { unsup("TXQ query " + std::to_string(q)); return; }
    b.capability(spv::CapImageQuery);
    uint32_t si_type = 0;
    uint32_t var = texture_var(hbank, hoff, NVSH_TEX_2D, 0, si_type);
    uint32_t img_t = 0;
    for (auto &t : textures) if (t.var == var) img_t = t.img_type;
    uint32_t img = op(spv::OpImage, img_t, {op(spv::OpLoad, si_type, {var})});
    uint32_t sz = op(spv::OpImageQuerySizeLod, b.t_vec(tI(), 2), {img, asI(R(ra))});
    unsigned dst[4] = {rd, rd == RZ ? RZ : rd + 1, rc, rc == RZ ? RZ : rc + 1};
    unsigned out = 0;
    for (unsigned k = 0; k < 4; k++) {
        if (!(mask >> k & 1)) continue;
        uint32_t v = k < 2 ? op(spv::OpBitcast, tU(), {op(spv::OpCompositeExtract, tI(), {sz, k})})
                   : k == 2 ? cu(1) : op(spv::OpBitcast, tU(), {op(spv::OpImageQueryLevels, tI(), {img})});
        setR(dst[out++], v);
    }
}

// ---------------------------------------------------------------------------------------------
// Dispatch and control flow.

// Storage-buffer bases (D-038, D-040): which uniform registers hold the address of storage-buffer
// slot i plus a constant, at each block's start. A forward dataflow over the blocks: ULDC.64 from
// the bank-0 table makes a base, UIADD3 URd, URa, imm (the low half of a 64-bit add of a constant)
// moves it, any other write to the register (or a disagreement where paths meet) ends it.
static bool writes_ur(const Insn &x, unsigned &rd) {
    unsigned o = x.op();
    rd = unsigned(x.bits(16, 6));
    if (o == 0x147 || o == 0x149 || o == 0x144 || o == 0x150) return false;
    return (o >= 0x080 && o < 0x0c0) || o == 0x1c2 || o == 0x1c3;  // uniform datapath, R2UR, S2UR
}
void Tr::base_step(const Insn &x, Base *st) const {
    unsigned rd;
    if (!writes_ur(x, rd) || rd >= 63) return;
    unsigned o = x.op();
    if (o == 0x0b9) {
        int slot = table_slot(unsigned(x.bits(54, 5)), unsigned(x.bits(38, 16)), unsigned(x.bits(73, 3)));
        st[rd] = slot >= 0 ? Base{slot, 0} : Base{-1, 0};
        if (x.bits(73, 3) == 5 && rd + 1 < 63) st[rd + 1] = Base{-1, 0};
        return;
    }
    if (o == 0x090 && x.form() == 4 && x.bits(64, 6) == URZ && !x.bit(72) && !x.bit(74) && !x.bit(75)) {
        Base src = st[unsigned(x.bits(24, 6)) < 63 ? unsigned(x.bits(24, 6)) : 0];
        if (unsigned(x.bits(24, 6)) >= 63 || src.slot < 0) st[rd] = Base{-1, 0};
        else st[rd] = Base{src.slot, src.off + int64_t(int32_t(uint32_t(x.bits(32, 32))))};
        return;
    }
    if (o == 0x082 && x.form() == 6 && x.bits(32, 6) < 63) {  // UMOV URd, URb: a copy
        st[rd] = st[unsigned(x.bits(32, 6))];
        return;
    }
    st[rd] = Base{-1, 0};
    if (o == 0x0b9 && x.bits(73, 3) == 5 && rd + 1 < 63) st[rd + 1] = Base{-1, 0};
}

void Tr::scan_ssbo_bases() {
    size_t n = prog.code.size();
    std::vector<size_t> starts;
    for (size_t i = 0; i < n; i++)
        if (block_of.empty() ? i == 0 : block_of[i] >= 0) starts.push_back(i);
    size_t nb = starts.size();
    base_in.assign(nb, std::vector<Base>(63));
    auto block_index = [&](size_t insn) { return size_t(block_of.empty() ? 0 : block_of[insn]); };
    for (auto &x : base_in[0]) x = Base{-1, 0};  // program start: no register holds a base
    std::vector<bool> queued(nb, true);
    std::vector<size_t> work;
    for (size_t k = nb; k-- > 0;) work.push_back(k);
    while (!work.empty()) {
        size_t k = work.back();
        work.pop_back();
        queued[k] = false;
        std::vector<Base> st = base_in[k];
        size_t end = k + 1 < nb ? starts[k + 1] : n;
        std::vector<size_t> succ;
        bool falls = true;
        for (size_t i = starts[k]; i < end; i++) {
            const Insn &x = prog.code[i];
            base_step(x, st.data());
            unsigned o = x.op();
            bool always = x.pred() == PT && !x.pred_neg();
            if (o == 0x147 || o == 0x144) {
                int64_t off = int64_t(x.bits(32, 50) << 14) >> 14;
                int64_t t = int64_t(i) + 1 + off / 16;
                if (t >= 0 && t < int64_t(n) && (block_of.empty() || block_of[size_t(t)] >= 0)) succ.push_back(block_index(size_t(t)));
                if (always && o == 0x147) falls = false;
            } else if (o == 0x149 || o == 0x150) {  // dynamic target: any block
                for (size_t j = 0; j < nb; j++) succ.push_back(j);
                if (always) falls = false;
            } else if ((o == 0x14d || o == 0x15b) && always) {
                falls = false;
            }
        }
        if (falls && k + 1 < nb) succ.push_back(k + 1);
        for (size_t j : succ) {
            bool changed = false;
            for (unsigned r = 0; r < 63; r++) {
                Base &d = base_in[j][r];
                const Base &v = st[r];
                if (v.slot == -2 || d.slot == -1) continue;
                if (d.slot == -2) { d = v; changed = true; }
                else if (d.slot != v.slot || d.off != v.off) { d = Base{-1, 0}; changed = true; }
            }
            if (changed && !queued[j]) { queued[j] = true; work.push_back(j); }
        }
    }
    block_start = starts;
}

uint32_t Tr::ssbo(unsigned slot) {
    if (ssbo_var[slot]) return ssbo_var[slot];
    uint32_t rt = b.id(), st = b.id(), ptr = b.id(), var = b.id();
    Builder::emit(b.types, spv::OpTypeRuntimeArray, {rt, tU()});
    b.decorate(rt, spv::ArrayStride, {4});
    Builder::emit(b.types, spv::OpTypeStruct, {st, rt});
    b.decorate(st, spv::Block);
    b.member_decorate(st, 0, spv::Offset, {0});
    ssbo_struct[slot] = st;  // NonWritable added at the end unless the program stores to it
    Builder::emit(b.types, spv::OpTypePointer, {ptr, spv::StorageBuffer, st});
    Builder::emit(b.vars, spv::OpVariable, {ptr, var, spv::StorageBuffer});
    b.decorate(var, spv::DescriptorSet, {0});
    b.decorate(var, spv::Binding, {96 + slot});
    if (opt.debug_names) b.name(var, "ssbo" + std::to_string(slot));
    if (opt.spirv_version >= 0x00010400) iface.push_back(var);
    res.ssbo_mask |= 1u << slot;
    return ssbo_var[slot] = var;
}

// The buffer tables in driver bank 0 (64-bit address + size per entry, 16 bytes apart).
// Graphics stages: storage-buffer slot i at 0x510 + 16 i (D-038) -> slot i; uniform buffer i at
// 0x100 + 16 i (read with LDG beyond what the constant bank shows) -> slot 16 + i (D-040).
// Compute: entry i at 0x10 + 16 i, the uniform buffers first and the storage buffers after them;
// the runtime maps entries to bindings from the counts in the NVN control section (D-040).
// The storage buffer for slot s is at binding 96 + s.
int Tr::table_slot(unsigned bk, unsigned off, unsigned size) const {
    if (bk != 0 || size != 5) return -1;
    if (stage == Stage::Compute) return off >= 0x10 && off < 0x10 + 16 * 32 && (off - 0x10) % 16 == 0 ? int((off - 0x10) / 16) : -1;
    if (off >= 0x510 && off < 0x510 + 16 * 16 && (off - 0x510) % 16 == 0) return int((off - 0x510) / 16);
    if (off >= 0x100 && off < 0x100 + 16 * 16 && (off - 0x100) % 16 == 0) return 16 + int((off - 0x100) / 16);
    return -1;
}

// The storage-buffer slot whose address (plus a constant `add`) uniform register `ub` holds at
// the current instruction; -1 if none.
int Tr::ssbo_slot_of(unsigned ub, int64_t &add) {
    add = 0;
    if (ub >= 63 || base_in.empty()) return -1;
    size_t at = size_t(in - prog.code.data());
    size_t k = size_t(std::upper_bound(block_start.begin(), block_start.end(), at) - block_start.begin()) - 1;
    std::vector<Base> st = base_in[k];
    for (size_t i = block_start[k]; i < at; i++) base_step(prog.code[i], st.data());
    if (st[ub].slot < 0) return -1;
    add = st[ub].off;
    return st[ub].slot;
}

uint32_t Tr::ssbo_word_ptr(unsigned slot, uint32_t word) {
    return op(spv::OpAccessChain, b.t_ptr(spv::StorageBuffer, tU()), {ssbo(slot), b.c_int(0), word});
}

// Register facts: a forward dataflow over the blocks (like scan_ssbo_bases) giving, per general
// register at each instruction, one int64 fact: -2 no information yet, -1 none, else a value.
// Two kinds:
// - RF_BASE, register-pair addresses. The game forms them as `LEA Rlo, P, Ridx, c[0][E], sh` (or
//   IADD3 / IMAD with c[0][E] as the addend) then IADD3.X / IMAD.X Rhi = c[0][E + 4] + P, where E
//   is a bank-0 buffer-table entry (table_slot), then LDG / STG / RED [Rlo.64 + imm]. The fact is E
//   for Rlo: made by an add of c[0][E], kept by adding unrelated values (IADD3, LEA's and IMAD's
//   addends) and by moves; any other write ends it. The byte offset into the buffer is then
//   Rlo - c[0][E] (32-bit arithmetic: right whatever address the table holds, below 4 GiB).
// - RF_CONST, registers holding a constant (MOV Rd, imm and moves of it): texture offsets.
void Tr::rfact_step(int kind, const Insn &x, int64_t *st) const {
    unsigned o = x.op();
    if (x.pred() == PT && x.pred_neg()) return;  // never executes
    switch (o) {  // no general-register result
    case 0x00b: case 0x00c: case 0x01c: case 0x004: case 0x186: case 0x188: case 0x19b: case 0x18e: case 0x122:
    case 0x118: case 0x11d: case 0x192: case 0x11a: case 0x1ab: case 0x15b: case 0x14d: case 0x147: case 0x149:
    case 0x144: case 0x150: case 0x145: case 0x141: case 0x1c2: case 0x148: case 0x187: case 0x142:
        return;
    }
    if ((o >= 0x080 && o < 0x0c0) || o == 0x1c3) return;  // uniform datapath, S2UR: uniform registers
    unsigned rd = unsigned(x.bits(16, 8));
    unsigned form = x.form();
    bool cb = form == 3 || form == 5;
    auto table_entry = [&]() -> int64_t {  // the 32-bit slot as a bank-0 table entry (low word)
        if (!cb || kind != RF_BASE) return -1;
        unsigned bk = unsigned(x.bits(54, 5)), off = unsigned(x.bits(40, 14)) * 4;
        return table_slot(bk, off, 5) >= 0 ? int64_t(off) : -1;
    };
    auto reg = [&](unsigned r) -> int64_t { return r == RZ ? -1 : st[r] >= 0 ? st[r] : -1; };
    auto creg = [&](unsigned r) -> int64_t { return r == RZ ? 0 : st[r] >= 0 ? st[r] : -1; };  // RF_CONST
    int64_t v = -1;
    bool single = true;  // writes only Rd
    switch (o) {
    case 0x002:  // MOV
        if (form == 1) v = kind == RF_CONST ? creg(unsigned(x.bits(32, 8))) : reg(unsigned(x.bits(32, 8)));
        else if (kind == RF_CONST && (form == 2 || form == 4)) v = int64_t(x.bits(32, 32));
        else v = table_entry();
        break;
    case 0x011:  // LEA (not .HI, .X or negated): the addend carries the base
        if (kind == RF_BASE && !x.bit(80) && !x.bit(74) && !x.bit(72) && !(form == 1 && x.bit(63)))
            v = form == 1 ? reg(unsigned(x.bits(32, 8))) : table_entry();
        break;
    case 0x010: {  // IADD3 (not .X): exactly one operand a base, not negated
        if (x.bit(74)) break;
        if (kind == RF_CONST) {  // constants: RZ + imm + RZ and the like
            if (x.bit(72) || x.bit(75) || (form == 1 && x.bit(63))) break;
            int64_t t[3] = {creg(unsigned(x.bits(24, 8))), form == 1 ? creg(unsigned(x.bits(32, 8))) : form == 2 || form == 4 ? int64_t(x.bits(32, 32)) : -1,
                            creg(unsigned(x.bits(64, 8)))};
            if (t[0] >= 0 && t[1] >= 0 && t[2] >= 0) v = (t[0] + t[1] + t[2]) & 0xffffffff;
            break;
        }
        int64_t cand[3] = {reg(unsigned(x.bits(24, 8))), form == 1 ? reg(unsigned(x.bits(32, 8))) : table_entry(),
                           reg(unsigned(x.bits(64, 8)))};
        bool neg[3] = {x.bit(72), form != 2 && form != 4 && x.bit(63), x.bit(75)};
        int n = 0, k = -1;
        for (int j = 0; j < 3; j++) if (cand[j] >= 0) { n++; k = j; }
        if (n == 1 && !neg[k]) v = cand[k];
        break;
    }
    case 0x024: {  // IMAD (not .X): the addend carries the base when the factors are not bases
        if (x.bit(74) || x.bit(75)) break;
        bool c32 = form == 2 || form == 3 || form == 7;
        if (kind == RF_CONST) {  // IMAD.MOV Rd, RZ, RZ, imm / Rc
            bool zero = x.bits(24, 8) == RZ || (c32 ? x.bits(64, 8) == RZ : form == 1 && x.bits(32, 8) == RZ);
            if (zero) v = c32 ? (form == 2 ? int64_t(x.bits(32, 32)) : -1) : creg(unsigned(x.bits(64, 8)));
            break;
        }
        int64_t c = c32 ? table_entry() : reg(unsigned(x.bits(64, 8)));
        int64_t fa = reg(unsigned(x.bits(24, 8))), fb = c32 ? reg(unsigned(x.bits(64, 8))) : form == 1 ? reg(unsigned(x.bits(32, 8))) : -1;
        if (fa < 0 && fb < 0) v = c;
        break;
    }
    case 0x007: case 0x008: case 0x009: case 0x00a: case 0x012: case 0x016: case 0x019: case 0x01a: case 0x013:
    case 0x017: case 0x020: case 0x021: case 0x023: case 0x045: case 0x105: case 0x106: case 0x107: case 0x108:
    case 0x109: case 0x100: case 0x119: case 0x126: case 0x003: case 0x03e: case 0x030: case 0x027:
        break;  // single-register results tracked by neither kind
    default:
        single = false;  // loads, textures, wide results...: possibly several registers
        break;
    }
    bool guarded = x.pred() != PT;
    auto put = [&](unsigned r, int64_t val) {
        if (r >= RZ) return;
        if (guarded && st[r] != -2 && st[r] != val) val = -1;
        st[r] = val;
    };
    if (single) { put(rd, v); return; }
    if (o == 0x160 || o == 0x163 || o == 0x166 || o == 0x169 || o == 0x16f) {
        // Texture family: the enabled components (mask 72..75) go to Rd, Rd+1, Rc (64..71), Rc+1.
        unsigned rc = unsigned(x.bits(64, 8)), n = unsigned(__builtin_popcount(unsigned(x.bits(72, 4))));
        unsigned dst[4] = {rd, rd == RZ ? RZ : rd + 1, rc, rc == RZ ? RZ : rc + 1};
        for (unsigned k = 0; k < n; k++) put(dst[k], -1);
        return;
    }
    unsigned n = 4;
    if (o == 0x181 || o == 0x182 || o == 0x184 || o == 0x183) {  // LDG, LDC, LDS, LDL: size 73..75
        unsigned size = unsigned(x.bits(73, 3));
        n = size <= 4 ? 1 : size == 5 ? 2 : 4;
    }
    for (unsigned k = 0; k < n; k++) put(rd + k, -1);
}

void Tr::scan_reg_facts() {
    size_t n = prog.code.size(), nb = block_start.size();
    auto block_index = [&](size_t insn) { return size_t(block_of.empty() ? 0 : block_of[insn]); };
    for (int kind = 0; kind < RF_KINDS; kind++) {
        auto &fin = rfact_in[kind];
        fin.assign(nb, std::vector<int64_t>(RZ, -2));
        if (!nb) continue;
        for (auto &x : fin[0]) x = -1;
        std::vector<bool> queued(nb, true);
        std::vector<size_t> work;
        for (size_t k = nb; k-- > 0;) work.push_back(k);
        while (!work.empty()) {
            size_t k = work.back();
            work.pop_back();
            queued[k] = false;
            std::vector<int64_t> st = fin[k];
            size_t end = k + 1 < nb ? block_start[k + 1] : n;
            std::vector<size_t> succ;
            bool falls = true;
            for (size_t i = block_start[k]; i < end; i++) {
                const Insn &x = prog.code[i];
                rfact_step(kind, x, st.data());
                unsigned o = x.op();
                bool always = x.pred() == PT && !x.pred_neg();
                if (o == 0x147 || o == 0x144) {
                    int64_t off = int64_t(x.bits(32, 50) << 14) >> 14;
                    int64_t t = int64_t(i) + 1 + off / 16;
                    if (t >= 0 && t < int64_t(n) && (block_of.empty() || block_of[size_t(t)] >= 0)) succ.push_back(block_index(size_t(t)));
                    if (always && o == 0x147) falls = false;
                } else if (o == 0x149 || o == 0x150) {
                    for (size_t j = 0; j < nb; j++) succ.push_back(j);
                    if (always) falls = false;
                } else if ((o == 0x14d || o == 0x15b) && always) {
                    falls = false;
                }
            }
            if (falls && k + 1 < nb) succ.push_back(k + 1);
            for (size_t j : succ) {
                bool changed = false;
                for (unsigned r = 0; r < RZ; r++) {
                    int64_t &d = fin[j][r];
                    int64_t v = st[r];
                    if (v == -2 || d == -1) continue;
                    if (d == -2) { d = v; changed = true; }
                    else if (d != v) { d = -1; changed = true; }
                }
                if (changed && !queued[j]) { queued[j] = true; work.push_back(j); }
            }
        }
    }
}

// The fact of the given kind for register r at the current instruction, or -1.
int64_t Tr::reg_fact(int kind, unsigned r) {
    if (r >= RZ || rfact_in[kind].empty()) return -1;
    size_t at = size_t(in - prog.code.data());
    size_t k = size_t(std::upper_bound(block_start.begin(), block_start.end(), at) - block_start.begin()) - 1;
    std::vector<int64_t> st = rfact_in[kind][k];
    for (size_t i = block_start[k]; i < at; i++) rfact_step(kind, prog.code[i], st.data());
    return st[r] >= 0 ? st[r] : -1;
}

// [Ra.64 + imm] as (storage-buffer slot, byte offset); slot -1 when Ra holds no tracked address.
int Tr::reg_address(unsigned ra, int32_t imm, uint32_t &byte) {
    int64_t e = reg_fact(RF_BASE, ra);
    if (e < 0) return -1;
    byte = op(spv::OpIAdd, tU(), {op(spv::OpISub, tU(), {R(ra), cbuf(0, unsigned(e))}), cu(uint32_t(imm))});
    return table_slot(0, unsigned(e), 5);
}

// LDG Rd, [Ra + URb + imm]: a load from storage buffer `slot` when URb holds its address (D-038).
// Fields (from the game's code): Rd 16..23, Ra 24..31 (32-bit offset, RZ = none), URb 32..37,
// signed byte offset 40..63, size 73..75 (3 S16, 4 32, 5 64, 6 128), bit 72 .E (64-bit addressing).
void Tr::h_ldg() {
    unsigned form = in->form();
    if (form != 4 && form != 1) { unsup("LDG form"); return; }
    guess("LDG as a storage-buffer load");
    unsigned rd = unsigned(F(16, 8)), ra = unsigned(F(24, 8));
    int32_t imm = int32_t(uint32_t(F(40, 24)) << 8) >> 8;
    unsigned size = unsigned(F(73, 3));
    F(72, 1);
    F(76, 12);  // caching / scope hints: no effect on a read here
    require(81, 3, 7, "LDG predicate output");
    if (size < 3 || size > 6) { unsup("LDG size"); return; }
    uint32_t byte = 0;
    int slot;
    if (form == 1) {
        // LDG Rd, [Ra.64 + imm] (826 in the game, bit 72 .E set on all): a register-pair address.
        if (ra == RZ) { unsup("LDG from an absolute address"); return; }
        slot = reg_address(ra, imm, byte);
        if (slot < 0) { unsup("LDG register address not a tracked storage-buffer address"); return; }
    } else {
        unsigned ub = unsigned(F(32, 6));
        F(91, 1);   // set when the base is a uniform register (as on uniform ALU ops)
        if (Bt(90) && ra != RZ) { unsup("LDG bit 90 with an offset register (64-bit Ra?)"); return; }  // set with Ra = RZ
        int64_t add = 0;
        slot = ssbo_slot_of(ub, add);
        imm += int32_t(add);
        if (ub >= 63 || slot < 0) { unsup("LDG base not a storage-buffer address"); return; }
        byte = cu(uint32_t(imm));
        if (ra != RZ) byte = op(spv::OpIAdd, tU(), {R(ra), byte});
    }
    uint32_t var = ssbo(unsigned(slot));
    uint32_t word = op(spv::OpShiftRightLogical, tU(), {byte, cu(2)});
    auto load = [&](uint32_t w) {
        uint32_t p = op(spv::OpAccessChain, b.t_ptr(spv::StorageBuffer, tU()), {var, b.c_int(0), w});
        return op(spv::OpLoad, tU(), {p});
    };
    if (size == 3) {  // S16: the half at byte & 2, sign-extended
        uint32_t v = load(word);
        uint32_t sh = op(spv::OpShiftLeftLogical, tU(), {op(spv::OpBitwiseAnd, tU(), {byte, cu(2)}), cu(3)});
        uint32_t half = op(spv::OpShiftRightLogical, tU(), {v, sh});
        setR(rd, op(spv::OpBitcast, tU(), {op(spv::OpBitFieldSExtract, tI(), {op(spv::OpBitcast, tI(), {half}), cu(0), cu(16)})}));
        return;
    }
    unsigned n = size == 4 ? 1 : size == 5 ? 2 : 4;
    for (unsigned k = 0; k < n; k++) {
        uint32_t wk = k ? op(spv::OpIAdd, tU(), {word, cu(k)}) : word;
        if (rd != RZ) setR(rd + k, load(wk));
    }
}

// ---------------------------------------------------------------------------------------------
// Compute (D-040). Encodings read from the game's compute programs (SHADER_ISA.md, "Compute").

// S2R Rd, SR (bits 72..79): 0x21..0x23 thread id x, y, z; 0x25..0x27 workgroup id x, y, z
// (consistent with how the game's code combines them into grid positions); 0x00 lane id;
// 0x39 the mask of lower lanes.
void Tr::h_s2r() {
    if (in->form() != 4) { unsup("S2R form"); return; }
    guess("S2R system registers");
    unsigned rd = unsigned(F(16, 8)), sr = unsigned(F(72, 8));
    uint32_t uv3 = b.t_vec(tU(), 3);
    if (stage == Stage::Compute && sr >= 0x21 && sr <= 0x23) {
        if (!v_lid) v_lid = builtin(spv::Input, uv3, spv::LocalInvocationId, "local_id");
        setR(rd, op(spv::OpCompositeExtract, tU(), {op(spv::OpLoad, uv3, {v_lid}), sr - 0x21}));
    } else if (stage == Stage::Compute && sr >= 0x25 && sr <= 0x27) {
        if (!v_wgid) v_wgid = builtin(spv::Input, uv3, spv::WorkgroupId, "workgroup_id");
        setR(rd, op(spv::OpCompositeExtract, tU(), {op(spv::OpLoad, uv3, {v_wgid}), sr - 0x25}));
    } else if (sr == 0x00) {
        b.capability(spv::CapGroupNonUniform);
        if (!v_lane) {
            v_lane = builtin(spv::Input, tU(), spv::SubgroupLocalInvocationId, "lane_id");
            if (stage == Stage::Fragment) b.decorate(v_lane, spv::Flat);
        }
        setR(rd, op(spv::OpLoad, tU(), {v_lane}));
    } else if (sr == 0x39) {
        b.capability(spv::CapGroupNonUniformBallot);
        uint32_t uv4 = b.t_vec(tU(), 4);
        if (!v_ltmask) {
            v_ltmask = builtin(spv::Input, uv4, spv::SubgroupLtMask, "lt_mask");
            if (stage == Stage::Fragment) b.decorate(v_ltmask, spv::Flat);
        }
        setR(rd, op(spv::OpCompositeExtract, tU(), {op(spv::OpLoad, uv4, {v_ltmask}), 0}));
    } else {
        char m[48];
        std::snprintf(m, sizeof m, "S2R system register 0x%02x", sr);
        unsup(m);
    }
}

// Shared memory: one array of uints whose length is specialization constant 3.
uint32_t Tr::shared_ptr(uint32_t word) {
    if (!shared_var) {
        uint32_t len = b.id(), arr = b.id(), ptr = b.id();
        Builder::emit(b.types, spv::OpSpecConstant, {tU(), len, 1});
        b.decorate(len, spv::SpecId, {3});
        Builder::emit(b.types, spv::OpTypeArray, {arr, tU(), len});
        Builder::emit(b.types, spv::OpTypePointer, {ptr, spv::Workgroup, arr});
        shared_var = b.id();
        Builder::emit(b.vars, spv::OpVariable, {ptr, shared_var, spv::Workgroup});
        if (opt.debug_names) b.name(shared_var, "shared");
        if (opt.spirv_version >= 0x00010400) iface.push_back(shared_var);
    }
    return op(spv::OpAccessChain, b.t_ptr(spv::Workgroup, tU()), {shared_var, word});
}

// LDS Rd, [Ra.scale + URb + imm] / STS [Ra.scale + imm], Rb. Fields: Rd 16..23, Ra 24..31, LDS URb
// 32..37 (bit 91 set when used), STS data Rb 32..39, signed byte offset 40..63, size 73..75 (4 32,
// 5 64, 6 128 bits), Ra scale 78..79 (1 x4, 2 x8, 3 x16: the shifts the game's code otherwise
// does by hand, e.g. thread id x16 for 128-bit elements).
void Tr::h_lds_sts(bool load) {
    if (stage != Stage::Compute) { unsup("shared memory outside compute shaders"); return; }
    if (in->form() != (load ? 4u : 1u)) { unsup(load ? "LDS form" : "STS form"); return; }
    guess(load ? "LDS fields" : "STS fields");
    unsigned ra = unsigned(F(24, 8)), size = unsigned(F(73, 3)), scale = unsigned(F(78, 2));
    int32_t imm = int32_t(uint32_t(F(40, 24)) << 8) >> 8;
    // LDS size 2 (764 in the game, 84 at byte offset 2): U16, zero-extended (0 U8, 1 S8, 3 S16 by the
    // LDG numbering, not seen). The game stores F2FP-packed halves with STS and reads single halves.
    bool sub = load && size < 4;
    if (sub) guess("LDS of 8/16 bits");
    else if (size < 4 || size > 6) { unsup("shared memory access size " + std::to_string(size)); return; }
    uint32_t byte = cu(uint32_t(imm));
    if (ra != RZ) {
        static const unsigned sh[] = {0, 2, 3, 4};
        uint32_t a = R(ra);
        if (scale) a = op(spv::OpShiftLeftLogical, tU(), {a, cu(sh[scale])});
        byte = op(spv::OpIAdd, tU(), {a, byte});
    }
    unsigned rd = 0, rb = 0;
    if (load) {
        rd = unsigned(F(16, 8));
        unsigned ub = unsigned(F(32, 6));
        F(91, 1);
        if (ub != URZ) byte = op(spv::OpIAdd, tU(), {byte, UR(ub)});
    } else {
        rb = unsigned(F(32, 8));
    }
    uint32_t word = op(spv::OpShiftRightLogical, tU(), {byte, cu(2)});
    if (sub) {
        uint32_t v = op(spv::OpLoad, tU(), {shared_ptr(word)});
        uint32_t sh = op(spv::OpShiftLeftLogical, tU(), {op(spv::OpBitwiseAnd, tU(), {byte, cu(3)}), cu(3)});
        v = op((size & 1) ? spv::OpBitFieldSExtract : spv::OpBitFieldUExtract, tU(), {v, sh, cu(size < 2 ? 8 : 16)});
        if (rd != RZ) setR(rd, v);
        return;
    }
    unsigned n = size == 4 ? 1 : size == 5 ? 2 : 4;
    std::vector<uint32_t> vals;
    for (unsigned k = 0; k < n; k++) {
        uint32_t p = shared_ptr(k ? op(spv::OpIAdd, tU(), {word, cu(k)}) : word);
        if (load) vals.push_back(op(spv::OpLoad, tU(), {p}));
        else b.op_void(spv::OpStore, {p, rb == RZ ? cu(0) : R(rb + k)});
    }
    for (unsigned k = 0; k < vals.size(); k++)
        if (rd != RZ) setR(rd + k, vals[k]);
}

// STG [Ra + URb + imm], Rb: a store into storage buffer `slot` when URb holds its address (like
// LDG, D-038). Fields (from the game's code): Ra 24..31, data Rb 32..39, URb 64..69, signed byte
// offset 40..63, size 73..75, bit 72 .E, 76..79 cache hints, bit 84 always set, bit 90 a hint.
// Form 1 (25 in the game): STG [Ra.64 + imm], Rb with a register-pair address (reg_address), no URb.
// Size 2 (U16, one in the game: the low half of `R & 0xffff`): the half at byte & 2 of its word,
// written with an atomic AND then OR so that the other half, which another invocation may be
// storing, is kept.
void Tr::h_stg() {
    unsigned form = in->form();
    if (form != 4 && form != 1) { unsup("STG form"); return; }
    guess("STG as a storage-buffer store");
    unsigned ra = unsigned(F(24, 8)), rb = unsigned(F(32, 8));
    int32_t imm = int32_t(uint32_t(F(40, 24)) << 8) >> 8;
    unsigned size = unsigned(F(73, 3));
    F(72, 1);
    F(76, 4);
    require(84, 1, 1, "STG bit 84");
    if (size != 2 && (size < 4 || size > 6)) { unsup("STG size " + std::to_string(size)); return; }
    uint32_t byte = 0;
    int slot;
    if (form == 1) {
        if (ra == RZ) { unsup("STG to an absolute address"); return; }
        slot = reg_address(ra, imm, byte);
        if (slot < 0) { unsup("STG register address not a tracked storage-buffer address"); return; }
    } else {
        unsigned ub = unsigned(F(64, 6));
        if (Bt(90) && ra != RZ) { unsup("STG bit 90 with an offset register (64-bit Ra?)"); return; }
        F(91, 1);
        int64_t add = 0;
        slot = ssbo_slot_of(ub, add);
        imm += int32_t(add);
        if (slot < 0) { unsup("STG base not a storage-buffer address"); return; }
        byte = cu(uint32_t(imm));
        if (ra != RZ) byte = op(spv::OpIAdd, tU(), {R(ra), byte});
    }
    ssbo_written |= 1u << slot;
    uint32_t word = op(spv::OpShiftRightLogical, tU(), {byte, cu(2)});
    if (size == 2) {
        guess("STG.U16 as atomic AND/OR on the containing word");
        uint32_t sh = op(spv::OpShiftLeftLogical, tU(), {op(spv::OpBitwiseAnd, tU(), {byte, cu(2)}), cu(3)});
        uint32_t keep = op(spv::OpNot, tU(), {op(spv::OpShiftLeftLogical, tU(), {cu(0xffff), sh})});
        uint32_t val = op(spv::OpShiftLeftLogical, tU(), {op(spv::OpBitwiseAnd, tU(), {R(rb), cu(0xffff)}), sh});
        uint32_t p = ssbo_word_ptr(unsigned(slot), word);
        op(spv::OpAtomicAnd, tU(), {p, cu(spv::ScopeDevice), cu(0), keep});
        op(spv::OpAtomicOr, tU(), {p, cu(spv::ScopeDevice), cu(0), val});
        return;
    }
    unsigned n = size == 4 ? 1 : size == 5 ? 2 : 4;
    for (unsigned k = 0; k < n; k++) {
        uint32_t wk = k ? op(spv::OpIAdd, tU(), {word, cu(k)}) : word;
        b.op_void(spv::OpStore, {ssbo_word_ptr(unsigned(slot), wk), rb == RZ ? cu(0) : R(rb + k)});
    }
}

// Storage images: one per (handle location, dimension), format left to the bound image.
uint32_t Tr::image_var(unsigned bank, unsigned offset, unsigned dim, uint32_t &type) {
    for (auto &m : images)
        if (m.bank == bank && m.offset == offset && m.dim == dim) { type = m.type; return m.var; }
    // dim: 0 1D, 2 1D array, 3 2D, 4 2D array, 5 3D (bits 61..63 of SULD / SUST)
    static const uint32_t sdim[] = {0, 0, 0, 1, 1, 2};
    bool arr = dim == 2 || dim == 4;
    if (dim == 0 || dim == 2) b.capability(44);  // Image1D
    type = b.type({tF(), sdim[dim], 0, arr ? 1u : 0u, 0, 2, 0}, spv::OpTypeImage);
    unsigned binding = 160 + unsigned(images.size());
    uint32_t v = global(spv::UniformConstant, type, "img" + std::to_string(images.size()));
    b.decorate(v, spv::DescriptorSet, {0});
    b.decorate(v, spv::Binding, {binding});
    images.push_back({bank, offset, dim, v, type});
    TextureUse u;
    u.binding = binding;
    u.handle_bank = bank;
    u.handle_offset = offset;
    u.dim = dim == 5 ? NVSH_TEX_3D : dim >= 3 ? NVSH_TEX_2D : NVSH_TEX_1D;
    u.flags = arr ? NVSH_TEXF_ARRAY : 0;
    res.images.push_back(u);
    return v;
}

// SULD Rd, [Ra..], handle / SUST [Ra..], Rb, handle (formatted, per component). Fields (from the
// game's code): Rd 16..23, coordinates Ra.. 24..31 (x, y, then layer or z), data Rb 32..39, handle
// bank 54..58 offset 40..53 (x4, like TEX), dimension 61..63, component mask 72..75, SULD
// predicate output 81..83 (PT), bit 84 set.
void Tr::h_suld_sust(bool load) {
    if (in->form() != 5) { unsup(load ? "SULD form" : "SUST form"); return; }
    guess(load ? "SULD fields" : "SUST fields");
    unsigned rd = load ? unsigned(F(16, 8)) : RZ, ra = unsigned(F(24, 8)), rb = load ? RZ : unsigned(F(32, 8));
    unsigned hoff = unsigned(F(40, 14)) * 4, hbank = unsigned(F(54, 5)), dim = unsigned(F(61, 3));
    unsigned mask = unsigned(F(72, 4));
    require(81, 3, load ? 7 : 0, load ? "SULD predicate output" : "SUST bits 81..83");
    require(84, 1, 1, "surface bit 84");
    if (dim == 1 || dim > 5) { unsup("surface dimension " + std::to_string(dim)); return; }
    if (!mask) { unsup("surface mask 0"); return; }
    unsigned nc = dim == 0 ? 1 : dim == 2 || dim == 3 ? 2 : 3;
    b.capability(load ? spv::CapStorageImageReadWithoutFormat : spv::CapStorageImageWriteWithoutFormat);
    uint32_t type = 0;
    uint32_t var = image_var(hbank, hoff, dim, type);
    std::vector<uint32_t> cs;
    for (unsigned k = 0; k < nc; k++) cs.push_back(asI(R(ra == RZ ? RZ : ra + k)));
    uint32_t coord = nc == 1 ? cs[0] : op(spv::OpCompositeConstruct, b.t_vec(tI(), nc), cs);
    uint32_t img = op(spv::OpLoad, type, {var});
    if (load) {
        uint32_t v = op(spv::OpImageRead, tV4F(), {img, coord});
        unsigned out = 0;
        for (unsigned k = 0; k < 4; k++)
            if (mask >> k & 1) setRf(rd == RZ ? RZ : rd + out++, op(spv::OpCompositeExtract, tF(), {v, k}));
    } else {
        std::vector<uint32_t> c4;
        unsigned src = 0;
        for (unsigned k = 0; k < 4; k++) c4.push_back(mask >> k & 1 ? Rf(rb == RZ ? RZ : rb + src++) : cf(0));
        b.op_void(spv::OpImageWrite, {img, coord, op(spv::OpCompositeConstruct, tV4F(), c4)});
    }
}

// BAR.SYNC 0 (all fields zero in the game): a workgroup execution and memory barrier.
void Tr::h_bar() {
    if (stage != Stage::Compute) { unsup("BAR outside compute shaders"); return; }
    if (in->form() != 5) { unsup("BAR form"); return; }
    guess("BAR as a workgroup barrier");
    b.op_void(spv::OpControlBarrier, {cu(spv::ScopeWorkgroup), cu(spv::ScopeWorkgroup),
                                      cu(spv::SemAcquireRelease | spv::SemWorkgroupMemory | spv::SemUniformMemory | spv::SemImageMemory)});
}

// MEMBAR (bits 76..79: scope variants, all treated as device scope).
void Tr::h_membar() {
    if (in->form() != 4) { unsup("MEMBAR form"); return; }
    guess("MEMBAR as a device memory barrier");
    F(76, 4);
    uint32_t sem = spv::SemAcquireRelease | spv::SemUniformMemory | spv::SemImageMemory;
    if (stage == Stage::Compute) sem |= spv::SemWorkgroupMemory;
    b.op_void(spv::OpMemoryBarrier, {cu(spv::ScopeDevice), cu(sem)});
}

// PLOP3 Pu, Pv, Pa, Pb, Pc, lut: Pu = lut(Pa, Pb, Pc) with the usual 3-input table convention
// (a = 0xf0, b = 0xcc, c = 0xaa). Fields (from the game's code): Pu 81..83, Pv 84..86 (PT in all
// 1,096 sampled), Pa 87..89 (negate 90), Pb 77..79 (80), Pc 68..70 (71), table bits 64..66 then
// 72..76 (decodes to the "clear" table 0x08 with PT inputs and the "copy" table 0x80, the idioms
// expected); bits 16..23 are taken as Pv's table. Bit 67 (1,644 in the game): Pc is a uniform
// predicate: `PLOP3 Pk = PT & PT & UPn` copies UPn, set by ULOP3 / UISETP just before, into a
// predicate the following branches and selects use (in 0cdf57e6ba3927fd no regular Pn is ever
// written before such copies are read; over the game the last writer of predicate number n is a
// uniform op ~600 times and a regular compare ~45 times).
// UPLOP3 (op 0x09c, 105 in the game): the same on uniform predicates (UPu = lut(UPa, UPb, UPc)),
// no bit 91; the game sets UP0 from UP3/UP5/UP6 that ULOP3s computed from a constant's bits.
void Tr::h_plop3(bool uni) {
    if (in->form() != 4) { unsup("PLOP3 form"); return; }
    guess(uni ? "UPLOP3 (op 0x09c)" : "PLOP3 fields");
    unsigned pu = unsigned(F(81, 3)), pv = unsigned(F(84, 3));
    uint32_t a = P(unsigned(F(87, 3)), Bt(90), uni);
    uint32_t bb = P(unsigned(F(77, 3)), Bt(80), uni);
    bool cuni = uni || Bt(67);
    if (!uni && cuni) guess("PLOP3 bit 67: Pc a uniform predicate");
    uint32_t c = P(unsigned(F(68, 3)), Bt(71), cuni);
    unsigned lut = unsigned(F(64, 3)) | unsigned(F(72, 5)) << 3;
    F(16, 8);
    if (pv != PT) { unsup("PLOP3 second destination"); return; }
    uint32_t idx = op(spv::OpIAdd, tU(), {op(spv::OpIAdd, tU(), {sel(tU(), a, cu(4), cu(0)), sel(tU(), bb, cu(2), cu(0))}), sel(tU(), c, cu(1), cu(0))});
    uint32_t bit = op(spv::OpBitwiseAnd, tU(), {op(spv::OpShiftRightLogical, tU(), {cu(lut), idx}), cu(1)});
    setP(pu, op(spv::OpINotEqual, tB(), {bit, cu(0)}), uni);
}

// F2FP.PACK_AB (op 0x03e, form 1; 796 in the game): Rd = half(Ra) << 16 | half(Rb), Rc (64..71)
// RZ. In the game `F2FP Rd, RZ, Rx` then `PRMT Rd, Rd, 0x5410, RZ` keeps the low half, which is
// then compared with 0x8000 and has 0x400 (one f16 exponent step) subtracted: the low half is
// Rb as an IEEE half (not bfloat16, whose exponent step would be 0x80).
void Tr::h_f2fp() {
    if (in->form() != 1) { unsup("F2FP form"); return; }
    guess("F2FP.PACK_AB (op 0x03e)");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = Rf(unsigned(F(24, 8)));
    uint32_t bb = asF(slot32());
    if (F(64, 8) != RZ) { unsup("F2FP with a third register"); return; }
    uint32_t v2 = op(spv::OpCompositeConstruct, b.t_vec(tF(), 2), {bb, a});
    setR(rd, ext(tU(), 58, {v2}));  // PackHalf2x16: component 0 in the low half
}

// HADD2.F32 (op 0x030; 5,404 in the game): `HADD2.F32 Rd, -RZ, Rb.Hn` converts one half of Rb to a
// float. Fields: Rd 16..23, Ra 24..31 (RZ, negated by bit 72 so that -0 stays -0), Rb 32..39 (form
// 1) or a constant (form 3), Rb half select 60..61 (2 = H0, bits 0..15; 3 = H1, bits 16..31: used in
// pairs on the same register after 32-bit loads of packed halves), bit 78 .F32 result. The other
// encoding in the game (348, after HMMA, bit 77 and Ra != RZ, f16x2 result) is not translated.
void Tr::h_hadd2_f32() {
    unsigned form = in->form();
    if (form != 1 && form != 3 && form != 5) { unsup("HADD2 form"); return; }
    guess("HADD2.F32 -RZ, Rb.Hn as a half to float conversion");
    unsigned rd = unsigned(F(16, 8));
    if (F(24, 8) != RZ) { unsup("HADD2 with Ra other than RZ"); return; }
    F(72, 1);  // -RZ
    if (!Bt(78)) { unsup("HADD2 with a half-precision result"); return; }
    unsigned hsel = unsigned(F(60, 2));
    if (hsel != 2 && hsel != 3) { unsup("HADD2 Rb half select " + std::to_string(hsel)); return; }
    uint32_t v2 = ext(b.t_vec(tF(), 2), 62, {slot32()});  // UnpackHalf2x16: component 0 = low half
    setRf(rd, op(spv::OpCompositeExtract, tF(), {v2, hsel - 2}));
}

// IMAD.HI (op 0x027, form 4; 411 in the game, all `IMAD.HI.U32 Rd, Ra, imm, RZ`): Rd = high 32
// bits of the unsigned product; used for division by constants (`IMAD.HI R4, R1, 0xba2e8ba3; SHF.R
// R4, R4, 3` = R1 / 11, `0xaaaaaaab` then >> 1 = / 3).
void Tr::h_imad_hi() {
    if (in->form() != 4) { unsup("IMAD.HI form"); return; }
    guess("IMAD.HI.U32 (op 0x027)");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = R(unsigned(F(24, 8)));
    uint32_t bb = slot32();
    if (F(64, 8) != RZ) { unsup("IMAD.HI with an addend"); return; }
    require(81, 3, 7, "IMAD.HI carry-out");
    require(87, 4, 0xf, "IMAD.HI carry-in");
    uint32_t t64 = b.t_uint64();
    uint32_t p = op(spv::OpIMul, t64, {op(spv::OpUConvert, t64, {a}), op(spv::OpUConvert, t64, {bb})});
    setR(rd, op(spv::OpUConvert, tU(), {op(spv::OpShiftRightLogical, t64, {p, b.constant64(32)})}));
}

// UIMAD.WIDE.U32 (op 0x0a5, form 1; 15 in the game): URd:URd+1 = URa * URb + URc:URc+1, all
// unsigned (URd 16..21, URa 24..29, URb 32..37, URc 64..69, bit 91). The game follows it with
// `UIMAD URx, URa, URb+1` and `UIADD3 URd+1, URd+1, URx`: a 64-bit product added to a 64-bit value.
void Tr::h_uimad_wide() {
    if (in->form() != 1) { unsup("UIMAD.WIDE form"); return; }
    guess("UIMAD.WIDE.U32 (op 0x0a5)");
    require(91, 1, 1, "UIMAD.WIDE without bit 91");
    unsigned rd = unsigned(F(16, 6));
    uint32_t a = UR(unsigned(F(24, 6)));
    uint32_t bb = slot32(true);
    unsigned rc = unsigned(F(64, 6));
    if (Bt(73)) { unsup("UIMAD.WIDE signed"); return; }
    require(81, 3, 7, "UIMAD.WIDE carry-out");
    require(87, 4, 0xf, "UIMAD.WIDE carry-in");
    if (rd >= URZ - 1) { unsup("UIMAD.WIDE into UR62/URZ"); return; }
    uint32_t t64 = b.t_uint64();
    uint32_t c = rc == URZ ? b.constant64(0)
               : op(spv::OpBitwiseOr, t64, {op(spv::OpShiftLeftLogical, t64, {op(spv::OpUConvert, t64, {UR(rc + 1)}), b.constant64(32)}),
                                            op(spv::OpUConvert, t64, {UR(rc)})});
    uint32_t v = op(spv::OpIAdd, t64, {op(spv::OpIMul, t64, {op(spv::OpUConvert, t64, {a}), op(spv::OpUConvert, t64, {bb})}), c});
    uint32_t lo = op(spv::OpUConvert, tU(), {v});
    uint32_t hi = op(spv::OpUConvert, tU(), {op(spv::OpShiftRightLogical, t64, {v, b.constant64(32)})});
    setUR(rd, lo);
    setUR(rd + 1, hi);
}

// ULDC URd, c[bank][URa + imm] (op 0x0bb, form 5; 121 in the game): ULDC with a uniform index
// register at 24..29 (ULDC, op 0x0b9, has none). Fields as ULDC: URd 16..21, offset 38..53, bank
// 54..58, size 73..75 (4 = 32, 5 = 64 bits), bit 91. The game indexes per-object constant arrays
// with it (`ULEA UR4, UR4, 0x30, 4` then `ULDC UR5, c[3][UR4]`).
void Tr::h_uldc_indexed() {
    if (in->form() != 5) { unsup("ULDC indexed form"); return; }
    guess("ULDC with a uniform index (op 0x0bb)");
    require(91, 1, 1, "ULDC indexed without bit 91");
    unsigned rd = unsigned(F(16, 6)), ra = unsigned(F(24, 6));
    unsigned bk = unsigned(F(54, 5)), off = unsigned(F(38, 16)), size = unsigned(F(73, 3));
    if (size != 4 && size != 5) { unsup("ULDC indexed size other than 32/64 bits"); return; }
    if (off & 3) { unsup("unaligned ULDC offset"); return; }
    unsigned n = size == 5 ? 2 : 1;
    for (unsigned k = 0; k < n; k++) {
        uint32_t v = ra == URZ ? cbuf(bk, off + 4 * k) : cbuf_dyn(bk, op(spv::OpIAdd, tU(), {UR(ra), cu(off + 4 * k)}));
        setUR(rd + k, v);
    }
}

// S2UR URd, SR (op 0x1c3, form 4; 8 in the game, compute only): URd 16..21, SR 72..79, as S2R's
// numbering; seen only with 0x25..0x27, the workgroup id x, y, z (uniform across the workgroup).
void Tr::h_s2ur() {
    if (in->form() != 4) { unsup("S2UR form"); return; }
    guess("S2UR (op 0x1c3)");
    unsigned rd = unsigned(F(16, 6)), sr = unsigned(F(72, 8));
    if (stage != Stage::Compute || sr < 0x25 || sr > 0x27) {
        char m[48];
        std::snprintf(m, sizeof m, "S2UR system register 0x%02x", sr);
        unsup(m);
        return;
    }
    uint32_t uv3 = b.t_vec(tU(), 3);
    if (!v_wgid) v_wgid = builtin(spv::Input, uv3, spv::WorkgroupId, "workgroup_id");
    setUR(rd, op(spv::OpCompositeExtract, tU(), {op(spv::OpLoad, uv3, {v_wgid}), sr - 0x25}));
}

// Op 0x1a1 (form 1; 10 in the game, compute): Pd (81..83), Rd = RZ, [Ra.64] (bit 73), a
// variable-latency test of a 64-bit address. In all 10 the next instructions are `@!Pd ATOMG/RED
// [Ra.64]` and a branch past a warp-aggregated version of the same atomic (VOTEU.ANY, FLO, POPC,
// leader-only ATOMG, SHFL): Pd says whether the lanes can share one atomic (the address is the
// same in every active lane). Translated as false, which takes the per-lane atomic path: correct
// whatever the test is, as long as that path is the general one (as in all 10).
void Tr::h_atom_aggregate_test() {
    if (in->form() != 1) { unsup("op 0x1a1 form"); return; }
    guess("op 0x1a1 (address-uniformity test before an atomic) as false");
    if (F(16, 8) != RZ) { unsup("op 0x1a1 with a destination register"); return; }
    F(24, 8);
    F(73, 1);
    unsigned pd = unsigned(F(81, 3));
    setP(pd, b.c_bool(false));
}

// Local memory: LDL Rd, [Ra + imm] (op 0x183, form 4; 43 in the game) and STL [Ra + imm], Rb
// (op 0x187, form 1; 537), as LDS/STS: Rd 16..23, Ra 24..31 (RZ = none), STL data Rb 32..39,
// signed byte offset 40..63, size 73..75 (4 32, 5 64, 6 128 bits), bit 84 set, 85 a hint. The game
// fills small arrays with constant offsets and reads them back with a register index. The size is
// header word 1 (bytes 4..7, low 24 bits): over the 22 programs it is the extent of the constant-
// offset accesses rounded up to 16 bytes (0x10, 0x30, 0x100, 0x200) or more (0x130 with 8 used).
// One Function array of uints; indices are clamped to it (the hardware's out-of-range behaviour is
// not modelled).
void Tr::h_ldl_stl(bool load) {
    if (in->form() != (load ? 4u : 1u)) { unsup(load ? "LDL form" : "STL form"); return; }
    guess(load ? "LDL (op 0x183) as a function-local array" : "STL (op 0x187) as a function-local array");
    if (stage == Stage::Compute) { unsup("local memory in compute shaders (size not in a header)"); return; }
    unsigned bytes = prog.sph.word(1) & 0xffffff;
    if (!bytes || bytes > 0x10000) { unsup("local memory size " + std::to_string(bytes)); return; }
    unsigned ra = unsigned(F(24, 8)), size = unsigned(F(73, 3));
    int32_t imm = int32_t(uint32_t(F(40, 24)) << 8) >> 8;
    require(84, 1, 1, "local memory bit 84");
    F(85, 1);
    if (size < 4 || size > 6) { unsup("local memory access size " + std::to_string(size)); return; }
    if (!local_mem) {
        local_words = (bytes + 3) / 4;
        uint32_t arr = b.id(), ptr = b.id();
        Builder::emit(b.types, spv::OpTypeArray, {arr, tU(), cu(local_words)});
        Builder::emit(b.types, spv::OpTypePointer, {ptr, spv::Function, arr});
        local_mem = b.id();
        Builder::emit(locals, spv::OpVariable, {ptr, local_mem, spv::Function});
        if (opt.debug_names) b.name(local_mem, "local");
    }
    uint32_t byte = cu(uint32_t(imm));
    if (ra != RZ) byte = op(spv::OpIAdd, tU(), {R(ra), byte});
    uint32_t word = op(spv::OpShiftRightLogical, tU(), {byte, cu(2)});
    unsigned n = size == 4 ? 1 : size == 5 ? 2 : 4;
    unsigned rd = load ? unsigned(F(16, 8)) : RZ, rb = load ? RZ : unsigned(F(32, 8));
    std::vector<uint32_t> vals;
    for (unsigned k = 0; k < n; k++) {
        uint32_t w = k ? op(spv::OpIAdd, tU(), {word, cu(k)}) : word;
        w = ext(tU(), spv::UMin, {w, cu(local_words - 1)});
        uint32_t p = op(spv::OpAccessChain, b.t_ptr(spv::Function, tU()), {local_mem, w});
        if (load) vals.push_back(op(spv::OpLoad, tU(), {p}));
        else b.op_void(spv::OpStore, {p, rb == RZ ? cu(0) : R(rb + k)});
    }
    for (unsigned k = 0; k < vals.size(); k++)
        if (rd != RZ) setR(rd + k, vals[k]);
}

void Tr::h_atom_global(bool ret) {
    unsup(ret ? "ATOMG not decoded yet" : "RED not decoded yet");
}

void Tr::handle() {
    unsigned o = in->op();
    switch (o) {
    case 0x002: h_mov(false); break;
    case 0x082: h_mov(true); break;
    case 0x020: case 0x021: case 0x023: h_fp3(); break;
    case 0x108: h_mufu(); break;
    case 0x00b: h_fsetp(false); break;
    case 0x00a: h_fsetp(true); break;
    case 0x00c: h_isetp(false); break;
    case 0x08c: h_isetp(true); break;
    case 0x008: h_fsel(); break;
    case 0x007: h_sel(false); break;
    case 0x087: h_sel(true); break;
    case 0x009: h_fmnmx(); break;
    case 0x017: h_imnmx(); break;
    case 0x012: h_lop3(false); break;
    case 0x092: h_lop3(true); break;
    case 0x010: h_iadd3(false); break;
    case 0x090: h_iadd3(true); break;
    case 0x024: h_imad(false); break;
    case 0x0a4: h_imad(true); break;
    case 0x011: h_lea(false); break;
    case 0x091: h_lea(true); break;
    case 0x019: h_shf(false); break;
    case 0x099: h_shf(true); break;
    case 0x013: h_iabs(); break;
    case 0x109: h_popc(); break;
    case 0x100: h_flo(); break;
    case 0x016: h_prmt(); break;
    case 0x01a: h_sgxt(); break;
    case 0x045: h_i2fp(); break;
    case 0x106: h_i2f(); break;
    case 0x105: h_f2i(); break;
    case 0x107: h_frnd(); break;
    case 0x005: h_cs2r(); break;
    case 0x003: h_p2r(false); break;
    case 0x083: h_p2r(true); break;
    case 0x004: h_r2p(); break;
    case 0x182: h_ldc(false); break;
    case 0x0b9: h_ldc(true); break;
    case 0x181: h_ldg(); break;
    case 0x1c2: h_r2ur(); break;
    case 0x121: h_ald_ast(true); break;
    case 0x122: h_ald_ast(false); break;
    case 0x126: h_ipa(); break;
    case 0x160: h_tex(0); break;
    case 0x163: h_tex(1); break;
    case 0x166: h_tex(2); break;
    case 0x169: h_tex(3); break;
    case 0x16f: h_txq(); break;
    case 0x119: h_s2r(); break;
    case 0x01c: h_plop3(false); break;
    case 0x09c: h_plop3(true); break;
    case 0x03e: h_f2fp(); break;
    case 0x030: h_hadd2_f32(); break;
    case 0x027: h_imad_hi(); break;
    case 0x0a5: h_uimad_wide(); break;
    case 0x0bb: h_uldc_indexed(); break;
    case 0x1c3: h_s2ur(); break;
    case 0x1a1: h_atom_aggregate_test(); break;
    case 0x183: h_ldl_stl(true); break;
    case 0x187: h_ldl_stl(false); break;
    case 0x142:  // BREAK Bn (16..17): leaves a convergence barrier (BSSY/BSYNC); no-op like them
        guess("BREAK as a no-op");
        if (in->form() != 4) { unsup("BREAK form"); break; }
        F(16, 2); F(87, 3);
        break;
    case 0x148:  // WARPSYNC 0xffffffff (3 in the game, before BAR): no divergence modelled, a no-op
        if (in->form() != 4 || F(32, 32) != 0xffffffffu) { unsup("WARPSYNC with a partial mask"); break; }
        guess("WARPSYNC as a no-op");
        F(87, 3);
        break;
    case 0x184: h_lds_sts(true); break;
    case 0x188: h_lds_sts(false); break;
    case 0x186: h_stg(); break;
    case 0x197: h_suld_sust(true); break;
    case 0x19b: h_suld_sust(false); break;
    case 0x11d: h_bar(); break;
    case 0x192: h_membar(); break;
    case 0x18e: h_atom_global(false); break;
    case 0x1a8: h_atom_global(true); break;
    case 0x1ab: // ERRBAR: waits for earlier errors to be reported; nothing to do
        guess("ERRBAR as a no-op");
        break;
    case 0x118: break; // NOP
    case 0x145: // BSSY Bn, target: reconvergence bookkeeping only
        guess("BSSY as a no-op");
        F(16, 2); F(32, 50); F(87, 3);
        break;
    case 0x141: // BSYNC Bn
        guess("BSYNC as a no-op");
        F(16, 2); F(87, 3);
        break;
    case 0x11a: // DEPBAR: scoreboard wait, scheduling only
        guess("DEPBAR as a no-op");
        F(32, 32);
        break;
    default:
        unsup(mnemonic(*in) + " not implemented");
        break;
    }
}

void Tr::begin_insn(size_t i) {
    in = &prog.code[i];
    idx = int(i);
    ulo = 0xffff; // opcode, form, guard
    uhi = 0;
    for (unsigned n = 105; n < 126; n++) uhi |= 1ull << (n - 64); // scheduling control
    st = InsnStatus::Ok;
    why.clear();
}

void Tr::end_insn() {
    if (st != InsnStatus::Unsupported) {
        uint64_t lo = in->lo & ~ulo, hi = in->hi & ~uhi;
        if (lo || hi) {
            char m[96];
            std::snprintf(m, sizeof m, "unknown bits set: %016llx%016llx", (unsigned long long)hi, (unsigned long long)lo);
            unsup(m);
        }
    }
    if (opt.collect) {
        res.status[size_t(idx)] = st;
        res.reason[size_t(idx)] = why;
    }
    if (st == InsnStatus::Unsupported || (st == InsnStatus::Unverified && opt.strict)) {
        if (!global_fail) {
            res.error = mnemonic(*in) + ": " + why;
            res.error_index = idx;
        }
        global_fail = true;
    } else if (st == InsnStatus::Unverified && !res.unverified) {
        res.unverified = true;
        if (!global_fail && res.error.empty()) {
            res.error = mnemonic(*in) + ": " + why;
            res.error_index = idx;
        }
    }
}

uint32_t Tr::next_pc_value(size_t i) {
    // Instruction index of the next leader after i (fallthrough); case values are indices.
    for (size_t k = i + 1; k < prog.code.size(); k++)
        if (block_of[k] >= 0) return uint32_t(k);
    return 0xffffffffu;
}

void Tr::jump_to(uint32_t value) {
    b.op_void(spv::OpStore, {pc_var, cu(value)});
    b.op_void(spv::OpBranch, {l_swmerge});
    term = true;
}

// Emits instruction i (with its guard) into the current block.
void Tr::emit_one(size_t i) {
    begin_insn(i);
    unsigned o = in->op();
    unsigned gp = in->pred();
    bool gn = in->pred_neg();
    if (gp == PT && gn) { // never executes
        if (opt.collect) res.status[i] = InsnStatus::Ok;
        return;
    }
    bool guarded = gp != PT;
    if (o == 0x147 || o == 0x149 || o == 0x144 || o == 0x150) { // BRA, BRX, CALL, RET
        const char *nm = o == 0x147 ? "BRA" : o == 0x149 ? "BRX" : o == 0x144 ? "CALL" : "RET";
        if (in->form() != 4) { unsup(std::string(nm) + " form"); end_insn(); return; }
        int64_t off = int64_t(F(32, 50) << 14) >> 14; // signed byte offset from the next instruction
        unsigned pp = unsigned(F(87, 3));
        bool ppn = Bt(90);
        bool uni = o == 0x147 && Bt(32);
        if ((pp != PT || ppn) && !uni) {
            // In every sample this field equals the guard predicate + 2 and names no predicate the
            // program sets: a hint, not a condition (SHADER_ISA.md).
            if (o != 0x147) { unsup(std::string(nm) + " with a predicate operand"); end_insn(); return; }
            guess("BRA bits 87..90 treated as a hint");
            pp = PT;
            ppn = false;
        }
        if (off % 16) { unsup("misaligned branch offset"); end_insn(); return; }
        guess(nm);
        uint32_t cond = 0;
        if (guarded) cond = P(gp, gn);
        if (uni) {
            uint32_t up = P(pp, ppn, true);
            cond = cond ? op(spv::OpLogicalAnd, tB(), {cond, up}) : up;
        }
        uint32_t target = 0; // instruction index (SPIR-V value)
        if (o == 0x147 || o == 0x144) {
            int64_t t = int64_t(i) + 1 + off / 16;
            if (t < 0 || t >= int64_t(prog.code.size()) || block_of[size_t(t)] < 0) {
                unsup("branch target outside the program");
                end_insn();
                return;
            }
            target = cu(uint32_t(t));
            if (o == 0x144) F(86, 1); // CALL: .NOINC-style flag (return address set by the code)
        } else {
            // BRX / RET: target byte = next + offset + Ra, relative to the code start
            // (SHADER_ISA.md: next + offset is 0 in every sample, Ra holds a code offset).
            unsigned ra = unsigned(F(24, 8));
            if (o == 0x150) { F(86, 1); }
            int64_t base = (int64_t(i) + 1) * 16 + off;
            uint32_t byte = op(spv::OpIAdd, tU(), {R(ra), cu(uint32_t(base))});
            target = op(spv::OpShiftRightLogical, tU(), {byte, cu(4)});
        }
        if (dispatch && !term) {
            uint32_t v = target;
            if (cond) v = sel(tU(), cond, target, cu(next_pc_value(i)));
            b.op_void(spv::OpStore, {pc_var, v});
            b.op_void(spv::OpBranch, {l_swmerge});
            term = true;
        }
        end_insn();
        return;
    }
    if (term) { // unreachable code after a terminator within a block
        if (opt.collect) res.status[i] = InsnStatus::Unreached;
        return;
    }
    uint32_t l_then = 0, l_after = 0;
    if (guarded) {
        // Uniform-datapath instructions (ops 0x080..0x0bf) are guarded by uniform predicates: in the
        // game the guard of a ULDC was last written by UISETP 7,012 times, by FSETP 92 times.
        uint32_t c = P(gp, gn, o >= 0x080 && o < 0x0c0);
        l_then = b.id();
        l_after = b.id();
        b.op_void(spv::OpSelectionMerge, {l_after, 0});
        b.op_void(spv::OpBranchConditional, {c, l_then, l_after});
        b.label(l_then);
    }
    if (o == 0x14d) { // EXIT
        if (in->form() != 4) unsup("EXIT form");
        require(87, 3, 7, "EXIT predicate");
        if (guarded) guess("predicated EXIT");
        ret_or_kill(false);
    } else if (o == 0x15b) { // KILL (discard): verified by the header correlation (SHADER_ISA.md)
        if (stage != Stage::Fragment) unsup("KILL outside fragment shaders");
        if (in->form() != 4) unsup("KILL form");
        require(87, 3, 7, "KILL predicate");
        note(NVSH_NOTE_DISCARD);
        ret_or_kill(true);
    } else {
        handle();
    }
    if (guarded) {
        if (!term) b.op_void(spv::OpBranch, {l_after});
        b.label(l_after);
        term = false;
    }
    end_insn();
}

void Tr::analyse_cfg() {
    size_t n = prog.code.size();
    std::vector<bool> leader(n, false);
    leader[0] = true;
    for (size_t i = 0; i + 1 < n; i++) {
        const Insn &x = prog.code[i];
        unsigned o = x.op();
        bool always = x.pred() == PT && !x.pred_neg();
        if (o == 0x147 || o == 0x144) { // BRA, CALL: static target
            dispatch = true;
            int64_t off = int64_t(x.bits(32, 50) << 14) >> 14;
            int64_t t = int64_t(i) + 1 + off / 16;
            if (off % 16 == 0 && t >= 0 && t < int64_t(n)) leader[size_t(t)] = true;
            leader[i + 1] = true;
        }
        if (o == 0x149 || o == 0x150) { // BRX, RET: dynamic target
            dispatch = true;
            leader[i + 1] = true;
        }
        // Code after an unconditional transfer can only be reached by a jump: a leader. This
        // also gives the targets of jump tables (switch cases) and return points.
        if (always && (o == 0x147 || o == 0x149 || o == 0x150 || o == 0x14d || o == 0x15b)) leader[i + 1] = true;
    }
    block_of.assign(n, -1);
    int nb = 0;
    for (size_t i = 0; i < n; i++)
        if (leader[i]) block_of[i] = nb++;
}

void Tr::emit_code() {
    size_t n = prog.code.size();
    // Vertex-stage outputs start as (0, 0, 0, 1), as on NVIDIA hardware: shaders often write only
    // some components (a full-screen pass writes position x and y only and relies on w = 1).
    // UNVERIFIED as a rule; observed in the game's full-screen vertex shader (SHADER_ISA.md).
    if (stage != Stage::Fragment) {
        uint32_t init = op(spv::OpCompositeConstruct, tV4F(), {cf(0), cf(0), cf(0), cf(1)});
        if (v_pos) b.op_void(spv::OpStore, {v_pos, init});
        for (unsigned g = 0; g < 32; g++)
            if (out_generic[g]) b.op_void(spv::OpStore, {out_generic[g], init});
    }
    if (!dispatch) {
        term = false;
        for (size_t i = 0; i + 1 < n; i++) {
            if (term) {
                if (opt.collect && !is_nop(prog.code[i])) res.status[i] = InsnStatus::Unreached;
                continue;
            }
            emit_one(i);
        }
        if (!term) {
            if (stage == Stage::Fragment) emit_fs_outputs();
            b.op_void(spv::OpReturn, {});
        }
        return;
    }
    note(NVSH_NOTE_DISPATCH_LOOP);
    pc_var = b.id();
    Builder::emit(locals, spv::OpVariable, {b.t_ptr(spv::Function, tU()), pc_var, spv::Function, cu(0)});
    if (opt.debug_names) b.name(pc_var, "pc");
    l_header = b.id();
    l_cont = b.id();
    l_merge = b.id();
    l_swmerge = b.id();
    uint32_t l_dispatch = b.id(), l_default = b.id();
    b.op_void(spv::OpBranch, {l_header});
    b.label(l_header);
    b.op_void(spv::OpLoopMerge, {l_merge, l_cont, 0});
    b.op_void(spv::OpBranch, {l_dispatch});
    b.label(l_dispatch);
    uint32_t pcv = op(spv::OpLoad, tU(), {pc_var});
    // Case labels.
    std::vector<std::pair<uint32_t, size_t>> blocks; // (label, first instruction)
    for (size_t i = 0; i + 1 < n; i++)
        if (block_of[i] >= 0) blocks.push_back({b.id(), i});
    std::vector<uint32_t> sw = {pcv, l_default};
    for (size_t k = 0; k < blocks.size(); k++) {
        sw.push_back(uint32_t(blocks[k].second));
        sw.push_back(blocks[k].first);
    }
    b.op_void(spv::OpSelectionMerge, {l_swmerge, 0});
    b.op_void(spv::OpSwitch, sw);
    for (size_t k = 0; k < blocks.size(); k++) {
        b.label(blocks[k].first);
        term = false;
        size_t end = k + 1 < blocks.size() ? blocks[k + 1].second : n - 1;
        for (size_t i = blocks[k].second; i < end; i++) emit_one(i);
        if (!term) jump_to(k + 1 < blocks.size() ? uint32_t(blocks[k + 1].second) : 0xffffffffu);
    }
    // Default: a pc that names no block (falls off the end): leave the loop.
    b.label(l_default);
    b.op_void(spv::OpBranch, {l_merge});
    b.label(l_swmerge);
    b.op_void(spv::OpBranch, {l_cont});
    b.label(l_cont);
    b.op_void(spv::OpBranch, {l_header});
    b.label(l_merge);
    if (stage == Stage::Fragment) emit_fs_outputs();
    b.op_void(spv::OpReturn, {});
}

TranslateResult Tr::run() {
    stage = prog.sph.stage();
    size_t n = prog.code.size();
    if (opt.collect) {
        res.status.assign(n, InsnStatus::Ok);
        res.reason.assign(n, "");
    }
    if (prog.compute) stage = Stage::Compute;
    if (stage != Stage::Vertex && stage != Stage::Fragment && stage != Stage::Compute) {
        res.error = std::string(stage_name(stage)) + " shaders not supported yet";
        if (opt.collect) res.status.assign(n, InsnStatus::Unsupported);
        return res;
    }
    b.capability(spv::CapShader);
    glsl = b.id();
    b.emit(b.imports, spv::OpExtInstImport, b.cat({glsl}, Builder::str("GLSL.std.450")));
    b.emit(b.imports, spv::OpMemoryModel, {0, 1}); // Logical, GLSL450
    if (stage != Stage::Compute && !declare_interface() && !opt.collect) return res;
    analyse_cfg();
    scan_ssbo_bases();
    scan_reg_facts();
    emit_code();
    if (global_fail) return res;
    finish_banks();
    for (unsigned k = 0; k < 32; k++)
        if (ssbo_struct[k] && !(ssbo_written >> k & 1)) b.member_decorate(ssbo_struct[k], 0, spv::NonWritable);
    res.ssbo_written = ssbo_written;

    uint32_t fn = b.id(), label = b.id();
    std::vector<uint32_t> func;
    Builder::emit(func, spv::OpFunction, {b.t_void(), fn, 0, b.t_fn(b.t_void())});
    Builder::emit(func, spv::OpLabel, {label});
    func.insert(func.end(), locals.begin(), locals.end());
    func.insert(func.end(), b.body.begin(), b.body.end());
    Builder::emit(func, spv::OpFunctionEnd, {});
    b.body = std::move(func);

    uint32_t model = stage == Stage::Vertex ? spv::Vertex : stage == Stage::Compute ? spv::GLCompute : spv::Fragment;
    b.emit(b.entry, spv::OpEntryPoint, b.cat(b.cat({model, fn}, Builder::str("main")), iface));
    if (stage == Stage::Compute) {
        // Workgroup size: specialization constants 0, 1, 2 (default 1), the WorkgroupSize built-in.
        b.emit(b.exec, spv::OpExecutionMode, {fn, 17, 1, 1, 1}); // LocalSize (overridden below)
        uint32_t sz[3];
        for (unsigned k = 0; k < 3; k++) {
            sz[k] = b.id();
            Builder::emit(b.types, spv::OpSpecConstant, {tU(), sz[k], 1});
            b.decorate(sz[k], spv::SpecId, {k});
        }
        uint32_t wg = b.id();
        Builder::emit(b.types, spv::OpSpecConstantComposite, {b.t_vec(tU(), 3), wg, sz[0], sz[1], sz[2]});
        b.decorate(wg, spv::BuiltIn, {spv::WorkgroupSize});
    }
    if (stage == Stage::Fragment) {
        b.emit(b.exec, spv::OpExecutionMode, {fn, 7}); // OriginUpperLeft
        if (v_depth) b.emit(b.exec, spv::OpExecutionMode, {fn, 12}); // DepthReplacing
    }
    if (opt.debug_names) b.name(fn, "main");
    res.words = b.finish(opt.spirv_version);
    res.ok = true;
    return res;
}

} // namespace

TranslateResult translate(const Program &prog, const TranslateOptions &opt) {
    Tr t(prog, opt);
    return t.run();
}

uint64_t program_hash(const Program &prog, const uint8_t *bytes) {
    size_t n = prog.code_offset() + prog.code.size() * 16;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ bytes[i]) * 1099511628211ull;
    return h;
}

} // namespace nvsh

// ---------------------------------------------------------------------------------------------
// C interface (nvsh.h).

extern "C" uint32_t nvsh_translate(const NvshInput *in, NvshOutput *out) {
    std::memset(out, 0, sizeof *out);
    out->error_index = -1;
    auto msg = [&](const std::string &m) { std::snprintf(out->message, sizeof out->message, "%s", m.c_str()); };
    nvsh::Program p;
    std::string err;
    bool compute = in && in->stage == NVSH_STAGE_COMPUTE;
    bool parsed = in && in->code &&
                  (compute ? nvsh::parse_compute_program(static_cast<const uint8_t *>(in->code), in->code_size, p, err)
                           : nvsh::parse_program(static_cast<const uint8_t *>(in->code), in->code_size, p, err));
    if (!parsed) {
        msg(in && in->code ? err : "no code");
        return out->status = NVSH_BAD_INPUT;
    }
    static const nvsh::Stage stages[] = {nvsh::Stage::Vertex, nvsh::Stage::TessControl, nvsh::Stage::TessEval,
                                         nvsh::Stage::Geometry, nvsh::Stage::Fragment, nvsh::Stage::Compute};
    nvsh::Stage s = compute ? nvsh::Stage::Compute : p.sph.stage();
    out->stage = s == nvsh::Stage::Vertex ? NVSH_STAGE_VERTEX : s == nvsh::Stage::TessControl ? NVSH_STAGE_TESS_CONTROL
               : s == nvsh::Stage::TessEval ? NVSH_STAGE_TESS_EVAL : s == nvsh::Stage::Geometry ? NVSH_STAGE_GEOMETRY
               : s == nvsh::Stage::Compute ? NVSH_STAGE_COMPUTE : NVSH_STAGE_FRAGMENT;
    out->code_bytes = p.code_offset() + p.code.size() * 16;
    out->code_hash = nvsh::program_hash(p, static_cast<const uint8_t *>(in->code));
    if (in->stage != NVSH_STAGE_ANY && (in->stage > NVSH_STAGE_COMPUTE || stages[in->stage] != s)) {
        msg("stage mismatch with the program header");
        return out->status = NVSH_BAD_INPUT;
    }
    nvsh::TranslateOptions opt;
    opt.strict = (in->flags & NVSH_FLAG_STRICT) != 0;
    opt.debug_names = (in->flags & NVSH_FLAG_NO_DEBUG_NAMES) == 0;
    if (in->spirv_version) opt.spirv_version = in->spirv_version;
    if (in->texture_binding_base) opt.texture_binding_base = in->texture_binding_base;
    if (in->driver_cbuf_binding_base) opt.driver_cbuf_binding_base = in->driver_cbuf_binding_base;
    nvsh::TranslateResult r = nvsh::translate(p, opt);
    out->notes = r.notes;
    out->error_index = r.error_index;
    msg(r.error);
    if (!r.ok) return out->status = NVSH_UNSUPPORTED;
    out->words = static_cast<uint32_t *>(std::malloc(r.words.size() * 4));
    if (!out->words) {
        msg("out of memory");
        return out->status = NVSH_UNSUPPORTED;
    }
    std::memcpy(out->words, r.words.data(), r.words.size() * 4);
    out->word_count = r.words.size();
    for (auto &v : r.inputs)
        if (out->input_count < NVSH_MAX_VARYINGS) out->inputs[out->input_count++] = {v.location, v.mask, v.interp};
    for (auto &v : r.outputs)
        if (out->output_count < NVSH_MAX_VARYINGS) out->outputs[out->output_count++] = {v.location, v.mask, v.interp};
    out->builtin_inputs = r.builtin_inputs;
    out->builtin_outputs = r.builtin_outputs;
    for (auto &c : r.cbufs)
        if (out->cbuf_count < NVSH_MAX_CBUFS) out->cbufs[out->cbuf_count++] = {c.bank, c.binding, c.size, c.dynamic ? 1u : 0u};
    for (auto &t : r.textures)
        if (out->texture_count < NVSH_MAX_TEXTURES)
            out->textures[out->texture_count++] = {t.binding, t.handle_bank, t.handle_offset, t.dim, t.flags};
    out->ssbo_mask = r.ssbo_mask;
    out->ssbo_written = r.ssbo_written;
    for (auto &t : r.images)
        if (out->image_count < NVSH_MAX_IMAGES)
            out->images[out->image_count++] = {t.binding, t.handle_bank, t.handle_offset, t.dim, t.flags};
    return out->status = r.unverified ? NVSH_OK_UNVERIFIED : NVSH_OK;
}

extern "C" void nvsh_output_free(NvshOutput *out) {
    if (!out) return;
    std::free(out->words);
    out->words = nullptr;
    out->word_count = 0;
}
