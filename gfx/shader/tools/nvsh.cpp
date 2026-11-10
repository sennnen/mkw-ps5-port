// nvsh: command-line front end of the shader decoder/translator.
//
//   nvsh dis <file> [offset]                 disassemble the program whose header is at offset
//   nvsh translate <file> <offset> <out.spv> [--lax]
//   nvsh sead <file> <outdir> [--lax]        sead NVN2 shader container: write the shipped SPIR-V
//                                            twins and our translations side by side
//   nvsh survey [--lax] [--category c] [--spirv-val <path> --out <dir>] [--list <file>] <files or corpus dirs...>
//     --list writes one line per program (file, offset, ok / failed, first reason) for comparing runs
//                                            find every program (headers on 256-byte boundaries,
//                                            zstd archives must be decompressed first) and report
//                                            opcode and translator coverage
//   nvsh reftest --spirv-val <path> [--dump <dir>] [--config <local.env>] [--out <dir>]
//                                            translate the sead reference pairs from the dump,
//                                            validate, compare interfaces; exit 77 = skipped
//   nvsh extract <romfs> <outdir>            every program in the shader-bearing RomFS folders
//                                            (zstd via the zstd tool), deduplicated, with index.tsv
//   nvsh cache <corpus dir> <out file> [--strict]
//                                            translate every program of an `nvsh extract` corpus
//                                            into the run-time cache (nvsh_cache.h); lax by default
//   nvsh selftest --spirv-val <path> --out <dir>
//                                            translate hand-encoded programs (no game data)
//
// Outputs derived from game files must stay outside the repository (CLAUDE.md).
#include "nvsh_cache.h"
#include "nvsh_float_controls.h"
#include "nvsh_vinput.h"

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
        std::string err2;
        if (!parse_compute_program(d.data() + off, d.size() - off, p, err2)) {
            std::fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
        std::printf("no program header: compute\n");
    } else {
        print_header(p.sph);
    }
    for (size_t i = 0; i < p.code.size(); i++)
        std::printf("%04zx: %s\n", p.code_offset() + 16 * i, disassemble(p.code[i]).c_str());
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
        std::string err2;
        if (off >= d.size() || !parse_compute_program(d.data() + off, d.size() - off, p, err2)) {
            std::fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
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
    // Task and mesh modules are SPIR-V 1.4 (SPV_EXT_mesh_shader, D-045): validated for Vulkan 1.3.
    uint32_t head[2] = {0, 0};
    if (FILE *f = std::fopen(file.c_str(), "rb")) {
        if (std::fread(head, 4, 2, f) != 2) head[1] = 0;
        std::fclose(f);
    }
    std::string cmd = "'" + val + "' --target-env " + (head[1] > 0x00010300 ? "vulkan1.3" : "vulkan1.1") + " '" + file + "' 2>&1";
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

// Task and mesh programs (D-045): stage-memory stores (op 0x127, form 4): [Ra 24..31 + imm 40..63] =
// Rb 32..39, space 72..79. Our own encodings of the layout in docs/SHADER_ISA.md.
static Enc ms_store(unsigned space, unsigned ra, unsigned imm, unsigned rb) {
    return Enc::make(0x927).set(24, 8, ra).set(32, 8, rb).set(40, 24, imm).set(72, 8, space);
}

static std::vector<uint8_t> self_task() {
    std::vector<uint8_t> b(0x80, 0);
    uint32_t w0 = 1 | (4 << 5) | (1 << 10) | (6 << 17);  // a vertex-type header, as the game's task programs
    std::memcpy(b.data(), &w0, 4);
    put(b, Enc::make(0x923).set(16, 8, 0).set(24, 8, 255).set(72, 8, 0x78)); // R0 = own workgroup id
    put(b, ms_store(0xb8, 255, 16, 0));                                      // payload word 0 = R0
    put(b, ms_store(0xb8, 255, 4, 255));                                     // mesh workgroups = 0
    end_program(b);
    return b;
}

static std::vector<uint8_t> self_mesh() {
    std::vector<uint8_t> b(0x80, 0);
    uint32_t w0 = 1 | (4 << 5) | (3 << 10) | (6 << 17);  // a tess-eval-type header, as the game's meshes after a task
    std::memcpy(b.data(), &w0, 4);
    b[0x35] = 0xf0;          // output position
    b[0x36] = 0x03;          // output generic 0 xy
    put(b, ms_store(0x88, 255, 3, 255));                                     // primitive count = 0
    put(b, Enc::make(0x923).set(16, 8, 0).set(24, 8, 255).set(40, 24, 16).set(72, 8, 0x38)); // R0 = payload word 0
    put(b, ms_store(0xf8, 0, 0x80, 0));                                      // output memory [R0 + 0x80] = R0
    put(b, ms_store(0x80, 255, 4, 0));                                       // index byte 0 = R0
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
    Case cases[] = {{"vs", self_vs(), Stage::Vertex, 9}, {"fs", self_fs(), Stage::Fragment, 12},
                    {"task", self_task(), Stage::Task, 5}, {"mesh", self_mesh(), Stage::Mesh, 6}};
    for (auto &c : cases) {
        Program p;
        std::string err;
        if (!parse_program(c.bytes.data(), c.bytes.size(), p, err) || program_stage(p) != c.stage ||
            p.code.size() != c.n || p.padding != 4) {
            std::printf("FAIL %s: parse (%s, %zu insns)\n", c.name, err.c_str(), p.code.size());
            failures++;
            continue;
        }
        for (auto &in : p.code) std::printf("  %s\n", disassemble(in).c_str());
        TranslateOptions topt;
        topt.strict = c.stage != Stage::Task && c.stage != Stage::Mesh;  // task / mesh: unverified encodings (D-045)
        TranslateResult r = translate(p, topt);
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
        // Float controls (D-046): the module without its SignedZeroInfNanPreserve mode (for devices
        // that lack it) must be three instructions shorter and stay valid.
        {
            std::vector<uint32_t> w = r.words;
            size_t nw = nvsh_float_controls_strip(w.data(), w.size());
            std::string f2 = out + "/self_" + c.name + "_nofc.spv";
            if (nw + 2 + 7 + 4 != w.size()) {
                std::printf("FAIL %s: float controls strip (%zu -> %zu words)\n", c.name, w.size(), nw);
                failures++;
                continue;
            }
            w.resize(nw);
            write_words(f2, w);
            if (run_spirv_val(val, f2, vout) != 0) {
                std::printf("FAIL %s without float controls: spirv-val:\n%s", c.name, vout.c_str());
                failures++;
                continue;
            }
            std::printf("ok   %s without float controls\n", c.name);
        }
        // Integer vertex attributes (D-046): the vertex shader retyped for a uint and a sint
        // format at location 0 must stay valid.
        if (c.stage == Stage::Vertex) {
            // An input without a vertex attribute (D-046): location 0 as a Private (0, 0, 0, 1).
            {
                std::vector<uint32_t> w(r.words.size() + 32);
                size_t nw = nvsh_vinput_defaults(r.words.data(), r.words.size(), 1, w.data());
                std::string f2 = out + "/self_" + c.name + "_default.spv";
                // One word more for the initialiser, four fewer for the decoration, one fewer in the interface.
                if (nw + 4 != r.words.size()) {
                    std::printf("FAIL %s: input default (%zu -> %zu words)\n", c.name, r.words.size(), nw);
                    failures++;
                    continue;
                }
                w.resize(nw);
                write_words(f2, w);
                if (run_spirv_val(val, f2, vout) != 0) {
                    std::printf("FAIL %s with a defaulted input: spirv-val:\n%s", c.name, vout.c_str());
                    failures++;
                    continue;
                }
                if (nvsh_vinput_defaults(r.words.data(), r.words.size(), 2, w.data()) != r.words.size()) {
                    std::printf("FAIL %s: input default for an unused location changed the module\n", c.name);
                    failures++;
                    continue;
                }
                std::printf("ok   %s with a defaulted input\n", c.name);
            }
            for (int sgn = 0; sgn < 2; sgn++) {
                std::vector<uint32_t> w = r.words;
                std::string f2 = out + "/self_" + c.name + (sgn ? "_sint.spv" : "_uint.spv");
                if (!nvsh_vinput_retype(w.data(), w.size(), sgn ? 0 : 1, sgn ? 1 : 0) || w == r.words) {
                    std::printf("FAIL %s: retype (%s)\n", c.name, sgn ? "sint" : "uint");
                    failures++;
                    continue;
                }
                write_words(f2, w);
                if (run_spirv_val(val, f2, vout) != 0) {
                    std::printf("FAIL %s retyped: spirv-val:\n%s", c.name, vout.c_str());
                    failures++;
                    continue;
                }
                std::printf("ok   %s retyped %s\n", c.name, sgn ? "sint" : "uint");
            }
        }
    }
    // Decoder field checks on the encodings above.
    Insn ffma = decode(self_vs().data() + 0x80 + 3 * 16);
    if (ffma.cbuf_bank() != 4 || ffma.cbuf_offset() != 4 || ffma.rc() != 4 || ffma.op() != 0x23 || ffma.form() != 5) {
        std::printf("FAIL decoder fields\n");
        failures++;
    }
    // Texture sampling is not translated yet: a TEX in place of the first IPA must be refused.
    {
        std::vector<uint8_t> bytes = self_fs();
        Enc tex = Enc::make(0xb60);
        std::memcpy(&bytes[0x80], &tex.lo, 8);
        std::memcpy(&bytes[0x88], &tex.hi, 8);
        Program p;
        std::string err;
        TranslateOptions lax;
        lax.strict = false;
        if (!parse_program(bytes.data(), bytes.size(), p, err) || translate(p, lax).ok) {
            std::printf("FAIL TEX accepted\n");
            failures++;
        }
    }
    return failures ? 1 : 0;
}


// ---- corpus extraction (runtime-independent) ----

static uint64_t fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static bool read_maybe_zstd(const fs::path &p, std::vector<uint8_t> &out) {
    if (p.extension() != ".zs") {
        out = read_file(p.string());
        return true;
    }
    std::string cmd = "zstd -dc -q '" + p.string() + "' 2>/dev/null";
    FILE *f = popen(cmd.c_str(), "r");
    if (!f) return false;
    out.clear();
    uint8_t buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    return pclose(f) == 0;
}

static std::string category_of(const std::string &rel) {
    if (rel.rfind("Layout/", 0) == 0 || rel.rfind("Lib/sead/", 0) == 0 || rel.rfind("Font/", 0) == 0) return "ui";
    if (rel.rfind("Lib/agl/", 0) == 0) return "agl";
    if (rel.rfind("Effect/", 0) == 0) return "effect";
    if (rel.rfind("Shader/", 0) == 0) return "drive";
    if (rel.rfind("Lib/Terrain/", 0) == 0) return "terrain";
    return "other";
}

// nvsh extract <romfs> <outdir>: every program in the shader-bearing RomFS folders, deduplicated.
static int cmd_extract(int argc, char **argv) {
    if (argc < 4) return 2;
    fs::path romfs = argv[2], out = argv[3];
    fs::create_directories(out);
    struct Entry { std::string stage, cat, src; size_t off = 0, insns = 0, count = 0; };
    std::map<uint64_t, Entry> seen;
    size_t files = 0, found = 0;
    for (const char *dir : {"Shader", "Layout", "Lib", "Effect", "Env", "Font"}) {
        if (!fs::exists(romfs / dir)) continue;
        for (auto &e : fs::recursive_directory_iterator(romfs / dir)) {
            if (!e.is_regular_file()) continue;
            std::string name = e.path().filename().string();
            bool sead = name.find("nvn2_") != std::string::npos && e.path().extension() == ".bin";
            if (name.find("Nin_Ounce_NVN2") == std::string::npos && !sead) continue;
            if (name.find(".changelist.json") != std::string::npos) continue;
            std::vector<uint8_t> d;
            if (!read_maybe_zstd(e.path(), d)) continue;
            files++;
            std::string rel = fs::relative(e.path(), romfs).string();
            for (size_t off = 0; off + 0x90 <= d.size(); off += 16) {
                Sph h;
                std::memcpy(h.raw, d.data() + off, 0x80);
                if (!h.plausible()) continue;
                Program p;
                std::string err;
                size_t lim = std::min(d.size() - off, size_t(4) << 20);
                if (!parse_program(d.data() + off, lim, p, err)) continue;
                size_t bytes = 0x80 + p.code.size() * 16;
                uint64_t hash = fnv1a(d.data() + off, bytes);
                found++;
                auto it = seen.find(hash);
                if (it == seen.end()) {
                    char nm[32];
                    std::snprintf(nm, sizeof nm, "%016llx.prog", (unsigned long long)hash);
                    write_bytes((out / nm).string(), d.data() + off, bytes);
                    seen[hash] = {stage_name(p.sph.stage()), category_of(rel), rel, off, p.code.size(), 1};
                } else {
                    it->second.count++;
                    // A program shared with the UI counts as UI (it draws the 2D screens too).
                    if (category_of(rel) == "ui") it->second.cat = "ui";
                }
                off += bytes - 16;
            }
        }
    }
    std::ofstream idx(out / "index.tsv");
    idx << "hash\tstage\tcategory\tinsns\tcopies\tfirst_source\toffset\n";
    std::map<std::string, size_t> bycat;
    for (auto &[h, e] : seen) {
        char nm[24];
        std::snprintf(nm, sizeof nm, "%016llx", (unsigned long long)h);
        idx << nm << "\t" << e.stage << "\t" << e.cat << "\t" << e.insns << "\t" << e.count << "\t" << e.src << "\t" << e.off << "\n";
        bycat[e.cat]++;
    }
    std::printf("%zu files, %zu programs found, %zu unique ->", files, found, seen.size());
    for (auto &[c, n] : bycat) std::printf(" %s %zu", c.c_str(), n);
    std::printf("\n");
    return 0;
}


// nvsh opstats <corpus> <opform hex | op hex with form 'x'> [--category c] [--samples n] [--field first:count ...]
// For field-layout work: which bits vary, value histograms of chosen fields, samples in context.
static int cmd_opstats(int argc, char **argv) {
    if (argc < 4) return 2;
    std::string dir = argv[2];
    std::string sel = argv[3];
    bool any_form = sel.find('x') != std::string::npos;
    unsigned want = unsigned(std::strtoul(sel.c_str(), nullptr, 16));
    std::string category;
    int samples = 6;
    std::vector<std::pair<unsigned, unsigned>> fields;
    for (int i = 4; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--category")) category = argv[i + 1];
        else if (!std::strcmp(argv[i], "--samples")) samples = std::atoi(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--field")) {
            unsigned a = 0, b = 0;
            std::sscanf(argv[i + 1], "%u:%u", &a, &b);
            fields.push_back({a, b});
        }
    }
    std::ifstream idx(fs::path(dir) / "index.tsv");
    std::string line;
    std::getline(idx, line);
    uint64_t or_lo = 0, or_hi = 0, and_lo = ~0ull, and_hi = ~0ull, n = 0;
    std::vector<std::map<uint64_t, uint64_t>> hist(fields.size());
    int shown = 0;
    while (std::getline(idx, line)) {
        std::istringstream ls(line);
        std::string hash, stage, cat;
        ls >> hash >> stage >> cat;
        if (!category.empty() && cat != category) continue;
        auto d = read_file((fs::path(dir) / (hash + ".prog")).string());
        Program p;
        std::string err;
        if (!parse_program(d.data(), d.size(), p, err)) continue;
        for (size_t i = 0; i < p.code.size(); i++) {
            const Insn &in = p.code[i];
            if (any_form ? in.op() != (want & 0x1ff) : in.opform() != want) continue;
            n++;
            or_lo |= in.lo; or_hi |= in.hi; and_lo &= in.lo; and_hi &= in.hi;
            for (size_t f = 0; f < fields.size(); f++) hist[f][in.bits(fields[f].first, fields[f].second)]++;
            if (shown < samples && (n % 37 == 1)) {
                shown++;
                std::printf("--- %s (%s) insn %zu\n", hash.c_str(), stage.c_str(), i);
                for (size_t k = i >= 3 ? i - 3 : 0; k < std::min(p.code.size(), i + 3); k++)
                    std::printf("%s %4zu: %s\n", k == i ? ">>" : "  ", k, disassemble(p.code[k]).c_str());
            }
        }
    }
    std::printf("\n%llu instructions\nvarying bits (0..104):", (unsigned long long)n);
    for (unsigned b = 0; b < 105; b++) {
        uint64_t o = b < 64 ? (or_lo >> b) & 1 : (or_hi >> (b - 64)) & 1;
        uint64_t a = b < 64 ? (and_lo >> b) & 1 : (and_hi >> (b - 64)) & 1;
        if (o != a) std::printf(" %u", b);
    }
    std::printf("\nalways set (12..104):");
    for (unsigned b = 12; b < 105; b++) {
        uint64_t a = b < 64 ? (and_lo >> b) & 1 : (and_hi >> (b - 64)) & 1;
        if (a) std::printf(" %u", b);
    }
    std::printf("\n");
    for (size_t f = 0; f < fields.size(); f++) {
        std::vector<std::pair<uint64_t, uint64_t>> v(hist[f].begin(), hist[f].end());
        std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second > b.second; });
        std::printf("field %u:%u:", fields[f].first, fields[f].second);
        for (size_t k = 0; k < v.size() && k < 16; k++)
            std::printf(" 0x%llx=%llu", (unsigned long long)v[k].first, (unsigned long long)v[k].second);
        std::printf("%s\n", v.size() > 16 ? " ..." : "");
    }
    return 0;
}

