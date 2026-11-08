// ARM64 -> C lifter. Encodings and semantics follow the Arm Architecture Reference Manual for
// A-profile (DDI 0487), section C4 (encoding index) and the shared pseudocode. Written from the
// manual; no code from other recompilers or emulators.
#include "recomp/lift.h"

#include <cinttypes>
#include <cstring>
#include <format>
#include <regex>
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
        if (spec_.jump_tables)
            for (auto &[br, ts] : *spec_.jump_tables)
                if (inside(br)) for (uint64_t t : ts) if (inside(t)) labels_.insert(t);
        // The body is generated first; register caching (D-021) then declares locals for the
        // registers it uses and expands the @SO@ (sync out) / @SI@ (sync in) markers.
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
                body_ = std::format("@SO@ rt_unimplemented(c, {}, 0x{:08x}u); return;", pcv(pc_), w);
            }
            if (spec_.compact) {
                out_ += std::format("/*{:x}*/ {}\n", pc_, body_);
            } else {
                out_ += std::format("    /* {:x}: {:08x}  {} */\n", pc_, w, mnem_);
                if (!body_.empty()) out_ += "    " + body_ + "\n";
            }
        }
        out_ += "@SO@\n";
        std::string enter = spec_.trace ? std::format("    rt_trace_enter(c, RT_PC(0x{:x}ull));\n", spec_.begin - spec_.image_base) : "";
        return std::format("void {}(CpuState *c) {{\n", spec_.name) + enter + cache_registers(out_, spec_.abi_sync) + "}\n";
    }

