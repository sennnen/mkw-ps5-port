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
#include <functional>
#include <initializer_list>
#include <map>

#include "internal.h"
#include "nvsh.h"
#include "spirv.h"

namespace nvsh {

namespace {

using spv::Builder;
constexpr unsigned URZ = 63;

// Storage-buffer base: slot -2 no information yet, -1 not a base. `hi`: the register holds the high
// word of the slot's address (plus a carry) rather than the low word plus `off`.
// `guard`: -1, or the register holds this only if predicate (guard & 7) negated by (guard & 8)
// was true at the write (a predicated write; uses under the same guard may rely on it).
// `dyn`: the offset is not known (uniform registers only; general registers always): at the
// access it is the register minus the table's low word. Slot -3: not a base but the known constant
// `off` (uniform registers set by UMOV, used to see through multiplications by 1).
struct Base {
    int slot = -2;
    int64_t off = 0;
    bool hi = false;
    int guard = -1;
    bool dyn = false;
    bool operator==(const Base &o) const {
        return slot == o.slot && off == o.off && hi == o.hi && guard == o.guard && dyn == o.dyn;
    }
};
// Base-tracking state: uniform registers UR0..UR62 at 0..62, then general registers R0..R254.
constexpr unsigned BASE_R0 = 63, BASE_N = 63 + 255;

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
    std::vector<std::vector<Base>> base_in;  // per block: register -> base (BASE_R0 / BASE_N)
    std::vector<size_t> block_start;
    void base_step(const Insn &x, Base *st) const;
    void base_step_r(const Insn &x, Base *st) const;
    Base base_here(unsigned index);
    unsigned table_off(unsigned slot) const;
    int pair_slot(unsigned ra);
    bool mem_address(bool uniform, unsigned ub, unsigned ra, int32_t imm, const char *what, unsigned &slot, uint32_t &byte);
    uint32_t ssbo_var[32] = {0}, ssbo_struct[32] = {0};
    uint32_t ssbo_written = 0;
    void scan_ssbo_bases();
    uint32_t ssbo(unsigned slot);
    int table_slot(unsigned bank, unsigned off, unsigned size) const;
    int ssbo_slot_of(unsigned ub, int64_t &add, bool &dyn);
    uint32_t ssbo_word_ptr(unsigned slot, uint32_t word);
    // Compute (D-040): workgroup size and shared memory size are specialization constants 0..2
    // and 3 (in 32-bit words), set by the runtime from the program's NVN control section.
    uint32_t v_lid = 0, v_wgid = 0, v_lane = 0, v_ltmask = 0;
    uint32_t shared_var = 0;
    uint32_t shared_ptr(uint32_t word);
    struct Img { unsigned bank, offset, dim; uint32_t var, type; bool atomic; };
    std::vector<Img> images;
    uint32_t image_var(unsigned bank, unsigned offset, unsigned dim, uint32_t &type, bool atomic = false);
    void h_sured();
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
    uint32_t global(uint32_t sc, uint32_t type, const std::string &name, uint32_t init = 0) {
        uint32_t v = b.id();
        if (init) Builder::emit(b.vars, spv::OpVariable, {b.t_ptr(sc, type), v, sc, init});
        else Builder::emit(b.vars, spv::OpVariable, {b.t_ptr(sc, type), v, sc});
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
    void h_ldl_stl(bool load);
    uint32_t local_mem = 0;
    unsigned local_words = 0;
    // Constant registers (rconst_step): per block, general register -> constant value; -2 no
    // information yet, -1 not a constant. Texture offsets must be constants in SPIR-V.
    std::vector<std::vector<int64_t>> rconst_in;
    void rconst_step(const Insn &x, int64_t *st) const;
    void scan_reg_consts();
    int64_t reg_const(unsigned r);
    void h_lds_sts(bool load);
    void h_stg();
    void h_suld_sust(bool load);
    void h_bar();
    void h_membar();
    void h_atom_global(bool ret);
    void h_match();
    void h_shfl();
    void h_vote(bool uni);
    void h_ubrev_uflo(bool flo);
    uint32_t flo_value(uint32_t v, bool sgn, bool sh);
    void h_s2ur();
    void h_uldc_indexed();
    void h_redux();
    void h_imad_hi();
    void h_uimad_wide();
    void h_hadd2_f32();
    void h_f2fp();
    uint32_t lane_id();
    // D-046 batch.
    void h_fswzadd();
    void h_isetp_ex(bool uni, uint32_t a, uint32_t bb);
    void h_ipa_indexed();
    void h_hsetp2();
    uint32_t half_lane(uint32_t packed, unsigned swz, unsigned lane);
    uint32_t out_default = 0;        // the vec4 (0, 0, 0, 1) vertex outputs start as
    uint32_t v4_default() {
        if (!out_default) {
            uint32_t t = tV4F(), z = cf(0), o = cf(1);
            out_default = b.id();
            Builder::emit(b.types, 44, {t, out_default, z, z, z, o});  // OpConstantComposite
        }
        return out_default;
    }
    std::vector<size_t> ret_points;  // instructions RET may return to (find_ret_points)
    bool ret_known = false;
    void find_ret_points();
    uint32_t texture_var(unsigned bank, unsigned offset, unsigned dim, unsigned flags, uint32_t &si_type);

    // ---- task and mesh programs (D-045) ----
    bool meshlike() const { return stage == Stage::Mesh || stage == Stage::Task; }
    bool cslike() const { return stage == Stage::Compute || meshlike(); }
    uint32_t ms_spec[10] = {0};
    uint32_t spec(unsigned id, uint32_t def);
    uint32_t wg_array(uint32_t elem, uint32_t len, uint32_t sc, const char *name);
    uint32_t wg_scalar(const char *name);
    void store_checked(uint32_t var, uint32_t sc, uint32_t index, uint32_t len, uint32_t value);
    uint32_t ms_isbe = 0, ms_idx = 0, ms_count = 0, ms_payload = 0, ms_tri = 0, v_lidx = 0;
    uint32_t ms_pp[NVSH_MESH_PERPRIM] = {0};
    unsigned ms_pp_base = 0;
    struct MSlot { uint32_t var; unsigned comp; };
    std::vector<MSlot> ms_vslots;  // per-vertex output slots in address order (position, generics)
    bool declare_mesh_interface();
    uint32_t ms_wgid();
    uint32_t ms_payload_word(uint32_t word);  // value of payload word `word` (clamped)
    void h_mesh_load();
    void h_mesh_store();
    void ms_loop(uint32_t var, uint32_t start, uint32_t end, uint32_t step, const std::function<void(uint32_t)> &body);
    uint32_t emit_mesh_main(uint32_t body_fn, std::vector<uint32_t> &mlocals);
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
                // Components the program never stores (on some path, or at all: the header's map is
                // per component) read as (0, 0, 0, 1) in the next stage instead of being undefined
                // (D-046; the default is the other NVN 2 port's finding, UNVERIFIED for this title).
                uint32_t v = global(spv::Output, tV4F(), "out" + std::to_string(g), v4_default());
                b.decorate(v, spv::Location, {g});
                out_generic[g] = v;
                res.outputs.push_back({g, omask, 0});
            }
        }
        // The runtime retypes inputs fed by integer formats to uvec4 / ivec4 (D-046,
        // nvsh_vinput.h): the types it needs must exist in the module.
        if (!in_generic.empty()) {
            for (uint32_t t : {tU(), tI()}) { b.t_ptr(spv::Input, b.t_vec(t, 4)); b.t_ptr(spv::Input, t); }
            // ...and makes inputs without a vertex attribute Private variables holding (0, 0, 0, 1).
            b.t_ptr(spv::Private, tV4F());
            b.t_ptr(spv::Private, tF());
            v4_default();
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
        if (form != 4 && form != 6) { unsup("UMOV form"); return; }
        guess("UMOV");
        if (form == 6) {  // UMOV URd, URb: URb at 32..37, bit 91 set (seen with URb = URZ)
            require(91, 1, 1, "UMOV without bit 91");
            setUR(unsigned(F(16, 6)), UR(unsigned(F(32, 6))));
            return;
        }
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
        // NaN-ignoring (D-046): a NaN saturates to 0, where FClamp would be undefined. UNVERIFIED
        // that the hardware does the same; it is the rule FMNMX follows.
        r = ext(tF(), spv::NMin, {ext(tF(), spv::NMax, {r, cf(0)}), cf(1)});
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
    if (Bt(72)) { h_isetp_ex(uni, a, bb); return; }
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
    // Selected as raw words (D-046): negate and abs only touch the sign bit, so the select needs no
    // float-typed value, and NaN payloads, infinities and integer patterns (27,663 of the game's
    // 33,349 FSEL have no modifier at all and are plain moves) pass through bit for bit on every
    // driver. Same result as the float select for ordinary numbers.
    auto wmod = [&](uint32_t v, bool neg, bool abs) {
        if (abs) v = op(spv::OpBitwiseAnd, tU(), {v, cu(0x7fffffffu)});
        if (neg) v = op(spv::OpBitwiseXor, tU(), {v, cu(0x80000000u)});
        return v;
    };
    uint32_t a = wmod(R(unsigned(F(24, 8))), Bt(72), Bt(73));
    uint32_t bb = slot32();
    if (slot32_has_mods()) bb = wmod(bb, Bt(63), Bt(62));
    setR(rd, sel(tU(), Pp(), a, bb));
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
    // .X (bit 74): add the carry-in predicate at 87..90, as IADD3.X (seen: IMAD.X Rd, RZ, RZ,
    // c[0][T + 4], Pn, the high word of a 64-bit address whose low word set Pn).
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

// LEA (and ULEA, op 0x091: the uniform form, URd 16..21, URa 24..29, URc 64..69, bit 91 set; seen
// as ULEA URd, URa, imm, sh and ULEA.HI URd, URa, imm, URZ, sh in the game).
void Tr::h_lea(bool uni) {
    unsigned form = in->form();
    if (uni ? (form != 1 && form != 4) : (form != 1 && form != 4 && form != 5 && form != 6)) { unsup("LEA form"); return; }
    guess(uni ? "ULEA" : "LEA");
    if (uni) require(91, 1, 1, "ULEA without bit 91");
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    uint32_t a = uni ? UR(unsigned(F(24, 6))) : R(unsigned(F(24, 8)));
    uint32_t bb = slot32(uni);
    if (form == 1 && Bt(63)) bb = op(spv::OpSNegate, tU(), {bb});
    if (Bt(72)) a = op(spv::OpSNegate, tU(), {a});
    bool sx = Bt(73);
    if (Bt(74)) { unsup("LEA bit 74 (.X?)"); return; }
    unsigned sh = unsigned(F(75, 5));
    bool hi = Bt(80);
    unsigned co = unsigned(F(81, 3));
    require(87, 4, 0xf, "LEA carry-in");
    uint32_t r;
    unsigned rcz = uni ? URZ : RZ;
    unsigned rcf = uni ? unsigned(F(64, 6)) : unsigned(F(64, 8));
    if (uni && co != PT) { unsup("ULEA carry-out"); return; }
    if (!hi) {
        if (sx) { unsup("LEA bit 73 without .HI"); return; }
        if (rcf != rcz) { unsup("LEA with a high register but no .HI"); return; }
        r = op(spv::OpShiftLeftLogical, tU(), {a, cu(sh)});
    } else if (sx) {
        // .HI.SX32 (bit 73, high register RZ): the high word is Ra's sign, i.e. Ra >> (32 - sh)
        // arithmetic. Seen as the rounding step of a signed division by 2^k (SHF / LOP3 / IADD3
        // then LEA.HI.SX32 with sh = 32 - k).
        guess("LEA.HI.SX32 (bit 73)");
        if (rcf != rcz) { unsup("LEA.HI.SX32 with a high register"); return; }
        r = op(spv::OpShiftRightArithmetic, tU(), {a, cu(sh ? 32 - sh : 31)});
    } else {
        uint32_t c = uni ? UR(rcf) : R(rcf);
        uint32_t t64 = b.t_uint64();
        uint32_t v = op(spv::OpBitwiseOr, t64, {op(spv::OpShiftLeftLogical, t64, {op(spv::OpUConvert, t64, {c}), b.constant64(32)}),
                                                op(spv::OpUConvert, t64, {a})});
        v = op(spv::OpShiftRightLogical, t64, {v, b.constant64(32 - sh)});
        r = op(spv::OpUConvert, tU(), {v});
    }
    uint32_t sum = op(spv::OpIAdd, tU(), {r, bb});
    if (co != PT) {
        // Carry out of the 32-bit add (seen: LEA Rd, Pn, Ra, c[0][T], sh, the low word of a 64-bit
        // address; IADD3.X / IMAD.X adds Pn into the high word).
        guess("LEA carry-out predicate");
        if (hi || in->bit(72) || (in->form() == 1 && in->bit(63))) { unsup("LEA carry-out with .HI or negation"); return; }
        setP(co, op(spv::OpULessThan, tB(), {sum, r}));
    }
    if (uni) setUR(rd, sum); else setR(rd, sum);
}

void Tr::h_shf(bool uni) {
    unsigned form = in->form();
    if (uni ? (form != 1 && form != 4) : (form != 1 && form != 2 && form != 4 && form != 5 && form != 6)) { unsup("SHF form"); return; }
    guess(uni ? "USHF" : "SHF");
    if (uni) require(91, 1, 1, "USHF without bit 91");
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    uint32_t lo = uni ? UR(unsigned(F(24, 6))) : R(unsigned(F(24, 8)));
    uint32_t s = slot32(uni);
    uint32_t hiv = uni ? UR(unsigned(F(64, 6))) : R(unsigned(F(64, 8)));
    // Form 2 (49 in the game): the immediate is the high word and the shift is the register at
    // 64..71, as FFMA's forms 2/3 swap their operands: `SHF.L.U32.HI R9, RZ, R9, 0xf` after
    // `R9 = lane & ~3` makes the lane mask of a quad (0xf << R9).
    if (form == 2) {
        guess("SHF form 2: immediate high word, shift at 64..71");
        std::swap(s, hiv);
    }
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

// POPC / FLO: form 1 register operand, form 6 uniform register (bit 91 set; seen as POPC / FLO of
// a VOTEU ballot).
void Tr::h_popc() {
    if (in->form() != 1 && in->form() != 6) { unsup("POPC form"); return; }
    guess("POPC");
    unsigned rd = unsigned(F(16, 8));
    uint32_t v = slot32();
    if (Bt(63)) v = op(spv::OpNot, tU(), {v});
    setR(rd, op(spv::OpBitCount, tU(), {v}));
}

// Find leading one: bit position (-1 if none), or with .SH (bit 74) the shift amount that moves it
// to bit 31 (31 - position; -1 if none), as PTX bfind.shiftamt.
uint32_t Tr::flo_value(uint32_t v, bool sgn, bool sh) {
    uint32_t pos = ext(tU(), sgn ? spv::FindSMsb : spv::FindUMsb, {v});
    if (!sh) return pos;
    uint32_t none = op(spv::OpIEqual, tB(), {pos, cu(0xffffffffu)});
    return sel(tU(), none, pos, op(spv::OpISub, tU(), {cu(31), pos}));
}

void Tr::h_flo() {
    if (in->form() != 1 && in->form() != 6) { unsup("FLO form"); return; }
    guess("FLO");
    unsigned rd = unsigned(F(16, 8));
    uint32_t v = slot32();
    bool sgn = Bt(73), sh = Bt(74);
    if (sh) guess("FLO.SH (bit 74)");
    require(81, 3, 7, "FLO predicate output");
    setR(rd, flo_value(v, sgn, sh));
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
    if (in->form() == 2) { h_ipa_indexed(); return; }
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
    uint32_t ms = flags & NVSH_TEXF_MULTISAMPLE ? 1u : 0u;
    uint32_t img = b.type({tF(), spv_dim[dim], shadow ? 1u : 0u, arr ? 1u : 0u, ms, 1, 0}, spv::OpTypeImage);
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
    // (TLD4 only, 6 in the game): four per-texel offsets in a register pair (D-046).
    bool aoffi = Bt(76);
    // Bit 77 (D-046): TLD4 with per-texel offsets (textureGatherOffsets); see the gather below.
    bool ptp = Bt(77);
    if (ptp && kind != 1) { unsup(std::string(name) + " bit 77"); return; }
    if (aoffi && kind != 0) { unsup(std::string(name) + " texel offset (bit 76)"); return; }
    bool dc = Bt(78);
    if (ptp && (dc || aoffi)) { unsup("TLD4 per-texel offsets with depth compare or a single offset"); return; }
    if (aoffi && dc) { unsup("TEX texel offset with depth compare (value order unknown)"); return; }
    // Bit 79 (TEX, 3 in the game, D-046): results as packed halves, see the end.
    bool f16 = Bt(79);
    if (f16 && (kind != 0 || dc)) { unsup(std::string(name) + " bit 79"); return; }
    if (kind == 3) require(80, 12, 0, "TMML bits 80..91");
    else {
        require(81, 3, 7, "TEX predicate output");
        require(84, 1, 1, "TEX bit 84");
    }
    unsigned lod = 0, comp = 0;
    if (kind == 0 || kind == 2) lod = unsigned(F(87, 3));
    if (kind == 1) { comp = unsigned(F(87, 2)); if (F(89, 1)) { unsup("TLD4 bit 89"); return; } }
    if (kind != 3) F(90, 1); // derivative / dependency hint: no effect on the result (unverified)
    // TLD bit 78 (D-046): multisample fetch (TLD.MS), the sample index one more value after the
    // coordinates. 14 in 3 fragment programs: 2D, level 0 (LOD mode 1), the four or eight samples
    // fetched with indices 0, 1, 2, ... in Rb and averaged x 1/n (MSAA resolves).
    bool ms = kind == 2 && dc;
    if (ms) {
        guess("TLD bit 78 as a multisample fetch");
        dc = false;
        if (lod != 1 || arr || dimf != 1) { unsup("TLD.MS other than 2D level 0"); return; }
    }
    if (kind == 3 && dc) { unsup(std::string(name) + " depth compare"); return; }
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
    unsigned slot = 0, total = ncoordregs + (has_lod ? 1 : 0) + (aoffi ? 1 : 0) + (dc ? 1 : 0) + (ptp ? 2 : 0) + (ms ? 1 : 0);
    unsigned regs[6];
    unsigned nregs = 0;
    unsigned nra = std_pack ? (total + 1) / 2 : ncoordregs;
    if (nra > total) nra = total;
    if (nra > 4) { unsup(std::string(name) + " coordinate packing"); return; }
    for (unsigned k = 0; k < nra; k++) regs[nregs++] = ra == RZ ? RZ : ra + k;
    for (unsigned k = 0; nregs < total && k < 2; k++) regs[nregs++] = rb == RZ ? RZ : rb + k;
    if (total > nregs || total > 6) { unsup(std::string(name) + " coordinate packing"); return; }
    auto next = [&]() { return regs[slot++]; };
    unsigned flags = (arr ? NVSH_TEXF_ARRAY : 0) | (dc ? NVSH_TEXF_SHADOW : 0) | (kind == 2 ? NVSH_TEXF_FETCH : 0) |
                     (ms ? NVSH_TEXF_MULTISAMPLE : 0);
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
        if (ms) result = op(spv::OpImageFetch, tV4F(), {img, coord, 0x40, asI(R(next()))});  // Sample
        else result = op(spv::OpImageFetch, tV4F(), {img, coord, 2, lv});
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
            int64_t packed = ro == RZ ? 0 : reg_const(ro);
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
        if (kind == 1 && ptp) {
            // TLD4 per-texel offsets (bit 77; 6 in 3 fragment programs of the game, all 2D, no depth
            // compare): the two registers after the coordinates hold four (x, y) offsets as signed
            // bytes, x0 y0 x1 y1 in the first, x2 y2 x3 y3 in the second (the game loads them as
            // constants: 0xff0000ff, 0x01000001 = (-1,0) (0,-1) (1,0) (0,1), a cross; 0xfe0000fe, 0 =
            // (-2,0) (0,-2) (0,0) (0,0)). Result k = the i0j0 texel (gather component w) of the
            // footprint at offset k, as GLSL textureGatherOffsets: four gathers with ConstOffset,
            // which needs no extended-gather support (UNVERIFIED reading, D-046).
            guess("TLD4 per-texel offsets (bit 77)");
            if (dim != NVSH_TEX_2D) { unsup("TLD4 per-texel offsets outside 2D"); return; }
            unsigned r0 = next(), r1 = next();
            int64_t w0 = r0 == RZ ? 0 : reg_const(r0), w1 = r1 == RZ ? 0 : reg_const(r1);
            if (w0 < 0 || w1 < 0) { unsup("TLD4 per-texel offsets not constants"); return; }
            uint64_t all = uint64_t(w0) | uint64_t(w1) << 32;
            std::vector<uint32_t> texels;
            for (unsigned k = 0; k < 4; k++) {
                int32_t ox = int8_t(uint8_t(all >> (16 * k))), oy = int8_t(uint8_t(all >> (16 * k + 8)));
                uint32_t offc = b.id();
                Builder::emit(b.types, 44, {b.t_vec(tI(), 2), offc, b.c_int(ox), b.c_int(oy)});  // OpConstantComposite
                uint32_t g = op(spv::OpImageGather, tV4F(), {si, coord, b.c_int(int(comp)), 8, offc});
                texels.push_back(op(spv::OpCompositeExtract, tF(), {g, 3}));
            }
            result = op(spv::OpCompositeConstruct, tV4F(), texels);
        } else if (kind == 1) {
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
    if (f16) {
        // TEX bit 79: the enabled components rounded to half and packed two per register, Rd then
        // Rc, low half first (from the game's code: mask 0xf to Rd, Rc, then HADD2.F32 of Rd.H0,
        // Rd.H1, Rc.H0 as colour and Rc.H1 as the alpha tested for discard; mask 0x8 to Rd, then
        // Rd.H0 alpha-tested). A lone last component leaves the high half 0 (not seen).
        guess("TEX bit 79 as packed half results");
        std::vector<uint32_t> vals;
        for (unsigned k = 0; k < 4; k++)
            if (mask >> k & 1) vals.push_back(op(spv::OpCompositeExtract, tF(), {result, k}));
        unsigned dsth[2] = {rd, rc};
        for (unsigned j = 0; 2 * j < vals.size(); j++) {
            uint32_t hi = 2 * j + 1 < vals.size() ? vals[2 * j + 1] : cf(0);
            uint32_t pair = op(spv::OpCompositeConstruct, b.t_vec(tF(), 2), {vals[2 * j], hi});
            setR(dsth[j], ext(tU(), 58, {pair}));  // GLSL.std.450 PackHalf2x16
        }
        return;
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

// Storage-buffer bases (D-038, D-040): which registers hold the address of storage-buffer slot i
// (plus something) at each block's start. A forward dataflow over the blocks.
// Uniform registers: ULDC.64 from the bank-0 table makes a base (the low word; the next register
// holds the high word), UIADD3 URd, URa, imm (the low half of a 64-bit add of a constant) moves it;
// UIADD3 / UIMAD / UIMAD.WIDE adding non-base registers to it (a multiplication counts only by a
// UMOV constant 1, as in the game's `UMOV UR6, 1; UIMAD.WIDE UR4, UR6, UR8, UR4`) keep it with an
// unknown offset; any other write to the register (or a disagreement where paths meet) ends it.
// General registers (64-bit register-pair addresses, [Ra.64]): a register holds "the low word of
// slot i's address plus an offset" when an IADD3 / LEA / IMAD / MOV adds the table's low word
// c[0][T] (or such a register) to non-base operands, and "the high word" when the .X form (carry
// in) adds c[0][T + 4] (or such a register). The offset is not tracked: at the access it is the
// register minus c[0][T], whatever the carries were. Any other write ends both.
static bool writes_ur(const Insn &x, unsigned &rd) {
    unsigned o = x.op();
    rd = unsigned(x.bits(16, 6));
    if (o == 0x147 || o == 0x149 || o == 0x144 || o == 0x150) return false;
    return (o >= 0x080 && o < 0x0c0) || o == 0x1c2 || o == 0x1c3 || o == 0x1c4;  // uniform datapath, R2UR, S2UR, REDUX
}
static unsigned pred_writes(const Insn &x);
void Tr::base_step(const Insn &x, Base *st) const {
    base_step_r(x, st);
    unsigned rd;
    if (!writes_ur(x, rd) || rd >= 63) return;
    unsigned o = x.op();
    if (o == 0x0b9) {
        int slot = table_slot(unsigned(x.bits(54, 5)), unsigned(x.bits(38, 16)), unsigned(x.bits(73, 3)));
        st[rd] = slot >= 0 ? Base{slot, 0, false} : Base{-1, 0, false};
        if (x.bits(73, 3) == 5 && rd + 1 < 63) st[rd + 1] = slot >= 0 ? Base{slot, 0, true} : Base{-1, 0, false};
        return;
    }
    if (o == 0x090 && x.form() == 4 && x.bits(64, 6) == URZ && !x.bit(72) && !x.bit(74) && !x.bit(75)) {
        unsigned ra = unsigned(x.bits(24, 6));
        Base src = ra < 63 ? st[ra] : Base{-1, 0, false};
        if (src.slot < 0 || src.hi) st[rd] = Base{-1, 0, false};
        else st[rd] = Base{src.slot, src.off + int64_t(int32_t(uint32_t(x.bits(32, 32)))), false, -1, src.dyn};
        return;
    }
    unsigned f = x.form();
    auto ur = [&](unsigned r) { return r < 63 ? st[r] : Base{-3, 0, false}; };  // URZ: constant 0
    auto is_one = [&](const Base &v) { return v.slot == -3 && v.off == 1; };
    // Sum of the given operands (`neg`: some operand negated): one low-word base and no high-word
    // one -> that base with an unknown offset; one high-word base and no low-word one -> high word.
    auto sum = [&](std::initializer_list<Base> ops, bool neg) {
        int lo = -1, hi = -1, nlo = 0, nhi = 0;
        for (const Base &v : ops) {
            if (v.slot < 0) continue;
            if (v.hi) { hi = v.slot; nhi++; } else { lo = v.slot; nlo++; }
        }
        if (neg || nlo + nhi != 1) return Base{-1, 0, false};
        return nlo ? Base{lo, 0, false, -1, true} : Base{hi, 0, true};
    };
    Base out{-1, 0, false};
    if (o == 0x082 && f == 4) {  // UMOV URd, imm
        out = Base{-3, int64_t(uint32_t(x.bits(32, 32))), false};
    } else if (o == 0x082 && f == 6) {  // UMOV URd, URb
        out = ur(unsigned(x.bits(32, 6)));
    } else if (o == 0x090 && (f == 1 || f == 4)) {  // UIADD3 URd, URa, URb / imm, URc
        Base a = ur(unsigned(x.bits(24, 6))), c = ur(unsigned(x.bits(64, 6)));
        Base bb = f == 1 ? ur(unsigned(x.bits(32, 6))) : Base{-3, 0, false};
        bool neg = (a.slot >= 0 && x.bit(72)) || (bb.slot >= 0 && x.bit(63)) || (c.slot >= 0 && x.bit(75));
        out = sum({a, bb, c}, neg);
    } else if ((o == 0x0a4 || o == 0x0a5) && f == 1) {  // UIMAD(.WIDE) URd, URa, URb, URc
        Base a = ur(unsigned(x.bits(24, 6))), bb = ur(unsigned(x.bits(32, 6))), c = ur(unsigned(x.bits(64, 6)));
        bool by_one = is_one(a) || is_one(bb);
        Base prod = is_one(a) ? bb : is_one(bb) ? a : Base{-1, 0, false};
        if (!by_one && (a.slot >= 0 || bb.slot >= 0)) out = Base{-1, 0, false};  // a base times something
        else if (o == 0x0a5 && prod.slot >= 0 && prod.hi) out = Base{-1, 0, false};
        else out = sum({prod, c}, (c.slot >= 0 && x.bit(75)) || x.bit(74));
    }
    st[rd] = out;
    // 64-bit results: UIMAD.WIDE, indexed ULDC.64.
    if ((o == 0x0a5 || (o == 0x0bb && x.bits(73, 3) == 5)) && rd + 1 < 63) st[rd + 1] = Base{-1, 0, false};
}

// General registers (see above). Instructions this does not model end the bases in their
// destination registers: Rd (bits 16..23) up to Rd + 3 (128-bit results), and for texture
// instructions also the second destination at 64..71.
void Tr::base_step_r(const Insn &x, Base *st) const {
    unsigned o = x.op(), f = x.form();
    unsigned rd = unsigned(x.bits(16, 8));
    Base *R = st + BASE_R0;
    unsigned dummy;
    if (writes_ur(x, dummy)) return;
    if (unsigned pm = pred_writes(x))  // bases that relied on a predicate this may change
        for (unsigned r = 0; r < 255; r++)
            if (R[r].guard >= 0 && (pm >> (R[r].guard & 7) & 1)) R[r] = Base{-1, 0, false};
    switch (o) {  // no general-register destination
    case 0x00b: case 0x00c: case 0x01c: case 0x004: case 0x186: case 0x188: case 0x18e: case 0x19b: case 0x19f:
    case 0x147: case 0x144: case 0x149: case 0x150: case 0x14d: case 0x15b: case 0x11d: case 0x192:
    case 0x1ab: case 0x118: case 0x145: case 0x141: case 0x11a: case 0x122: case 0x187: case 0x142: case 0x034:
        return;
    }
    auto kill = [&](unsigned r) {
        for (unsigned k = 0; k < 4 && r != RZ && r + k < 255; k++) R[r + k] = Base{-1, 0, false};
    };
    // Kind of an operand: 0 not a base, 1 low word of slot s, 2 high word of slot s. A base that
    // holds only under a guard counts only for an instruction with the same guard.
    int guard_here = int(x.pred() | (x.pred_neg() ? 8 : 0));
    auto reg = [&](unsigned r, int &s) -> int {
        if (r >= 255 || R[r].slot < 0) return 0;
        if (R[r].guard >= 0 && R[r].guard != guard_here) return 0;
        s = R[r].slot;
        return R[r].hi ? 2 : 1;
    };
    auto slot32 = [&](int &s) -> int {  // the 32-bit slot operand by form (as Tr::slot32)
        switch (f) {
        case 1: return reg(unsigned(x.bits(32, 8)), s);
        case 3: case 5: {
            unsigned bk = unsigned(x.bits(54, 5)), off = unsigned(x.bits(40, 14)) * 4;
            int t = table_slot(bk, off, 5);
            if (t >= 0) { s = t; return 1; }
            t = off >= 4 ? table_slot(bk, off - 4, 5) : -1;
            if (t >= 0) { s = t; return 2; }
            return 0;
        }
        case 6: {
            unsigned u = unsigned(x.bits(32, 6));
            if (u >= 63 || st[u].slot < 0) return 0;
            s = st[u].slot;
            return st[u].hi ? 2 : 1;
        }
        }
        return 0;
    };
    bool slot_neg = f != 2 && f != 4 && x.bit(63);
    Base out{-1, 0, false};
    bool modelled = true;
    // Result of adding operands of the given kinds (`neg`: some base operand is negated): one
    // low-word base and no high-word one -> low word; with carry in, one high-word base -> high.
    auto sum = [&](const int *k, const int *s, unsigned n, bool carry_in, bool neg) {
        int want = carry_in ? 2 : 1, found = -1;
        for (unsigned i = 0; i < n; i++) {
            if (k[i] == 0) continue;
            if (k[i] != want || found >= 0 || neg) return;
            found = s[i];
        }
        if (found >= 0) out = Base{found, 0, carry_in};
    };
    if (o == 0x010 && (f == 1 || f == 4 || f == 5 || f == 6)) {  // IADD3 Rd, Ra, slot, Rc
        int k[3], s[3] = {0, 0, 0};
        k[0] = reg(unsigned(x.bits(24, 8)), s[0]);
        k[1] = slot32(s[1]);
        k[2] = reg(unsigned(x.bits(64, 8)), s[2]);
        bool neg = (k[0] && x.bit(72)) || (k[1] && slot_neg) || (k[2] && x.bit(75));
        sum(k, s, 3, x.bit(74), neg);
    } else if (o == 0x024 && f >= 1 && f <= 7) {  // IMAD Rd, Ra, Rb, Rc (+ carry with .X, bit 74)
        bool c_slot = f == 2 || f == 3 || f == 7;
        int ka, kb, kc, sa = 0, sb = 0, sc = 0;
        ka = reg(unsigned(x.bits(24, 8)), sa);
        unsigned r64 = unsigned(x.bits(64, 8));
        if (c_slot) { kb = reg(r64, sb); kc = slot32(sc); }
        else { kb = slot32(sb); kc = reg(r64, sc); }
        if (!ka && !kb) {  // a product of non-bases plus a base: still that base
            int k[1] = {kc}, s[1] = {sc};
            sum(k, s, 1, x.bit(74), kc && x.bit(75));
        }
    } else if (o == 0x011 && (f == 1 || f == 4 || f == 5 || f == 6) && !x.bit(80)) {  // LEA Rd, Ra, slot, sh
        int ks, sa = 0, ss = 0;
        int ka = reg(unsigned(x.bits(24, 8)), sa);
        ks = slot32(ss);
        if (!ka && !x.bit(73) && !x.bit(74)) {
            int k[1] = {ks}, s[1] = {ss};
            sum(k, s, 1, false, ks && f == 1 && x.bit(63));
        }
    } else if (o == 0x002 && x.bits(72, 4) == 0xf) {  // MOV Rd, slot
        int ss = 0, ks = slot32(ss);
        if (ks) out = Base{ss, 0, ks == 2};
    } else {
        modelled = false;
    }
    if (!modelled) {
        // Registers written: one for the single-result ALU ops the translator handles, by the size
        // field for loads, else up to four from Rd (and the texture second destination).
        unsigned w = 4;
        switch (o) {
        case 0x002: case 0x020: case 0x021: case 0x023: case 0x108: case 0x00a: case 0x008: case 0x007:
        case 0x009: case 0x017: case 0x012: case 0x010: case 0x024: case 0x011: case 0x019: case 0x013:
        case 0x109: case 0x100: case 0x016: case 0x01a: case 0x045: case 0x106: case 0x107: case 0x119:
        case 0x126: case 0x189: case 0x006: case 0x003: case 0x105: case 0x1a1: case 0x027: case 0x030:
        case 0x03e: case 0x022:
            w = 1;
            break;
        case 0x181: case 0x184: case 0x182: case 0x183: {
            unsigned sz = unsigned(x.bits(73, 3));
            w = sz == 5 ? 2 : sz == 6 ? 4 : 1;
            break;
        }
        case 0x121: w = unsigned(x.bits(74, 2)) + 1; break;  // ALD: count - 1 at 74..75
        case 0x005: w = x.bit(80) ? 2 : 1; break;             // CS2R
        case 0x197: w = unsigned(__builtin_popcount(unsigned(x.bits(72, 4)))); break;  // SULD: mask
        case 0x1a8: w = x.bits(73, 3) == 0 ? 1 : 2; break;    // ATOMG
        }
        unsigned rc = unsigned(x.bits(64, 8)), wc = o >= 0x160 && o <= 0x16f ? 4 : 0;
        if (o == 0x160 || o == 0x163 || o == 0x166 || o == 0x169) {
            // TEX family: the enabled components (mask 72..75) go to Rd, Rd+1, Rc, Rc+1 in order.
            unsigned n = unsigned(__builtin_popcount(unsigned(x.bits(72, 4))));
            w = n < 2 ? n : 2;
            wc = n > 2 ? n - 2 : 0;
        }
        for (unsigned k = 0; k < w && rd != RZ && rd + k < 255; k++) R[rd + k] = Base{-1, 0, false};
        for (unsigned k = 0; k < wc && rc != RZ && rc + k < 255; k++) R[rc + k] = Base{-1, 0, false};
        return;
    }
    if (rd == RZ) return;
    bool guarded = x.pred() != PT || x.pred_neg();
    if (!guarded) { R[rd] = out; return; }
    // Predicated write: the register holds `out` when the guard held, else its old value.
    Base old = R[rd];
    old.guard = -1;
    if (out.slot >= 0 && !(pred_writes(x) >> x.pred() & 1)) {
        Base g = out;
        g.guard = int(x.pred() | (x.pred_neg() ? 8 : 0));
        R[rd] = (R[rd].guard < 0 && old == out) ? out : g;
    } else {
        R[rd] = Base{-1, 0, false};
    }
}

// Predicates an instruction may write, as the handlers translate them: P at 81..83 for the
// compare / logic / add / shuffle families, also 84..86 for FSETP / ISETP / PLOP3 / IADD3; R2P
// any.
static unsigned pred_writes(const Insn &x) {
    unsigned o = x.op(), m = 0;
    switch (o) {
    case 0x004: return 0x7f;
    case 0x00b: case 0x00c: case 0x01c: case 0x010: case 0x034:
        if (x.bits(84, 3) != PT) m |= 1u << x.bits(84, 3);
        [[fallthrough]];
    case 0x012: case 0x011: case 0x189: case 0x1a1:
        if (x.bits(81, 3) != PT) m |= 1u << x.bits(81, 3);
        return m;
    }
    return 0;
}

void Tr::scan_ssbo_bases() {
    size_t n = prog.code.size();
    std::vector<size_t> starts;
    for (size_t i = 0; i < n; i++)
        if (block_of.empty() ? i == 0 : block_of[i] >= 0) starts.push_back(i);
    size_t nb = starts.size();
    base_in.assign(nb, std::vector<Base>(BASE_N));
    auto block_index = [&](size_t insn) { return size_t(block_of.empty() ? 0 : block_of[insn]); };
    for (auto &x : base_in[0]) x = Base{-1, 0, false};  // program start: no register holds a base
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
            } else if (o == 0x149 || o == 0x150) {  // dynamic target: any block (RET: the return points)
                if (o == 0x150 && ret_known) for (size_t t : ret_points) succ.push_back(block_index(t));
                else for (size_t j = 0; j < nb; j++) succ.push_back(j);
                if (always) falls = false;
            } else if ((o == 0x14d || o == 0x15b) && always) {
                falls = false;
            }
        }
        if (falls && k + 1 < nb) succ.push_back(k + 1);
        for (size_t j : succ) {
            bool changed = false;
            for (unsigned r = 0; r < BASE_N; r++) {
                Base &d = base_in[j][r];
                const Base &v = st[r];
                if (v.slot == -2 || d.slot == -1) continue;
                if (d.slot == -2) { d = v; changed = true; }
                else if (!(d == v)) { d = Base{-1, 0, false}; changed = true; }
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
    if (meshlike()) {  // D-045: task table at 0x670, mesh table at 0x770 (UNVERIFIED, see SHADER_ISA.md)
        unsigned t0 = stage == Stage::Task ? 0x670 : 0x770;
        return off >= t0 && off < t0 + 16 * 16 && (off - t0) % 16 == 0 ? int((off - t0) / 16) : -1;
    }
    if (off >= 0x510 && off < 0x510 + 16 * 16 && (off - 0x510) % 16 == 0) return int((off - 0x510) / 16);
    if (off >= 0x100 && off < 0x100 + 16 * 16 && (off - 0x100) % 16 == 0) return 16 + int((off - 0x100) / 16);
    return -1;
}

// Bank-0 offset of the table entry for slot `slot` (inverse of table_slot).
unsigned Tr::table_off(unsigned slot) const {
    if (stage == Stage::Compute) return 0x10 + 16 * slot;
    if (meshlike()) return (stage == Stage::Task ? 0x670 : 0x770) + 16 * slot;
    return slot < 16 ? 0x510 + 16 * slot : 0x100 + 16 * (slot - 16);
}

// Base information of state entry `index` (BASE_R0 / BASE_N) just before the current instruction.
Base Tr::base_here(unsigned index) {
    if (index >= BASE_N || base_in.empty()) return Base{-1, 0, false};
    size_t at = size_t(in - prog.code.data());
    size_t k = size_t(std::upper_bound(block_start.begin(), block_start.end(), at) - block_start.begin()) - 1;
    std::vector<Base> st = base_in[k];
    for (size_t i = block_start[k]; i < at; i++) base_step(prog.code[i], st.data());
    return st[index];
}

// The storage-buffer slot whose address (plus a constant `add`) uniform register `ub` holds at
// the current instruction; -1 if none.
int Tr::ssbo_slot_of(unsigned ub, int64_t &add, bool &dyn) {
    add = 0;
    dyn = false;
    if (ub >= 63) return -1;
    Base bs = base_here(ub);
    if (bs.slot < 0 || bs.hi) return -1;
    add = bs.off;
    dyn = bs.dyn;
    return bs.slot;
}

// The slot whose address register pair Ra:Ra+1 holds (low word plus an offset, high word); -1 if
// none.
int Tr::pair_slot(unsigned ra) {
    if (ra >= 254 || (ra & 1)) return -1;
    Base lo = base_here(BASE_R0 + ra), hi = base_here(BASE_R0 + ra + 1);
    if (lo.slot < 0 || lo.hi || hi.slot != lo.slot || !hi.hi) return -1;
    int g = int(in->pred() | (in->pred_neg() ? 8 : 0));
    if ((lo.guard >= 0 && lo.guard != g) || (hi.guard >= 0 && hi.guard != g)) return -1;
    return lo.slot;
}

// Address of a global-memory access as (storage-buffer slot, byte offset). `uniform`: [Ra + URb +
// imm] with Ra a 32-bit offset (RZ = none); otherwise [Ra.64 + imm], a register pair whose base
// tracking leads to a bank-0 table entry, the offset being Ra - c[0][entry].
bool Tr::mem_address(bool uniform, unsigned ub, unsigned ra, int32_t imm, const char *what, unsigned &slot, uint32_t &byte) {
    if (uniform) {
        int64_t add = 0;
        bool dyn = false;
        int s = ssbo_slot_of(ub, add, dyn);
        if (s < 0) { unsup(std::string(what) + " base not a storage-buffer address"); return false; }
        slot = unsigned(s);
        byte = cu(uint32_t(imm + int32_t(add)));
        if (dyn) {
            guess(std::string(what) + " uniform base plus a register offset, traced to a bank-0 table entry");
            byte = op(spv::OpIAdd, tU(), {op(spv::OpISub, tU(), {UR(ub), cbuf(0, table_off(slot))}), byte});
        }
        if (ra != RZ) byte = op(spv::OpIAdd, tU(), {R(ra), byte});
        return true;
    }
    int s = pair_slot(ra);
    if (s < 0) { unsup(std::string(what) + " 64-bit register address not traced to a storage buffer"); return false; }
    guess(std::string(what) + " register-pair address traced to a bank-0 table entry");
    slot = unsigned(s);
    byte = op(spv::OpISub, tU(), {R(ra), cbuf(0, table_off(slot))});
    if (imm) byte = op(spv::OpIAdd, tU(), {byte, cu(uint32_t(imm))});
    return true;
}

uint32_t Tr::ssbo_word_ptr(unsigned slot, uint32_t word) {
    return op(spv::OpAccessChain, b.t_ptr(spv::StorageBuffer, tU()), {ssbo(slot), b.c_int(0), word});
}

// LDG Rd, [Ra + URb + imm]: a load from storage buffer `slot` when URb holds its address (D-038).
// Fields (from the game's code): Rd 16..23, Ra 24..31 (32-bit offset, RZ = none), URb 32..37,
// signed byte offset 40..63, size 73..75 (3 S16, 4 32, 5 64, 6 128), bit 72 .E (64-bit addressing).
// Form 1 (op 0x381): LDG Rd, [Ra.64 + imm], no URb (bits 32..39 zero), Ra:Ra+1 a 64-bit address.
void Tr::h_ldg() {
    unsigned form = in->form();
    if (form != 4 && form != 1) { unsup("LDG form"); return; }
    guess("LDG as a storage-buffer load");
    unsigned rd = unsigned(F(16, 8)), ra = unsigned(F(24, 8));
    unsigned ub = form == 4 ? unsigned(F(32, 6)) : URZ;
    if (form == 1) require(32, 8, 0, "LDG bits 32..39 without a uniform base");
    int32_t imm = int32_t(uint32_t(F(40, 24)) << 8) >> 8;
    unsigned size = unsigned(F(73, 3));
    F(72, 1);
    F(76, 12);  // caching / scope hints: no effect on a read here
    if (form == 4) {
        F(91, 1);   // set when the base is a uniform register (as on uniform ALU ops)
        if (Bt(90) && ra != RZ) { unsup("LDG bit 90 with an offset register (64-bit Ra?)"); return; }  // set with Ra = RZ
    }
    require(81, 3, 7, "LDG predicate output");
    if (form == 4 && ub >= 63) { unsup("LDG base not a storage-buffer address"); return; }
    if (size < 3 || size > 6) { unsup("LDG size"); return; }
    unsigned slot = 0;
    uint32_t byte = 0;
    if (!mem_address(form == 4, ub, ra, imm, "LDG", slot, byte)) return;
    uint32_t var = ssbo(slot);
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
    if (cslike() && sr >= 0x21 && sr <= 0x23) {
        if (!v_lid) v_lid = builtin(spv::Input, uv3, spv::LocalInvocationId, "local_id");
        setR(rd, op(spv::OpCompositeExtract, tU(), {op(spv::OpLoad, uv3, {v_lid}), sr - 0x21}));
    } else if (cslike() && sr >= 0x25 && sr <= 0x27) {
        if (!v_wgid) v_wgid = builtin(spv::Input, uv3, spv::WorkgroupId, "workgroup_id");
        setR(rd, op(spv::OpCompositeExtract, tU(), {op(spv::OpLoad, uv3, {v_wgid}), sr - 0x25}));
    } else if (sr == 0x00) {
        setR(rd, lane_id());
    } else if (sr == 0x39) {
        b.capability(spv::CapGroupNonUniformBallot);
        note(NVSH_NOTE_SUBGROUP);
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

// The lane id (SubgroupLocalInvocationId; subgroups of 32 lanes are assumed, NVSH_NOTE_SUBGROUP).
uint32_t Tr::lane_id() {
    b.capability(spv::CapGroupNonUniform);
    note(NVSH_NOTE_SUBGROUP);
    if (!v_lane) {
        v_lane = builtin(spv::Input, tU(), spv::SubgroupLocalInvocationId, "lane_id");
        if (stage == Stage::Fragment) b.decorate(v_lane, spv::Flat);
    }
    return op(spv::OpLoad, tU(), {v_lane});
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
// Form 1 (op 0x386): STG [Ra.64 + imm], Rb with no URb (bits 64..69 zero).
// Size 2 (U16, one in the game: the low half of `R & 0xffff`): the half at byte & 2 of its word,
// written with an atomic AND then OR so that the other half, which another invocation may be
// storing, is kept.
void Tr::h_stg() {
    unsigned form = in->form();
    if (form != 4 && form != 1) { unsup("STG form"); return; }
    guess("STG as a storage-buffer store");
    unsigned ra = unsigned(F(24, 8)), rb = unsigned(F(32, 8));
    unsigned ub = form == 4 ? unsigned(F(64, 6)) : URZ;
    if (form == 1) require(64, 6, 0, "STG bits 64..69 without a uniform base");
    int32_t imm = int32_t(uint32_t(F(40, 24)) << 8) >> 8;
    unsigned size = unsigned(F(73, 3));
    F(72, 1);
    F(76, 4);
    require(84, 1, 1, "STG bit 84");
    if (form == 4) {
        if (Bt(90) && ra != RZ) { unsup("STG bit 90 with an offset register (64-bit Ra?)"); return; }
        F(91, 1);
    }
    if (size != 2 && (size < 4 || size > 6)) { unsup("STG size " + std::to_string(size)); return; }
    unsigned slot = 0;
    uint32_t byte = 0;
    if (!mem_address(form == 4, ub, ra, imm, "STG", slot, byte)) return;
    ssbo_written |= 1u << slot;
    uint32_t word = op(spv::OpShiftRightLogical, tU(), {byte, cu(2)});
    if (size == 2) {
        guess("STG.U16 as atomic AND/OR on the containing word");
        uint32_t sh = op(spv::OpShiftLeftLogical, tU(), {op(spv::OpBitwiseAnd, tU(), {byte, cu(2)}), cu(3)});
        uint32_t keep = op(spv::OpNot, tU(), {op(spv::OpShiftLeftLogical, tU(), {cu(0xffff), sh})});
        uint32_t val = op(spv::OpShiftLeftLogical, tU(), {op(spv::OpBitwiseAnd, tU(), {R(rb), cu(0xffff)}), sh});
        uint32_t ptr = ssbo_word_ptr(slot, word);
        op(spv::OpAtomicAnd, tU(), {ptr, cu(spv::ScopeDevice), cu(0), keep});
        op(spv::OpAtomicOr, tU(), {ptr, cu(spv::ScopeDevice), cu(0), val});
        return;
    }
    unsigned n = size == 4 ? 1 : size == 5 ? 2 : 4;
    for (unsigned k = 0; k < n; k++) {
        uint32_t wk = k ? op(spv::OpIAdd, tU(), {word, cu(k)}) : word;
        b.op_void(spv::OpStore, {ssbo_word_ptr(slot, wk), rb == RZ ? cu(0) : R(rb + k)});
    }
}

// Storage images: one per (handle location, dimension), format left to the bound image.
uint32_t Tr::image_var(unsigned bank, unsigned offset, unsigned dim, uint32_t &type, bool atomic) {
    for (auto &m : images)
        if (m.bank == bank && m.offset == offset && m.dim == dim && m.atomic == atomic) { type = m.type; return m.var; }
    // dim: 0 1D, 2 1D array, 3 2D, 4 2D array, 5 3D (bits 61..63 of SULD / SUST)
    static const uint32_t sdim[] = {0, 0, 0, 1, 1, 2};
    bool arr = dim == 2 || dim == 4;
    if (dim == 0 || dim == 2) b.capability(44);  // Image1D
    // Atomics need a declared format: an image of 32-bit unsigned words, R32ui (D-046, SURED).
    if (atomic) type = b.type({tU(), sdim[dim], 0, arr ? 1u : 0u, 0, 2, 33}, spv::OpTypeImage);
    else type = b.type({tF(), sdim[dim], 0, arr ? 1u : 0u, 0, 2, 0}, spv::OpTypeImage);
    unsigned binding = 160 + unsigned(images.size());
    uint32_t v = global(spv::UniformConstant, type, "img" + std::to_string(images.size()));
    b.decorate(v, spv::DescriptorSet, {0});
    b.decorate(v, spv::Binding, {binding});
    images.push_back({bank, offset, dim, v, type, atomic});
    TextureUse u;
    u.binding = binding;
    u.handle_bank = bank;
    u.handle_offset = offset;
    u.dim = dim == 5 ? NVSH_TEX_3D : dim >= 3 ? NVSH_TEX_2D : NVSH_TEX_1D;
    u.flags = (arr ? NVSH_TEXF_ARRAY : 0) | (atomic ? NVSH_TEXF_ATOMIC : 0);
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

// Op 0x19f (form 2; once in the game, in a 15-instruction compute program the PS5 runs at the
// title screen): an atomic reduction on a storage image without a result, to SUST what RED is to
// STG (0x19b + 4; RED = STG + 8). Fields as SUST / RED: bits 16..23 zero (no destination, as RED),
// coordinates Ra.. 24..31, data Rb 32..39, handle offset 40..53 (x4) and bank 54..58, dimension
// 61..63, bits 81..83 zero, bit 84 set, operation 87..89 (0 = ADD as RED; the only value). Bits
// 77..79 = 7 (not understood: a data type?). The program: `v = buffer[tid.y * c + c']; if
// (float(tid.x) / 64 >= v) { R0 = 1; op 0x19f img[tid.x, tid.y], R0 }` with the coordinates in
// R4, R5 (dimension 3 = 2D) and the 1 loaded just before. Translated as an atomic add on an
// R32ui image; UNVERIFIED (the operation and the image's format are by analogy only: with the
// data 1 an OR, a MAX or an exchange would leave the same value in a cleared image).
void Tr::h_sured() {
    if (in->form() != 2) { unsup("op 0x19f form"); return; }
    guess("op 0x19f as an atomic add on a storage image");
    unsigned ra = unsigned(F(24, 8)), rb = unsigned(F(32, 8));
    unsigned hoff = unsigned(F(40, 14)) * 4, hbank = unsigned(F(54, 5)), dim = unsigned(F(61, 3));
    require(16, 8, 0, "op 0x19f bits 16..23");
    require(72, 5, 0, "op 0x19f bits 72..76");
    require(77, 3, 7, "op 0x19f bits 77..79");
    require(81, 3, 0, "op 0x19f bits 81..83");
    require(84, 1, 1, "surface bit 84");
    if (F(87, 3) != 0) { unsup("op 0x19f operation other than 0 (not seen)"); return; }
    if (dim == 1 || dim > 5) { unsup("surface dimension " + std::to_string(dim)); return; }
    unsigned nc = dim == 0 ? 1 : dim == 2 || dim == 3 ? 2 : 3;
    uint32_t type = 0;
    uint32_t var = image_var(hbank, hoff, dim, type, true);
    std::vector<uint32_t> cs;
    for (unsigned k = 0; k < nc; k++) cs.push_back(asI(R(ra == RZ ? RZ : ra + k)));
    uint32_t coord = nc == 1 ? cs[0] : op(spv::OpCompositeConstruct, b.t_vec(tI(), nc), cs);
    uint32_t p = op(60, b.t_ptr(11, tU()), {var, coord, cu(0)});  // OpImageTexelPointer, storage class Image
    op(spv::OpAtomicIAdd, tU(), {p, cu(spv::ScopeDevice), cu(0), R(rb)});
}

// BAR.SYNC 0 (all fields zero in the game): a workgroup execution and memory barrier.
void Tr::h_bar() {
    if (!cslike()) { unsup("BAR outside compute, task and mesh shaders"); return; }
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
    if (cslike()) sem |= spv::SemWorkgroupMemory;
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

// Constant registers: a forward dataflow over the blocks (like scan_ssbo_bases) giving, per general
// register at each instruction, its value when it is a known constant (MOV Rd, imm; IMAD.MOV Rd,
// RZ, RZ, imm; IADD3 of constants; moves). Any other write makes it unknown. Used for texture
// offsets, which SPIR-V sampling takes only as constants.
void Tr::rconst_step(const Insn &x, int64_t *st) const {
    unsigned o = x.op();
    if (x.pred() == PT && x.pred_neg()) return;  // never executes
    switch (o) {  // no general-register result
    case 0x00b: case 0x00c: case 0x01c: case 0x004: case 0x186: case 0x188: case 0x19b: case 0x18e: case 0x122: case 0x19f:
    case 0x118: case 0x11d: case 0x192: case 0x11a: case 0x1ab: case 0x15b: case 0x14d: case 0x147: case 0x149:
    case 0x144: case 0x150: case 0x145: case 0x141: case 0x1c2: case 0x148: case 0x187: case 0x142: case 0x034:
        return;
    }
    if ((o >= 0x080 && o < 0x0c0) || o == 0x1c3 || o == 0x1c4) return;  // uniform registers only
    unsigned rd = unsigned(x.bits(16, 8));
    unsigned form = x.form();
    auto creg = [&](unsigned r) -> int64_t { return r == RZ ? 0 : st[r] >= 0 ? st[r] : -1; };
    int64_t v = -1;
    bool single = true;  // writes only Rd
    switch (o) {
    case 0x002:  // MOV
        if (form == 1) v = creg(unsigned(x.bits(32, 8)));
        else if (form == 2 || form == 4) v = int64_t(x.bits(32, 32));
        break;
    case 0x010: {  // IADD3 (not .X, no negation) of constants
        if (x.bit(74) || x.bit(72) || x.bit(75) || (form == 1 && x.bit(63))) break;
        int64_t t[3] = {creg(unsigned(x.bits(24, 8))), form == 1 ? creg(unsigned(x.bits(32, 8))) : form == 2 || form == 4 ? int64_t(x.bits(32, 32)) : -1,
                        creg(unsigned(x.bits(64, 8)))};
        if (t[0] >= 0 && t[1] >= 0 && t[2] >= 0) v = (t[0] + t[1] + t[2]) & 0xffffffff;
        break;
    }
    case 0x024: {  // IMAD.MOV Rd, RZ, RZ, imm / Rc
        if (x.bit(74) || x.bit(75)) break;
        bool c32 = form == 2 || form == 3 || form == 7;
        bool zero = x.bits(24, 8) == RZ || (c32 ? x.bits(64, 8) == RZ : form == 1 && x.bits(32, 8) == RZ);
        if (zero) v = c32 ? (form == 2 ? int64_t(x.bits(32, 32)) : -1) : creg(unsigned(x.bits(64, 8)));
        break;
    }
    case 0x007: case 0x008: case 0x009: case 0x00a: case 0x012: case 0x016: case 0x019: case 0x01a: case 0x013:
    case 0x017: case 0x011: case 0x020: case 0x021: case 0x023: case 0x045: case 0x105: case 0x106: case 0x107:
    case 0x108: case 0x109: case 0x100: case 0x119: case 0x126: case 0x003: case 0x03e: case 0x030: case 0x027:
    case 0x022:
        break;  // single-register results, not tracked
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

void Tr::scan_reg_consts() {
    size_t n = prog.code.size(), nb = block_start.size();
    auto block_index = [&](size_t insn) { return size_t(block_of.empty() ? 0 : block_of[insn]); };
    rconst_in.assign(nb, std::vector<int64_t>(RZ, -2));
    if (!nb) return;
    for (auto &x : rconst_in[0]) x = -1;
    std::vector<bool> queued(nb, true);
    std::vector<size_t> work;
    for (size_t k = nb; k-- > 0;) work.push_back(k);
    while (!work.empty()) {
        size_t k = work.back();
        work.pop_back();
        queued[k] = false;
        std::vector<int64_t> st = rconst_in[k];
        size_t end = k + 1 < nb ? block_start[k + 1] : n;
        std::vector<size_t> succ;
        bool falls = true;
        for (size_t i = block_start[k]; i < end; i++) {
            const Insn &x = prog.code[i];
            rconst_step(x, st.data());
            unsigned o = x.op();
            bool always = x.pred() == PT && !x.pred_neg();
            if (o == 0x147 || o == 0x144) {
                int64_t off = int64_t(x.bits(32, 50) << 14) >> 14;
                int64_t t = int64_t(i) + 1 + off / 16;
                if (t >= 0 && t < int64_t(n) && (block_of.empty() || block_of[size_t(t)] >= 0)) succ.push_back(block_index(size_t(t)));
                if (always && o == 0x147) falls = false;
            } else if (o == 0x149 || o == 0x150) {
                if (o == 0x150 && ret_known) for (size_t t : ret_points) succ.push_back(block_index(t));
                else for (size_t j = 0; j < nb; j++) succ.push_back(j);
                if (always) falls = false;
            } else if ((o == 0x14d || o == 0x15b) && always) {
                falls = false;
            }
        }
        if (falls && k + 1 < nb) succ.push_back(k + 1);
        for (size_t j : succ) {
            bool changed = false;
            for (unsigned r = 0; r < RZ; r++) {
                int64_t &d = rconst_in[j][r];
                int64_t v = st[r];
                if (v == -2 || d == -1) continue;
                if (d == -2) { d = v; changed = true; }
                else if (d != v) { d = -1; changed = true; }
            }
            if (changed && !queued[j]) { queued[j] = true; work.push_back(j); }
        }
    }
}

// The constant in register r at the current instruction, or -1.
int64_t Tr::reg_const(unsigned r) {
    if (r >= RZ || rconst_in.empty()) return -1;
    size_t at = size_t(in - prog.code.data());
    size_t k = size_t(std::upper_bound(block_start.begin(), block_start.end(), at) - block_start.begin()) - 1;
    std::vector<int64_t> st = rconst_in[k];
    for (size_t i = block_start[k]; i < at; i++) rconst_step(prog.code[i], st.data());
    return st[r] >= 0 ? st[r] : -1;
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
        // Zero-initialised (D-046): like the registers, memory read before it is written must not
        // be undefined (UNVERIFIED that the hardware's local memory starts as zero).
        uint32_t zero = b.id();
        Builder::emit(b.types, 46, {arr, zero});  // OpConstantNull
        Builder::emit(locals, spv::OpVariable, {ptr, local_mem, spv::Function, zero});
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

// ATOMG Rd, [address], Rb (op 0x1a8, returns the old value) / RED [address], Rb (op 0x18e, no
// result): global atomics on storage buffers. Fields (from the game's code, 154 RED and 20 ATOMG):
// Rd 16..23 (RED: zero), Ra 24..31, data Rb 32..39, signed byte offset 40..63, bit 72 .E, size
// 73..75 (0 in every sample: 32 bits), 76..79 cache / scope hints, 81..83 (7 on ATOMG, 0 on RED),
// bit 84 set, operation 87..89 (0 ADD, 1 MIN, 2 MAX), bit 90 64-bit Ra next to a uniform base
// (set with Ra = RZ), bit 91 uniform base URb at 64..69 (form 4). Without bit 91 (ATOMG form 1,
// RED form 4 with bit 91 clear) the address is the register pair Ra:Ra+1. ATOMG form 4 also sets
// bit 70 in all 10 samples (meaning unknown; taken as a hint).
// MIN / MAX: the game's fragment shaders reduce a depth range with MIN then MAX of the same
// transformed values (F2I of non-negative numbers), its compute shaders clamp a counter with MIN
// [count], capacity and raise an indirect group count with MAX; ADD follows warp-aggregated
// counter increments (VOTEU, POPC, leader election, then SHFL of the old value).
void Tr::h_atom_global(bool ret) {
    unsigned form = in->form();
    if (ret ? (form != 1 && form != 4) : form != 4) { unsup(ret ? "ATOMG form" : "RED form"); return; }
    const char *nm = ret ? "ATOMG" : "RED";
    guess(std::string(nm) + " fields");
    unsigned rd = ret ? unsigned(F(16, 8)) : RZ;
    if (!ret) require(16, 8, 0, "RED bits 16..23");
    unsigned ra = unsigned(F(24, 8)), rb = unsigned(F(32, 8));
    int32_t imm = int32_t(uint32_t(F(40, 24)) << 8) >> 8;
    bool uniform = form == 4 && Bt(91);
    unsigned ub = URZ;
    if (uniform) {
        ub = unsigned(F(64, 6));
        if (ret) require(70, 1, 1, "ATOMG bit 70");
        if (Bt(90) && ra != RZ) { unsup(std::string(nm) + " 64-bit offset register next to a uniform base"); return; }
    } else {
        require(64, 8, 0, "atomic bits 64..71 without a uniform base");
        require(90, 1, 0, "atomic bit 90 without a uniform base");
    }
    F(72, 1);
    unsigned size = unsigned(F(73, 3));
    F(76, 4);
    require(81, 3, ret ? 7 : 0, ret ? "ATOMG bits 81..83" : "RED bits 81..83");
    require(84, 1, 1, "atomic bit 84");
    unsigned opn = unsigned(F(87, 3));
    if (size != 0) { unsup(std::string(nm) + " size " + std::to_string(size) + " (only 0 = 32 bits seen)"); return; }
    static const uint16_t ops[] = {spv::OpAtomicIAdd, spv::OpAtomicUMin, spv::OpAtomicUMax};
    if (opn > 2) { unsup(std::string(nm) + " operation " + std::to_string(opn) + " (not seen in the game)"); return; }
    unsigned slot = 0;
    uint32_t byte = 0;
    if (!mem_address(uniform, ub, ra, imm, nm, slot, byte)) return;
    ssbo_written |= 1u << slot;
    uint32_t p = ssbo_word_ptr(slot, op(spv::OpShiftRightLogical, tU(), {byte, cu(2)}));
    uint32_t v = op(ops[opn], tU(), {p, cu(spv::ScopeDevice), cu(0), rb == RZ ? cu(0) : R(rb)});
    if (ret) setR(rd, v);
}

// S2UR URd, SR (op 0x1c3, form 4): system register into a uniform register. Fields (from the game's
// code): URd 16..21, SR 72..79: 0x25..0x27 workgroup id x, y, z (as S2R; at the start of compute
// programs).
void Tr::h_s2ur() {
    if (in->form() != 4) { unsup("S2UR form"); return; }
    guess("S2UR system registers");
    unsigned rd = unsigned(F(16, 6)), sr = unsigned(F(72, 8));
    if (!cslike() || sr < 0x25 || sr > 0x27) {
        char m[48];
        std::snprintf(m, sizeof m, "S2UR system register 0x%02x", sr);
        unsup(m);
        return;
    }
    uint32_t uv3 = b.t_vec(tU(), 3);
    if (!v_wgid) v_wgid = builtin(spv::Input, uv3, spv::WorkgroupId, "workgroup_id");
    setUR(rd, op(spv::OpCompositeExtract, tU(), {op(spv::OpLoad, uv3, {v_wgid}), sr - 0x25}));
}

// ULDC URd, c[bank][URa + offset] (op 0x0bb, form 5): the ULDC layout (URd 16..21, offset 38..53,
// bank 54..58, size 73..75: 4 32-bit, 5 64-bit) with an index register URa at 24..29, bit 91 set.
// Read from the game's code (121 samples, e.g. c[0x3][UR4] and c[0x9][UR5 + 0x6530]).
void Tr::h_uldc_indexed() {
    if (in->form() != 5) { unsup("indexed ULDC form"); return; }
    guess("op 0x0bb as ULDC with a uniform index register");
    require(91, 1, 1, "indexed ULDC without bit 91");
    unsigned rd = unsigned(F(16, 6)), ra = unsigned(F(24, 6));
    require(30, 2, 0, "indexed ULDC bits 30..31");
    unsigned off = unsigned(F(38, 16)), bk = unsigned(F(54, 5)), size = unsigned(F(73, 3));
    if (size != 4 && size != 5) { unsup("indexed ULDC size"); return; }
    if (off & 3) { unsup("unaligned indexed ULDC offset"); return; }
    for (unsigned k = 0; k < (size == 5 ? 2u : 1u); k++) {
        uint32_t byte = op(spv::OpIAdd, tU(), {UR(ra), cu(off + 4 * k)});
        setUR(rd + k, cbuf_dyn(bk, byte));
    }
}

// REDUX URd, Ra (op 0x1c4, form 1): a reduction of Ra over the active lanes into a uniform
// register. Fields (from the game's code, 5 samples): URd 16..21, Ra 24..31, operation 78..80
// (3: the sum fed to a warp-aggregated ATOMG.ADD; 5: the value fed to a RED.MAX of an indirect group
// count, read as unsigned MAX).
void Tr::h_redux() {
    if (in->form() != 1) { unsup("REDUX form"); return; }
    guess("REDUX");
    unsigned rd = unsigned(F(16, 6)), ra = unsigned(F(24, 8));
    unsigned opn = unsigned(F(78, 3));
    if (opn != 3 && opn != 5) { unsup("REDUX operation " + std::to_string(opn) + " (not seen)"); return; }
    b.capability(spv::CapGroupNonUniformArithmetic);
    note(NVSH_NOTE_SUBGROUP);
    uint32_t v = op(opn == 3 ? spv::OpGroupNonUniformIAdd : spv::OpGroupNonUniformUMax, tU(),
                    {cu(spv::ScopeSubgroup), 0 /* Reduce */, R(ra)});
    setUR(rd, v);
}

// IMAD.HI Rd, Ra, B, Rc (op 0x027): the high 32 bits of Ra * B. Fields as IMAD (Rd 16..23, Ra
// 24..31, B the 32-bit slot, Rc 64..71 = RZ in every sample, bit 73 signed). Seen with the
// division magic numbers 0xaaaaaaab (divide by 3) in the game's code.
void Tr::h_imad_hi() {
    unsigned form = in->form();
    if (form != 1 && form != 4 && form != 5) { unsup("IMAD.HI form"); return; }
    guess("IMAD.HI");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = R(unsigned(F(24, 8)));
    uint32_t bb = slot32();
    if (form != 4 && F(63, 1)) { unsup("IMAD.HI negate"); return; }
    if (F(64, 8) != RZ) { unsup("IMAD.HI with an addend (not seen)"); return; }
    bool sgn = Bt(73);
    require(81, 3, 7, "IMAD.HI carry-out");
    require(87, 4, 0xf, "IMAD.HI carry-in");
    uint32_t t64 = b.t_uint64();
    uint32_t a64, b64;
    if (sgn) {
        uint32_t ti64 = b.type({64, 1}, spv::OpTypeInt);
        a64 = op(spv::OpBitcast, t64, {op(spv::OpSConvert, ti64, {asI(a)})});
        b64 = op(spv::OpBitcast, t64, {op(spv::OpSConvert, ti64, {asI(bb)})});
    } else {
        a64 = op(spv::OpUConvert, t64, {a});
        b64 = op(spv::OpUConvert, t64, {bb});
    }
    uint32_t p = op(spv::OpIMul, t64, {a64, b64});
    setR(rd, op(spv::OpUConvert, tU(), {op(spv::OpShiftRightLogical, t64, {p, b.constant64(32)})}));
}

// UIMAD.WIDE URd, URa, URb, URc (op 0x0a5, form 1): URd:URd+1 = URa * URb + URc:URc+1 (64-bit).
// Fields (from the game's code, 15 samples): URd 16..21, URa 24..29, URb 32..37, URc 64..69, bit 73
// signed (clear in all), bit 91 set.
void Tr::h_uimad_wide() {
    if (in->form() != 1) { unsup("UIMAD.WIDE form"); return; }
    guess("UIMAD.WIDE");
    require(91, 1, 1, "UIMAD.WIDE without bit 91");
    unsigned rd = unsigned(F(16, 6)), uc = unsigned(F(64, 6));
    uint32_t a = UR(unsigned(F(24, 6))), bb = UR(unsigned(F(32, 6)));
    if (Bt(73)) { unsup("UIMAD.WIDE signed (not seen)"); return; }
    require(81, 3, 7, "UIMAD.WIDE carry-out");
    require(87, 4, 0xf, "UIMAD.WIDE carry-in");
    uint32_t t64 = b.t_uint64();
    uint32_t c64 = op(spv::OpBitwiseOr, t64, {op(spv::OpShiftLeftLogical, t64, {op(spv::OpUConvert, t64, {uc == URZ ? cu(0) : UR(uc + 1)}), b.constant64(32)}),
                                              op(spv::OpUConvert, t64, {UR(uc)})});
    uint32_t r = op(spv::OpIAdd, t64, {op(spv::OpIMul, t64, {op(spv::OpUConvert, t64, {a}), op(spv::OpUConvert, t64, {bb})}), c64});
    uint32_t lo = op(spv::OpUConvert, tU(), {r});
    uint32_t hi = op(spv::OpUConvert, tU(), {op(spv::OpShiftRightLogical, t64, {r, b.constant64(32)})});
    setUR(rd, lo);
    if (rd != URZ) setUR(rd + 1, hi);
}

// HADD2.F32 Rd, -RZ, B.H0_H0 / .H1_H1 (op 0x030): one half of B converted to float. Only this
// idiom is translated: Ra = RZ negated (bit 72), bit 78 (.F32 result), B a register at 32..39
// (form 1, 5,396 samples) or a constant c[54..58][40..53] (form 3, 8 samples), half select 60..61
// (2 low, 3 high). Seen unpacking 64-bit loads of packed halves before float arithmetic.
void Tr::h_hadd2_f32() {
    unsigned form = in->form();
    if (form != 1 && form != 3) { unsup("HADD2 form"); return; }
    guess("HADD2.F32 -RZ, B.Hx as a half-to-float conversion");
    unsigned rd = unsigned(F(16, 8));
    if (F(24, 8) != RZ || !Bt(72) || !Bt(78)) { unsup("HADD2 other than the half-to-float idiom"); return; }
    uint32_t bv = form == 1 ? R(unsigned(F(32, 8))) : cbuf(unsigned(F(54, 5)), unsigned(F(40, 14)) * 4);
    unsigned swz = unsigned(F(60, 2));
    if (swz != 2 && swz != 3) { unsup("HADD2 half select " + std::to_string(swz)); return; }
    uint32_t v2 = ext(b.t_vec(tF(), 2), spv::UnpackHalf2x16, {bv});
    setRf(rd, op(spv::OpCompositeExtract, tF(), {v2, swz - 2}));
}

// F2FP.F16.F32.PACK_AB Rd, Ra, Rb (op 0x03e, form 1): two floats rounded to halves and packed, Rb
// in the low half and Ra in the high half. Fields (from the game's code, about 800 samples): Rd
// 16..23, Ra 24..31 (RZ in 172), Rb 32..39, bits 64..71 RZ, nothing else set. Seen as
// `F2FP Rd, RZ, Rb` then `PRMT Rd, Rd, 0x5410, RZ` and integer tests of the 16-bit pattern
// (0x8000 sign, exponent offsets): the low half holds Rb. Ra in the high half follows.
void Tr::h_f2fp() {
    if (in->form() != 1) { unsup("F2FP form"); return; }
    guess("op 0x03e as F2FP.F16.F32.PACK_AB");
    unsigned rd = unsigned(F(16, 8));
    uint32_t a = Rf(unsigned(F(24, 8))), bb = Rf(unsigned(F(32, 8)));
    require(64, 8, RZ, "F2FP bits 64..71");
    uint32_t v = op(spv::OpCompositeConstruct, b.t_vec(tF(), 2), {bb, a});
    setR(rd, ext(tU(), spv::PackHalf2x16, {v}));
}

// MATCH.ALL Pd, Rd, Ra (op 0x1a1, form 1): Pd = every active lane holds the same Ra (bit 73: the
// 64-bit pair Ra:Ra+1). Fields (from the game's code, 10 samples): Rd 16..23 (RZ in all), Ra
// 24..31, bit 73 set in all, Pd 81..83 (P0). Read as MATCH.ALL because it has a predicate result
// and the code that follows uses it to choose between one atomic per lane and a warp-aggregated
// one on a single address.
void Tr::h_match() {
    if (in->form() != 1) { unsup("MATCH form"); return; }
    guess("MATCH.ALL");
    unsigned rd = unsigned(F(16, 8)), ra = unsigned(F(24, 8));
    bool w64 = Bt(73);
    unsigned pd = unsigned(F(81, 3));
    if (rd != RZ) { unsup("MATCH with a mask destination (not seen)"); return; }
    b.capability(spv::CapGroupNonUniformVote);
    note(NVSH_NOTE_SUBGROUP);
    uint32_t sg = cu(spv::ScopeSubgroup);
    uint32_t eq = op(spv::OpGroupNonUniformAllEqual, tB(), {sg, R(ra)});
    if (w64) eq = op(spv::OpLogicalAnd, tB(), {eq, op(spv::OpGroupNonUniformAllEqual, tB(), {sg, ra == RZ ? cu(0) : R(ra + 1)})});
    setP(pd, eq);
}

// SHFL Rd, Pd, Ra, lane, c (op 0x189): warp shuffle. Fields (from the game's code, 950 samples):
// Rd 16..23, value Ra 24..31; form 2: lane in register 32..39, c immediate 40..52; form 7: lane
// immediate 53..57, c immediate 40..52; form 4: lane immediate 53..57, c in register 64..71 (RZ in
// all 132); c holds the clamp in bits 0..4 and the segment mask in bits 8..12; mode 58..59 (0 IDX,
// 1 UP, 3 BFLY), Pd 81..83. Samples: BFLY 1, 2, 4, 8, 16 with c = 0x1f (warp reductions); BFLY 1,
// 2, 3 with c = 0x1c1f (quad swaps); IDX 0..2 with c = 0x1c03 (quad broadcasts); IDX by register
// with c = 0x1f (broadcast of an aggregated atomic's result); UP 1 with c = 0 (compare with the
// previous lane). Semantics as PTX shfl.sync: minLane = lane & segmask, maxLane = minLane | (clamp
// & ~segmask); IDX j = minLane | (b & ~segmask), UP j = lane - b (valid if j >= maxLane), BFLY
// j = lane ^ b; Pd = j valid (IDX / BFLY: j <= maxLane), else j = lane.
void Tr::h_shfl() {
    unsigned form = in->form();
    if (form != 2 && form != 4 && form != 7) { unsup("SHFL form"); return; }
    guess("SHFL fields");
    unsigned rd = unsigned(F(16, 8)), ra = unsigned(F(24, 8));
    unsigned mode = unsigned(F(58, 2));
    unsigned pd = unsigned(F(81, 3));
    uint32_t bv, cv;
    if (form == 2) {
        bv = R(unsigned(F(32, 8)));
        require(53, 5, 0, "SHFL lane immediate with a lane register");
    } else {
        bv = cu(uint32_t(F(53, 5)));
        require(32, 8, 0, "SHFL bits 32..39 with a lane immediate");
    }
    if (form == 4) {
        require(40, 13, 0, "SHFL c immediate with a c register");
        cv = op(spv::OpBitwiseAnd, tU(), {R(unsigned(F(64, 8))), cu(0x1fff)});
    } else {
        cv = cu(uint32_t(F(40, 13)));
    }
    if (mode == 2) { unsup("SHFL mode 2 (DOWN?) not seen in the game"); return; }
    b.capability(spv::CapGroupNonUniformShuffle);
    note(NVSH_NOTE_SUBGROUP);
    uint32_t segmask = op(spv::OpBitwiseAnd, tU(), {op(spv::OpShiftRightLogical, tU(), {cv, cu(8)}), cu(0x1f)});
    uint32_t notseg = op(spv::OpBitwiseAnd, tU(), {op(spv::OpNot, tU(), {segmask}), cu(0x1f)});
    uint32_t lane = lane_id();
    uint32_t minl = op(spv::OpBitwiseAnd, tU(), {lane, segmask});
    uint32_t maxl = op(spv::OpBitwiseOr, tU(), {minl, op(spv::OpBitwiseAnd, tU(), {cv, notseg})});
    uint32_t j, pv;
    if (mode == 0) {
        j = op(spv::OpBitwiseOr, tU(), {minl, op(spv::OpBitwiseAnd, tU(), {bv, notseg})});
        pv = op(spv::OpULessThanEqual, tB(), {j, maxl});
    } else if (mode == 1) {
        j = op(spv::OpISub, tU(), {lane, op(spv::OpBitwiseAnd, tU(), {bv, cu(0x1f)})});
        pv = op(spv::OpSGreaterThanEqual, tB(), {asI(j), asI(maxl)});
    } else {
        j = op(spv::OpBitwiseXor, tU(), {lane, op(spv::OpBitwiseAnd, tU(), {bv, cu(0x1f)})});
        pv = op(spv::OpULessThanEqual, tB(), {j, maxl});
    }
    j = sel(tU(), pv, j, lane);
    uint32_t v = op(spv::OpGroupNonUniformShuffle, tU(), {cu(spv::ScopeSubgroup), R(ra), j});
    setP(pd, pv);
    setR(rd, v);
}

// VOTE Rd, Pd, Pa (op 0x006) / VOTEU URd, UPd, Pa (op 0x086): Rd = the ballot of Pa over the
// active lanes. Fields (from the game's code, 215 VOTE and 141 VOTEU): Rd 16..23 (VOTEU: 16..21),
// mode 72..73 (0, or 1 on 11 VOTEU), Pd 81..83, Pa 87..89 with negate 90. Pd is PT / UPT except in
// 132 VOTE RZ, Pn, Pn (mode 0) of a few large compute programs that also use unsupported
// half-precision instructions; whether mode 0 is ALL or ANY is not established, so a predicate
// result is refused.
void Tr::h_vote(bool uni) {
    if (in->form() != 4) { unsup(uni ? "VOTEU form" : "VOTE form"); return; }
    guess(uni ? "VOTEU ballot" : "VOTE ballot");
    unsigned rd = uni ? unsigned(F(16, 6)) : unsigned(F(16, 8));
    F(72, 2);
    unsigned pd = unsigned(F(81, 3));
    uint32_t pa = Pp();
    if (pd != PT) { unsup("VOTE predicate result (not seen in the game)"); return; }
    b.capability(spv::CapGroupNonUniformBallot);
    note(NVSH_NOTE_SUBGROUP);
    uint32_t uv4 = b.t_vec(tU(), 4);
    uint32_t bal = op(spv::OpGroupNonUniformBallot, uv4, {cu(spv::ScopeSubgroup), pa});
    uint32_t v = op(spv::OpCompositeExtract, tU(), {bal, 0});
    if (uni) setUR(rd, v); else setR(rd, v);
}

// UBREV URd, URb (op 0x0be, form 1): bit reverse; UFLO URd, URb (op 0x0bd, form 1): find leading
// one, bit 74 .SH (the shift amount 31 - position). Fields (from the game's code): URd 16..21, URb
// 32..37, bits 24..31 zero, bit 91 set, UFLO 81..83 UPT. Seen as UBREV then UFLO.SH: the lowest
// set lane of a VOTEU ballot (leader election before an aggregated atomic).
void Tr::h_ubrev_uflo(bool flo) {
    if (in->form() != 1) { unsup(flo ? "UFLO form" : "UBREV form"); return; }
    guess(flo ? "UFLO" : "UBREV");
    require(91, 1, 1, "uniform op without bit 91");
    require(24, 8, 0, "UBREV / UFLO bits 24..31");
    unsigned rd = unsigned(F(16, 6));
    uint32_t v = slot32(true);
    if (!flo) { setUR(rd, op(spv::OpBitReverse, tU(), {v})); return; }
    bool sh = Bt(74);
    require(81, 3, 7, "UFLO predicate output");
    setUR(rd, flo_value(v, false, sh));
}

// ---- D-046 batch (readings of the game's code, all UNVERIFIED; SHADER_ISA.md) ----

// FSWZADD Rd, Ra, pattern, Rb (op 0x022, form 4; 102 in 37 fragment programs): a per-quad-lane
// add / subtract used for screen-space derivatives. Rd 16..23, Ra 24..31, pattern 32..39, Rb
// 64..71; no other bit is set in the game. Lane q = lane & 3 of the quad uses the 2-bit code at
// bits 6 - 2q of the pattern (lane 0 the top pair): 1 Ra - Rb, 2 Rb - Ra, 3 Rb (its result is
// never used in the game), 0 (not seen: refused). Evidence: Ra = SHFL.BFLY 1 of Rb with 0x66
// (fine d/dx), BFLY 2 with 0x5a (fine d/dy), and Ra = quad lane 0 of Rb with 0xeb followed by
// broadcasts of lanes 1 and 2 (coarse d/dx, d/dy): only the lane order above makes all three
// compute the same-signed derivative; that it is +derivative rather than -derivative everywhere is
// from the compiler having no reason to negate.
void Tr::h_fswzadd() {
    if (in->form() != 4) { unsup("FSWZADD form"); return; }
    guess("FSWZADD (op 0x022) as a quad derivative step");
    unsigned rd = unsigned(F(16, 8)), ra = unsigned(F(24, 8)), rb = unsigned(F(64, 8));
    unsigned pat = unsigned(F(32, 8));
    for (unsigned q = 0; q < 4; q++)
        if ((pat >> (6 - 2 * q) & 3) == 0) { unsup("FSWZADD code 0 (not seen in the game)"); return; }
    uint32_t a = Rf(ra), bb = Rf(rb);
    uint32_t q = op(spv::OpBitwiseAnd, tU(), {lane_id(), cu(3)});
    uint32_t sh = op(spv::OpISub, tU(), {cu(6), op(spv::OpShiftLeftLogical, tU(), {q, cu(1)})});
    uint32_t code = op(spv::OpBitwiseAnd, tU(), {op(spv::OpShiftRightLogical, tU(), {cu(pat), sh}), cu(3)});
    uint32_t amb = op(spv::OpFSub, tF(), {a, bb}), bma = op(spv::OpFSub, tF(), {bb, a});
    uint32_t v = sel(tF(), op(spv::OpIEqual, tB(), {code, cu(1)}), amb,
                     sel(tF(), op(spv::OpIEqual, tB(), {code, cu(2)}), bma, bb));
    setRf(rd, v);
}

// ISETP.EX Pd, Ra, B, Pc (bit 72): the high-word step of a 64-bit comparison. Pc (68..70, negate
// 71; PT for plain ISETP) is the result of the same comparison of the low words, which decides
// when the high words are equal: EQ -> hi == hi' && Pc, NE -> hi != hi' || Pc, LT / LE / GT / GE
// -> hi strictly ordered, or equal and Pc. Then combined with Pp (87..90) as plain ISETP. In the
// game: 12, all `ISETP.NE P0, Rlo, Rlo'` then `ISETP.NE.EX P0, Rhi, Rhi', P0`, a 64-bit key
// search in 6 vertex programs (UNVERIFIED reading of the code; the other comparisons follow the
// same rule but are not seen).
void Tr::h_isetp_ex(bool uni, uint32_t a, uint32_t bb) {
    guess("ISETP.EX (64-bit compare, high word)");
    bool sgn = Bt(73);
    unsigned bo = unsigned(F(74, 2)), code = unsigned(F(76, 3));
    uint32_t pc = P(unsigned(F(68, 3)), Bt(71), uni);
    if (code == 0 || code == 7) { unsup("ISETP.EX with an F / T comparison"); return; }
    uint32_t eq = op(spv::OpIEqual, tB(), {a, bb});
    uint32_t strict;  // the result when the high words differ
    if (code == 2) strict = b.c_bool(false);
    else if (code == 5) strict = b.c_bool(true);
    else strict = icmp(code == 1 || code == 3 ? 1 : 4, sgn, a, bb);  // LT / LE -> <, GT / GE -> >
    uint32_t c = sel(tB(), eq, pc, strict);
    uint32_t pp = Pp(uni);
    unsigned pd = unsigned(F(81, 3)), pq = unsigned(F(84, 3));
    if (pq != PT) { unsup("ISETP.EX with a second result (not seen)"); return; }
    setP(pd, bop(bo, c, pp), uni);
}

// Lane 0 / 1 of a packed-half operand as a float, by its swizzle: 0 H1_H0 (lane n = half n),
// 2 H0_H0, 3 H1_H1 (1 = a 32-bit float: refused by the callers).
uint32_t Tr::half_lane(uint32_t packed, unsigned swz, unsigned lane) {
    unsigned h = swz == 2 ? 0 : swz == 3 ? 1 : lane;
    uint32_t v2 = ext(b.t_vec(tF(), 2), 62, {packed});  // GLSL.std.450 UnpackHalf2x16
    return op(spv::OpCompositeExtract, tF(), {v2, h});
}

// HSETP2 Pd, Pq, Ra, B, Pc (op 0x034; 132 in 30 compute programs (form 1) that also need HMMA /
// LDSM, 2 in 2 vertex programs (form 3)): compares the two half lanes of Ra and B. Fields: Ra 24..31
// with negate 72, abs 73, swizzle 74..75; B a register at 32..39 (form 1) or a constant (form 3),
// swizzle 60..61, abs 62, negate 63; comparison 76..79 (as FSETP), FTZ 80; Pd 81..83 gets lane 0,
// Pq 84..86 lane 1, each combined with Pc (87..89, negate 90) by the operation at 69..70; bit 71
// (H_AND, both lanes into Pd) not seen. In the game: Ra.H0_H0 against B.H1_H1 (EQ of a register
// with its own halves in compute; RZ > c.H1 in the vertex programs), Pq = PT. UNVERIFIED reading:
// consistent with the samples' fields and with the NX2navi notes (docs/REFERENCES.md, D-046).
void Tr::h_hsetp2() {
    unsigned form = in->form();
    if (form != 1 && form != 3) { unsup("HSETP2 form"); return; }
    guess("HSETP2 (op 0x034)");
    uint32_t a = R(unsigned(F(24, 8)));
    bool an = Bt(72), aa = Bt(73);
    unsigned as = unsigned(F(74, 2));
    uint32_t bv = slot32();
    unsigned bs = unsigned(F(60, 2));
    bool bab = Bt(62), bn = Bt(63);
    unsigned bo = unsigned(F(69, 2)), code = unsigned(F(76, 4));
    F(80, 1);  // flush-to-zero: halves here are compared as floats
    if (Bt(71)) { unsup("HSETP2.H_AND (not seen)"); return; }
    if (F(64, 5) != 0) { unsup("HSETP2 bits 64..68"); return; }
    if (as == 1 || bs == 1) { unsup("HSETP2 32-bit operand swizzle"); return; }
    uint32_t pc = Pp();
    unsigned pd = unsigned(F(81, 3)), pq = unsigned(F(84, 3));
    for (unsigned lane = 0; lane < 2; lane++) {
        unsigned dst = lane ? pq : pd;
        if (dst == PT) continue;
        uint32_t x = fmod(half_lane(a, as, lane), an, aa), y = fmod(half_lane(bv, bs, lane), bn, bab);
        setP(dst, bop(bo, fcmp(code, x, y), pc));
    }
}

// IPA Rd, a[URa + addr] (op 0x126, form 2; 12 in 4 fragment programs): IPA with the attribute
// byte address offset by a uniform register: URa 24..29 (bit 91 set), multiplier register 32..39,
// word index 64..71, bits 81..83 = 7 as form 1. In the game URa is always USHF.L of a UMOV URZ
// (0) by 4, i.e. a vec4 index times 16 (an unrolled array of varyings at element 0). Translated
// exactly for any value: the generic input words the header declares are selected by the address
// (an address the header does not declare reads 0), perspective ones scaled by 1/w as form 1.
void Tr::h_ipa_indexed() {
    if (stage != Stage::Fragment) { unsup("IPA outside fragment shaders"); return; }
    guess("IPA form 2 (attribute address + uniform register)");
    unsigned rd = unsigned(F(16, 8));
    unsigned ura = unsigned(F(24, 6));
    require(30, 2, 0, "IPA form 2 bits 30..31");
    require(91, 1, 1, "IPA form 2 without bit 91");
    unsigned mul = unsigned(F(32, 8));
    unsigned base = unsigned(F(64, 8)) * 4;
    if (Bt(76)) note(NVSH_NOTE_IGNORED_BITS);
    if (Bt(78)) note(NVSH_NOTE_IGNORED_BITS);
    require(81, 3, 7, "IPA bits 81..83");
    uint32_t addr = op(spv::OpIAdd, tU(), {UR(ura), cu(base)});
    uint32_t fcw = op(spv::OpLoad, tF(), {attr_ptr(v_fragcoord, 3, spv::Input)});
    uint32_t v = cf(0);
    for (auto &[g, var] : in_generic) {
        for (unsigned k = 0; k < 4; k++) {
            unsigned a = 0x80 + 16 * g + 4 * k;
            unsigned mode = prog.sph.ps_input_mode(a);
            if (!mode) continue;
            uint32_t x = op(spv::OpLoad, tF(), {attr_ptr(var, k, spv::Input)});
            if (mode == 2) x = op(spv::OpFMul, tF(), {x, fcw});
            v = sel(tF(), op(spv::OpIEqual, tB(), {addr, cu(a)}), x, v);
        }
    }
    if (mul != RZ) v = op(spv::OpFMul, tF(), {v, Rf(mul)});
    setRf(rd, v);
}

// ---------------------------------------------------------------------------------------------
// Task and mesh programs (D-045; SHADER_ISA.md "Mesh and task programs"; all UNVERIFIED readings
// of the game's code). The hardware model, as the game's programs use it:
//   - op 0x127 (form 4) stores a register to the mesh pipeline's on-chip memory at [Ra + imm]
//     (bytes), op 0x123 (form 4) loads from it; bits 72..79 name the space.
//   - mesh, space 0xf8: the output memory. Per-vertex outputs in blocks of 32 vertices: vertex v,
//     output slot s (the enabled output-map components in address order: position, generics) at
//     byte (v / 32) * slots * 128 + s * 128 + (v % 32) * 4. Per-primitive values follow the
//     ceil(max vertices / 32) vertex blocks in the same layout, their slots being the fragment
//     inputs the vertices do not provide (linked by the runtime).
//   - mesh, space 0x80: primitive index bytes, primitive p's corner k at byte 4 + 3 p + k;
//     space 0x88 byte 3: the primitive count.
//   - task, space 0xb8: byte 4 the number of mesh workgroups to launch, the payload from byte 16.
//     A mesh launched by a task reads that memory with space 0x38: byte 0 its index in the launch,
//     the payload from byte 16.
//   - space 0x78 (loads), byte 0: the workgroup's own id (task, or mesh without a task).
// SPIR-V (VK_EXT_mesh_shader): the program becomes a function; `main` clears the count, calls it,
// waits at a workgroup barrier and then emits mesh tasks (task), or sets the output counts and
// copies the output memory, kept in workgroup arrays, to the mesh outputs (mesh): NVIDIA's shaders
// write the primitive count last, VK_EXT_mesh_shader wants it before any output write.

uint32_t Tr::spec(unsigned id, uint32_t def) {
    if (!ms_spec[id]) {
        ms_spec[id] = b.id();
        Builder::emit(b.types, spv::OpSpecConstant, {tU(), ms_spec[id], def});
        b.decorate(ms_spec[id], spv::SpecId, {id});
    }
    return ms_spec[id];
}

uint32_t Tr::wg_array(uint32_t elem, uint32_t len, uint32_t sc, const char *name) {
    uint32_t arr = b.id(), var = b.id();
    Builder::emit(b.types, spv::OpTypeArray, {arr, elem, len});
    Builder::emit(b.vars, spv::OpVariable, {b.t_ptr(sc, arr), var, sc});
    if (opt.debug_names) b.name(var, name);
    iface.push_back(var);  // SPIR-V 1.4: every global the entry point uses
    return var;
}

uint32_t Tr::wg_scalar(const char *name) {
    uint32_t var = b.id();
    Builder::emit(b.vars, spv::OpVariable, {b.t_ptr(spv::Workgroup, tU()), var, spv::Workgroup});
    if (opt.debug_names) b.name(var, name);
    iface.push_back(var);
    return var;
}

// var[index] = value when index < len (workgroup arrays have no robustness).
void Tr::store_checked(uint32_t var, uint32_t sc, uint32_t index, uint32_t len, uint32_t value) {
    uint32_t c = op(spv::OpULessThan, tB(), {index, len});
    uint32_t l_then = b.id(), l_after = b.id();
    b.op_void(spv::OpSelectionMerge, {l_after, 0});
    b.op_void(spv::OpBranchConditional, {c, l_then, l_after});
    b.label(l_then);
    b.op_void(spv::OpStore, {op(spv::OpAccessChain, b.t_ptr(sc, tU()), {var, index}), value});
    b.op_void(spv::OpBranch, {l_after});
    b.label(l_after);
}

uint32_t Tr::ms_wgid() {
    uint32_t uv3 = b.t_vec(tU(), 3);
    if (!v_wgid) v_wgid = builtin(spv::Input, uv3, spv::WorkgroupId, "workgroup_id");
    return op(spv::OpCompositeExtract, tU(), {op(spv::OpLoad, uv3, {v_wgid}), 0});
}

uint32_t Tr::ms_payload_word(uint32_t word) {
    uint32_t n = spec(6, 64);
    uint32_t w = ext(tU(), spv::UMin, {word, op(spv::OpISub, tU(), {n, cu(1)})});
    return op(spv::OpLoad, tU(), {op(spv::OpAccessChain, b.t_ptr(spv::TaskPayloadWorkgroupEXT, tU()), {ms_payload, w})});
}

bool Tr::declare_mesh_interface() {
    const Sph &h = prog.sph;
    auto header_fail = [&](const std::string &m) {
        res.error = m;
        res.error_index = -1;
        global_fail = true;
        return false;
    };
    // Which memory the program uses beyond its own counters (a pre-scan: the declarations come first).
    bool payload = false;
    for (const Insn &x : prog.code) {
        unsigned o = x.op(), sp = unsigned(x.bits(72, 8)), ra = x.ra();
        int32_t imm = int32_t(uint32_t(x.bits(40, 24)) << 8) >> 8;
        if (o == 0x123 && sp == 0x38 && !(ra == RZ && imm == 0)) payload = true;
        if (o == 0x127 && sp == 0xb8 && !(ra == RZ && imm == 4)) payload = true;
    }
    // Input map: only the bit at 0x2fc is set in the game's task and mesh headers (meaning unknown).
    for (unsigned addr = 0; addr < 0x400; addr += 4)
        if (h.vtg_input(addr) && addr != 0x2fc) return header_fail("task/mesh header input map bit " + std::to_string(addr));
    v_lidx = builtin(spv::Input, tU(), spv::LocalInvocationIndex, "local_index");
    spec(0, 32); spec(1, 1); spec(2, 1);
    if (payload) {
        ms_payload = wg_array(tU(), spec(6, 64), spv::TaskPayloadWorkgroupEXT, "payload");
        res.mesh_info |= 1u << 8;
    }
    if (stage == Stage::Task) {
        for (unsigned addr = 0; addr < 0x400; addr += 4)
            if (h.vtg_output(addr)) return header_fail("task header with outputs");
        ms_count = wg_scalar("task_count");
        return true;
    }
    // Mesh: per-vertex outputs from the output map (position and generic vectors only).
    uint32_t V = spec(4, 64), P = spec(5, 64);
    uint32_t arr_v4 = b.id(), arr_u3 = b.id(), arr_f = b.id();
    Builder::emit(b.types, spv::OpTypeArray, {arr_v4, tV4F(), V});
    Builder::emit(b.types, spv::OpTypeArray, {arr_u3, b.t_vec(tU(), 3), P});
    Builder::emit(b.types, spv::OpTypeArray, {arr_f, tF(), P});
    for (unsigned addr = 0; addr < 0x400; addr += 4) {
        if (!h.vtg_output(addr)) continue;
        if (addr >= 0x70 && addr < 0x80) {
            if (!v_pos) {
                v_pos = global(spv::Output, arr_v4, "position");
                b.decorate(v_pos, spv::BuiltIn, {spv::Position});
                res.builtin_outputs |= NVSH_BUILTIN_POSITION;
            }
            ms_vslots.push_back({v_pos, (addr - 0x70) / 4});
        } else if (addr >= 0x80 && addr < 0x280) {
            unsigned g = (addr - 0x80) / 16;
            if (!out_generic.count(g)) {
                uint32_t v = global(spv::Output, arr_v4, "out" + std::to_string(g));
                b.decorate(v, spv::Location, {g});
                out_generic[g] = v;
                res.outputs.push_back({g, 0, 0});
            }
            res.outputs.back().mask |= 1u << ((addr - 0x80) / 4 % 4);
            ms_vslots.push_back({out_generic[g], (addr - 0x80) / 4 % 4});
        } else {
            char m[64];
            std::snprintf(m, sizeof m, "mesh output at 0x%x", addr);
            return header_fail(m);
        }
    }
    if (ms_vslots.empty() || ms_vslots.size() > 128) return header_fail("mesh without outputs");
    res.mesh_info |= unsigned(ms_vslots.size());
    ms_tri = global(spv::Output, arr_u3, "indices");
    b.decorate(ms_tri, spv::BuiltIn, {spv::PrimitiveTriangleIndicesEXT});
    // Per-primitive slots: placeholders after the last generic output (the runtime moves them).
    ms_pp_base = out_generic.empty() ? 0 : out_generic.rbegin()->first + 1;
    if (ms_pp_base + NVSH_MESH_PERPRIM / 4 > 32) return header_fail("no room for per-primitive outputs");
    res.mesh_info |= ms_pp_base << 16;
    for (unsigned j = 0; j < NVSH_MESH_PERPRIM; j++) {
        ms_pp[j] = global(spv::Output, arr_f, "perprim" + std::to_string(j));
        b.decorate(ms_pp[j], spv::Location, {ms_pp_base + j / 4});
        b.decorate(ms_pp[j], spv::Component, {j % 4});
        b.decorate(ms_pp[j], spv::PerPrimitiveEXT);
    }
    ms_isbe = wg_array(tU(), spec(7, 64 * 32), spv::Workgroup, "outmem");
    ms_idx = wg_array(tU(), spec(9, 3 * 64), spv::Workgroup, "index_bytes");
    ms_count = wg_scalar("prim_count");
    spec(8, 0);
    return true;
}

// Op 0x123 (form 4): Rd 16..23 = [Ra 24..31 + imm 40..63], space 72..79 (bits 32..39 and 64..71 zero).
void Tr::h_mesh_load() {
    if (!meshlike()) { unsup("op 0x123 outside task and mesh programs"); return; }
    if (in->form() != 4) { unsup("op 0x123 form"); return; }
    guess("mesh/task memory load (op 0x123)");
    unsigned rd = unsigned(F(16, 8)), ra = unsigned(F(24, 8)), sp = unsigned(F(72, 8));
    require(32, 8, 0, "op 0x123 bits 32..39");
    require(64, 8, 0, "op 0x123 bits 64..71");
    int32_t imm = int32_t(uint32_t(F(40, 24)) << 8) >> 8;
    if (sp == 0x78) {
        if (ra != RZ || imm != 0) { unsup("op 0x123 space 0x78 beyond byte 0"); return; }
        setR(rd, ms_wgid());
    } else if (sp == 0x38 && stage == Stage::Mesh) {
        if (ra == RZ && imm == 0) { setR(rd, ms_wgid()); return; }
        if (!ms_payload) { unsup("payload without declaration"); return; }
        if (ra == RZ) {
            if (imm < 16 || imm % 4) { unsup("op 0x123 space 0x38 header word"); return; }
            setR(rd, ms_payload_word(cu(uint32_t(imm - 16) / 4)));
            return;
        }
        uint32_t a = op(spv::OpIAdd, tU(), {R(ra), cu(uint32_t(imm))});
        uint32_t pw = ms_payload_word(op(spv::OpShiftRightLogical, tU(), {op(spv::OpISub, tU(), {a, cu(16)}), cu(2)}));
        uint32_t hdr = sel(tU(), op(spv::OpIEqual, tB(), {a, cu(0)}), ms_wgid(), cu(0));
        setR(rd, sel(tU(), op(spv::OpULessThan, tB(), {a, cu(16)}), hdr, pw));
    } else {
        char m[48];
        std::snprintf(m, sizeof m, "op 0x123 space 0x%02x", sp);
        unsup(m);
    }
}

// Op 0x127 (form 4): [Ra 24..31 + imm 40..63] = Rb 32..39, space 72..79 (bits 16..23, 64..71 zero).
void Tr::h_mesh_store() {
    if (!meshlike()) { unsup("op 0x127 outside task and mesh programs"); return; }
    if (in->form() != 4) { unsup("op 0x127 form"); return; }
    guess("mesh/task memory store (op 0x127)");
    unsigned ra = unsigned(F(24, 8)), rb = unsigned(F(32, 8)), sp = unsigned(F(72, 8));
    require(16, 8, 0, "op 0x127 bits 16..23");
    require(64, 8, 0, "op 0x127 bits 64..71");
    int32_t imm = int32_t(uint32_t(F(40, 24)) << 8) >> 8;
    uint32_t v = R(rb);
    uint32_t a = ra == RZ ? cu(uint32_t(imm)) : op(spv::OpIAdd, tU(), {R(ra), cu(uint32_t(imm))});
    if (stage == Stage::Mesh && sp == 0xf8) {
        store_checked(ms_isbe, spv::Workgroup, op(spv::OpShiftRightLogical, tU(), {a, cu(2)}), spec(7, 64 * 32), v);
    } else if (stage == Stage::Mesh && sp == 0x80) {
        store_checked(ms_idx, spv::Workgroup, op(spv::OpISub, tU(), {a, cu(4)}), spec(9, 3 * 64),
                      op(spv::OpBitwiseAnd, tU(), {v, cu(0xff)}));
    } else if (stage == Stage::Mesh && sp == 0x88) {
        if (ra != RZ || imm != 3) { unsup("op 0x127 space 0x88 other than byte 3"); return; }
        b.op_void(spv::OpStore, {ms_count, v});  // clamped to the primitive limit in main
    } else if (stage == Stage::Task && sp == 0xb8) {
        if (ra == RZ && imm == 4) { b.op_void(spv::OpStore, {ms_count, v}); return; }
        if (ra == RZ && (imm < 16 || imm % 4)) { unsup("op 0x127 space 0xb8 header word"); return; }
        if (!ms_payload) { unsup("payload without declaration"); return; }
        // Payload word (a - 16) / 4; addresses below 16 (the header) are not written.
        uint32_t w = op(spv::OpShiftRightLogical, tU(), {op(spv::OpISub, tU(), {a, cu(16)}), cu(2)});
        uint32_t ok = op(spv::OpUGreaterThanEqual, tB(), {a, cu(16)});
        store_checked(ms_payload, spv::TaskPayloadWorkgroupEXT, sel(tU(), ok, w, cu(0xffffffffu)), spec(6, 64), v);
    } else {
        char m[48];
        std::snprintf(m, sizeof m, "op 0x127 space 0x%02x", sp);
        unsup(m);
    }
}

// for (var = start; var < end; var += step) body(var), in the current function (structured loop).
void Tr::ms_loop(uint32_t var, uint32_t start, uint32_t end, uint32_t step, const std::function<void(uint32_t)> &body) {
    b.op_void(spv::OpStore, {var, start});
    uint32_t l_head = b.id(), l_body = b.id(), l_cont = b.id(), l_merge = b.id();
    b.op_void(spv::OpBranch, {l_head});
    b.label(l_head);
    uint32_t i = op(spv::OpLoad, tU(), {var});
    uint32_t c = op(spv::OpULessThan, tB(), {i, end});
    b.op_void(spv::OpLoopMerge, {l_merge, l_cont, 0});
    b.op_void(spv::OpBranchConditional, {c, l_body, l_merge});
    b.label(l_body);
    body(i);
    b.op_void(spv::OpBranch, {l_cont});
    b.label(l_cont);
    b.op_void(spv::OpStore, {var, op(spv::OpIAdd, tU(), {op(spv::OpLoad, tU(), {var}), step})});
    b.op_void(spv::OpBranch, {l_head});
    b.label(l_merge);
}

// The body of `main` of a task or mesh module, emitted into b.body (empty on entry). Function
// variables it needs are added to mlocals.
uint32_t Tr::emit_mesh_main(uint32_t body_fn, std::vector<uint32_t> &mlocals) {
    uint32_t barrier_sem = cu(spv::SemAcquireRelease | spv::SemWorkgroupMemory);
    auto barrier = [&] { b.op_void(spv::OpControlBarrier, {cu(spv::ScopeWorkgroup), cu(spv::ScopeWorkgroup), barrier_sem}); };
    uint32_t lidx = op(spv::OpLoad, tU(), {v_lidx});
    {   // invocation 0 clears the count; the program writes it at its end (or never: nothing emitted)
        uint32_t first = op(spv::OpIEqual, tB(), {lidx, cu(0)});
        uint32_t l_then = b.id(), l_after = b.id();
        b.op_void(spv::OpSelectionMerge, {l_after, 0});
        b.op_void(spv::OpBranchConditional, {first, l_then, l_after});
        b.label(l_then);
        b.op_void(spv::OpStore, {ms_count, cu(0)});
        b.op_void(spv::OpBranch, {l_after});
        b.label(l_after);
    }
    barrier();
    op(spv::OpFunctionCall, b.t_void(), {body_fn});
    barrier();
    uint32_t count = op(spv::OpLoad, tU(), {ms_count});
    uint32_t W = op(spv::OpIMul, tU(), {op(spv::OpIMul, tU(), {spec(0, 32), spec(1, 1)}), spec(2, 1)});
    if (stage == Stage::Task) {
        // At most one mesh workgroup per task thread: every task of the game counts the threads that
        // pass its test (POPC of a ballot), and a garbage count must not launch thousands of groups.
        count = ext(tU(), spv::UMin, {count, W});
        if (ms_payload) b.op_void(spv::OpEmitMeshTasksEXT, {count, cu(1), cu(1), ms_payload});
        else b.op_void(spv::OpEmitMeshTasksEXT, {count, cu(1), cu(1)});  // a block terminator
        return 0;
    }
    uint32_t V = spec(4, 64), P = spec(5, 64), NP = spec(8, 0), S = spec(7, 64 * 32), SI = spec(9, 3 * 64);
    uint32_t nv = uint32_t(ms_vslots.size());
    uint32_t pc = ext(tU(), spv::UMin, {count, P});
    // MKW_MESH_VARIANT (diagnostics, read when the cache is built; never set for a real cache):
    // 1 the program runs but the primitive count is taken as 0; 2 every index is 0; 3 every
    // vertex is written as (0, 0, 0, 1).
    static const int variant = std::getenv("MKW_MESH_VARIANT") ? std::atoi(std::getenv("MKW_MESH_VARIANT")) : 0;
    if (variant == 1) pc = cu(0);
    // Never zero primitives. A workgroup of the game's quad meshes whose threads all leave early
    // (nothing of theirs in view) writes no count; with a primitive count of 0 the PS5's GPU stopped
    // in its geometry stage (geometry engine, shader exporter and primitive assembly busy, the scan
    // converter idle) until the system reset it. AMD's first NGG hardware is known to hang when a
    // shader exports no primitive, and Mesa's remedy there is the one used here: one degenerate
    // triangle on vertex 0. (D-045, console findings; UNVERIFIED that this is the PS5's reason.)
    uint32_t none = op(spv::OpIEqual, tB(), {pc, cu(0)});
    b.op_void(spv::OpSetMeshOutputsEXT, {V, sel(tU(), none, cu(1), pc)});
    uint32_t smax = op(spv::OpISub, tU(), {S, cu(1)});
    auto mem = [&](uint32_t word) {
        uint32_t w = ext(tU(), spv::UMin, {word, smax});
        return op(spv::OpLoad, tU(), {op(spv::OpAccessChain, b.t_ptr(spv::Workgroup, tU()), {ms_isbe, w})});
    };
    uint32_t iv = b.id(), ip = b.id();
    Builder::emit(mlocals, spv::OpVariable, {b.t_ptr(spv::Function, tU()), iv, spv::Function, cu(0)});
    Builder::emit(mlocals, spv::OpVariable, {b.t_ptr(spv::Function, tU()), ip, spv::Function, cu(0)});
    ms_loop(iv, lidx, V, W, [&](uint32_t v) {
        uint32_t base = op(spv::OpIAdd, tU(), {op(spv::OpIMul, tU(), {op(spv::OpShiftRightLogical, tU(), {v, cu(5)}), cu(nv * 32)}),
                                               op(spv::OpBitwiseAnd, tU(), {v, cu(31)})});
        for (uint32_t s = 0; s < nv; s++) {
            uint32_t val = asF(mem(op(spv::OpIAdd, tU(), {base, cu(s * 32)})));
            if (variant == 3) val = cf(ms_vslots[s].var == v_pos && ms_vslots[s].comp == 3 ? 1.0f : 0.0f);
            uint32_t p = op(spv::OpAccessChain, b.t_ptr(spv::Output, tF()), {ms_vslots[s].var, v, cu(ms_vslots[s].comp)});
            b.op_void(spv::OpStore, {p, val});
        }
    });
    // Per-primitive values start after the vertex blocks: ceil(V / 32) blocks of nv slots.
    uint32_t pbase = op(spv::OpIMul, tU(), {op(spv::OpShiftRightLogical, tU(), {op(spv::OpIAdd, tU(), {V, cu(31)}), cu(5)}), cu(nv * 32)});
    uint32_t pstride = op(spv::OpIMul, tU(), {NP, cu(32)});
    uint32_t vmax = op(spv::OpISub, tU(), {V, cu(1)}), simax = op(spv::OpISub, tU(), {SI, cu(1)});
    ms_loop(ip, lidx, pc, W, [&](uint32_t p) {
        uint32_t c[3];
        for (unsigned k = 0; k < 3; k++) {
            uint32_t at = ext(tU(), spv::UMin, {op(spv::OpIAdd, tU(), {op(spv::OpIMul, tU(), {p, cu(3)}), cu(k)}), simax});
            uint32_t ix = op(spv::OpLoad, tU(), {op(spv::OpAccessChain, b.t_ptr(spv::Workgroup, tU()), {ms_idx, at})});
            c[k] = variant == 2 ? cu(0) : ext(tU(), spv::UMin, {ix, vmax});
        }
        uint32_t uv3 = b.t_vec(tU(), 3);
        b.op_void(spv::OpStore, {op(spv::OpAccessChain, b.t_ptr(spv::Output, uv3), {ms_tri, p}), op(spv::OpCompositeConstruct, uv3, {c[0], c[1], c[2]})});
        uint32_t blk = op(spv::OpIMul, tU(), {op(spv::OpShiftRightLogical, tU(), {p, cu(5)}), pstride});
        uint32_t pb = op(spv::OpIAdd, tU(), {pbase, op(spv::OpIAdd, tU(), {blk, op(spv::OpBitwiseAnd, tU(), {p, cu(31)})})});
        for (unsigned j = 0; j < NVSH_MESH_PERPRIM; j++) {
            uint32_t used = op(spv::OpULessThan, tB(), {cu(j), NP});
            uint32_t l_then = b.id(), l_after = b.id();
            b.op_void(spv::OpSelectionMerge, {l_after, 0});
            b.op_void(spv::OpBranchConditional, {used, l_then, l_after});
            b.label(l_then);
            uint32_t val = asF(mem(op(spv::OpIAdd, tU(), {pb, cu(j * 32)})));
            b.op_void(spv::OpStore, {op(spv::OpAccessChain, b.t_ptr(spv::Output, tF()), {ms_pp[j], p}), val});
            b.op_void(spv::OpBranch, {l_after});
            b.label(l_after);
        }
    });
    {   // the degenerate triangle of an empty workgroup: thread 0 writes it after its vertex copies
        uint32_t mine = op(spv::OpLogicalAnd, tB(), {none, op(spv::OpIEqual, tB(), {lidx, cu(0)})});
        uint32_t l_then = b.id(), l_after = b.id();
        b.op_void(spv::OpSelectionMerge, {l_after, 0});
        b.op_void(spv::OpBranchConditional, {mine, l_then, l_after});
        b.label(l_then);
        uint32_t uv3 = b.t_vec(tU(), 3);
        b.op_void(spv::OpStore, {op(spv::OpAccessChain, b.t_ptr(spv::Output, uv3), {ms_tri, cu(0)}), op(spv::OpCompositeConstruct, uv3, {cu(0), cu(0), cu(0)})});
        if (v_pos)
            b.op_void(spv::OpStore, {op(spv::OpAccessChain, b.t_ptr(spv::Output, tV4F()), {v_pos, cu(0)}),
                                     op(spv::OpCompositeConstruct, tV4F(), {cf(0), cf(0), cf(0), cf(1)})});
        b.op_void(spv::OpBranch, {l_after});
        b.label(l_after);
    }
    b.op_void(spv::OpReturn, {});
    return 0;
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
    case 0x184: h_lds_sts(true); break;
    case 0x188: h_lds_sts(false); break;
    case 0x186: h_stg(); break;
    case 0x197: h_suld_sust(true); break;
    case 0x19b: h_suld_sust(false); break;
    case 0x19f: h_sured(); break;
    case 0x11d: h_bar(); break;
    case 0x192: h_membar(); break;
    case 0x18e: h_atom_global(false); break;
    case 0x1a8: h_atom_global(true); break;
    case 0x183: h_ldl_stl(true); break;
    case 0x187: h_ldl_stl(false); break;
    case 0x142:  // BREAK Bn (16..17): leaves a convergence barrier (BSSY/BSYNC); no-op like them
        guess("BREAK as a no-op");
        if (in->form() != 4) { unsup("BREAK form"); break; }
        F(16, 2); F(87, 3);
        break;
    case 0x123: h_mesh_load(); break;
    case 0x127: h_mesh_store(); break;
    case 0x1a1: h_match(); break;
    case 0x189: h_shfl(); break;
    case 0x006: h_vote(false); break;
    case 0x086: h_vote(true); break;
    case 0x0bd: h_ubrev_uflo(true); break;
    case 0x0be: h_ubrev_uflo(false); break;
    case 0x0bf:  // UPOPC URd, URb (D-045): population count of a uniform register; the 2 in the game
                 // (one mesh program) count a VOTEU ballot, then scale the count by a record size
        if (in->form() != 1) { unsup("UPOPC form"); break; }
        guess("UPOPC (op 0x0bf)");
        require(91, 1, 1, "uniform op without bit 91");
        require(24, 8, 0, "UPOPC bits 24..31");
        setUR(unsigned(F(16, 6)), op(spv::OpBitCount, tU(), {slot32(true)}));
        break;
    case 0x1c3: h_s2ur(); break;
    case 0x0bb: h_uldc_indexed(); break;
    case 0x1c4: h_redux(); break;
    case 0x027: h_imad_hi(); break;
    case 0x0a5: h_uimad_wide(); break;
    case 0x030: h_hadd2_f32(); break;
    case 0x03e: h_f2fp(); break;
    case 0x022: h_fswzadd(); break;
    case 0x034: h_hsetp2(); break;
    case 0x148:  // WARPSYNC mask (bits 32..63): all 0xffffffff in the game, nothing to do
        guess("WARPSYNC as a no-op");
        if (in->form() != 4 || F(32, 32) != 0xffffffffu) unsup("WARPSYNC with a partial mask");
        require(87, 4, 7, "WARPSYNC predicate");
        break;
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
    {   // MKW_MESH_CUT_LEN / MKW_MESH_CUT_AT (diagnostics, read when the cache is built): the mesh
        // program of that many instructions ends at instruction index AT, as if an EXIT stood there.
        static const long cut_len = std::getenv("MKW_MESH_CUT_LEN") ? std::atol(std::getenv("MKW_MESH_CUT_LEN")) : -1;
        static const long cut_at = std::getenv("MKW_MESH_CUT_AT") ? std::atol(std::getenv("MKW_MESH_CUT_AT")) : -1;
        if (cut_len >= 0 && i == 0 && std::getenv("MKW_MESH_CUT_SAY")) std::fprintf(stderr, "cut: stage %d, %zu instructions\n", int(stage), prog.code.size());
        if (cut_len >= 0 && stage == Stage::Mesh && long(prog.code.size()) == cut_len && long(i) >= cut_at) {
            ret_or_kill(false);
            ulo = ~0ull; uhi = ~0ull;  // nothing of this instruction is read
            end_insn();
            return;
        }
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
        if (guarded) guess("predicated EXIT");
        unsigned ep = unsigned(F(87, 3));
        bool epn = Bt(90);
        if (ep != PT || epn) {
            // EXIT with a predicate operand (D-046): the lane exits only where it holds as well.
            // In the game (10 fragment programs) it always repeats a KILL's condition under the
            // same guard some instructions later (`@P1 KILL` with P1 = c && P0, P1 = c, `@P0 EXIT
            // P1`): it ends lanes already discarded, and live lanes (operand false) go on, which is
            // the only reading under which the code after it computes their colour. UNVERIFIED.
            if (!guarded) unsup("unguarded EXIT with a predicate operand (not seen)");
            guess("EXIT with a predicate operand");
            uint32_t l_x = b.id(), l_on = b.id(), c = P(ep, epn);
            b.op_void(spv::OpSelectionMerge, {l_on, 0});
            b.op_void(spv::OpBranchConditional, {c, l_x, l_on});
            b.label(l_x);
            ret_or_kill(false);
            b.label(l_on);
            term = false;
        } else {
            ret_or_kill(false);
        }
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
    find_ret_points();
}

// Where RET can go, for the dataflows (D-046): the game's subroutines (559 CALL / RET in 232
// programs) are called as `MOV Rx, <byte address of the instruction after the CALL>; CALL`, and
// RET jumps to that register (copied around in the callee). When every CALL has such a MOV among
// the eight instructions before it, the successors of a RET are the instructions after the
// CALLs; otherwise any block, as for BRX. The translated RET still jumps to the register's value.
void Tr::find_ret_points() {
    ret_points.clear();
    ret_known = true;
    size_t n = prog.code.size();
    for (size_t i = 0; i + 1 < n; i++) {
        if (prog.code[i].op() != 0x144) continue;
        bool found = false;
        for (size_t k = i; k-- > 0 && k + 8 >= i && !found;) {
            const Insn &x = prog.code[k];
            if (x.op() == 0x002 && (x.form() == 2 || x.form() == 4) && x.pred() == PT && !x.pred_neg() &&
                x.bits(32, 32) == (i + 1) * 16)
                found = true;
        }
        if (!found || block_of[i + 1] < 0) { ret_known = false; return; }
        ret_points.push_back(i + 1);
    }
}

void Tr::emit_code() {
    size_t n = prog.code.size();
    // Vertex-stage outputs start as (0, 0, 0, 1), as on NVIDIA hardware: shaders often write only
    // some components (a full-screen pass writes position x and y only and relies on w = 1).
    // UNVERIFIED as a rule; observed in the game's full-screen vertex shader (SHADER_ISA.md).
    if (stage == Stage::Vertex) {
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
    stage = program_stage(prog);
    size_t n = prog.code.size();
    if (opt.collect) {
        res.status.assign(n, InsnStatus::Ok);
        res.reason.assign(n, "");
    }
    bool ms = meshlike();
    if (ms && opt.spirv_version < 0x00010400) opt.spirv_version = 0x00010400;  // SPV_EXT_mesh_shader needs 1.4
    if (stage != Stage::Vertex && stage != Stage::Fragment && stage != Stage::Compute && !ms) {
        res.error = std::string(stage_name(stage)) + " shaders not supported yet";
        if (opt.collect) res.status.assign(n, InsnStatus::Unsupported);
        return res;
    }
    b.capability(spv::CapShader);
    if (ms) {
        b.capability(spv::CapMeshShadingEXT);
        b.extension("SPV_EXT_mesh_shader");
    }
    glsl = b.id();
    // Float controls (D-046): the machine code relies on IEEE results for NaN, infinity and signed
    // zero (and carries them through float operations); without this mode a driver may assume they
    // do not occur. Needs shaderSignedZeroInfNanPreserveFloat32: the runtime removes the three
    // instructions where the device lacks it (nvsh_float_controls.h).
    b.capability(4466);  // SignedZeroInfNanPreserve
    b.emit(b.imports, 10, Builder::str("SPV_KHR_float_controls"));  // OpExtension
    b.emit(b.imports, spv::OpExtInstImport, b.cat({glsl}, Builder::str("GLSL.std.450")));
    b.emit(b.imports, spv::OpMemoryModel, {0, 1}); // Logical, GLSL450
    if (ms) {
        if (!declare_mesh_interface() && !opt.collect) return res;
    } else if (stage != Stage::Compute && !declare_interface() && !opt.collect) return res;
    analyse_cfg();
    scan_ssbo_bases();
    scan_reg_consts();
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
    if (ms) {
        // The program is a function that `main` calls between its set-up and its outputs (D-045).
        std::vector<uint32_t> program = std::move(b.body), mlocals;
        b.body.clear();
        if (opt.debug_names) b.name(fn, "program");
        uint32_t body_fn = fn;
        fn = b.id();
        uint32_t mlabel = b.id();
        emit_mesh_main(body_fn, mlocals);
        std::vector<uint32_t> mainf;
        Builder::emit(mainf, spv::OpFunction, {b.t_void(), fn, 0, b.t_fn(b.t_void())});
        Builder::emit(mainf, spv::OpLabel, {mlabel});
        mainf.insert(mainf.end(), mlocals.begin(), mlocals.end());
        mainf.insert(mainf.end(), b.body.begin(), b.body.end());
        Builder::emit(mainf, spv::OpFunctionEnd, {});
        program.insert(program.end(), mainf.begin(), mainf.end());
        b.body = std::move(program);
    }

    uint32_t model = stage == Stage::Vertex ? spv::Vertex : stage == Stage::Compute ? spv::GLCompute
                   : stage == Stage::Task ? spv::TaskEXT : stage == Stage::Mesh ? spv::MeshEXT : spv::Fragment;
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
    if (ms) {
        // Workgroup size: specialization constants 0..2 through the WorkgroupSize built-in, as for
        // compute (LocalSizeId would need the maintenance4 feature). Mesh: maximum vertices /
        // primitives; these literals equal specialization constants 4 / 5's defaults and the runtime
        // patches both.
        b.emit(b.exec, spv::OpExecutionMode, {fn, spv::ModeLocalSize, 32, 1, 1});
        uint32_t wg = b.id();
        Builder::emit(b.types, spv::OpSpecConstantComposite, {b.t_vec(tU(), 3), wg, spec(0, 32), spec(1, 1), spec(2, 1)});
        b.decorate(wg, spv::BuiltIn, {spv::WorkgroupSize});
        if (stage == Stage::Mesh) {
            b.emit(b.exec, spv::OpExecutionMode, {fn, spv::ModeOutputVertices, 64});
            b.emit(b.exec, spv::OpExecutionMode, {fn, spv::ModeOutputPrimitivesEXT, 64});
            b.emit(b.exec, spv::OpExecutionMode, {fn, spv::ModeOutputTrianglesEXT});
        }
    }
    if (stage == Stage::Fragment) {
        b.emit(b.exec, spv::OpExecutionMode, {fn, 7}); // OriginUpperLeft
        if (v_depth) b.emit(b.exec, spv::OpExecutionMode, {fn, 12}); // DepthReplacing
    }
    b.emit(b.exec, spv::OpExecutionMode, {fn, 4461, 32});  // SignedZeroInfNanPreserve, 32-bit floats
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
                                         nvsh::Stage::Geometry, nvsh::Stage::Fragment, nvsh::Stage::Compute,
                                         nvsh::Stage::Task, nvsh::Stage::Mesh};
    nvsh::Stage s = nvsh::program_stage(p);
    out->stage = s == nvsh::Stage::Vertex ? NVSH_STAGE_VERTEX : s == nvsh::Stage::TessControl ? NVSH_STAGE_TESS_CONTROL
               : s == nvsh::Stage::TessEval ? NVSH_STAGE_TESS_EVAL : s == nvsh::Stage::Geometry ? NVSH_STAGE_GEOMETRY
               : s == nvsh::Stage::Compute ? NVSH_STAGE_COMPUTE : s == nvsh::Stage::Task ? NVSH_STAGE_TASK
               : s == nvsh::Stage::Mesh ? NVSH_STAGE_MESH : NVSH_STAGE_FRAGMENT;
    out->code_bytes = p.code_offset() + p.code.size() * 16;
    out->code_hash = nvsh::program_hash(p, static_cast<const uint8_t *>(in->code));
    if (in->stage != NVSH_STAGE_ANY && (in->stage > NVSH_STAGE_MESH || stages[in->stage] != s)) {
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
    out->mesh_info = r.mesh_info;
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