// ---- survey ----

static int cmd_survey(int argc, char **argv) {
    bool strict = true;
    std::string val, out, category, list;
    std::vector<std::string> files;
    for (int i = 2; i < argc; i++) {
        if (!std::strcmp(argv[i], "--lax")) strict = false;
        else if (!std::strcmp(argv[i], "--list") && i + 1 < argc) list = argv[++i];
        else if (!std::strcmp(argv[i], "--spirv-val") && i + 1 < argc) val = argv[++i];
        else if (!std::strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!std::strcmp(argv[i], "--category") && i + 1 < argc) category = argv[++i];
        else files.push_back(argv[i]);
    }
    // A corpus directory from `nvsh extract`: one program per file, filtered by category.
    bool corpus = false;
    std::vector<std::string> expanded;
    for (auto &f : files) {
        if (!fs::is_directory(f)) { expanded.push_back(f); continue; }
        corpus = true;
        std::ifstream idx(fs::path(f) / "index.tsv");
        std::string line;
        std::getline(idx, line);
        while (std::getline(idx, line)) {
            std::istringstream ls(line);
            std::string hash, stage, cat;
            ls >> hash >> stage >> cat;
            if (category.empty() || category == cat) expanded.push_back((fs::path(f) / (hash + ".prog")).string());
        }
    }
    files = expanded;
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
    std::ofstream listf;
    if (!list.empty()) listf.open(list);
    for (auto &f : files) {
        auto d = read_file(f);
        uint64_t here = 0;
        for (size_t off = 0; off + 0x90 <= d.size(); off += 256) {
            Program p;
            std::string err;
            Sph h;
            std::memcpy(h.raw, d.data() + off, 0x80);
            bool compute = corpus && off == 0 && !h.plausible();  // corpus files hold one program each
            if (compute ? !parse_compute_program(d.data(), d.size(), p, err)
                        : (!h.plausible() || !parse_program(d.data() + off, d.size() - off, p, err))) continue;
            programs++;
            here++;
            stages[program_stage(p)]++;
            bool all = true;
            std::set<std::string> blockers;  // distinct reasons, for --list
            TranslateOptions copt = opt;
            copt.collect = true;
            TranslateResult cr = translate(p, copt);
            for (size_t i = 0; i + 1 < p.code.size(); i++) {
                const Insn &in = p.code[i];
                InsnStatus is = cr.status.empty() ? InsnStatus::Unsupported : cr.status[i];
                bool ok = is == InsnStatus::Ok || is == InsnStatus::Unreached || (is == InsnStatus::Unverified && !strict);
                auto &s = ops[in.op()];
                s.n++;
                s.ok += ok;
                s.forms.insert(in.form());
                insns++;
                insn_ok += ok;
                if (!ok) {
                    all = false;
                    reasons[mnemonic(in) + ": " + (cr.reason.empty() ? cr.error : cr.reason[i])]++;
                    blockers.insert(mnemonic(in) + ": " + (cr.reason.empty() ? cr.error : cr.reason[i]));
                }
            }
            progs_insn_ok += all;
            TranslateResult r = translate(p, opt);
            if (listf.is_open())
                listf << fs::path(f).filename().string() << '\t' << off << '\t' << (r.ok ? "ok" : "failed") << '\t'
                      << (r.ok ? std::string() : r.error);
            if (listf.is_open()) {
                for (auto &bl : blockers) listf << '\t' << bl;
                listf << '\n';
            }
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
            if (compute) break;
            off += (p.code.size() * 16 + 0x80 + 255) / 256 * 256 - 256; // skip the program body
        }
        if (!corpus) std::printf("%s: %llu programs\n", fs::path(f).filename().c_str(), (unsigned long long)here);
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

// ---- run-time cache ----

static int cmd_cache(int argc, char **argv) {
    if (argc < 4) return 2;
    bool strict = false;
    for (int i = 4; i < argc; i++)
        if (!std::strcmp(argv[i], "--strict")) strict = true;
    fs::path dir = argv[2];
    std::ifstream idx(dir / "index.tsv");
    if (!idx) {
        std::fprintf(stderr, "%s: no index.tsv (make it with nvsh extract)\n", argv[2]);
        return 1;
    }
    std::string line;
    std::getline(idx, line);
    struct Item { uint64_t hash; NvshCacheReflect refl; std::vector<uint32_t> words; };
    std::vector<Item> items;
    uint64_t ok = 0, unverified = 0, failed = 0;
    while (std::getline(idx, line)) {
        std::istringstream ls(line);
        std::string hash, stage;
        ls >> hash >> stage;
        auto d = read_file((dir / (hash + ".prog")).string());
        NvshInput in{};
        // Programs without a header (captured at run time with stage "unknown") are compute.
        Sph hh;
        if (d.size() >= 0x80) std::memcpy(hh.raw, d.data(), 0x80);
        in.stage = stage == "unknown" && !hh.plausible() ? NVSH_STAGE_COMPUTE : NVSH_STAGE_ANY;
        in.code = d.data();
        in.code_size = d.size();
        in.flags = (strict ? NVSH_FLAG_STRICT : 0) | NVSH_FLAG_NO_DEBUG_NAMES;
        NvshOutput out;
        nvsh_translate(&in, &out);
        Item it{};
        size_t n = nvsh_cache_program_size(d.data(), d.size());
        it.hash = nvsh_cache_hash(d.data(), n);
        // Compute programs: the key is the runtime's scan (which starts after a would-be header, so it
        // can run past a program shorter than 8 instructions); the translator stops at the real end.
        bool key_only = in.stage == NVSH_STAGE_COMPUTE;
        if (it.hash != std::strtoull(hash.c_str(), nullptr, 16) || (out.words && !key_only && out.code_hash != it.hash)) {
            std::fprintf(stderr, "%s: hash mismatch (C scan %016llx, translator %016llx)\n", hash.c_str(),
                         (unsigned long long)it.hash, (unsigned long long)out.code_hash);
            return 1;
        }
        NvshCacheReflect &r = it.refl;
        r.status = out.status; r.notes = out.notes; r.stage = out.stage;
        r.input_count = out.input_count; std::memcpy(r.inputs, out.inputs, sizeof r.inputs);
        r.output_count = out.output_count; std::memcpy(r.outputs, out.outputs, sizeof r.outputs);
        r.builtin_inputs = out.builtin_inputs; r.builtin_outputs = out.builtin_outputs;
        r.cbuf_count = out.cbuf_count; std::memcpy(r.cbufs, out.cbufs, sizeof r.cbufs);
        r.texture_count = out.texture_count; std::memcpy(r.textures, out.textures, sizeof r.textures);
        r.error_index = out.error_index; r.code_bytes = uint32_t(n);
        r.ssbo_mask = out.ssbo_mask;
        r.ssbo_written = out.ssbo_written;
        r.mesh_info = out.mesh_info;
        r.image_count = out.image_count; std::memcpy(r.images, out.images, sizeof r.images);
        std::memcpy(r.message, out.message, sizeof r.message);
        if (out.status == NVSH_OK || out.status == NVSH_OK_UNVERIFIED) {
            it.words.assign(out.words, out.words + out.word_count);
            (out.status == NVSH_OK ? ok : unverified)++;
        } else {
            failed++;
        }
        nvsh_output_free(&out);
        items.push_back(std::move(it));
    }
    std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.hash < b.hash; });
    std::vector<uint8_t> f(sizeof(NvshCacheHeader) + items.size() * sizeof(NvshCacheEntry));
    std::vector<NvshCacheEntry> ents(items.size());
    for (size_t i = 0; i < items.size(); i++) {
        auto &it = items[i];
        ents[i].hash = it.hash;
        ents[i].status = it.refl.status;
        ents[i].reflect_offset = f.size();
        const uint8_t *rp = reinterpret_cast<const uint8_t *>(&it.refl);
        f.insert(f.end(), rp, rp + sizeof it.refl);
        while (f.size() % 4) f.push_back(0);
        ents[i].spirv_offset = f.size();
        ents[i].spirv_words = uint32_t(it.words.size());
        const uint8_t *wp = reinterpret_cast<const uint8_t *>(it.words.data());
        f.insert(f.end(), wp, wp + it.words.size() * 4);
    }
    NvshCacheHeader h{};
    h.magic = NVSH_CACHE_MAGIC;
    h.version = NVSH_CACHE_VERSION;
    h.count = uint32_t(items.size());
    h.flags = strict ? NVSH_FLAG_STRICT : 0;
    std::memcpy(f.data(), &h, sizeof h);
    std::memcpy(f.data() + sizeof h, ents.data(), ents.size() * sizeof(NvshCacheEntry));
    std::ofstream o(argv[3], std::ios::binary);
    o.write(reinterpret_cast<const char *>(f.data()), std::streamsize(f.size()));
    std::printf("%zu programs: %llu verified, %llu with unverified encodings, %llu not translated; %zu bytes\n", items.size(),
                (unsigned long long)ok, (unsigned long long)unverified, (unsigned long long)failed, f.size());
    return o ? 0 : 1;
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
    if (c == "extract") return cmd_extract(argc, argv);
    if (c == "opstats") return cmd_opstats(argc, argv);
    if (c == "cache") return cmd_cache(argc, argv);
    std::fprintf(stderr, "unknown command %s\n", c.c_str());
    return 2;
}