private:
    // Register caching (D-021): guest registers live in C locals (gx0..gx30, gsp, gF) inside a
    // function and are written back to CpuState at sync points (calls, indirect branches, returns,
    // SVC, traps), then reloaded after calls. Only registers the function uses are cached; only
    // those it writes are stored back.
    static std::string cache_registers(const std::string &body, bool abi) {
        static const std::regex use_re(R"(\bgx(\d+)\b)"), def_re(R"(\bgx(\d+) = )");
        std::set<int> used, written;
        for (auto it = std::sregex_iterator(body.begin(), body.end(), use_re); it != std::sregex_iterator(); ++it)
            used.insert(std::stoi((*it)[1]));
        for (auto it = std::sregex_iterator(body.begin(), body.end(), def_re); it != std::sregex_iterator(); ++it)
            written.insert(std::stoi((*it)[1]));
        bool sp = body.find("gsp") != std::string::npos, sp_w = body.find("gsp = ") != std::string::npos;
        bool fl = body.find("gF") != std::string::npos;
        // Calls (@CO@/@CI@) follow the AArch64 procedure call standard: store argument/result
        // registers x0-x8, the platform register x18, the callee-saved x19-x29 and SP (so the
        // values callees save on the stack are right for unwinding); reload only x0-x8 and x18
        // afterwards (callees preserve x19-x29 and SP; x9-x17, x30 and NZCV are dead across a call
        // in compiled code). Everything else (@SO@/@SI@: SVC, returns, indirect jumps, traps) syncs
        // all cached registers.
        auto at_call_out = [](int r) { return r <= 8 || r >= 18; };
        auto at_call_in = [](int r) { return r <= 8 || r == 18; };
        // Returns (@RO@) store what the caller can see: results x0-x8, x18, x19-x29 and SP. Tail
        // calls and indirect jumps (@TO@) use the call set (which includes x30: the callee returns
        // through it) plus x16/x17, the intra-procedure-call registers: PLT stubs, PLT0 and rtld's
        // lazy resolver pass values in them across exactly these jumps. NZCV is synced only at
        // full sync points (falling off the end, SVC, traps).
        auto at_ret = [](int r) { return r <= 8 || (r >= 18 && r <= 29); };
        std::string decl, out, in, cout, cin, rout, tout;
        for (int r : used) {
            decl += std::format("    uint64_t gx{0} = c->x[{0}];\n", r);
            in += std::format("gx{0} = c->x[{0}]; ", r);
            if (at_call_in(r)) cin += std::format("gx{0} = c->x[{0}]; ", r);
        }
        for (int r : written) {
            out += std::format("c->x[{0}] = gx{0}; ", r);
            if (at_ret(r)) rout += std::format("c->x[{0}] = gx{0}; ", r);
            if (at_call_out(r) && r != 30) cout += std::format("c->x[{0}] = gx{0}; ", r);
            if (r == 30) cout += "c->x[30] = gx30; ";
            if (r == 16 || r == 17) tout += std::format("c->x[{0}] = gx{0}; ", r);
        }
        if (sp) { decl += "    uint64_t gsp = c->sp;\n"; in += "gsp = c->sp; "; }
        if (sp_w) { out += "c->sp = gsp; "; cout += "c->sp = gsp; "; rout += "c->sp = gsp; "; }
        if (fl) { decl += "    Flags gF = c->f;\n"; in += "gF = c->f; "; out += "c->f = gF; "; }
        tout = cout + tout;
        if (!abi) { cout = out; cin = in; rout = out; tout = out; }
        std::string r;
        r.reserve(body.size() + decl.size() + 64);
        r += decl;
        size_t pos = 0;
        while (true) {
            size_t a = body.find('@', pos);
            if (a == std::string::npos) { r.append(body, pos, std::string::npos); break; }
            r.append(body, pos, a - pos);
            if (body.compare(a, 4, "@SO@") == 0) { r += out; pos = a + 4; }
            else if (body.compare(a, 4, "@SI@") == 0) { r += in; pos = a + 4; }
            else if (body.compare(a, 4, "@CO@") == 0) { r += cout; pos = a + 4; }
            else if (body.compare(a, 4, "@CI@") == 0) { r += cin; pos = a + 4; }
            else if (body.compare(a, 4, "@RO@") == 0) { r += rout; pos = a + 4; }
            else if (body.compare(a, 4, "@TO@") == 0) { r += tout; pos = a + 4; }
            else { r += '@'; pos = a + 1; }
        }
        return r;
    }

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
    static std::string X(unsigned r) { return r == 31 ? std::string("0ull") : std::format("gx{}", r); }
    static std::string W(unsigned r) { return r == 31 ? std::string("0u") : std::format("(uint32_t)gx{}", r); }
    static std::string XSP(unsigned r) { return r == 31 ? std::string("gsp") : std::format("gx{}", r); }
    static std::string WSP(unsigned r) { return r == 31 ? std::string("(uint32_t)gsp") : std::format("(uint32_t)gx{}", r); }
    static std::string R(unsigned r, bool sf) { return sf ? X(r) : W(r); }
    static std::string RSP(unsigned r, bool sf) { return sf ? XSP(r) : WSP(r); }
    // Write; for 32-bit results the upper half is zeroed.
    static std::string set(unsigned r, bool sf, const std::string &e) {
        if (r == 31) return std::format("(void)({});", e);
        return sf ? std::format("gx{} = {};", r, e) : std::format("gx{} = (uint32_t)({});", r, e);
    }
    static std::string set_sp(unsigned r, bool sf, const std::string &e) {
        if (r == 31) return sf ? std::format("gsp = {};", e) : std::format("gsp = (uint32_t)({});", e);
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
            return sub ? std::format("{}(&gF, {}, ~({})({}), 1)", sf ? "add64_flags" : "add32_flags", a, T(sf), b)
                       : std::format("{}(&gF, {}, {}, 0)", sf ? "add64_flags" : "add32_flags", a, b);
        }
        return std::format("({})({} {} {})", T(sf), a, sub ? "-" : "+", b);
    }

    // ---- top-level decode (C4.1) ----
    bool lift(uint32_t w) {
        if (bits(w, 31, 16) == 0) {  // UDF #imm16: the game's deliberate traps
            mnem_ = "udf";
            body_ = std::format("@SO@ rt_udf(c, {}, {}); return;", pcv(pc_), bits(w, 15, 0));
            return true;
        }
        uint32_t op0 = bits(w, 28, 25);
        if ((op0 & 0b1110) == 0b1000) return dp_imm(w);
        if ((op0 & 0b1110) == 0b1010) return branch_sys(w);
        if ((op0 & 0b0101) == 0b0100) return ldst(w);
        if ((op0 & 0b0111) == 0b0101) return dp_reg(w);
        if ((op0 & 0b0111) == 0b0111) return simd_fp(w);
        return false;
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
                body_ = std::format("{{ {} r = {}; {}(&gF, r); {} }}", T(sf), e, sf ? "logic64_flags" : "logic32_flags", set(rd, sf, "r"));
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
        // A backward branch closes a loop: RT_LOOP_BARRIER makes the C compiler re-read guest memory
        // on every iteration, as the hardware does (a spin-wait on another thread's store must see it).
        if (inside(target)) return std::format("{}goto L_{:x};", target <= pc_ ? "RT_LOOP_BARRIER(); " : "", target);
        if (spec_.function_at) if (auto f = spec_.function_at(target)) return std::format("@TO@ {}(c); return;", *f);
        return std::format("@TO@ rt_branch_indirect(c, {}); return;", pcv(target));
    }
    std::string call(uint64_t target) {
        std::string ret = std::format("gx30 = {}; ", pcv(pc_ + 4));
        if (spec_.function_at) if (auto f = spec_.function_at(target)) return ret + std::format("@CO@ {}(c); @CI@", *f);
        return ret + std::format("@CO@ rt_call_indirect(c, {}); @CI@", pcv(target));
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
            body_ = cond >= 14 ? goto_or_leave(t) : std::format("if (cond_holds(&gF, {})) {{ {} }}", cond, goto_or_leave(t));
            return true;
        }
        if (bits(w, 31, 24) == 0b11010100) {  // exception generation
            unsigned opc = bits(w, 23, 21), ll = bits(w, 1, 0), imm = bits(w, 20, 5);
            if (bits(w, 4, 2)) return false;
            if (opc == 0 && ll == 1) { mnem_ = "svc"; body_ = std::format("@SO@ rt_svc(c, {}); @SI@", imm); return true; }
            if (opc == 1 && ll == 0) { mnem_ = "brk"; body_ = std::format("@SO@ rt_brk(c, {}, {}); return;", imm, pcv(pc_)); return true; }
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
            body_ = spec_.trace ? std::format("@RO@ rt_trace_exit(c, RT_PC(0x{:x}ull)); c->pc = {}; return;", spec_.begin - spec_.image_base, X(r))
                                : std::format("@RO@ c->pc = {}; return;", X(r));
            return true;
        }
        if (base == 0b0000 || base == 0b0001) {
            if (!pac && op4 != 0) return false;
            if (base == 0) {
                mnem_ = pac ? "braa" : "br";
                const std::vector<uint64_t> *jt = nullptr;
                if (spec_.jump_tables) { auto it = spec_.jump_tables->find(pc_); if (it != spec_.jump_tables->end()) jt = &it->second; }
                if (jt) {  // resolved jump table: a switch over the case labels
                    std::set<uint64_t> uniq(jt->begin(), jt->end());
                    std::string sw = std::format("{}switch ({} - {}) {{ ", *uniq.begin() <= pc_ ? "RT_LOOP_BARRIER(); " : "", X(rn), pcv(0));
                    for (uint64_t t : uniq) sw += std::format("case 0x{:x}: goto L_{:x}; ", t - spec_.image_base, t);
                    body_ = sw + std::format("default: @TO@ rt_branch_indirect(c, {}); return; }}", X(rn));
                } else {
                    body_ = std::format("@TO@ rt_branch_indirect(c, {}); return;", X(rn));
                }
            }
            else {
                mnem_ = pac ? "blraa" : "blr";
                body_ = std::format("{{ uint64_t t = {}; gx30 = {}; @CO@ rt_call_indirect(c, t); @CI@ }}", X(rn), pcv(pc_ + 4));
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
                if (reg == "nzcv") body_ = set(rt, true, "get_nzcv(&gF)");
                else if (!reg.empty()) body_ = set(rt, true, std::format("(uint64_t)c->{}", reg));
                else body_ = set(rt, true, std::format("rt_read_sysreg(c, 0x{:x})", enc));
            } else {
                mnem_ = "msr " + (reg.empty() ? std::format("s{}_{}_c{}_c{}_{}", op0, op1, crn, crm, op2) : reg);
                if (reg == "nzcv") body_ = std::format("set_nzcv(&gF, (unsigned)({} >> 28));", X(rt));
                else if (reg == "fpcr") body_ = std::format("c->fpcr = (uint32_t){}; rt_fpcr_apply(c->fpcr);", X(rt));
                else if (reg == "fpsr") body_ = std::format("c->fpsr = (uint32_t){};", X(rt));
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
        return kind == 3 ? std::format("gx{} = (uint32_t){};", rt, v) : std::format("gx{} = {};", rt, v);
    }
    // SIMD&FP register access of `bytes` (1..16). Loads zero the rest of the register.
    static std::string fp_access(unsigned bytes, bool load, unsigned rt, const char *a) {
        if (load) return std::format("memset(c->vreg[{0}], 0, 16); memcpy(c->vreg[{0}], MEM({1}), {2});", rt, a, bytes);
        return std::format("WATCH_STORE({0}, {2}, 0); memcpy(MEM({0}), c->vreg[{1}], {2});", a, rt, bytes);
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
        // AdvSIMD load/store multiple and single structures
        if (!bit(w, 31) && V && bits(w, 29, 25) == 0b00110) return ldst_simd_struct(w);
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
                body_ = std::format("WATCH_STORE({1}, {4}, {3}); __atomic_store_n(({0} *)MEM({1}), ({2}){3}, __ATOMIC_RELEASE);", ut(size), XSP(rn), ut(size), X(rt), 1u << size);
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
        if (!o2 && o1 && !bit(w, 31)) {  // CASP, CASPA, CASPL, CASPAL: register pairs
            if (rt2 != 31 || (rs & 1) || (rt & 1)) return false;
            bool sz64 = bit(w, 30);
            mnem_ = std::format("casp{}{}", L ? "a" : "", o0 ? "l" : "");
            if (sz64)
                body_ = std::format("{{ unsigned __int128 o = at_cas128({}, ((unsigned __int128){} << 64) | {}, ((unsigned __int128){} << 64) | {}, {}); {} {} }}",
                                    XSP(rn), X(rs + 1), X(rs), X(rt + 1), X(rt), order(L, o0), set(rs, true, "(uint64_t)o"), set(rs + 1, true, "(uint64_t)(o >> 64)"));
            else
                body_ = std::format("{{ uint64_t o = at_cas64({}, ((uint64_t){} << 32) | {}, ((uint64_t){} << 32) | {}, {}); {} {} }}",
                                    XSP(rn), W(rs + 1), W(rs), W(rt + 1), W(rt), order(L, o0), set(rs, false, "o"), set(rs + 1, false, "o >> 32"));
            return true;
        }
        return false;  // LDXP/STXP: not yet (not used by the game)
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

    // ---- SIMD and floating point (C4.1.68 onwards) ----
    // VFPExpandImm(): 8-bit immediate to single (N=32) or double (N=64).
    static uint64_t vfp_expand_imm(unsigned imm8, int N) {
        int E = N == 32 ? 8 : 11, F = N - E - 1;
        uint64_t sign = imm8 >> 7, b6 = (imm8 >> 6) & 1;
        uint64_t exp = ((b6 ^ 1) << (E - 1)) | ((b6 ? ones(E - 3) : 0) << 2) | ((imm8 >> 4) & 3);
        uint64_t frac = (uint64_t)(imm8 & 15) << (F - 4);
        return (sign << (N - 1)) | (exp << F) | frac;
    }
    // AdvSIMDExpandImm(op, cmode, imm8).
    static bool simd_expand_imm(unsigned op, unsigned cmode, unsigned imm8, uint64_t &out) {
        uint64_t i = imm8;
        switch (cmode >> 1) {
        case 0: out = (i << 32) | i; return true;
        case 1: out = (i << 40) | (i << 8); return true;
        case 2: out = (i << 48) | (i << 16); return true;
        case 3: out = (i << 56) | (i << 24); return true;
        case 4: out = (i << 48) | (i << 32) | (i << 16) | i; return true;
        case 5: out = (i << 56) | (i << 40) | (i << 24) | (i << 8); return true;
        case 6: {
            uint64_t e = (cmode & 1) ? ((i << 16) | 0xffff) : ((i << 8) | 0xff);
            out = (e << 32) | e;
            return true;
        }
        default:
            if (!(cmode & 1) && !op) { out = i * 0x0101010101010101ull; return true; }
            if (!(cmode & 1) && op) {
                out = 0;
                for (int b = 0; b < 8; b++) if (i >> b & 1) out |= 0xffull << (8 * b);
                return true;
            }
            if ((cmode & 1) && !op) {
                uint64_t f = ((i >> 7) << 31) | ((((i >> 6) & 1) ^ 1) << 30) | (((i >> 6) & 1 ? 0x1fu : 0u) << 25) | ((i & 0x3f) << 19);
                out = (f << 32) | f;
                return true;
            }
            out = vfp_expand_imm(imm8, 64);  // FMOV Vd.2D (caller checks Q)
            return true;
        }
    }
    static std::string V(unsigned n) { return std::format("c->vreg[{}]", n); }

    bool simd_fp(uint32_t w) {
        unsigned rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
        // Scalar floating point: bits 30:24 = 0011110 (data processing) or 0011111 (3-source).
        if (bits(w, 30, 24) == 0b0011111 && !bit(w, 31)) return fp_3source(w);
        if (bits(w, 30, 24) == 0b0011110) {
            if (!bit(w, 21)) return fp_fixed(w);
            unsigned op3 = bits(w, 11, 10);
            if (op3 != 0 && bit(w, 31)) return false;
            if (op3 == 0b01) return fp_ccmp(w);
            if (op3 == 0b10) return fp_2source(w);
            if (op3 == 0b11) return fp_csel(w);
            if (bits(w, 15, 10) == 0) return fp_int(w);
            if (bit(w, 31)) return false;
            if (bits(w, 14, 10) == 0b10000) return fp_1source(w);
            if (bits(w, 13, 10) == 0b1000) return fp_cmp(w);
            if (bits(w, 12, 10) == 0b100) {  // FMOV (scalar, immediate)
                unsigned type = bits(w, 23, 22), imm8 = bits(w, 20, 13);
                if (bits(w, 9, 5) || type > 1) return false;
                mnem_ = "fmov (imm)";
                body_ = type == 0 ? std::format("ws(c, {}, 0x{:x}u);", rd, vfp_expand_imm(imm8, 32))
                                  : std::format("wd(c, {}, 0x{:x}ull);", rd, vfp_expand_imm(imm8, 64));
                return true;
            }
            return false;
        }
        // AdvSIMD modified immediate: 0 Q op 0111100000 abc cmode o2 1 defgh Rd
        if (!bit(w, 31) && bits(w, 28, 19) == 0b0111100000 && bit(w, 10)) {
            unsigned Q = bit(w, 30), op = bit(w, 29), cmode = bits(w, 15, 12), o2 = bit(w, 11);
            unsigned imm8 = (bits(w, 18, 16) << 5) | bits(w, 9, 5);
            if (o2) return false;  // FMOV (vector, half precision): not yet
            if (cmode == 0b1111 && op && !Q) return false;
            uint64_t imm;
            simd_expand_imm(op, cmode, imm8, imm);
            bool orr = !op && (((cmode & 0b1001) == 0b0001) || ((cmode & 0b1101) == 0b1001));
            bool bic = op && (((cmode & 0b1001) == 0b0001) || ((cmode & 0b1101) == 0b1001));
            bool mvni = op && ((cmode & 0b1001) == 0b0000 || (cmode & 0b1101) == 0b1000 || (cmode & 0b1110) == 0b1100);
            std::string hi = Q ? "v" : "0";
            if (orr || bic) {
                mnem_ = orr ? "orr (vector, imm)" : "bic (vector, imm)";
                std::string opx = orr ? std::format("| 0x{:x}ull", imm) : std::format("& ~0x{:x}ull", imm);
                body_ = std::format("{{ uint64_t v = rvd(c, {0}, 0) {1}; wvd(c, {0}, 0, v); v = {2} ? (rvd(c, {0}, 1) {1}) : 0; wvd(c, {0}, 1, v); }}",
                                    rd, opx, Q ? 1 : 0);
            } else {
                uint64_t v = mvni ? ~imm : imm;
                mnem_ = cmode == 0b1111 ? "fmov (vector, imm)" : mvni ? "mvni" : "movi";
                body_ = std::format("{{ wvd(c, {0}, 0, 0x{1:x}ull); wvd(c, {0}, 1, {2}); }}", rd, v, Q ? std::format("0x{:x}ull", v) : "0");
            }
            return true;
        }
        // AdvSIMD copy: 0 Q op 01110000 imm5 0 imm4 1 Rn Rd
        if (!bit(w, 31) && bits(w, 28, 21) == 0b01110000 && !bit(w, 15) && bit(w, 10)) return simd_copy(w);
        // AdvSIMD scalar copy: 01 op 11110000 imm5 0 imm4 1 Rn Rd (DUP element, scalar)
        if (bits(w, 31, 30) == 1 && bits(w, 28, 21) == 0b11110000 && !bit(w, 15) && bit(w, 10)) {
            unsigned imm5 = bits(w, 20, 16);
            if (bit(w, 29) || bits(w, 14, 11) || !(imm5 & 15)) return false;
            unsigned sz = __builtin_ctz(imm5), idx = imm5 >> (sz + 1), bytes = 1u << sz;
            mnem_ = "dup (element, scalar)";
            body_ = std::format("{{ uint8_t t[16] = {{0}}; memcpy(t, {} + {}, {}); memcpy({}, t, 16); }}", V(rn), idx * bytes, bytes, V(rd));
            return true;
        }
        // AdvSIMD scalar two-register miscellaneous: conversions, then the rest.
        if (bits(w, 31, 30) == 1 && bits(w, 28, 24) == 0b11110 && bits(w, 21, 17) == 0b10000 && bits(w, 11, 10) == 0b10)
            return simd_scalar_cvt(w) || s_two_misc(w);
        if (!bit(w, 31)) {  // vector forms
            if (bits(w, 28, 24) == 0b01110 && bit(w, 21) && bit(w, 10)) return v_three_same(w);
            if (bits(w, 28, 24) == 0b01110 && bits(w, 21, 17) == 0b10000 && bits(w, 11, 10) == 0b10) return v_two_misc(w);
            if (bits(w, 28, 24) == 0b01110 && bits(w, 21, 17) == 0b11000 && bits(w, 11, 10) == 0b10) return v_across(w);
            if (bits(w, 28, 24) == 0b01110 && bit(w, 21) && bits(w, 11, 10) == 0b00) return v_three_diff(w);
            if (bits(w, 29, 24) == 0b001110 && !bit(w, 21) && !bit(w, 15) && bits(w, 11, 10) == 0b10) return v_permute(w);
            if (bits(w, 29, 24) == 0b101110 && bits(w, 23, 21) == 0 && !bit(w, 15) && !bit(w, 10)) return v_ext(w);
            if (bits(w, 29, 24) == 0b001110 && bits(w, 23, 21) == 0 && !bit(w, 15) && bits(w, 11, 10) == 0b00) return v_tbl(w);
            if (bits(w, 28, 23) == 0b011110 && bits(w, 22, 19) && bit(w, 10)) return v_shift_imm(w, false);
            if (bits(w, 28, 24) == 0b01111 && !bit(w, 10)) return v_by_elem(w, false);
        }
        if (bits(w, 31, 30) == 1) {  // scalar forms
            if (bits(w, 28, 24) == 0b11110 && bit(w, 21) && bit(w, 10)) return s_three_same(w);
            if (bits(w, 28, 24) == 0b11110 && bits(w, 21, 17) == 0b11000 && bits(w, 11, 10) == 0b10) return s_pairwise(w);
            if (bits(w, 28, 23) == 0b111110 && bits(w, 22, 19) && bit(w, 10)) return v_shift_imm(w, true);
            if (bits(w, 28, 24) == 0b11111 && !bit(w, 10)) return v_by_elem(w, true);
        }
        (void)rm;
        return false;
    }

    static const char *fb(unsigned type) { return type == 0 ? "32" : "64"; }
    static std::string fr(unsigned type, unsigned n) { return std::format("{}(c, {})", type == 0 ? "rs" : "rd", n); }
    // Write a result given as a bit pattern (all fp_* helpers return bits).
    static std::string fw(unsigned type, unsigned n, const std::string &e) { return std::format("{}(c, {}, {});", type == 0 ? "ws" : "wd", n, e); }
    // Write a result given as a float/double value (never a NaN-producing operation).
    static std::string fwv(unsigned type, unsigned n, const std::string &e) { return std::format("{}(c, {}, {}({}));", type == 0 ? "ws" : "wd", n, type == 0 ? "f2u" : "d2u", e); }

    bool fp_2source(uint32_t w) {
        unsigned type = bits(w, 23, 22), opc = bits(w, 15, 12), rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16);
        if (type > 1 || opc > 8) return false;
        static const char *ops[9] = {"mul", "div", "add", "sub", "max", "min", "maxnm", "minnm", "nmul"};
        mnem_ = std::format("f{} (scalar)", ops[opc]);
        body_ = fw(type, rd, std::format("fp_{}_{}(c, {}, {})", ops[opc], fb(type), fr(type, rn), fr(type, rm)));
        return true;
    }

    bool fp_3source(uint32_t w) {
        unsigned type = bits(w, 23, 22), o1 = bit(w, 21), o0 = bit(w, 15), rd = bits(w, 4, 0), rn = bits(w, 9, 5),
                 rm = bits(w, 20, 16), ra = bits(w, 14, 10);
        if (type > 1) return false;
        std::string a = fr(type, ra), n = fr(type, rn), m = fr(type, rm);
        std::string neg = std::format("fp_neg_{}", fb(type));
        if (o1) a = std::format("{}({})", neg, a);        // FNMADD, FNMSUB negate the addend
        if (o0 != o1) n = std::format("{}({})", neg, n);  // FMSUB, FNMADD negate the product
        static const char *names[4] = {"fmadd", "fmsub", "fnmadd", "fnmsub"};
        mnem_ = names[o1 * 2 + o0];
        body_ = fw(type, rd, std::format("fp_fma_{}(c, {}, {}, {})", fb(type), a, n, m));
        return true;
    }

    bool fp_1source(uint32_t w) {
        unsigned type = bits(w, 23, 22), opc = bits(w, 20, 15), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
        if (opc >= 4 && opc <= 7) {  // FCVT between precisions
            unsigned to = opc & 3;
            if (to == 2 || to == type || type == 2) return false;
            static const char *tn[4] = {"s", "d", "?", "h"};
            mnem_ = std::format("fcvt ({}->{})", tn[type], tn[to]);
            std::string src = type == 0 ? std::format("rs(c, {})", rn) : type == 1 ? std::format("rd(c, {})", rn) : std::format("rh(c, {})", rn);
            std::string fn = std::format("fp_{}2{}", tn[type], tn[to]);
            if (type == 0 && to == 1) fn = "fp_cvt_s2d";
            if (type == 1 && to == 0) fn = "fp_cvt_d2s";
            std::string e = std::format("{}(c, {})", fn, src);
            body_ = to == 0 ? std::format("ws(c, {}, {});", rd, e) : to == 1 ? std::format("wd(c, {}, {});", rd, e) : std::format("wh(c, {}, {});", rd, e);
            return true;
        }
        if (type > 1) return false;
        switch (opc) {
        case 0: mnem_ = "fmov (register)"; body_ = fw(type, rd, std::format("rvd(c, {}, 0){}", rn, type ? "" : " & 0xffffffffu")); return true;
        case 1: mnem_ = "fabs (scalar)"; body_ = fw(type, rd, std::format("fp_absb_{}({})", fb(type), fr(type, rn))); return true;
        case 2: mnem_ = "fneg (scalar)"; body_ = fw(type, rd, std::format("fp_negb_{}({})", fb(type), fr(type, rn))); return true;
        case 3: mnem_ = "fsqrt (scalar)"; body_ = fw(type, rd, std::format("fp_sqrt_{}(c, {})", fb(type), fr(type, rn))); return true;
        case 8: case 9: case 10: case 11: case 12: case 14: case 15: {
            static const int rm[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 0, 5, 5};
            static const char *nm[16] = {"", "", "", "", "", "", "", "", "frintn", "frintp", "frintm", "frintz", "frinta", "", "frintx", "frinti"};
            mnem_ = nm[opc];
            body_ = fw(type, rd, std::format("fp_rint_{}(c, {}, {})", fb(type), fr(type, rn), rm[opc]));
            return true;
        }
        default: return false;
        }
    }

    bool fp_cmp(uint32_t w) {
        unsigned type = bits(w, 23, 22), rn = bits(w, 9, 5), rm = bits(w, 20, 16), opc = bits(w, 4, 0);
        if (type > 1 || bits(w, 15, 14) || (opc & 7)) return false;
        bool zero = opc & 8;
        if (zero && rm) return false;
        mnem_ = std::format("fcmp{}{}", (opc & 16) ? "e" : "", zero ? " (zero)" : "");
        body_ = std::format("fp_cmp_{}(&gF, {}, {});", fb(type), fr(type, rn), zero ? (type ? "0.0" : "0.0f") : fr(type, rm));
        return true;
    }

    bool fp_ccmp(uint32_t w) {
        unsigned type = bits(w, 23, 22), rn = bits(w, 9, 5), rm = bits(w, 20, 16), cond = bits(w, 15, 12), nzcv = bits(w, 3, 0);
        if (type > 1) return false;
        mnem_ = bit(w, 4) ? "fccmpe" : "fccmp";
        body_ = std::format("if (cond_holds(&gF, {})) fp_cmp_{}(&gF, {}, {}); else set_nzcv(&gF, {});", cond, fb(type), fr(type, rn), fr(type, rm), nzcv);
        return true;
    }

    bool fp_csel(uint32_t w) {
        unsigned type = bits(w, 23, 22), rd = bits(w, 4, 0), rn = bits(w, 9, 5), rm = bits(w, 20, 16), cond = bits(w, 15, 12);
        if (type > 1) return false;
        mnem_ = "fcsel";
        std::string mask = type ? "" : " & 0xffffffffu";
        body_ = fw(type, rd, std::format("cond_holds(&gF, {}) ? (rvd(c, {}, 0){}) : (rvd(c, {}, 0){})", cond, rn, mask, rm, mask));
        return true;
    }

    // Float <-> integer, including FMOV between general and SIMD&FP registers.
    bool fp_int(uint32_t w) {
        bool sf = bit(w, 31);
        unsigned type = bits(w, 23, 22), rmode = bits(w, 20, 19), opc = bits(w, 18, 16), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
        if (opc == 6 || opc == 7) {  // FMOV
            bool to_gpr = opc == 6;
            if (type == 2 && rmode == 1 && sf) {
                mnem_ = to_gpr ? "fmov (x <- v.d[1])" : "fmov (v.d[1] <- x)";
                body_ = to_gpr ? set(rd, true, std::format("rvd(c, {}, 1)", rn)) : std::format("wvd(c, {}, 1, {});", rd, X(rn));
                return true;
            }
            if (rmode != 0 || !((type == 0 && !sf) || (type == 1 && sf) || type == 3)) return false;
            mnem_ = to_gpr ? "fmov (general <- fp)" : "fmov (fp <- general)";
            if (type == 3) {
                body_ = to_gpr ? set(rd, sf, std::format("(uint64_t)rh(c, {})", rn)) : std::format("wh(c, {}, (uint16_t){});", rd, X(rn));
            } else if (to_gpr) {
                body_ = set(rd, sf, sf ? std::format("rvd(c, {}, 0)", rn) : std::format("(uint32_t)rvd(c, {}, 0)", rn));
            } else {
                body_ = sf ? std::format("{{ memset({0}, 0, 16); wvd(c, {1}, 0, {2}); }}", V(rd), rd, X(rn))
                           : std::format("{{ memset({0}, 0, 16); wvd(c, {1}, 0, (uint32_t){2}); }}", V(rd), rd, X(rn));
            }
            return true;
        }
        if (type > 1) return false;
        std::string src = fr(type, rn);
        if (opc <= 1 || opc == 4 || opc == 5) {  // FCVT{N,P,M,Z,A}{S,U}
            if ((opc == 4 || opc == 5) && rmode != 0) return false;
            int rm = (opc >= 4) ? 4 : (int)rmode;  // rmode 00 N, 01 P, 10 M, 11 Z
            bool u = opc & 1;
            static const char *rn_[5] = {"n", "p", "m", "z", "a"};
            mnem_ = std::format("fcvt{}{}", rn_[rm], u ? "u" : "s");
            std::string fn = std::format("fp_to_{}{}", u ? "u" : "s", sf ? "64" : "32");
            body_ = set(rd, sf, std::format("({})({}((double){}, {}, 0))", sf ? "uint64_t" : "uint32_t", fn, src, rm));
            return true;
        }
        if ((opc == 2 || opc == 3) && rmode == 0) {  // SCVTF, UCVTF
            bool u = opc == 3;
            std::string i = u ? (sf ? X(rn) : W(rn)) : (sf ? std::format("(int64_t){}", X(rn)) : std::format("(int32_t){}", W(rn)));
            mnem_ = u ? "ucvtf" : "scvtf";
            body_ = fwv(type, rd, std::format("({}){}", type ? "double" : "float", i));
            return true;
        }
        return false;  // FJCVTZS and half-precision conversions: not yet
    }

    bool fp_fixed(uint32_t w) {
        bool sf = bit(w, 31);
        unsigned type = bits(w, 23, 22), rmode = bits(w, 20, 19), opc = bits(w, 18, 16), scale = bits(w, 15, 10),
                 rd = bits(w, 4, 0), rn = bits(w, 9, 5);
        if (type > 1 || (!sf && scale < 32)) return false;
        unsigned fbits = 64 - scale;
        if (rmode == 3 && opc <= 1) {
            bool u = opc;
            mnem_ = std::format("fcvtz{} (fixed)", u ? "u" : "s");
            body_ = set(rd, sf, std::format("({})(fp_to_{}{}((double){}, 3, {}))", sf ? "uint64_t" : "uint32_t", u ? "u" : "s",
                                            sf ? "64" : "32", fr(type, rn), fbits));
            return true;
        }
        if (rmode == 0 && (opc == 2 || opc == 3)) {
            bool u = opc == 3;
            std::string i = u ? (sf ? X(rn) : W(rn)) : (sf ? std::format("(int64_t){}", X(rn)) : std::format("(int32_t){}", W(rn)));
            mnem_ = std::format("{}cvtf (fixed)", u ? "u" : "s");
            body_ = fwv(type, rd, type ? std::format("ldexp((double){}, -{})", i, fbits) : std::format("ldexpf((float){}, -{})", i, fbits));
            return true;
        }
        return false;
    }

    bool simd_scalar_cvt(uint32_t w) {
        unsigned U = bit(w, 29), size = bits(w, 23, 22), opc = bits(w, 16, 12), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
        unsigned type = size & 1;  // 0 single, 1 double
        bool hi = size & 2;
        int rm = -1;
        if (!hi && opc == 0b11010) rm = 0;      // FCVTN*
        if (!hi && opc == 0b11011) rm = 2;      // FCVTM*
        if (!hi && opc == 0b11100) rm = 4;      // FCVTA*
        if (hi && opc == 0b11010) rm = 1;       // FCVTP*
        if (hi && opc == 0b11011) rm = 3;       // FCVTZ*
        if (rm >= 0) {
            static const char *rn_[5] = {"n", "p", "m", "z", "a"};
            mnem_ = std::format("fcvt{}{} (scalar simd)", rn_[rm], U ? "u" : "s");
            std::string fn = std::format("fp_to_{}{}", U ? "u" : "s", type ? "64" : "32");
            body_ = type ? std::format("{{ uint64_t r = (uint64_t){}((double)rd(c, {}), {}, 0); memset({}, 0, 16); wvd(c, {}, 0, r); }}", fn, rn, rm, V(rd), rd)
                         : std::format("{{ uint32_t r = (uint32_t){}((double)rs(c, {}), {}, 0); memset({}, 0, 16); memcpy({}, &r, 4); }}", fn, rn, rm, V(rd), V(rd));
            return true;
        }
        if (!hi && opc == 0b11101) {  // SCVTF, UCVTF (integer in a SIMD&FP register)
            mnem_ = std::format("{}cvtf (scalar simd)", U ? "u" : "s");
            std::string i = type ? (U ? std::format("rvd(c, {}, 0)", rn) : std::format("(int64_t)rvd(c, {}, 0)", rn))
                                 : (U ? std::format("(uint32_t)rvd(c, {}, 0)", rn) : std::format("(int32_t)(uint32_t)rvd(c, {}, 0)", rn));
            body_ = fwv(type, rd, std::format("({}){}", type ? "double" : "float", i));
            return true;
        }
        return false;
    }

    bool simd_copy(uint32_t w) {
        unsigned Q = bit(w, 30), op = bit(w, 29), imm5 = bits(w, 20, 16), imm4 = bits(w, 14, 11), rd = bits(w, 4, 0), rn = bits(w, 9, 5);
        if (!(imm5 & 15)) return false;
        unsigned sz = __builtin_ctz(imm5), bytes = 1u << sz, idx = imm5 >> (sz + 1);
        if (op) {  // INS (element)
            if (!Q) return false;
            unsigned idx2 = imm4 >> sz;
            mnem_ = "ins (element)";
            body_ = std::format("{{ uint8_t e[8]; memcpy(e, {} + {}, {}); memcpy({} + {}, e, {}); }}", V(rn), idx2 * bytes, bytes, V(rd), idx * bytes, bytes);
            return true;
        }
        unsigned lanes = (Q ? 16 : 8) / bytes;
        switch (imm4) {
        case 0b0000:  // DUP (element)
            if (sz == 3 && !Q) return false;
            mnem_ = "dup (element)";
            body_ = std::format("{{ uint8_t e[8], t[16] = {{0}}; memcpy(e, {} + {}, {}); for (int i = 0; i < {}; i++) memcpy(t + {} * i, e, {}); memcpy({}, t, 16); }}",
                                V(rn), idx * bytes, bytes, lanes, bytes, bytes, V(rd));
            return true;
        case 0b0001:  // DUP (general)
            if (sz == 3 && !Q) return false;
            mnem_ = "dup (general)";
            body_ = std::format("{{ uint64_t e = {}; uint8_t t[16] = {{0}}; for (int i = 0; i < {}; i++) memcpy(t + {} * i, &e, {}); memcpy({}, t, 16); }}",
                                X(rn), lanes, bytes, bytes, V(rd));
            return true;
        case 0b0011:  // INS (general)
            if (!Q) return false;
            mnem_ = "ins (general)";
            body_ = std::format("{{ uint64_t e = {}; memcpy({} + {}, &e, {}); }}", X(rn), V(rd), idx * bytes, bytes);
            return true;
        case 0b0101: case 0b0111: {  // SMOV, UMOV
            bool s = imm4 == 0b0101;
            if (s && (sz >= 3 || (sz == 2 && !Q))) return false;
            if (!s && ((sz == 3) != (bool)Q)) return false;
            static const char *st[4] = {"int8_t", "int16_t", "int32_t", "int64_t"};
            static const char *ut[4] = {"uint8_t", "uint16_t", "uint32_t", "uint64_t"};
            mnem_ = s ? "smov" : "umov";
            std::string e = s ? std::format("(uint64_t)(int64_t)e") : "(uint64_t)e";
            body_ = std::format("{{ {} e; memcpy(&e, {} + {}, {}); {} }}", s ? st[sz] : ut[sz], V(rn), idx * bytes, bytes, set(rd, Q, e));
            return true;
        }
        default: return false;
        }
    }

#include "neon.inc"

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
                if (opc == 3) body_ = std::format("{{ {} r = {}; {}(&gF, r); {} }}", T(sf), e, sf ? "logic64_flags" : "logic32_flags", set(rd, sf, "r"));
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
            if (s) body_ = set(rd, sf, std::format("{}(&gF, {}, {}, gF.c)", sf ? "add64_flags" : "add32_flags", R(rn, sf), b));
            else body_ = set(rd, sf, std::format("({})({} + {} + gF.c)", T(sf), R(rn, sf), b));
            return true;
        }
        if (op2 == 0b0010) {  // conditional compare
            if (!bit(w, 29) || bit(w, 10) || bit(w, 4)) return false;
            bool sub = bit(w, 30), imm = bit(w, 11);
            unsigned cond = bits(w, 15, 12), nzcv = bits(w, 3, 0);
            std::string b = imm ? hex(rm) : R(rm, sf);
            mnem_ = std::format("{} ({})", sub ? "ccmp" : "ccmn", imm ? "imm" : "reg");
            body_ = std::format("if (cond_holds(&gF, {})) {{ (void){}; }} else set_nzcv(&gF, {});", cond, addsub(sf, sub, true, R(rn, sf), b), nzcv);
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
            body_ = set(rd, sf, std::format("cond_holds(&gF, {}) ? ({}){} : ({}){}", cond, T(sf), R(rn, sf), T(sf), alt));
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
                case 0b010000: case 0b010001: case 0b010010: case 0b010011:
                case 0b010100: case 0b010101: case 0b010110: case 0b010111: {  // CRC32{B,H,W,X}, CRC32C{B,H,W,X}
                    unsigned sz = opcode & 3, C = (opcode >> 2) & 1;
                    if ((sz == 3) != sf) return false;
                    static const char *suf = "bhwx";
                    mnem_ = std::format("crc32{}{}", C ? "c" : "", suf[sz]);
                    body_ = set(rd, false, std::format("crc32_bytes({}, {}, {}, 0x{:x}u)", W(rn), X(rm), 1u << sz, C ? 0x82F63B78u : 0xEDB88320u));
                    return true;
                }
                default: return false;  // PACGA, SUBP...: not yet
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
