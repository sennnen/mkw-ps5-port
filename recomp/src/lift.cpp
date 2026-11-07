// ARM64 -> C lifter. Encodings and semantics follow the Arm Architecture Reference Manual for
// A-profile (DDI 0487), section C4 (encoding index) and the shared pseudocode. Written from the
// manual; no code from other recompilers or emulators.
#include "recomp/lift.h"

#include <cinttypes>
#include <cstring>
#include <format>
#include <vector>

namespace recomp {
namespace {

uint32_t bits(uint32_t w, int hi, int lo) { return (w >> lo) & ((hi - lo == 31) ? ~0u : ((1u << (hi - lo + 1)) - 1)); }
uint32_t bit(uint32_t w, int b) { return (w >> b) & 1; }
int64_t sext(uint64_t v, int n) { return (int64_t)(v << (64 - n)) >> (64 - n); }
uint64_t ones(unsigned n) { return n >= 64 ? ~0ull : ((1ull << n) - 1); }
std::string hex(uint64_t v) { return std::format("0x{:x}ull", v); }

// DecodeBitMasks() from the shared pseudocode.
bool decode_bit_masks(unsigned N, unsigned imms, unsigned immr, bool immediate, unsigned datasize,
                      uint64_t &wmask, uint64_t &tmask) {
    unsigned combined = (N << 6) | (~imms & 0x3f);
    if (combined == 0) return false;
    int len = 31 - __builtin_clz(combined);
    if (len < 1) return false;
    unsigned levels = (1u << len) - 1;
    if (immediate && (imms & levels) == levels) return false;
    unsigned S = imms & levels, R = immr & levels, d = (S - R) & levels;
    unsigned esize = 1u << len;
    if (esize > datasize) return false;
    uint64_t emask = ones(esize);
    uint64_t welem = ones(S + 1), telem = ones(d + 1);
    if (R) welem = ((welem >> R) | (welem << (esize - R))) & emask;
    wmask = tmask = 0;
    for (unsigned i = 0; i < datasize; i += esize) {
        wmask |= welem << i;
        tmask |= telem << i;
    }
    return true;
}

const char *kCond[16] = {"eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc",
                         "hi", "ls", "ge", "lt", "gt", "le", "al", "nv"};

class Lifter {
public:
    Lifter(const FunctionSpec &s, LiftStats &st) : spec_(s), stats_(st) {}

    std::string run() {
        size_t n = (spec_.end - spec_.begin) / 4;
        words_.resize(n);
        std::memcpy(words_.data(), spec_.code, n * 4);
        for (size_t i = 0; i < n; i++) scan_targets(words_[i], spec_.begin + i * 4);
        out_ += std::format("void {}(CpuState *c) {{\n", spec_.name);
        for (size_t i = 0; i < n; i++) {
            pc_ = spec_.begin + i * 4;
            uint32_t w = words_[i];
            if (labels_.count(pc_)) out_ += std::format("L_{:x}:;\n", pc_);
            mnem_ = "?";
            body_.clear();
            bool ok = lift(w);
            stats_.instructions++;
            if (!ok) {
                stats_.unimplemented++;
                body_ = std::format("rt_unimplemented(c, {}, 0x{:08x}u); return;", pcv(pc_), w);
            }
            out_ += std::format("    /* {:x}: {:08x}  {} */\n", pc_, w, mnem_);
            if (!body_.empty()) out_ += "    " + body_ + "\n";
        }
        out_ += "}\n";
        return out_;
    }

private:
    const FunctionSpec &spec_;
    LiftStats &stats_;
    std::vector<uint32_t> words_;
    std::set<uint64_t> labels_;
    uint64_t pc_ = 0;
    std::string out_, body_, mnem_;

    bool inside(uint64_t a) const { return a >= spec_.begin && a < spec_.end; }
    std::string pcv(uint64_t a) const { return std::format("RT_PC(0x{:x}ull)", a - spec_.image_base); }

    void scan_targets(uint32_t w, uint64_t pc) {
        std::optional<uint64_t> t;
        if (bits(w, 30, 26) == 0b00101 && !bit(w, 31)) t = pc + sext(bits(w, 25, 0) << 2, 28);
        else if (bits(w, 31, 24) == 0b01010100) t = pc + sext(bits(w, 23, 5) << 2, 21);
        else if (bits(w, 30, 25) == 0b011010) t = pc + sext(bits(w, 23, 5) << 2, 21);
        else if (bits(w, 30, 25) == 0b011011) t = pc + sext(bits(w, 18, 5) << 2, 16);
        if (t && inside(*t)) labels_.insert(*t);
    }

    // ---- register access ----
    static std::string X(unsigned r) { return r == 31 ? std::string("0ull") : std::format("c->x[{}]", r); }
    static std::string W(unsigned r) { return r == 31 ? std::string("0u") : std::format("(uint32_t)c->x[{}]", r); }
    static std::string XSP(unsigned r) { return r == 31 ? std::string("c->sp") : std::format("c->x[{}]", r); }
    static std::string WSP(unsigned r) { return r == 31 ? std::string("(uint32_t)c->sp") : std::format("(uint32_t)c->x[{}]", r); }
    static std::string R(unsigned r, bool sf) { return sf ? X(r) : W(r); }
    static std::string RSP(unsigned r, bool sf) { return sf ? XSP(r) : WSP(r); }
    // Write; for 32-bit results the upper half is zeroed.
    static std::string set(unsigned r, bool sf, const std::string &e) {
        if (r == 31) return std::format("(void)({});", e);
        return sf ? std::format("c->x[{}] = {};", r, e) : std::format("c->x[{}] = (uint32_t)({});", r, e);
    }
    static std::string set_sp(unsigned r, bool sf, const std::string &e) {
        if (r == 31) return sf ? std::format("c->sp = {};", e) : std::format("c->sp = (uint32_t)({});", e);
        return set(r, sf, e);
    }
    static const char *T(bool sf) { return sf ? "uint64_t" : "uint32_t"; }

