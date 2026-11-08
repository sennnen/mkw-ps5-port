// nvsh: command-line front end of the shader decoder/translator.
//
//   nvsh dis <file> [offset]                 disassemble the program whose header is at offset
//   nvsh translate <file> <offset> <out.spv> [--lax]
//   nvsh sead <file> <outdir> [--lax]        sead NVN2 shader container: write the shipped SPIR-V
//                                            twins and our translations side by side
//   nvsh survey [--lax] [--spirv-val <path> --out <dir>] <files...>
//                                            find every program (headers on 256-byte boundaries,
//                                            zstd archives must be decompressed first) and report
//                                            opcode and translator coverage
//   nvsh reftest --spirv-val <path> [--dump <dir>] [--config <local.env>] [--out <dir>]
//                                            translate the sead reference pairs from the dump,
//                                            validate, compare interfaces; exit 77 = skipped
//   nvsh selftest --spirv-val <path> --out <dir>
//                                            translate hand-encoded programs (no game data)
//
// Outputs derived from game files must stay outside the repository (CLAUDE.md).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "nvshader/nvshader.h"
#include "spirv_eval.h"

namespace fs = std::filesystem;
using namespace nvsh;

static std::vector<uint8_t> read_file(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::fprintf(stderr, "cannot read %s\n", path.c_str());
        std::exit(2);
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static void write_words(const std::string &path, const std::vector<uint32_t> &w) {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char *>(w.data()), std::streamsize(w.size() * 4));
}

static void write_bytes(const std::string &path, const uint8_t *p, size_t n) {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char *>(p), std::streamsize(n));
}

static uint32_t rd32(const std::vector<uint8_t> &d, size_t o) {
    uint32_t v;
    std::memcpy(&v, d.data() + o, 4);
    return v;
}

static void print_header(const Sph &h) {
    std::printf("header: word0=0x%08x type=%u version=%u stage=%s sass=%u\n", h.word(0),
                h.sph_type(), h.version(), stage_name(h.stage()), h.sass_version());
    std::printf("  nonzero header bytes:");
    for (unsigned i = 0; i < 0x80; i++)
        if (h.raw[i]) std::printf(" [%02x]=%02x", i, h.raw[i]);
    std::printf("\n");
}

