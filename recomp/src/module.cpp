// Whole-module lifting: every function of a module to C, split into files, plus the module's
// address -> function table. Inputs come from the Python loader tools (tools/loader/):
//   image     the loaded memory image of the module (nso.py --out)
//   funcs     "start end" per line, hex, from the unwind data (functions.py)
//   stubs     "address symbol" per line, the module's PLT stubs (importuse.py --stubs)
// Outputs, all into a directory OUTSIDE the repository (game-derived):
//   <name>_NNNN.c        lifted functions, each file declaring only what it calls
//   <name>_functable.c   sorted table of (offset, function) for indirect calls and tail jumps
//   <name>_lift.txt      statistics: functions, instructions, unimplemented, jump tables
#include "recomp/module.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>

#include "recomp/lift.h"

// Rewrite a generated file only when its contents change, so incremental builds recompile only
// what a lifter or function-list change actually touched.
static void write_if_changed(const std::string &path, const std::string &text) {
    std::ifstream in(path, std::ios::binary);
    if (in) {
        std::string old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (old == text) return;
    }
    std::ofstream(path, std::ios::binary) << text;
}

namespace recomp {
namespace {

uint32_t bits(uint32_t w, int hi, int lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1); }
int64_t sext(uint64_t v, int n) { return (int64_t)(v << (64 - n)) >> (64 - n); }

// ---- jump tables ----
// LLVM's AArch64 shape (BINARY_MAP.md):
//   cmp  wI, #N ; b.hi default            (bound, optional to find)
//   adrp xT, table ; add xT, xT, #lo      (table address)
//   adr  xB, anchor                       (or adrp/add)
//   ldrb/ldrh/ldrsw  wO, [xT, xI{, lsl #s}]
//   add  xB, xB, xO{, lsl #k | sxtw #k}
//   br   xB
// Targets are anchor + (entry << k). Everything is read from the module image; a table whose
// targets leave the function, or a site that does not match, is left unresolved.
bool bit_ld(uint32_t w) {
    // Load of an integer register (any addressing form): V = 0 and opc != 00 (store).
    return bits(w, 26, 26) == 0 && bits(w, 23, 22) != 0;
}

std::optional<std::vector<uint64_t>> resolve_jump_table(const std::vector<uint8_t> &img, uint64_t fbegin, uint64_t fend,
                                                        uint64_t br_pc) {
    auto word = [&](uint64_t a) -> uint32_t { uint32_t w; std::memcpy(&w, img.data() + a, 4); return w; };
    uint32_t br = word(br_pc);
    unsigned rb = bits(br, 9, 5);
    // Walk back at most 24 instructions, staying in the function.
    auto find_writer = [&](uint64_t from, unsigned reg, uint64_t &at, unsigned window = 24) -> std::optional<uint32_t> {
        for (uint64_t a = from; a >= fbegin && a + window * 4 > from; a -= 4) {
            uint32_t w = word(a);
            unsigned rd = bits(w, 4, 0);
            // Instructions this matcher understands as writers (Rd field in bits 4:0).
            bool is_alu = (bits(w, 28, 24) == 0b01011) || (bits(w, 28, 23) == 0b100010) ||  // add/sub reg, add imm
                          (bits(w, 28, 24) == 0b10000) ||                                     // adr/adrp
                          (bits(w, 29, 27) == 0b111 && bit_ld(w)) ||                          // loads
                          (bits(w, 28, 24) == 0b01010) ||                                     // logical reg (mov)
                          (bits(w, 28, 23) == 0b100101) || (bits(w, 28, 23) == 0b100110);     // movz/k/n, bitfield (uxtw)
            if (is_alu && rd == reg) { at = a; return w; }
            if (a == fbegin) break;
        }
        return std::nullopt;
    };
    uint64_t at_add, at_ld, at_base, at_tab = 0, at_tab2 = 0;
    auto add = find_writer(br_pc - 4, rb, at_add, 64);
    if (!add) return std::nullopt;
    // The compiler may schedule unrelated address set-up between the add and the BR (seen: 17
    // adrp/add pairs). Beyond the usual distance, accept only straight-line instructions this
    // matcher understands, none of them writing the branch register.
    if (br_pc - at_add > 24 * 4)
        for (uint64_t a = at_add + 4; a < br_pc; a += 4) {
            uint32_t w = word(a);
            bool known = (bits(w, 28, 24) == 0b10000) || (bits(w, 28, 23) == 0b100010) ||  // adr/adrp, add/sub imm
                         (bits(w, 28, 24) == 0b01010) || (bits(w, 28, 23) == 0b100101);    // logical reg (mov), movz/k/n
            if (!known || bits(w, 4, 0) == rb) return std::nullopt;
        }
    unsigned shift = 0, rbase, roff;
    if (bits(*add, 31, 21) == 0b10001011000 || bits(*add, 31, 21) == 0b10001011001) {  // add x, x, x{, lsl #k} / extended
        rbase = bits(*add, 9, 5);
        roff = bits(*add, 20, 16);
        shift = bits(*add, 21, 21) ? bits(*add, 12, 10) : bits(*add, 15, 10);
        if (!bits(*add, 21, 21) && bits(*add, 23, 22) != 0) return std::nullopt;  // only LSL
        if (shift > 4) return std::nullopt;
    } else {
        return std::nullopt;
    }
    auto ld = find_writer(at_add - 4, roff, at_ld);
    if (!ld) return std::nullopt;
    // ldrb (reg) 0x38600800, ldrh (reg) 0x78600800, ldrsw (reg) 0xb8a00800, ldr w (reg) 0xb8600800
    unsigned esz;
    bool sgn = false;
    if ((*ld & 0xffe00c00) == 0x38600800) esz = 1;
    else if ((*ld & 0xffe00c00) == 0x78600800) esz = 2;
    else if ((*ld & 0xffe00c00) == 0xb8a00800) { esz = 4; sgn = true; }
    else if ((*ld & 0xffe00c00) == 0xb8600800) esz = 4;
    else if ((*ld & 0xffe00c00) == 0x38e00800) { esz = 1; sgn = true; }  // ldrsb x
    else if ((*ld & 0xffe00c00) == 0x78e00800) { esz = 2; sgn = true; }  // ldrsh x
    else return std::nullopt;
    unsigned rtab = bits(*ld, 9, 5), ridx = bits(*ld, 20, 16);
    // anchor
    auto base = find_writer(at_add - 4, rbase, at_base);
    if (!base) return std::nullopt;
    uint64_t anchor;
    if ((*base & 0x9f000000) == 0x10000000) {  // adr
        anchor = at_base + sext((bits(*base, 23, 5) << 2) | bits(*base, 30, 29), 21);
    } else if ((*base & 0xff800000) == 0x91000000) {  // add x, x, #imm  (after adrp)
        unsigned rsrc = bits(*base, 9, 5);
        auto p = find_writer(at_base - 4, rsrc, at_tab2);
        if (!p || (*p & 0x9f000000) != 0x90000000) return std::nullopt;
        uint64_t page = (at_tab2 & ~0xfffull) + (sext((bits(*p, 23, 5) << 2) | bits(*p, 30, 29), 21) << 12);
        anchor = page + (bits(*base, 21, 10) << (bits(*base, 22, 22) ? 12 : 0));
    } else {
        return std::nullopt;
    }
    // Fallback when the table itself cannot be read: every instruction address inside the function
    // that the encoding can produce from this anchor (anchor + (entry << shift), entry of esz bytes,
    // signed or not). A superset of the real targets: the generated switch dispatches on the address
    // the code computes at run time, so the extra labels are never taken by mistake.
    auto all_reachable = [&]() -> std::optional<std::vector<uint64_t>> {
        int64_t span = (int64_t)1 << (8 * esz + shift);
        uint64_t lo = sgn ? (anchor > fbegin + (uint64_t)span / 2 ? anchor - (uint64_t)span / 2 : fbegin) : anchor;
        uint64_t hi = std::min<uint64_t>(fend, anchor + (uint64_t)(sgn ? span / 2 : span));
        if (lo < fbegin) lo = fbegin;
        std::vector<uint64_t> t;
        for (uint64_t a = (lo + 3) & ~3ull; a < hi; a += (4u > (1u << shift) ? 4u : (1u << shift))) t.push_back(a);
        if (t.empty()) return std::nullopt;
        return t;
    };
    // table address: add xT, xT, #lo ; adrp xT. The compiler may hoist these far above the switch
    // (out of a loop), so search the whole function; such a match is only accepted with a bound
    // (below) and every entry inside the function.
    bool far = false;
    std::optional<uint64_t> table_addr;
    auto tadd = find_writer(at_ld - 4, rtab, at_tab);
    if (tadd && (*tadd & 0x9f000000) == 0x10000000) {  // adr xT, table (small modules)
        table_addr = at_tab + sext((bits(*tadd, 23, 5) << 2) | bits(*tadd, 30, 29), 21);
    } else if (tadd && (*tadd & 0xff800000) == 0x91000000) {
        auto tp = find_writer(at_tab - 4, bits(*tadd, 9, 5), at_tab2);
        if (tp && (*tp & 0x9f000000) == 0x90000000)
            table_addr = (at_tab2 & ~0xfffull) + (sext((bits(*tp, 23, 5) << 2) | bits(*tp, 30, 29), 21) << 12) +
                         (bits(*tadd, 21, 10) << (bits(*tadd, 22, 22) ? 12 : 0));
    }
    if (!table_addr) {
        // Hoisted: the nearest table-address definition of xT before the load ("adr xT, table", or
        // "adrp xS, page; add xT, xS, #lo"). Accepted only with a bound and every entry inside the
        // function (below), so a definition that does not reach the switch is rejected there.
        far = true;
        uint64_t best_at = 0;
        for (uint64_t a = fbegin; a < at_ld; a += 4) {
            uint32_t w = word(a);
            if ((w & 0x9f000000) == 0x10000000 && bits(w, 4, 0) == rtab) {
                table_addr = a + sext((bits(w, 23, 5) << 2) | bits(w, 30, 29), 21);
                best_at = a;
            } else if (a > fbegin && (w & 0xff800000) == 0x91000000 && bits(w, 4, 0) == rtab) {
                uint32_t p = word(a - 4);
                if ((p & 0x9f000000) == 0x90000000 && bits(p, 4, 0) == bits(w, 9, 5)) {
                    table_addr = ((a - 4) & ~0xfffull) + (sext((bits(p, 23, 5) << 2) | bits(p, 30, 29), 21) << 12) +
                                 (bits(w, 21, 10) << (bits(w, 22, 22) ? 12 : 0));
                    best_at = a;
                }
            }
        }
        (void)best_at;
        if (!table_addr) return all_reachable();
    }
    uint64_t table = *table_addr;
    // bound: cmp (subs zr) on the index register or a register moved into it, then b.hi
    int count = -1;
    for (uint64_t a = br_pc - 4; a >= fbegin && a + 40 * 4 > br_pc; a -= 4) {
        uint32_t w = word(a);
        if ((w & 0x7f80001f) == 0x7100001f) {  // subs wzr/xzr, Rn, #imm  (cmp)
            uint32_t nx = word(a + 4);
            if ((nx & 0xff00001f) == 0x54000008) {  // b.hi
                count = (int)(bits(w, 21, 10) << (bits(w, 22, 22) ? 12 : 0)) + 1;
                break;
            }
        }
        if (a == fbegin) break;
    }
    (void)ridx;
    // A hoisted table without a compare-and-branch bound (seen: the index is a loop counter with
    // its own limit) is read as far as its entries stay valid, at most 256. The case labels are
    // only goto targets for the address the code computes at run time: a superset is harmless,
    // and an address not among them still leaves through rt_branch_indirect.
    std::vector<uint64_t> targets;
    int limit = count > 0 ? std::min(count, 4096) : far ? 256 : 1024;
    for (int i = 0; i < limit; i++) {
        uint64_t ea = table + (uint64_t)i * esz;
        if (ea + esz > img.size()) break;
        uint64_t raw = 0;
        std::memcpy(&raw, img.data() + ea, esz);
        int64_t e = sgn ? sext(raw, 8 * esz) : (int64_t)raw;
        uint64_t t = anchor + (uint64_t)(e << shift);
        if (t < fbegin || t >= fend || (t & 3)) {
            if (count > 0) return far ? all_reachable() : std::nullopt;  // a bounded table must be entirely valid
            break;
        }
        targets.push_back(t);
    }
    if (targets.empty()) return std::nullopt;
    return targets;
}

}  // namespace