    static std::string shifted(const std::string &v, unsigned type, unsigned amt, bool sf) {
        if (amt == 0 && type != 3) return v;
        switch (type) {
        case 0: return std::format("(({})({}) << {})", T(sf), v, amt);
        case 1: return std::format("(({})({}) >> {})", T(sf), v, amt);
        case 2: return std::format("{}({}, {})", sf ? "asr64" : "asr32", v, amt);
        default: return std::format("{}({}, {})", sf ? "ror64" : "ror32", v, amt);
        }
    }
    // ExtendReg(): option 0..7 = UXTB UXTH UXTW UXTX SXTB SXTH SXTW SXTX, then << shift.
    static std::string extended(unsigned r, unsigned option, unsigned shift, bool sf) {
        std::string v;
        switch (option) {
        case 0: v = std::format("(uint64_t)(uint8_t){}", X(r)); break;
        case 1: v = std::format("(uint64_t)(uint16_t){}", X(r)); break;
        case 2: v = std::format("(uint64_t)(uint32_t){}", X(r)); break;
        case 3: v = X(r); break;
        case 4: v = std::format("(uint64_t)(int64_t)(int8_t){}", X(r)); break;
        case 5: v = std::format("(uint64_t)(int64_t)(int16_t){}", X(r)); break;
        case 6: v = std::format("(uint64_t)(int64_t)(int32_t){}", X(r)); break;
        default: v = X(r); break;
        }
        if (shift) v = std::format("({} << {})", v, shift);
        return sf ? v : std::format("(uint32_t)({})", v);
    }

    std::string addsub(bool sf, bool sub, bool setflags, const std::string &a, const std::string &b) {
        if (setflags) {
            return sub ? std::format("{}(c, {}, ~({})({}), 1)", sf ? "add64_flags" : "add32_flags", a, T(sf), b)
                       : std::format("{}(c, {}, {}, 0)", sf ? "add64_flags" : "add32_flags", a, b);
        }
        return std::format("({})({} {} {})", T(sf), a, sub ? "-" : "+", b);
    }

    // ---- top-level decode (C4.1) ----
    bool lift(uint32_t w) {
        uint32_t op0 = bits(w, 28, 25);
        if ((op0 & 0b1110) == 0b1000) return dp_imm(w);
        if ((op0 & 0b1110) == 0b1010) return branch_sys(w);
        if ((op0 & 0b0101) == 0b0100) return ldst(w);
        if ((op0 & 0b0111) == 0b0101) return dp_reg(w);
        return false;  // SIMD/FP data processing and unallocated: not yet
    }

    // ---- data processing, immediate ----
    bool dp_imm(uint32_t w) {
        unsigned op = bits(w, 25, 23), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
        bool sf = bit(w, 31);
        switch (op) {
        case 0b000: case 0b001: {  // ADR, ADRP
            int64_t imm = sext((bits(w, 23, 5) << 2) | bits(w, 30, 29), 21);
            if (!bit(w, 31)) {
                mnem_ = "adr";
                body_ = set(rd, true, pcv(pc_ + imm));
            } else {
                mnem_ = "adrp";
                // Valid because the image base is 4 KiB aligned (asserted by the runtime).
                body_ = set(rd, true, pcv((pc_ & ~0xfffull) + (uint64_t)(imm << 12)));
            }
            return true;
        }
        case 0b010: {  // add/sub immediate
            bool sub = bit(w, 30), s = bit(w, 29);
            uint64_t imm = bits(w, 21, 10) << (bit(w, 22) ? 12 : 0);
            mnem_ = std::format("{}{} (imm)", sub ? "sub" : "add", s ? "s" : "");
            std::string e = addsub(sf, sub, s, RSP(rn, sf), hex(imm));
            body_ = s ? set(rd, sf, e) : set_sp(rd, sf, e);
            return true;
        }
        case 0b100: {  // logical immediate
            unsigned opc = bits(w, 30, 29), N = bit(w, 22);
            if (!sf && N) return false;
            uint64_t wmask, tmask;
            if (!decode_bit_masks(N, bits(w, 15, 10), bits(w, 21, 16), true, sf ? 64 : 32, wmask, tmask)) return false;
            static const char *names[4] = {"and", "orr", "eor", "ands"};
            static const char *ops[4] = {"&", "|", "^", "&"};
            mnem_ = std::format("{} (imm)", names[opc]);
            std::string e = std::format("({})({} {} {})", T(sf), R(rn, sf), ops[opc], hex(wmask));
            if (opc == 3) {
                body_ = std::format("{{ {} r = {}; {}(c, r); {} }}", T(sf), e, sf ? "logic64_flags" : "logic32_flags", set(rd, sf, "r"));
            } else {
                body_ = set_sp(rd, sf, e);
            }
            return true;
        }
        case 0b101: {  // move wide
            unsigned opc = bits(w, 30, 29), hw = bits(w, 22, 21);
            if (opc == 1 || (!sf && hw >= 2)) return false;
            uint64_t imm = (uint64_t)bits(w, 20, 5) << (hw * 16);
            if (opc == 0) { mnem_ = "movn"; body_ = set(rd, sf, hex(sf ? ~imm : (uint32_t)~imm)); }
            else if (opc == 2) { mnem_ = "movz"; body_ = set(rd, sf, hex(imm)); }
            else {
                mnem_ = "movk";
                body_ = set(rd, sf, std::format("({} & ~{}) | {}", X(rd), hex(0xffffull << (hw * 16)), hex(imm)));
            }
            return true;
        }
        case 0b110: {  // bitfield
            unsigned opc = bits(w, 30, 29), N = bit(w, 22), immr = bits(w, 21, 16), imms = bits(w, 15, 10);
            if (opc == 3 || N != (unsigned)sf) return false;
            if (!sf && (immr >= 32 || imms >= 32)) return false;
            uint64_t wmask, tmask;
            if (!decode_bit_masks(N, imms, immr, false, sf ? 64 : 32, wmask, tmask)) return false;
            static const char *names[3] = {"sbfm", "bfm", "ubfm"};
            mnem_ = names[opc];
            const char *t = T(sf);
            std::string src = R(rn, sf), rot = sf ? std::format("ror64({}, {})", src, immr) : std::format("ror32({}, {})", src, immr);
            std::string bot = opc == 1 ? std::format("((({}){} & ~({}){}) | ({} & {}))", t, R(rd, sf), t, hex(wmask), rot, hex(wmask))
                                       : std::format("({} & {})", rot, hex(wmask));
            std::string top = opc == 0 ? std::format("(({})0 - ((({}){} >> {}) & 1))", t, t, src, imms)
                                       : opc == 1 ? std::format("({}){}", t, R(rd, sf)) : std::format("({})0", t);
            body_ = set(rd, sf, std::format("({} & ~({}){}) | ({} & {})", top, t, hex(tmask), bot, hex(tmask)));
            return true;
        }
        case 0b111: {  // extract
            unsigned rm = bits(w, 20, 16), lsb = bits(w, 15, 10);
            if (bits(w, 30, 29) != 0 || bit(w, 21) || bit(w, 22) != (unsigned)sf || (!sf && lsb >= 32)) return false;
            mnem_ = "extr";
            if (lsb == 0) body_ = set(rd, sf, R(rm, sf));
            else body_ = set(rd, sf, std::format("(({})({}) >> {}) | (({})({}) << {})", T(sf), R(rm, sf), lsb, T(sf), R(rn, sf), (sf ? 64 : 32) - lsb));
            return true;
        }
        default: return false;
        }
    }