static int cmd_dis(int argc, char **argv) {
    if (argc < 3) return 2;
    auto d = read_file(argv[2]);
    size_t off = argc > 3 ? std::strtoull(argv[3], nullptr, 0) : 0;
    if (off >= d.size()) return 2;
    Program p;
    std::string err;
    if (!parse_program(d.data() + off, d.size() - off, p, err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    print_header(p.sph);
    for (size_t i = 0; i < p.code.size(); i++)
        std::printf("%04zx: %s\n", 0x80 + 16 * i, disassemble(p.code[i]).c_str());
    std::printf("(+%zu NOPs of padding)\n", p.padding);
    return 0;
}

static int cmd_translate(int argc, char **argv) {
    if (argc < 5) return 2;
    auto d = read_file(argv[2]);
    size_t off = std::strtoull(argv[3], nullptr, 0);
    TranslateOptions opt;
    for (int i = 5; i < argc; i++)
        if (!std::strcmp(argv[i], "--lax")) opt.strict = false;
    Program p;
    std::string err;
    if (off >= d.size() || !parse_program(d.data() + off, d.size() - off, p, err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    TranslateResult r = translate(p, opt);
    if (!r.ok) {
        std::fprintf(stderr, "insn %d: %s\n", r.error_index, r.error.c_str());
        return 1;
    }
    write_words(argv[4], r.words);
    return 0;
}

// ---- sead NVN2 shader container (layout in SHADER_ISA.md) ----

struct SeadStage {
    Stage stage;
    std::vector<uint8_t> spirv;
    size_t code_off;
};

static bool sead_parse(const std::vector<uint8_t> &d, std::vector<SeadStage> &out, std::string &err) {
    if (d.size() < 16) { err = "too small"; return false; }
    std::vector<size_t> spv;
    for (size_t o = 8; o + 20 <= d.size(); o += 4)
        if (rd32(d, o) == 0x07230203) spv.push_back(o);
    if (spv.size() != 2) { err = "expected two SPIR-V modules"; return false; }
    size_t code[2] = {rd32(d, 8), rd32(d, 12)};
    for (int i = 0; i < 2; i++) {
        size_t n = rd32(d, spv[i] - 8);
        if (spv[i] + n > d.size() || code[i] + 0x90 > d.size()) { err = "bad offsets"; return false; }
        SeadStage s;
        s.stage = i == 0 ? Stage::Vertex : Stage::Fragment;
        s.spirv.assign(d.begin() + long(spv[i]), d.begin() + long(spv[i] + n));
        s.code_off = code[i];
        out.push_back(std::move(s));
    }
    return true;
}

// ---- SPIR-V interface reader, for comparing with the shipped modules ----

struct Interface {
    unsigned model = ~0u;
    std::set<unsigned> in_loc, out_loc, in_builtin, out_builtin;
    std::set<std::pair<unsigned, unsigned>> uniforms; // (set, binding)
    std::string describe() const {
        std::ostringstream s;
        auto list = [&](const char *n, const std::set<unsigned> &v) {
            s << n << "{";
            for (unsigned x : v) s << " " << x;
            s << " } ";
        };
        list("in.loc", in_loc);
        list("in.builtin", in_builtin);
        list("out.loc", out_loc);
        list("out.builtin", out_builtin);
        s << "uniform{";
        for (auto &u : uniforms) s << " " << u.first << ":" << u.second;
        s << " }";
        return s.str();
    }
};

static bool read_interface(const std::vector<uint32_t> &w, Interface &itf) {
    if (w.size() < 5 || w[0] != 0x07230203) return false;
    std::map<uint32_t, uint32_t> ptr_pointee, var_type, var_sc;
    std::map<uint32_t, std::map<uint32_t, uint32_t>> dec;     // id -> decoration -> value
    std::map<uint32_t, std::set<uint32_t>> member_builtins;   // struct -> builtins
    std::vector<uint32_t> iface;
    for (size_t i = 5; i < w.size();) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > w.size()) return false;
        const uint32_t *a = &w[i + 1];
        if (op == 15) { // OpEntryPoint
            itf.model = a[0];
            size_t k = 2;
            while (k < n - 1 && (a[k] & 0xff000000u) && (a[k] & 0xff0000u) && (a[k] & 0xff00u) && (a[k] & 0xffu)) k++;
            k++; // the word holding the terminating NUL
            for (; k < n - 1; k++) iface.push_back(a[k]);
        } else if (op == 32) {
            ptr_pointee[a[0]] = a[2];
        } else if (op == 59) {
            var_type[a[1]] = a[0];
            var_sc[a[1]] = a[2];
        } else if (op == 71 && n >= 4) {
            dec[a[0]][a[1]] = a[2];
        } else if (op == 71) {
            dec[a[0]][a[1]] = 0;
        } else if (op == 72 && n >= 5 && a[2] == 11) {
            member_builtins[a[0]].insert(a[3]);
        }
        i += n;
    }
    for (auto &[v, sc] : var_sc) {
        auto &d = dec[v];
        uint32_t pointee = ptr_pointee[var_type[v]];
        if (sc == 1 || sc == 3) {
            bool used = std::find(iface.begin(), iface.end(), v) != iface.end();
            if (!used) continue;
            auto &loc = sc == 1 ? itf.in_loc : itf.out_loc;
            auto &bi = sc == 1 ? itf.in_builtin : itf.out_builtin;
            if (d.count(30)) loc.insert(d[30]);
            if (d.count(11)) bi.insert(d[11]);
            for (uint32_t b : member_builtins[pointee]) bi.insert(b);
        } else if (sc == 2) {
            itf.uniforms.insert({d.count(34) ? d[34] : 0, d.count(33) ? d[33] : 0});
        }
    }
    return true;
}

static std::vector<uint32_t> to_words(const std::vector<uint8_t> &b) {
    std::vector<uint32_t> w(b.size() / 4);
    std::memcpy(w.data(), b.data(), w.size() * 4);
    return w;
}

// Ours against shipped: same stage; our inputs, uniforms subset of theirs; same output locations;
// a vertex shader writes Position iff theirs does. Shipped fragment shaders read gl_FragCoord
// implicitly through the hardware, so our FragCoord input is not compared.
static bool compare_interfaces(const Interface &ours, const Interface &ref, std::string &why) {
    auto subset = [](const auto &a, const auto &b) {
        return std::includes(b.begin(), b.end(), a.begin(), a.end());
    };
    if (ours.model != ref.model) { why = "execution model differs"; return false; }
    if (!subset(ours.in_loc, ref.in_loc)) { why = "input locations not in the shipped module"; return false; }
    if (ours.out_loc != ref.out_loc) { why = "output locations differ"; return false; }
    if (ours.out_builtin.count(0) != ref.out_builtin.count(0)) { why = "Position output differs"; return false; }
    if (!subset(ours.uniforms, ref.uniforms)) { why = "uniform bindings not in the shipped module"; return false; }
    return true;
}

// Runs ours and the shipped module on the same random inputs and uniform data; compares every
// output the shipped module writes (relative tolerance: FFMA is fused, the shipped code is not).
static bool compare_behaviour(const std::vector<uint32_t> &ours, const std::vector<uint32_t> &ref,
                              const Interface &ref_itf, std::string &why) {
    spveval::Module a(ours), b(ref);
    uint32_t seed = 12345;
    auto rnd = [&](float lo, float hi) {
        seed = seed * 1664525u + 1013904223u;
        return lo + (hi - lo) * float(seed >> 8) / float(1u << 24);
    };
    for (int trial = 0; trial < 64; trial++) {
        spveval::Inputs in;
        for (unsigned l = 0; l < 8; l++) in.loc[l] = {rnd(-2, 2), rnd(-2, 2), rnd(-2, 2), rnd(-2, 2)};
        in.fragcoord = {rnd(0, 1000), rnd(0, 1000), rnd(0, 1), rnd(0.25f, 2)};
        for (auto &u : ref_itf.uniforms) {
            std::vector<uint8_t> bytes(4096);
            for (size_t k = 0; k < bytes.size(); k += 4) {
                float x = rnd(-2, 2);
                std::memcpy(&bytes[k], &x, 4);
            }
            in.ubo[u.second] = bytes;
        }
        spveval::Outputs oa, ob;
        std::string err;
        if (!a.run(in, oa, err)) { why = "ours: " + err; return false; }
        if (!b.run(in, ob, err)) { why = "shipped: " + err; return false; }
        auto close = [](const std::vector<float> &x, const std::vector<float> &y) {
            if (x.size() != y.size()) return false;
            for (size_t k = 0; k < x.size(); k++) {
                float scale = std::max(1.0f, std::max(std::fabs(x[k]), std::fabs(y[k])));
                if (!(std::fabs(x[k] - y[k]) <= 1e-4f * scale)) return false;
            }
            return true;
        };
        for (auto &[loc, v] : ob.loc) {
            if (!oa.loc.count(loc) || !close(oa.loc[loc], v)) {
                why = "trial " + std::to_string(trial) + ": output location " + std::to_string(loc) + " differs";
                return false;
            }
        }
        if (!ob.position.empty() && !close(oa.position, ob.position)) {
            why = "trial " + std::to_string(trial) + ": position differs";
            return false;
        }
    }
    return true;
}

static int run_spirv_val(const std::string &val, const std::string &file, std::string &out) {
    std::string cmd = "'" + val + "' --target-env vulkan1.1 '" + file + "' 2>&1";
    FILE *p = popen(cmd.c_str(), "r");
    if (!p) return -1;
    char buf[512];
    out.clear();
    while (fgets(buf, sizeof buf, p)) out += buf;
    int st = pclose(p);
    return st;
}

static std::string config_value(const std::string &file, const std::string &key) {
    std::ifstream f(file);
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind(key + "=", 0) == 0) {
            std::string v = line.substr(key.size() + 1);
            if (v.size() >= 2 && (v[0] == '"' || v[0] == '\'')) v = v.substr(1, v.size() - 2);
            return v;
        }
    }
    return "";
}