int lift_module(const ModuleConfig &cfg) {
    std::ifstream f(cfg.image, std::ios::binary);
    std::vector<uint8_t> img((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (img.empty()) { std::cerr << "cannot read " << cfg.image << "\n"; return 1; }
    struct Fn { uint64_t begin, end; std::string name; bool stub; };
    std::vector<Fn> fns;
    {
        std::ifstream ff(cfg.funcs);
        std::string a, b;
        while (ff >> a >> b) fns.push_back({std::stoull(a, nullptr, 16), std::stoull(b, nullptr, 16), "", false});
    }
    std::map<uint64_t, std::string> stub_sym;
    if (!cfg.stubs.empty()) {
        std::ifstream sf(cfg.stubs);
        std::string line;
        while (std::getline(sf, line)) {
            std::istringstream ls(line);
            std::string a, sym;
            if (ls >> a >> sym) {
                uint64_t ad = std::stoull(a, nullptr, 16);
                stub_sym[ad] = sym;
                fns.push_back({ad, ad + 16, "", true});
            }
        }
    }
    std::sort(fns.begin(), fns.end(), [](const Fn &x, const Fn &y) { return x.begin < y.begin; });
    std::map<uint64_t, std::string> names;
    for (auto &fn : fns) {
        fn.name = std::format("{}_{}{:x}", cfg.name, fn.stub ? "plt_" : "", fn.begin);
        names[fn.begin] = fn.name;
    }
    // Jump tables.
    std::map<uint64_t, std::vector<uint64_t>> jts;
    size_t br_total = 0, br_tail = 0, jt_ok = 0, jt_fail = 0;
    std::vector<uint64_t> jt_failed;
    for (auto &fn : fns) {
        if (fn.stub) continue;
        for (uint64_t a = fn.begin; a < fn.end; a += 4) {
            uint32_t w;
            std::memcpy(&w, img.data() + a, 4);
            if ((w & 0xfffffc1f) != 0xd61f0000) continue;  // BR
            br_total++;
            // A BR right after the frame is torn down (autibsp / ldp x29, x30) is an indirect tail call.
            uint32_t prev;
            std::memcpy(&prev, img.data() + a - 4, 4);
            bool after_epilogue = prev == 0xd50323ff /* autibsp */ || prev == 0xd50323bf /* autiasp */ ||
                                  (prev & 0xffc07fff) == 0xa8c07bfd /* ldp x29, x30, [sp], #n */;
            // A table-shaped load shortly before marks a jump table; without one, a BR is an indirect
            // tail call (frame torn down, or a frameless thunk).
            bool table_load = false;
            for (int k = 1; k <= 10 && a - 4 * k >= fn.begin; k++) {
                uint32_t p;
                std::memcpy(&p, img.data() + a - 4 * k, 4);
                uint32_t m = p & 0xffe00c00;
                if (m == 0x38600800 || m == 0x78600800 || m == 0xb8a00800 || m == 0xb8600800) table_load = true;
            }
            // A target loaded from an object (ldr xT, [xN, #imm], the BR register's last writer
            // within the few instructions before) is a virtual tail call, whatever loads precede it.
            bool vcall = false;
            for (int k = 1; k <= 6 && a - 4 * k >= fn.begin; k++) {
                uint32_t p;
                std::memcpy(&p, img.data() + a - 4 * k, 4);
                if ((p & 0x1f) != ((w >> 5) & 0x1f)) continue;
                vcall = (p & 0xffc00000) == 0xf9400000;  // ldr x (unsigned offset)
                break;
            }
            auto t = resolve_jump_table(img, fn.begin, fn.end, a);
            if (t) { jts[a] = *t; jt_ok++; }
            else if (after_epilogue || !table_load || vcall) br_tail++;
            else { jt_fail++; jt_failed.push_back(a); }
        }
    }
    // Lift, in files of cfg.per_file functions.
    LiftStats total;
    std::vector<std::pair<uint64_t, std::string>> table;
    size_t file_index = 0;
    for (size_t i = 0; i < fns.size(); i += cfg.per_file) {
        std::string body;
        std::set<std::string> referenced, defined;
        for (size_t k = i; k < std::min(fns.size(), i + cfg.per_file); k++) {
            auto &fn = fns[k];
            FunctionSpec spec{fn.name, img.data() + fn.begin, fn.begin, fn.end, 0,
                              [&](uint64_t a) -> std::optional<std::string> {
                                  auto it = names.find(a);
                                  if (it == names.end()) return std::nullopt;
                                  referenced.insert(it->second);
                                  return it->second;
                              }};
            spec.jump_tables = &jts;
            spec.compact = cfg.compact;
            spec.abi_sync = true;
            spec.trace = cfg.trace.count(fn.begin) != 0;
            if (fn.stub) body += std::format("/* PLT stub: {} */\n", stub_sym[fn.begin]);
            body += lift_function(spec, total);
            defined.insert(fn.name);
            table.push_back({fn.begin, fn.name});
        }
        std::string head = std::format("/* Generated by mkw-lift from module {}. Game-derived: never commit. */\n"
                                       "#define RT_MEM_IDENTITY 1\n#define RT_INLINE_CACHE 1\n#include \"cpu.h\"\n#undef RT_PC\nextern uint64_t mkw_base_{};\n"
                                       "#define RT_PC(off) (mkw_base_{} + (uint64_t)(off))\n", cfg.name, cfg.name, cfg.name);
        // Declare everything referenced, including functions defined later in this file.
        for (auto &r : referenced) head += std::format("void {}(CpuState *c);\n", r);
        write_if_changed(std::format("{}/{}_{:04}.c", cfg.out, cfg.name, file_index++), head + body);
    }
    {
        std::ostringstream out;
        out << "/* Generated by mkw-lift. Game-derived: never commit. */\n#include \"cpu.h\"\n";
        out << std::format("uint64_t mkw_base_{};  /* load address, set by the runtime before any call */\n", cfg.name);
        for (auto &[a, n] : table) out << "void " << n << "(CpuState *c);\n";
        out << std::format("const RtFunction mkw_functable_{}[] = {{\n", cfg.name);
        for (auto &[a, n] : table) out << std::format("  {{0x{:x}ull, {}}},\n", a, n);
        out << "};\n" << std::format("const unsigned long mkw_functable_{}_count = {};\n", cfg.name, table.size());
        write_if_changed(std::format("{}/{}_functable.c", cfg.out, cfg.name), out.str());
    }
    std::ofstream st(std::format("{}/{}_lift.txt", cfg.out, cfg.name));
    std::string summary = std::format(
        "module {}: {} functions ({} PLT stubs), {} files; {} instructions, {} unimplemented\n"
        "BR: {} in all; {} jump tables resolved ({} case targets), {} indirect tail calls, {} unresolved\n",
        cfg.name, fns.size(), stub_sym.size(), file_index, total.instructions, total.unimplemented, br_total, jt_ok,
        [&] { size_t n = 0; for (auto &[a, t] : jts) n += t.size(); return n; }(), br_tail, jt_fail);
    st << summary;
    for (auto a : jt_failed) st << std::format("unresolved BR at 0x{:x}\n", a);
    std::cout << summary;
    return 0;
}

}  // namespace recomp