    // ---- branches, exception generation, system ----
    std::string goto_or_leave(uint64_t target) {
        if (inside(target)) return std::format("goto L_{:x};", target);
        if (spec_.function_at) if (auto f = spec_.function_at(target)) return std::format("{}(c); return;", *f);
        return std::format("rt_branch_indirect(c, {}); return;", pcv(target));
    }
    std::string call(uint64_t target) {
        std::string ret = std::format("c->x[30] = {}; ", pcv(pc_ + 4));
        if (spec_.function_at) if (auto f = spec_.function_at(target)) return ret + std::format("{}(c);", *f);
        return ret + std::format("rt_call_indirect(c, {});", pcv(target));
    }

    bool branch_sys(uint32_t w) {
        if (bits(w, 30, 26) == 0b00101) {  // B, BL
            uint64_t t = pc_ + sext(bits(w, 25, 0) << 2, 28);
            if (bit(w, 31)) { mnem_ = "bl"; body_ = call(t); }
            else { mnem_ = "b"; body_ = goto_or_leave(t); }
            return true;
        }
        if (bits(w, 30, 25) == 0b011010) {  // CBZ, CBNZ
            bool sf = bit(w, 31), nz = bit(w, 24);
            uint64_t t = pc_ + sext(bits(w, 23, 5) << 2, 21);
            mnem_ = nz ? "cbnz" : "cbz";
            body_ = std::format("if ({} {} 0) {{ {} }}", R(bits(w, 4, 0), sf), nz ? "!=" : "==", goto_or_leave(t));
            return true;
        }
        if (bits(w, 30, 25) == 0b011011) {  // TBZ, TBNZ
            unsigned b = (bit(w, 31) << 5) | bits(w, 23, 19);
            bool nz = bit(w, 24);
            uint64_t t = pc_ + sext(bits(w, 18, 5) << 2, 16);
            mnem_ = nz ? "tbnz" : "tbz";
            body_ = std::format("if ((({} >> {}) & 1) {} 0) {{ {} }}", X(bits(w, 4, 0)), b, nz ? "!=" : "==", goto_or_leave(t));
            return true;
        }
        if (bits(w, 31, 24) == 0b01010100) {  // B.cond, BC.cond
            unsigned cond = bits(w, 3, 0);
            uint64_t t = pc_ + sext(bits(w, 23, 5) << 2, 21);
            mnem_ = std::format("b.{}", kCond[cond]);
            body_ = cond >= 14 ? goto_or_leave(t) : std::format("if (cond_holds(c, {})) {{ {} }}", cond, goto_or_leave(t));
            return true;
        }
        if (bits(w, 31, 24) == 0b11010100) {  // exception generation
            unsigned opc = bits(w, 23, 21), ll = bits(w, 1, 0), imm = bits(w, 20, 5);
            if (bits(w, 4, 2)) return false;
            if (opc == 0 && ll == 1) { mnem_ = "svc"; body_ = std::format("rt_svc(c, {});", imm); return true; }
            if (opc == 1 && ll == 0) { mnem_ = "brk"; body_ = std::format("rt_brk(c, {}, {}); return;", imm, pcv(pc_)); return true; }
            return false;
        }
        if (bits(w, 31, 22) == 0b1101010100) return system(w);
        if (bits(w, 31, 25) == 0b1101011) return branch_reg(w);
        return false;
    }