static int cmd_sead(int argc, char **argv) {
    if (argc < 4) return 2;
    auto d = read_file(argv[2]);
    TranslateOptions opt;
    for (int i = 4; i < argc; i++)
        if (!std::strcmp(argv[i], "--lax")) opt.strict = false;
    std::vector<SeadStage> st;
    std::string err;
    if (!sead_parse(d, st, err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    fs::create_directories(argv[3]);
    for (auto &s : st) {
        std::string base = std::string(argv[3]) + "/" + (s.stage == Stage::Vertex ? "vs" : "fs");
        write_bytes(base + ".shipped.spv", s.spirv.data(), s.spirv.size());
        Program p;
        if (!parse_program(d.data() + s.code_off, d.size() - s.code_off, p, err)) {
            std::printf("%s: %s\n", stage_name(s.stage), err.c_str());
            continue;
        }
        TranslateResult r = translate(p, opt);
        if (!r.ok) {
            std::printf("%s: not translated: insn %d: %s\n", stage_name(s.stage), r.error_index, r.error.c_str());
            continue;
        }
        write_words(base + ".ours.spv", r.words);
        std::printf("%s: %zu words -> %s.ours.spv\n", stage_name(s.stage), r.words.size(), base.c_str());
    }
    return 0;
}

static int cmd_reftest(int argc, char **argv) {
    std::string val, dump, config, out;
    for (int i = 2; i + 1 < argc; i += 2) {
        std::string k = argv[i];
        if (k == "--spirv-val") val = argv[i + 1];
        else if (k == "--dump") dump = argv[i + 1];
        else if (k == "--config") config = argv[i + 1];
        else if (k == "--out") out = argv[i + 1];
    }
    if (dump.empty() && std::getenv("MKW_DUMP_DIR")) dump = std::getenv("MKW_DUMP_DIR");
    if (dump.empty() && !config.empty()) dump = config_value(config, "MKW_DUMP_DIR");
    if (dump.empty() || !fs::exists(dump)) {
        std::printf("SKIP: MKW_DUMP_DIR not set (environment or config/local.env)\n");
        return 77;
    }
    if (out.empty()) {
        std::string work = std::getenv("MKW_WORK_DIR") ? std::getenv("MKW_WORK_DIR") : "";
        if (work.empty() && !config.empty()) work = config_value(config, "MKW_WORK_DIR");
        out = work.empty() ? (fs::temp_directory_path() / "nvsh-reftest").string() : work + "/shader-tests";
    }
    fs::create_directories(out);
    const std::string lib = dump + "/base/romfs/Lib/sead/";
    struct Ref { const char *path; bool required; };
    const Ref refs[] = {
        {"primitive_renderer/primitive_drawer_nvn2_shader.bin", true},
        {"nvn2_font/nvn2_font_shader.bin", false},
        {"nvn2_font/nvn2_font_shader_jis1.bin", false},
        {"nvn2_font/nvn2_font_shader_jis1_mipmap.bin", false},
    };
    int failures = 0, translated = 0;
    for (const Ref &ref : refs) {
        std::string path = lib + ref.path;
        if (!fs::exists(path)) {
            std::printf("FAIL %s: missing\n", ref.path);
            failures++;
            continue;
        }
        auto d = read_file(path);
        std::vector<SeadStage> st;
        std::string err;
        if (!sead_parse(d, st, err)) {
            std::printf("FAIL %s: %s\n", ref.path, err.c_str());
            failures++;
            continue;
        }
        for (auto &s : st) {
            std::string tag = std::string(ref.path) + " " + stage_name(s.stage);
            Program p;
            if (!parse_program(d.data() + s.code_off, d.size() - s.code_off, p, err) ||
                p.sph.stage() != s.stage) {
                std::printf("FAIL %s: program: %s\n", tag.c_str(), err.empty() ? "stage mismatch" : err.c_str());
                failures++;
                continue;
            }
            TranslateResult r = translate(p);
            if (!r.ok) {
                std::printf("%s %s: not translated: insn %d (%s): %s\n", ref.required ? "FAIL" : "note",
                            tag.c_str(), r.error_index,
                            r.error_index >= 0 ? disassemble(p.code[size_t(r.error_index)], false).c_str() : "header",
                            r.error.c_str());
                failures += ref.required;
                continue;
            }
            std::string file = out + "/" + fs::path(ref.path).stem().string() +
                               (s.stage == Stage::Vertex ? ".vs.spv" : ".fs.spv");
            write_words(file, r.words);
            std::string vout;
            int vs = run_spirv_val(val, file, vout);
            if (vs != 0) {
                std::printf("FAIL %s: spirv-val:\n%s", tag.c_str(), vout.c_str());
                failures++;
                continue;
            }
            Interface ours, shipped;
            if (!read_interface(r.words, ours) || !read_interface(to_words(s.spirv), shipped)) {
                std::printf("FAIL %s: cannot read interfaces\n", tag.c_str());
                failures++;
                continue;
            }
            std::string why;
            if (!compare_interfaces(ours, shipped, why)) {
                std::printf("FAIL %s: %s\n  ours:    %s\n  shipped: %s\n", tag.c_str(), why.c_str(),
                            ours.describe().c_str(), shipped.describe().c_str());
                failures++;
                continue;
            }
            if (!compare_behaviour(r.words, to_words(s.spirv), shipped, why)) {
                std::printf("FAIL %s: behaviour: %s\n", tag.c_str(), why.c_str());
                failures++;
                continue;
            }
            translated++;
            std::printf("ok   %s: %zu instructions -> %zu words, valid, interface and outputs match (64 random runs)\n  ours:    %s\n  shipped: %s\n",
                        tag.c_str(), p.code.size(), r.words.size(), ours.describe().c_str(),
                        shipped.describe().c_str());
        }
    }
    std::printf("%d stages translated and checked, %d failures (outputs in %s)\n", translated, failures, out.c_str());
    return failures ? 1 : 0;
}

// ---- self-test: programs encoded by hand from the documented field layout (no game data) ----

struct Enc {
    uint64_t lo = 0, hi = 0;
    Enc &set(unsigned first, unsigned count, uint64_t v) {
        for (unsigned i = 0; i < count; i++) {
            unsigned n = first + i;
            uint64_t b = (v >> i) & 1;
            if (n < 64) lo = (lo & ~(1ull << n)) | (b << n);
            else hi = (hi & ~(1ull << (n - 64))) | (b << (n - 64));
        }
        return *this;
    }
    // opcode/form, predicate PT, no barriers
    static Enc make(unsigned opform) {
        Enc e;
        e.set(0, 12, opform).set(12, 3, 7).set(110, 3, 7).set(113, 3, 7);
        return e;
    }
};

static void put(std::vector<uint8_t> &b, const Enc &e) {
    size_t o = b.size();
    b.resize(o + 16);
    std::memcpy(&b[o], &e.lo, 8);
    std::memcpy(&b[o + 8], &e.hi, 8);
}

static void end_program(std::vector<uint8_t> &b) {
    put(b, Enc::make(0x94d).set(87, 3, 7));                               // EXIT
    put(b, Enc::make(0x947).set(32, 48, 0xfffffffffff0ull).set(87, 3, 7)); // BRA self
    for (int i = 0; i < 4; i++) put(b, Enc::make(0x918));                  // NOP
}

static Enc fp(unsigned opform, unsigned rd, unsigned ra) {
    return Enc::make(opform).set(16, 8, rd).set(24, 8, ra).set(80, 1, 1);
}

static std::vector<uint8_t> self_vs() {
    std::vector<uint8_t> b(0x80, 0);
    uint32_t w0 = 1 | (4 << 5) | (1 << 10) | (6 << 17);
    std::memcpy(b.data(), &w0, 4);
    b[0x18] = 0x0f;          // input generic 0 xyzw
    b[0x35] = 0xf0;          // output position (words 28..31 from bit 400)
    b[0x36] = 0x0f;          // output generic 0
    put(b, Enc::make(0x321).set(16, 8, 0).set(24, 8, 255).set(32, 8, 255).set(40, 10, 0x80).set(74, 2, 3)); // ALD.128 R0, a[0x80]
    put(b, fp(0xa20, 4, 0).set(40, 14, 0).set(54, 5, 3).set(84, 3, 4));  // FMUL R4, R0, c[3][0]
    put(b, fp(0x421, 5, 1).set(32, 32, 0x3f800000).set(72, 1, 1));      // FADD R5, -R1, 1.0
    put(b, fp(0xa23, 6, 2).set(40, 14, 1).set(54, 5, 4).set(64, 8, 4)); // FFMA R6, R2, c[4][4], R4
    put(b, Enc::make(0xa02).set(16, 8, 7).set(40, 14, 2).set(54, 5, 3).set(72, 4, 0xf)); // MOV R7, c[3][8]
    put(b, Enc::make(0x322).set(24, 8, 255).set(32, 8, 0).set(40, 10, 0x70).set(64, 8, 255).set(74, 2, 3)); // AST.128 a[0x70], R0
    put(b, Enc::make(0x322).set(24, 8, 255).set(32, 8, 4).set(40, 10, 0x80).set(64, 8, 255).set(74, 2, 3)); // AST.128 a[0x80], R4
    end_program(b);
    return b;
}

static std::vector<uint8_t> self_fs() {
    std::vector<uint8_t> b(0x80, 0);
    uint32_t w0 = 2 | (4 << 5) | (5 << 10) | (1 << 14) | (6 << 17);
    std::memcpy(b.data(), &w0, 4);
    b[0x17] = 0x80; // position w
    b[0x18] = 0xaa; // generic 0 xyzw perspective
    b[0x48] = 0x0f; // RT0 rgba
    auto ipa = [](unsigned rd, unsigned word) {
        return Enc::make(0x326).set(16, 8, rd).set(32, 8, 255).set(64, 8, word).set(81, 3, 7);
    };
    put(b, ipa(8, 0x1f));
    for (unsigned k = 0; k < 4; k++) put(b, ipa(9 + k, 0x20 + k));
    put(b, Enc::make(0x308).set(16, 8, 8).set(32, 8, 8).set(74, 4, 4)); // MUFU.RCP R8, R8
    for (unsigned k = 0; k < 4; k++)
        put(b, fp(0x220, k, 8).set(32, 8, 9 + k).set(78, 2, 3).set(84, 3, 4)); // FMUL Rk, R8, R(9+k)
    end_program(b);
    return b;
}

static int cmd_selftest(int argc, char **argv) {
    std::string val, out;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--spirv-val")) val = argv[i + 1];
        else if (!std::strcmp(argv[i], "--out")) out = argv[i + 1];
    }
    if (val.empty() || out.empty()) return 2;
    fs::create_directories(out);
    int failures = 0;
    struct Case { const char *name; std::vector<uint8_t> bytes; Stage stage; unsigned n; };
    Case cases[] = {{"vs", self_vs(), Stage::Vertex, 9}, {"fs", self_fs(), Stage::Fragment, 12}};
    for (auto &c : cases) {
        Program p;
        std::string err;
        if (!parse_program(c.bytes.data(), c.bytes.size(), p, err) || p.sph.stage() != c.stage ||
            p.code.size() != c.n || p.padding != 4) {
            std::printf("FAIL %s: parse (%s, %zu insns)\n", c.name, err.c_str(), p.code.size());
            failures++;
            continue;
        }
        for (auto &in : p.code) std::printf("  %s\n", disassemble(in).c_str());
        TranslateResult r = translate(p);
        if (!r.ok) {
            std::printf("FAIL %s: insn %d: %s\n", c.name, r.error_index, r.error.c_str());
            failures++;
            continue;
        }
        std::string file = out + "/self_" + c.name + ".spv";
        write_words(file, r.words);
        std::string vout;
        if (run_spirv_val(val, file, vout) != 0) {
            std::printf("FAIL %s: spirv-val:\n%s", c.name, vout.c_str());
            failures++;
            continue;
        }
        std::printf("ok   %s\n", c.name);
    }
    // Decoder field checks on the encodings above.
    Insn ffma = decode(self_vs().data() + 0x80 + 3 * 16);
    if (ffma.cbuf_bank() != 4 || ffma.cbuf_offset() != 4 || ffma.rc() != 4 || ffma.op() != 0x23 || ffma.form() != 5) {
        std::printf("FAIL decoder fields\n");
        failures++;
    }
    std::string why;
    Enc tex_enc = Enc::make(0xb60);
    Insn tex;
    tex.lo = tex_enc.lo;
    tex.hi = tex_enc.hi;
    if (translatable(tex, Stage::Fragment, true, &why)) { // texture sampling is not translated yet
        std::printf("FAIL TEX accepted\n");
        failures++;
    }
    return failures ? 1 : 0;
}

// ---- survey ----

static int cmd_survey(int argc, char **argv) {
    bool strict = true;
    std::string val, out;
    std::vector<std::string> files;
    for (int i = 2; i < argc; i++) {
        if (!std::strcmp(argv[i], "--lax")) strict = false;
        else if (!std::strcmp(argv[i], "--spirv-val") && i + 1 < argc) val = argv[++i];
        else if (!std::strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else files.push_back(argv[i]);
    }
    if (!val.empty() && out.empty()) out = (fs::temp_directory_path() / "nvsh-survey").string();
    if (!val.empty()) fs::create_directories(out);
    uint64_t valid = 0, invalid = 0;
    struct OpStat { uint64_t n = 0, ok = 0; std::set<unsigned> forms; };
    std::map<unsigned, OpStat> ops;
    std::map<std::string, uint64_t> reasons, prog_fail;
    std::map<Stage, uint64_t> stages;
    uint64_t programs = 0, insns = 0, insn_ok = 0, progs_insn_ok = 0, progs_translated = 0;
    TranslateOptions opt;
    opt.strict = strict;
    for (auto &f : files) {
        auto d = read_file(f);
        uint64_t here = 0;
        for (size_t off = 0; off + 0x90 <= d.size(); off += 256) {
            Program p;
            std::string err;
            Sph h;
            std::memcpy(h.raw, d.data() + off, 0x80);
            if (!h.plausible() || !parse_program(d.data() + off, d.size() - off, p, err)) continue;
            programs++;
            here++;
            stages[p.sph.stage()]++;
            bool all = true;
            for (size_t i = 0; i + 1 < p.code.size(); i++) {
                const Insn &in = p.code[i];
                std::string why;
                bool ok = translatable(in, p.sph.stage(), strict, &why);
                auto &s = ops[in.op()];
                s.n++;
                s.ok += ok;
                s.forms.insert(in.form());
                insns++;
                insn_ok += ok;
                if (!ok) {
                    all = false;
                    reasons[mnemonic(in) + ": " + why]++;
                }
            }
            progs_insn_ok += all;
            TranslateResult r = translate(p, opt);
            if (r.ok) {
                progs_translated++;
                if (!val.empty()) {
                    char name[64];
                    std::snprintf(name, sizeof name, "/%llu.spv", (unsigned long long)programs);
                    write_words(out + name, r.words);
                    std::string vout;
                    if (run_spirv_val(val, out + name, vout) == 0) valid++;
                    else {
                        invalid++;
                        std::printf("spirv-val failed on %s (%s+0x%zx):\n%s", name + 1, f.c_str(), off, vout.c_str());
                    }
                }
            } else {
                std::string e = r.error;
                if (r.error_index >= 0) e = e.substr(0, e.find(':'));
                prog_fail[e]++;
            }
            off += (p.code.size() * 16 + 0x80 + 255) / 256 * 256 - 256; // skip the program body
        }
        std::printf("%s: %llu programs\n", fs::path(f).filename().c_str(), (unsigned long long)here);
    }
    std::printf("\nmode: %s\nprograms: %llu (", strict ? "strict (verified encodings only)" : "lax (unverified guesses accepted)",
                (unsigned long long)programs);
    for (auto &[s, n] : stages) std::printf(" %s %llu", stage_name(s), (unsigned long long)n);
    std::printf(" )\ninstructions (without the final branch): %llu\n", (unsigned long long)insns);
    std::printf("instructions the translator accepts: %llu (%.1f%%)\n", (unsigned long long)insn_ok,
                insns ? 100.0 * double(insn_ok) / double(insns) : 0.0);
    std::printf("programs with every instruction accepted: %llu (%.1f%%)\n", (unsigned long long)progs_insn_ok,
                programs ? 100.0 * double(progs_insn_ok) / double(programs) : 0.0);
    std::printf("programs translated end to end: %llu (%.1f%%)\n", (unsigned long long)progs_translated,
                programs ? 100.0 * double(progs_translated) / double(programs) : 0.0);
    if (!val.empty())
        std::printf("spirv-val: %llu valid, %llu invalid\n", (unsigned long long)valid, (unsigned long long)invalid);
    std::printf("\n");
    std::vector<std::pair<unsigned, OpStat>> v(ops.begin(), ops.end());
    std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second.n > b.second.n; });
    std::printf("%-6s %-12s %-9s %10s %7s %9s  forms\n", "op", "name", "verified", "count", "share", "accepted");
    for (auto &[op, s] : v) {
        const OpInfo *oi = op_info(op);
        std::printf("0x%03x  %-12s %-9s %10llu %6.2f%% %8.1f%%  ", op, oi ? oi->name : "?",
                    oi ? (oi->verified ? "yes" : "no") : "-", (unsigned long long)s.n,
                    100.0 * double(s.n) / double(insns), 100.0 * double(s.ok) / double(s.n));
        for (unsigned f : s.forms) std::printf("%u", f);
        std::printf("\n");
    }
    auto top = [](const std::map<std::string, uint64_t> &m, const char *title, size_t k) {
        std::vector<std::pair<std::string, uint64_t>> r(m.begin(), m.end());
        std::sort(r.begin(), r.end(), [](auto &a, auto &b) { return a.second > b.second; });
        std::printf("\n%s\n", title);
        for (size_t i = 0; i < r.size() && i < k; i++)
            std::printf("%10llu  %s\n", (unsigned long long)r[i].second, r[i].first.c_str());
    };
    top(reasons, "top reasons an instruction is not accepted:", 25);
    top(prog_fail, "first reason a program is not translated:", 15);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: nvsh dis|translate|sead|survey|reftest|selftest ...\n");
        return 2;
    }
    std::string c = argv[1];
    if (c == "dis") return cmd_dis(argc, argv);
    if (c == "translate") return cmd_translate(argc, argv);
    if (c == "sead") return cmd_sead(argc, argv);
    if (c == "survey") return cmd_survey(argc, argv);
    if (c == "reftest") return cmd_reftest(argc, argv);
    if (c == "selftest") return cmd_selftest(argc, argv);
    std::fprintf(stderr, "unknown command %s\n", c.c_str());
    return 2;
}