    bool branch_reg(uint32_t w) {
        unsigned opc = bits(w, 24, 21), op2 = bits(w, 20, 16), op3 = bits(w, 15, 10), rn = bits(w, 9, 5), op4 = bits(w, 4, 0);
        if (op2 != 0b11111) return false;
        // Pointer authentication variants (BRAA, BLRAA, RETAA, ...) behave as their plain forms:
        // lifted code never signs pointers, so authentication is the identity (DECISIONS.md D-004).
        bool pac = (op3 & 0b111110) == 0b000010;
        if (op3 != 0 && !pac) return false;
        unsigned base = opc & 0b0111;  // bit 24 selects the register-modifier PAC forms
        if (base == 0b0010) {          // RET, RETAA, RETAB
            if (!pac && op4 != 0) return false;
            unsigned r = pac ? 30 : rn;
            mnem_ = pac ? "retaa/retab" : "ret";
            body_ = std::format("c->pc = {}; return;", X(r));
            return true;
        }
        if (base == 0b0000 || base == 0b0001) {
            if (!pac && op4 != 0) return false;
            if (base == 0) { mnem_ = pac ? "braa" : "br"; body_ = std::format("rt_branch_indirect(c, {}); return;", X(rn)); }
            else {
                mnem_ = pac ? "blraa" : "blr";
                body_ = std::format("{{ uint64_t t = {}; c->x[30] = {}; rt_call_indirect(c, t); }}", X(rn), pcv(pc_ + 4));
            }
            return true;
        }
        return false;
    }

    bool system(uint32_t w) {
        unsigned L = bit(w, 21), op0 = bits(w, 20, 19), op1 = bits(w, 18, 16), crn = bits(w, 15, 12),
                 crm = bits(w, 11, 8), op2 = bits(w, 7, 5), rt = bits(w, 4, 0);
        if (!L && op0 == 0 && op1 == 3 && crn == 2 && rt == 31) {  // HINT
            unsigned h = (crm << 3) | op2;
            mnem_ = std::format("hint #{}", h);
            // NOP, YIELD, WFE, WFI, SEV, SEVL, PAC/AUT hints, XPACLRI, BTI, ...: no architectural
            // effect for lifted code (PAC: D-004). WFE/YIELD are spin-loop hints only.
            body_ = "";
            return true;
        }
        if (!L && op0 == 0 && op1 == 3 && crn == 3 && rt == 31) {  // barriers
            switch (op2) {
            case 2: mnem_ = "clrex"; body_ = "c->excl_valid = 0;"; return true;
            case 4: mnem_ = "dsb"; body_ = "RT_FENCE();"; return true;
            case 5: mnem_ = "dmb"; body_ = "RT_FENCE();"; return true;
            case 6: mnem_ = "isb"; body_ = ""; return true;
            default: return false;
            }
        }
        if (op0 == 1 && !L) {  // SYS: cache maintenance
            if (op1 == 3 && crn == 7 && crm == 4 && op2 == 1) {
                mnem_ = "dc zva";
                body_ = std::format("memset(MEM({} & ~63ull), 0, 64);", X(rt));
                return true;
            }
            if (crn == 7) { mnem_ = "dc/ic (no-op)"; body_ = ""; return true; }
            return false;
        }
        if (op0 >= 2) {  // MRS / MSR (register)
            unsigned enc = bits(w, 20, 5);
            std::string reg;
            if (op0 == 3 && op1 == 3 && crn == 4 && crm == 2 && op2 == 0) reg = "nzcv";
            else if (op0 == 3 && op1 == 3 && crn == 4 && crm == 4 && op2 == 0) reg = "fpcr";
            else if (op0 == 3 && op1 == 3 && crn == 4 && crm == 4 && op2 == 1) reg = "fpsr";
            else if (op0 == 3 && op1 == 3 && crn == 13 && crm == 0 && op2 == 2) reg = "tpidr_el0";
            else if (op0 == 3 && op1 == 3 && crn == 13 && crm == 0 && op2 == 3) reg = "tpidrro_el0";
            if (L) {
                mnem_ = "mrs " + (reg.empty() ? std::format("s{}_{}_c{}_c{}_{}", op0, op1, crn, crm, op2) : reg);
                if (reg == "nzcv") body_ = set(rt, true, "get_nzcv(c)");
                else if (!reg.empty()) body_ = set(rt, true, std::format("(uint64_t)c->{}", reg));
                else body_ = set(rt, true, std::format("rt_read_sysreg(c, 0x{:x})", enc));
            } else {
                mnem_ = "msr " + (reg.empty() ? std::format("s{}_{}_c{}_c{}_{}", op0, op1, crn, crm, op2) : reg);
                if (reg == "nzcv") body_ = std::format("set_nzcv(c, (unsigned)({} >> 28));", X(rt));
                else if (reg == "fpcr" || reg == "fpsr") body_ = std::format("c->{} = (uint32_t){};", reg, X(rt));
                else if (!reg.empty()) body_ = std::format("c->{} = {};", reg, X(rt));
                else body_ = std::format("rt_write_sysreg(c, 0x{:x}, {});", enc, X(rt));
            }
            return true;
        }
        return false;
    }

    // ---- loads and stores (C4.1.66) ----
    // Integer access of `size` bytes at address variable `a`. kind: 0 store, 1 load zero-extend,
    // 2 load sign-extend to 64, 3 load sign-extend to 32.
    static std::string int_access(unsigned size, int kind, unsigned rt, const char *a) {
        static const char *rd[4] = {"rd8", "rd16", "rd32", "rd64"};
        static const char *wr[4] = {"wr8", "wr16", "wr32", "wr64"};
        static const char *st[4] = {"int8_t", "int16_t", "int32_t", "int64_t"};
        static const char *ut[4] = {"uint8_t", "uint16_t", "uint32_t", "uint64_t"};
        if (kind == 0) return std::format("{}({}, ({}){});", wr[size], a, ut[size], X(rt));
        std::string v = std::format("{}({})", rd[size], a);
        if (kind == 2) v = std::format("(uint64_t)(int64_t)({}){}", st[size], v);
        if (kind == 3) v = std::format("(uint32_t)(int32_t)({}){}", st[size], v);
        if (rt == 31) return std::format("(void){};", v);
        return kind == 3 ? std::format("c->x[{}] = (uint32_t){};", rt, v) : std::format("c->x[{}] = {};", rt, v);
    }
    // SIMD&FP register access of `bytes` (1..16). Loads zero the rest of the register.
    static std::string fp_access(unsigned bytes, bool load, unsigned rt, const char *a) {
        if (load) return std::format("memset(c->vreg[{0}], 0, 16); memcpy(c->vreg[{0}], MEM({1}), {2});", rt, a, bytes);
        return std::format("memcpy(MEM({}), c->vreg[{}], {});", a, rt, bytes);
    }
    // Decode (size, V, opc) of the single-register classes. Returns false if unallocated.
    // For integer: out kind/size; for SIMD&FP: out bytes. PRFM sets prefetch.
    static bool reg_class(unsigned size, bool V, unsigned opc, int &kind, unsigned &sz, unsigned &bytes, bool &prefetch) {
        prefetch = false;
        if (V) {
            if (opc & 2) { if (size != 0) return false; bytes = 16; }
            else bytes = 1u << size;
            kind = (opc & 1) ? 1 : 0;
            sz = 0;
            return true;
        }
        sz = size;
        switch (opc) {
        case 0: kind = 0; return true;
        case 1: kind = 1; return true;
        case 2: if (size == 3) { prefetch = true; kind = 1; return true; } kind = 2; return true;
        default: if (size >= 2) return false; kind = 3; return true;
        }
    }
    std::string access(bool V, int kind, unsigned sz, unsigned bytes, unsigned rt) {
        return V ? fp_access(bytes, kind != 0, rt, "a") : int_access(sz, kind, rt, "a");
    }

    bool ldst(uint32_t w) {
        unsigned op0 = bits(w, 31, 28), op2 = bits(w, 24, 23), op3 = bits(w, 21, 16), op4 = bits(w, 11, 10);
        bool V = bit(w, 26);
        unsigned rt = bits(w, 4, 0), rn = bits(w, 9, 5);
        // load/store exclusive, ordered, compare-and-swap
        if ((op0 & 0b0011) == 0b0000 && !V && bits(w, 29, 24) == 0b001000) return ldst_excl(w);
        // load register (literal)
        if ((op0 & 0b0011) == 0b0001 && !bit(w, 24)) {
            unsigned opc = bits(w, 31, 30);
            int64_t off = sext(bits(w, 23, 5) << 2, 21);
            std::string a = std::format("uint64_t a = {};", pcv(pc_ + off));
            if (V) {
                if (opc == 3) return false;
                mnem_ = "ldr (literal, simd&fp)";
                body_ = "{ " + a + " " + fp_access(4u << opc, true, rt, "a") + " }";
            } else if (opc == 3) {
                mnem_ = "prfm (literal)"; body_ = "";
            } else {
                mnem_ = opc == 2 ? "ldrsw (literal)" : "ldr (literal)";
                body_ = "{ " + a + " " + int_access(opc == 0 ? 2 : opc == 1 ? 3 : 2, opc == 2 ? 2 : 1, rt, "a") + " }";
            }
            return true;
        }
        // load/store pair
        if ((op0 & 0b0011) == 0b0010) return ldst_pair(w);
        // load/store register variants
        if ((op0 & 0b0011) == 0b0011) {
            unsigned size = bits(w, 31, 30), opc = bits(w, 23, 22);
            if (bit(w, 24)) {  // unsigned immediate
                int kind; unsigned sz, bytes; bool pf;
                if (!reg_class(size, V, opc, kind, sz, bytes, pf)) return false;
                unsigned scale = V ? __builtin_ctz(bytes) : size;
                uint64_t off = (uint64_t)bits(w, 21, 10) << scale;
                mnem_ = pf ? "prfm" : std::format("{} (uimm)", kind ? "ldr" : "str");
                if (pf) { body_ = ""; return true; }
                body_ = std::format("{{ uint64_t a = {} + {}; {} }}", XSP(rn), hex(off), access(V, kind, sz, bytes, rt));
                return true;
            }
            if (!bit(w, 21)) {  // imm9: unscaled, post-index, unprivileged, pre-index
                int kind; unsigned sz, bytes; bool pf;
                if (!reg_class(size, V, opc, kind, sz, bytes, pf)) return false;
                int64_t imm = sext(bits(w, 20, 12), 9);
                std::string addr = std::format("{} + {}", XSP(rn), hex((uint64_t)imm));
                switch (op4) {
                case 0: case 2:  // LDUR/STUR, LDTR/STTR (unprivileged == normal at EL0)
                    mnem_ = pf ? "prfum" : std::format("{} (unscaled)", kind ? "ldur" : "stur");
                    if (pf) { body_ = ""; return true; }
                    body_ = std::format("{{ uint64_t a = {}; {} }}", addr, access(V, kind, sz, bytes, rt));
                    return true;
                case 1:  // post-index
                    if (pf) return false;
                    mnem_ = std::format("{} (post)", kind ? "ldr" : "str");
                    body_ = std::format("{{ uint64_t a = {}; {} {} = a + {}; }}", XSP(rn), access(V, kind, sz, bytes, rt), XSP(rn), hex((uint64_t)imm));
                    return true;
                default:  // pre-index
                    if (pf) return false;
                    mnem_ = std::format("{} (pre)", kind ? "ldr" : "str");
                    body_ = std::format("{{ uint64_t a = {}; {} {} = a; }}", addr, access(V, kind, sz, bytes, rt), XSP(rn));
                    return true;
                }
            }
            if (op4 == 0b10) {  // register offset
                unsigned option = bits(w, 15, 13), S = bit(w, 12), rm = bits(w, 20, 16);
                if (!(option & 2)) return false;
                int kind; unsigned sz, bytes; bool pf;
                if (!reg_class(size, V, opc, kind, sz, bytes, pf)) return false;
                unsigned scale = V ? __builtin_ctz(bytes) : size;
                mnem_ = pf ? "prfm (reg)" : std::format("{} (reg)", kind ? "ldr" : "str");
                if (pf) { body_ = ""; return true; }
                body_ = std::format("{{ uint64_t a = {} + {}; {} }}", XSP(rn), extended(rm, option, S ? scale : 0, true), access(V, kind, sz, bytes, rt));
                return true;
            }
            if (op4 == 0b00 && !V) return ldst_atomic(w);
            return false;
        }
        (void)op2; (void)op3;
        return false;
    }

    bool ldst_pair(uint32_t w) {
        unsigned opc = bits(w, 31, 30), mode = bits(w, 24, 23), L = bit(w, 22);
        bool V = bit(w, 26);
        unsigned rt = bits(w, 4, 0), rt2 = bits(w, 14, 10), rn = bits(w, 9, 5);
        unsigned bytes; int kind = L ? 1 : 0; unsigned sz = 0;
        if (V) { if (opc == 3) return false; bytes = 4u << opc; }
        else {
            if (opc == 0) { sz = 2; bytes = 4; }
            else if (opc == 1) { if (!L) return false; sz = 2; bytes = 4; kind = 2; }  // LDPSW (STGP not supported)
            else if (opc == 2) { sz = 3; bytes = 8; }
            else return false;
        }
        int64_t off = sext(bits(w, 21, 15), 7) * (int64_t)bytes;
        std::string a2 = std::format("a + {}", bytes);
        std::string first = V ? fp_access(bytes, L, rt, "a") : int_access(sz, kind, rt, "a");
        std::string second = V ? fp_access(bytes, L, rt2, "a2") : int_access(sz, kind, rt2, "a2");
        mnem_ = std::format("{}{}", L ? "ldp" : "stp", mode == 1 ? " (post)" : mode == 3 ? " (pre)" : "");
        std::string base = XSP(rn);
        switch (mode) {
        case 0: case 2:
            body_ = std::format("{{ uint64_t a = {} + {}; uint64_t a2 = {}; {} {} }}", base, hex((uint64_t)off), a2, first, second);
            return true;
        case 1:
            body_ = std::format("{{ uint64_t a = {}; uint64_t a2 = {}; {} {} {} = a + {}; }}", base, a2, first, second, base, hex((uint64_t)off));
            return true;
        default:
            body_ = std::format("{{ uint64_t a = {} + {}; uint64_t a2 = {}; {} {} {} = a; }}", base, hex((uint64_t)off), a2, first, second, base);
            return true;
        }
    }

    static const char *order(bool acq, bool rel) {
        if (acq && rel) return "__ATOMIC_ACQ_REL";
        if (acq) return "__ATOMIC_ACQUIRE";
        if (rel) return "__ATOMIC_RELEASE";
        return "__ATOMIC_RELAXED";
    }
    static const char *ut(unsigned size) { static const char *t[4] = {"uint8_t", "uint16_t", "uint32_t", "uint64_t"}; return t[size]; }

    bool ldst_excl(uint32_t w) {
        unsigned size = bits(w, 31, 30), o2 = bit(w, 23), L = bit(w, 22), o1 = bit(w, 21), rs = bits(w, 20, 16),
                 o0 = bit(w, 15), rt2 = bits(w, 14, 10), rn = bits(w, 9, 5), rt = bits(w, 4, 0);
        unsigned n = 1u << size;
        if (!o2 && !o1) {  // LDXR/LDAXR, STXR/STLXR
            if (rt2 != 31) return false;
            if (L) {
                mnem_ = o0 ? "ldaxr" : "ldxr";
                body_ = std::format("{{ uint64_t v = ld_excl(c, {}, {}, {}); {} }}", XSP(rn), n, o0, set(rt, true, "v"));
            } else {
                mnem_ = o0 ? "stlxr" : "stxr";
                body_ = std::format("{{ uint32_t s = st_excl(c, {}, {}, ({}){}, {}); {} }}", XSP(rn), n, ut(size), X(rt), o0, set(rs, false, "s"));
            }
            return true;
        }
        if (o2 && !o1) {  // LDAR/LDLAR, STLR/STLLR
            if (rs != 31 || rt2 != 31) return false;
            if (L) {
                mnem_ = o0 ? "ldar" : "ldlar";
                body_ = set(rt, true, std::format("(uint64_t)__atomic_load_n(({} *)MEM({}), __ATOMIC_ACQUIRE)", ut(size), XSP(rn)));
            } else {
                mnem_ = o0 ? "stlr" : "stllr";
                body_ = std::format("__atomic_store_n(({} *)MEM({}), ({}){}, __ATOMIC_RELEASE);", ut(size), XSP(rn), ut(size), X(rt));
            }
            return true;
        }
        if (o2 && o1) {  // CAS, CASA, CASL, CASAL (B/H/W/X)
            if (rt2 != 31) return false;
            static const char *bitsz[4] = {"8", "16", "32", "64"};
            mnem_ = std::format("cas{}{}", L ? "a" : "", o0 ? "l" : "");
            body_ = std::format("{{ uint64_t o = at_cas{}({}, ({}){}, ({}){}, {}); {} }}", bitsz[size], XSP(rn), ut(size), X(rs), ut(size), X(rt),
                                order(L, o0), set(rs, true, "o"));
            return true;
        }
        return false;  // LDXP/STXP, CASP: not yet (need 128-bit atomics on the PS5 toolchain)
    }

    bool ldst_atomic(uint32_t w) {
        unsigned size = bits(w, 31, 30), A = bit(w, 23), Rl = bit(w, 22), rs = bits(w, 20, 16), o3 = bit(w, 15),
                 opc = bits(w, 14, 12), rn = bits(w, 9, 5), rt = bits(w, 4, 0);
        static const char *bitsz[4] = {"8", "16", "32", "64"};
        if (o3 && opc == 4) {  // LDAPR, LDAPRH, LDAPRB (RCpc)
            if (!A || Rl || rs != 31) return false;
            mnem_ = "ldapr";
            body_ = set(rt, true, std::format("(uint64_t)__atomic_load_n(({} *)MEM({}), __ATOMIC_ACQUIRE)", ut(size), XSP(rn)));
            return true;
        }
        static const char *ops[8] = {"add", "clr", "eor", "set", "smax", "smin", "umax", "umin"};
        const char *op;
        if (o3) { if (opc != 0) return false; op = "swp"; }
        else op = ops[opc];
        mnem_ = std::format("{}{}{}", o3 ? "swp" : std::string("ld") + op, A ? "a" : "", Rl ? "l" : "");
        body_ = std::format("{{ uint64_t o = at_{}{}({}, ({}){}, {}); {} }}", op, bitsz[size], XSP(rn), ut(size), X(rs),
                            order(A && rt != 31, Rl), set(rt, true, "o"));
        return true;
    }

    // ---- data processing, register ----
    bool dp_reg(uint32_t w) {
        bool sf = bit(w, 31);
        unsigned op1 = bit(w, 28), op2 = bits(w, 24, 21), rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
        if (!op1) {
            if (!(op2 & 8)) {  // logical (shifted register)
                unsigned opc = bits(w, 30, 29), shift = bits(w, 23, 22), N = bit(w, 21), imm6 = bits(w, 15, 10);
                if (!sf && imm6 >= 32) return false;
                static const char *names[2][4] = {{"and", "orr", "eor", "ands"}, {"bic", "orn", "eon", "bics"}};
                static const char *ops[4] = {"&", "|", "^", "&"};
                mnem_ = names[N][opc];
                std::string m = shifted(R(rm, sf), shift, imm6, sf);
                if (N) m = std::format("~({})({})", T(sf), m);
                std::string e = std::format("({})({} {} {})", T(sf), R(rn, sf), ops[opc], m);
                if (opc == 3) body_ = std::format("{{ {} r = {}; {}(c, r); {} }}", T(sf), e, sf ? "logic64_flags" : "logic32_flags", set(rd, sf, "r"));
                else body_ = set(rd, sf, e);
                return true;
            }
            bool sub = bit(w, 30), s = bit(w, 29);
            if (!(op2 & 1)) {  // add/sub (shifted register)
                unsigned shift = bits(w, 23, 22), imm6 = bits(w, 15, 10);
                if (shift == 3 || (!sf && imm6 >= 32)) return false;
                mnem_ = std::format("{}{} (shifted)", sub ? "sub" : "add", s ? "s" : "");
                body_ = set(rd, sf, addsub(sf, sub, s, R(rn, sf), shifted(R(rm, sf), shift, imm6, sf)));
                return true;
            }
            // add/sub (extended register)
            unsigned opt = bits(w, 23, 22), option = bits(w, 15, 13), imm3 = bits(w, 12, 10);
            if (opt != 0 || imm3 > 4) return false;
            mnem_ = std::format("{}{} (extended)", sub ? "sub" : "add", s ? "s" : "");
            std::string e = addsub(sf, sub, s, RSP(rn, sf), extended(rm, option, imm3, sf));
            body_ = s ? set(rd, sf, e) : set_sp(rd, sf, e);
            return true;
        }
        if (op2 == 0b0000) {  // add/sub with carry
            if (bits(w, 15, 10) != 0) return false;
            bool sub = bit(w, 30), s = bit(w, 29);
            mnem_ = std::format("{}{}", sub ? "sbc" : "adc", s ? "s" : "");
            std::string b = sub ? std::format("~({})({})", T(sf), R(rm, sf)) : R(rm, sf);
            if (s) body_ = set(rd, sf, std::format("{}(c, {}, {}, c->c)", sf ? "add64_flags" : "add32_flags", R(rn, sf), b));
            else body_ = set(rd, sf, std::format("({})({} + {} + c->c)", T(sf), R(rn, sf), b));
            return true;
        }
        if (op2 == 0b0010) {  // conditional compare
            if (!bit(w, 29) || bit(w, 10) || bit(w, 4)) return false;
            bool sub = bit(w, 30), imm = bit(w, 11);
            unsigned cond = bits(w, 15, 12), nzcv = bits(w, 3, 0);
            std::string b = imm ? hex(rm) : R(rm, sf);
            mnem_ = std::format("{} ({})", sub ? "ccmp" : "ccmn", imm ? "imm" : "reg");
            body_ = std::format("if (cond_holds(c, {})) {{ (void){}; }} else set_nzcv(c, {});", cond, addsub(sf, sub, true, R(rn, sf), b), nzcv);
            return true;
        }
        if (op2 == 0b0100) {  // conditional select
            if (bit(w, 29) || bit(w, 11)) return false;
            unsigned op = bit(w, 30), o2 = bit(w, 10), cond = bits(w, 15, 12);
            static const char *names[2][2] = {{"csel", "csinc"}, {"csinv", "csneg"}};
            mnem_ = names[op][o2];
            std::string alt = R(rm, sf);
            if (op == 0 && o2 == 1) alt = std::format("({})({} + 1)", T(sf), alt);
            if (op == 1 && o2 == 0) alt = std::format("({})~({})", T(sf), alt);
            if (op == 1 && o2 == 1) alt = std::format("({})(0 - ({}))", T(sf), alt);
            body_ = set(rd, sf, std::format("cond_holds(c, {}) ? ({}){} : ({}){}", cond, T(sf), R(rn, sf), T(sf), alt));
            return true;
        }
        if (op2 == 0b0110) {
            if (bit(w, 29)) return false;
            unsigned opcode = bits(w, 15, 10);
            if (!bit(w, 30)) {  // data processing (2 source)
                const char *s = sf ? "64" : "32";
                switch (opcode) {
                case 0b000010: mnem_ = "udiv"; body_ = set(rd, sf, std::format("udiv{}({}, {})", s, R(rn, sf), R(rm, sf))); return true;
                case 0b000011: mnem_ = "sdiv"; body_ = set(rd, sf, std::format("sdiv{}({}, {})", s, R(rn, sf), R(rm, sf))); return true;
                case 0b001000: mnem_ = "lslv"; body_ = set(rd, sf, std::format("({})({} << ({} & {}))", T(sf), R(rn, sf), R(rm, sf), sf ? 63 : 31)); return true;
                case 0b001001: mnem_ = "lsrv"; body_ = set(rd, sf, std::format("({})({} >> ({} & {}))", T(sf), R(rn, sf), R(rm, sf), sf ? 63 : 31)); return true;
                case 0b001010: mnem_ = "asrv"; body_ = set(rd, sf, std::format("asr{}({}, (unsigned){})", s, R(rn, sf), R(rm, sf))); return true;
                case 0b001011: mnem_ = "rorv"; body_ = set(rd, sf, std::format("ror{}({}, (unsigned){})", s, R(rn, sf), R(rm, sf))); return true;
                default: return false;  // CRC32*, PACGA, SUBP...: not yet
                }
            }
            // data processing (1 source)
            unsigned opcode2 = bits(w, 20, 16);
            if (opcode2 == 0b00001 && sf) {  // PACIA, AUTIA, XPACI, ...: identity (D-004)
                mnem_ = "pac/aut/xpac";
                body_ = "";
                return true;
            }
            if (opcode2 != 0) return false;
            switch (opcode) {
            case 0: mnem_ = "rbit"; body_ = set(rd, sf, std::format("{}({})", sf ? "rbit64" : "rbit32", R(rn, sf))); return true;
            case 1: mnem_ = "rev16"; body_ = set(rd, sf, std::format("({})rev16_64({})", T(sf), R(rn, sf))); return true;
            case 2:
                if (sf) { mnem_ = "rev32"; body_ = set(rd, true, std::format("rev32_64({})", X(rn))); }
                else { mnem_ = "rev"; body_ = set(rd, false, std::format("__builtin_bswap32({})", W(rn))); }
                return true;
            case 3: if (!sf) return false; mnem_ = "rev"; body_ = set(rd, true, std::format("__builtin_bswap64({})", X(rn))); return true;
            case 4: mnem_ = "clz"; body_ = set(rd, sf, std::format("{}({})", sf ? "clz64" : "clz32", R(rn, sf))); return true;
            case 5: mnem_ = "cls"; body_ = set(rd, sf, std::format("{}({})", sf ? "cls64" : "cls32", R(rn, sf))); return true;
            default: return false;
            }
        }
        if (op2 & 8) {  // data processing (3 source)
            unsigned op54 = bits(w, 30, 29), op31 = bits(w, 23, 21), o0 = bit(w, 15), ra = bits(w, 14, 10);
            if (op54) return false;
            const char *pm = o0 ? "-" : "+";
            switch (op31) {
            case 0:
                mnem_ = o0 ? "msub" : "madd";
                body_ = set(rd, sf, std::format("({})({} {} ({})({} * {}))", T(sf), R(ra, sf), pm, T(sf), R(rn, sf), R(rm, sf)));
                return true;
            case 1: case 5: {
                if (!sf) return false;
                bool u = op31 == 5;
                mnem_ = std::format("{}m{}l", u ? "u" : "s", o0 ? "subl" : "addl");
                std::string a = u ? std::format("(uint64_t){}", W(rn)) : std::format("(uint64_t)(int64_t)(int32_t){}", W(rn));
                std::string b = u ? std::format("(uint64_t){}", W(rm)) : std::format("(uint64_t)(int64_t)(int32_t){}", W(rm));
                body_ = set(rd, true, std::format("{} {} ({} * {})", X(ra), pm, a, b));
                return true;
            }
            case 2: case 6:
                if (!sf || o0) return false;
                mnem_ = op31 == 6 ? "umulh" : "smulh";
                body_ = set(rd, true, std::format("{}({}, {})", op31 == 6 ? "umulh64" : "smulh64", X(rn), X(rm)));
                return true;
            default: return false;
            }
        }
        return false;
    }
};

}  // namespace

std::string lift_function(const FunctionSpec &spec, LiftStats &stats) {
    return Lifter(spec, stats).run();
}

std::string mnemonic(uint32_t insn) {
    static uint8_t dummy[4];
    std::memcpy(dummy, &insn, 4);
    FunctionSpec s{"m", dummy, 0, 4, 0, nullptr};
    LiftStats st;
    std::string c = lift_function(s, st);
    auto p = c.find("  ", c.find("/* 0:"));
    auto e = c.find(" */", p);
    return st.unimplemented ? "?" : c.substr(p + 2, e - p - 2);
}

}  // namespace recomp
