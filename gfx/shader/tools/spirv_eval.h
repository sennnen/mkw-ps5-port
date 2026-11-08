// A small evaluator for straight-line SPIR-V shader modules (one block, float/uint arithmetic,
// vectors, matrices, uniform blocks with explicit layout). Test-only: it lets the reference test
// run our translation and the shipped SPIR-V on the same inputs and compare the outputs.
// Written from the SPIR-V 1.6 specification; anything it does not know is reported, not guessed.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace spveval {

struct Inputs {
    std::map<unsigned, std::vector<float>> loc;   // location -> 4 floats
    std::vector<float> fragcoord = {0, 0, 0, 1};
    std::map<unsigned, std::vector<uint8_t>> ubo; // binding (set 0) -> bytes
};
struct Outputs {
    std::map<unsigned, std::vector<float>> loc;   // location -> 4 floats (missing comps 0)
    std::vector<float> position;                  // empty if not written
};

class Module {
public:
    explicit Module(const std::vector<uint32_t> &w) : w_(w) { parse(); }
    bool run(const Inputs &in, Outputs &out, std::string &err);

private:
    struct Type {
        enum K { Void, Bool, Int, Float, Vec, Mat, Arr, Struct, Ptr, Fn, Other } k = Other;
        uint32_t elem = 0, n = 0, sc = 0;
        std::vector<uint32_t> members;
    };
    struct Ptr { uint32_t var = 0; uint32_t off = 0; uint32_t type = 0; uint32_t matstride = 16; };
    struct Var { uint32_t sc = 0; uint32_t type = 0; std::vector<uint8_t> mem; };

    std::vector<uint32_t> w_;
    std::map<uint32_t, Type> types_;
    std::map<uint32_t, std::vector<uint32_t>> consts_;
    std::map<uint32_t, uint32_t> const_type_;
    std::map<uint32_t, std::map<uint32_t, uint32_t>> dec_;                 // id -> dec -> value
    std::map<uint32_t, std::map<uint32_t, std::map<uint32_t, uint32_t>>> mdec_; // struct -> member -> dec -> value
    std::map<uint32_t, Var> vars_;
    size_t body_ = 0; // word index of the first instruction after OpFunction's OpLabel
    std::string glsl_;
    uint32_t glsl_id_ = 0;

    void parse() {
        for (size_t i = 5; i < w_.size();) {
            uint32_t n = w_[i] >> 16, op = w_[i] & 0xffff;
            if (!n) break;
            const uint32_t *a = &w_[i + 1];
            switch (op) {
            case 11: glsl_id_ = a[0]; break;
            case 19: types_[a[0]].k = Type::Void; break;
            case 20: types_[a[0]].k = Type::Bool; break;
            case 21: types_[a[0]] = {Type::Int, 0, 32, 0, {}}; break;
            case 22: types_[a[0]] = {Type::Float, 0, 32, 0, {}}; break;
            case 23: types_[a[0]] = {Type::Vec, a[1], a[2], 0, {}}; break;
            case 24: types_[a[0]] = {Type::Mat, a[1], a[2], 0, {}}; break;
            case 28: types_[a[0]] = {Type::Arr, a[1], 0, 0, {}}; types_[a[0]].n = consts_[a[2]][0]; break;
            case 30: types_[a[0]] = {Type::Struct, 0, n - 2, 0, std::vector<uint32_t>(a + 1, a + n - 1)}; break;
            case 32: types_[a[0]] = {Type::Ptr, a[2], 0, a[1], {}}; break;
            case 33: types_[a[0]].k = Type::Fn; break;
            case 43: consts_[a[1]] = {a[2]}; const_type_[a[1]] = a[0]; break;
            case 44: {
                std::vector<uint32_t> v;
                for (uint32_t k = 2; k < n - 1; k++) v.insert(v.end(), consts_[a[k]].begin(), consts_[a[k]].end());
                consts_[a[1]] = v;
                const_type_[a[1]] = a[0];
                break;
            }
            case 71: dec_[a[0]][a[1]] = n > 3 ? a[2] : 0; break;
            case 72: mdec_[a[0]][a[1]][a[2]] = n > 4 ? a[3] : 0; break;
            case 59:
                if (a[2] != 7) vars_[a[1]] = {a[2], types_[a[0]].elem, {}};
                break;
            case 248:
                if (!body_) body_ = i + n;
                break;
            }
            i += n;
        }
    }

    uint32_t size(uint32_t t) {
        Type &ty = types_[t];
        switch (ty.k) {
        case Type::Int:
        case Type::Float:
        case Type::Bool: return 4;
        case Type::Vec: return 4 * ty.n;
        case Type::Mat: return ty.n * size(ty.elem);
        case Type::Arr: return ty.n * stride(t);
        case Type::Struct: {
            uint32_t s = 0;
            for (uint32_t m = 0; m < ty.members.size(); m++) s = std::max(s, member_off(t, m) + size(ty.members[m]));
            return s;
        }
        default: return 0;
        }
    }
    uint32_t stride(uint32_t arr) {
        auto d = dec_[arr];
        return d.count(6) ? d[6] : size(types_[arr].elem);
    }
    uint32_t member_off(uint32_t st, uint32_t m) {
        auto &md = mdec_[st][m];
        if (md.count(35)) return md[35];
        uint32_t o = 0;
        for (uint32_t k = 0; k < m; k++) o += size(types_[st].members[k]);
        return o;
    }
    uint32_t mat_stride(uint32_t st, uint32_t m, uint32_t mt) {
        auto &md = mdec_[st][m];
        return md.count(7) ? md[7] : size(types_[mt].elem);
    }

    void load(Var &v, uint32_t off, uint32_t t, uint32_t ms, std::vector<uint32_t> &out) {
        Type &ty = types_[t];
        switch (ty.k) {
        case Type::Int:
        case Type::Float:
        case Type::Bool: {
            uint32_t x = 0;
            if (off + 4 <= v.mem.size()) std::memcpy(&x, &v.mem[off], 4);
            out.push_back(x);
            break;
        }
        case Type::Vec:
            for (uint32_t k = 0; k < ty.n; k++) load(v, off + 4 * k, ty.elem, ms, out);
            break;
        case Type::Mat:
            for (uint32_t k = 0; k < ty.n; k++) load(v, off + k * ms, ty.elem, ms, out);
            break;
        case Type::Arr:
            for (uint32_t k = 0; k < ty.n; k++) load(v, off + k * stride(t), ty.elem, ms, out);
            break;
        case Type::Struct:
            for (uint32_t m = 0; m < ty.members.size(); m++) {
                uint32_t mt = ty.members[m];
                load(v, off + member_off(t, m), mt, types_[mt].k == Type::Mat ? mat_stride(t, m, mt) : ms, out);
            }
            break;
        default: break;
        }
    }
    void store(Var &v, uint32_t off, uint32_t t, uint32_t ms, const std::vector<uint32_t> &in, size_t &pos) {
        Type &ty = types_[t];
        switch (ty.k) {
        case Type::Int:
        case Type::Float:
        case Type::Bool:
            if (v.mem.size() < off + 4) v.mem.resize(off + 4);
            std::memcpy(&v.mem[off], &in[pos++], 4);
            break;
        case Type::Vec:
            for (uint32_t k = 0; k < ty.n; k++) store(v, off + 4 * k, ty.elem, ms, in, pos);
            break;
        case Type::Mat:
            for (uint32_t k = 0; k < ty.n; k++) store(v, off + k * ms, ty.elem, ms, in, pos);
            break;
        case Type::Arr:
            for (uint32_t k = 0; k < ty.n; k++) store(v, off + k * stride(t), ty.elem, ms, in, pos);
            break;
        case Type::Struct:
            for (uint32_t m = 0; m < ty.members.size(); m++) {
                uint32_t mt = ty.members[m];
                store(v, off + member_off(t, m), mt, types_[mt].k == Type::Mat ? mat_stride(t, m, mt) : ms, in, pos);
            }
            break;
        default: break;
        }
    }
    // Packed (logical) word offset of element `idx` of a composite value of type t.
    uint32_t words(uint32_t t) {
        Type &ty = types_[t];
        switch (ty.k) {
        case Type::Vec: return ty.n;
        case Type::Mat:
        case Type::Arr: return ty.n * words(ty.elem);
        case Type::Struct: {
            uint32_t s = 0;
            for (uint32_t m : ty.members) s += words(m);
            return s;
        }
        default: return 1;
        }
    }

    // Interface variables: each leaf (scalar/vector) of a Location-decorated variable takes one
    // location; block members with BuiltIn are handled by name.
    struct Leaf { uint32_t off; uint32_t type; int loc; int builtin; };
    void leaves(uint32_t t, uint32_t off, int &loc, int builtin, std::vector<Leaf> &out) {
        Type &ty = types_[t];
        if (ty.k == Type::Struct) {
            for (uint32_t m = 0; m < ty.members.size(); m++) {
                auto &md = mdec_[t][m];
                int bi = md.count(11) ? int(md[11]) : -1;
                if (md.count(30)) loc = int(md[30]);
                leaves(ty.members[m], off + member_off(t, m), loc, bi, out);
            }
            return;
        }
        if (ty.k == Type::Arr) {
            for (uint32_t k = 0; k < ty.n; k++) leaves(ty.elem, off + k * stride(t), loc, builtin, out);
            return;
        }
        out.push_back({off, t, builtin >= 0 ? -1 : loc, builtin});
        if (builtin < 0 && loc >= 0) loc++;
    }

    static float f(uint32_t x) { float r; std::memcpy(&r, &x, 4); return r; }
    static uint32_t u(float x) { uint32_t r; std::memcpy(&r, &x, 4); return r; }
};

inline bool Module::run(const Inputs &in, Outputs &out, std::string &err) {
    // Fill inputs and uniforms.
    for (auto &[id, v] : vars_) {
        v.mem.assign(size(v.type), 0);
        auto &d = dec_[id];
        if (v.sc == 2) {
            auto it = in.ubo.find(d.count(33) ? d[33] : 0);
            if (it != in.ubo.end()) {
                v.mem = it->second;
                if (v.mem.size() < size(v.type)) v.mem.resize(size(v.type));
            }
        } else if (v.sc == 1) {
            int loc = d.count(30) ? int(d[30]) : -1;
            std::vector<Leaf> ls;
            leaves(v.type, 0, loc, d.count(11) ? int(d[11]) : -1, ls);
            for (auto &l : ls) {
                const std::vector<float> *src = nullptr;
                if (l.builtin == 15) src = &in.fragcoord;
                else if (l.loc >= 0 && in.loc.count(unsigned(l.loc))) src = &in.loc.at(unsigned(l.loc));
                if (!src) continue;
                uint32_t n = types_[l.type].k == Type::Vec ? types_[l.type].n : 1;
                for (uint32_t k = 0; k < n && k < src->size(); k++) {
                    uint32_t x = u((*src)[k]);
                    std::memcpy(&v.mem[l.off + 4 * k], &x, 4);
                }
            }
        }
    }
    std::map<uint32_t, std::vector<uint32_t>> val = consts_;
    std::map<uint32_t, Ptr> ptr;
    std::map<uint32_t, uint32_t> vtype = const_type_;
    std::map<uint32_t, Var> locals;
    for (auto &[id, v] : vars_) ptr[id] = {id, 0, v.type, 16};
    auto var_of = [&](uint32_t id) -> Var & { return vars_.count(id) ? vars_[id] : locals[id]; };
    auto fbin = [&](const uint32_t *a, float (*op)(float, float)) {
        auto &x = val[a[2]], &y = val[a[3]];
        std::vector<uint32_t> r(x.size());
        for (size_t k = 0; k < x.size(); k++) r[k] = u(op(f(x[k]), f(y[k])));
        val[a[1]] = r;
        vtype[a[1]] = a[0];
    };
    for (size_t i = body_; i < w_.size();) {
        uint32_t n = w_[i] >> 16, op = w_[i] & 0xffff;
        const uint32_t *a = &w_[i + 1];
        i += n;
        switch (op) {
        case 59: { // function-local variable
            Var v{7, types_[a[0]].elem, {}};
            v.mem.assign(size(v.type), 0);
            if (n > 4) {
                size_t pos = 0;
                store(v, 0, v.type, 16, val[a[3]], pos);
            }
            locals[a[1]] = v;
            ptr[a[1]] = {a[1], 0, v.type, 16};
            break;
        }
        case 61: { // OpLoad
            Ptr p = ptr[a[2]];
            std::vector<uint32_t> r;
            load(var_of(p.var), p.off, a[0], p.matstride, r);
            val[a[1]] = r;
            vtype[a[1]] = a[0];
            break;
        }
        case 62: { // OpStore
            Ptr p = ptr[a[0]];
            size_t pos = 0;
            store(var_of(p.var), p.off, p.type, p.matstride, val[a[1]], pos);
            break;
        }
        case 65: { // OpAccessChain
            Ptr p = ptr[a[2]];
            for (uint32_t k = 3; k < n - 1; k++) {
                uint32_t idx = val[a[k]][0];
                Type &ty = types_[p.type];
                if (ty.k == Type::Struct) {
                    uint32_t mt = ty.members[idx];
                    if (types_[mt].k == Type::Mat) p.matstride = mat_stride(p.type, idx, mt);
                    p.off += member_off(p.type, idx);
                    p.type = mt;
                } else if (ty.k == Type::Arr) {
                    p.off += idx * stride(p.type);
                    p.type = ty.elem;
                } else if (ty.k == Type::Mat) {
                    p.off += idx * p.matstride;
                    p.type = ty.elem;
                } else if (ty.k == Type::Vec) {
                    p.off += 4 * idx;
                    p.type = ty.elem;
                } else {
                    err = "access chain into a scalar";
                    return false;
                }
            }
            ptr[a[1]] = p;
            break;
        }
        case 79: { // OpVectorShuffle
            std::vector<uint32_t> cat = val[a[2]];
            cat.insert(cat.end(), val[a[3]].begin(), val[a[3]].end());
            std::vector<uint32_t> r;
            for (uint32_t k = 4; k < n - 1; k++) r.push_back(cat[a[k]]);
            val[a[1]] = r;
            break;
        }
        case 80: { // OpCompositeConstruct
            std::vector<uint32_t> r;
            for (uint32_t k = 2; k < n - 1; k++) r.insert(r.end(), val[a[k]].begin(), val[a[k]].end());
            val[a[1]] = r;
            vtype[a[1]] = a[0];
            break;
        }
        case 81: { // OpCompositeExtract
            uint32_t t = vtype[a[2]], off = 0;
            for (uint32_t k = 3; k < n - 1; k++) {
                Type &ty = types_[t];
                if (ty.k == Type::Struct) {
                    for (uint32_t m = 0; m < a[k]; m++) off += words(ty.members[m]);
                    t = ty.members[a[k]];
                } else {
                    off += a[k] * words(ty.elem);
                    t = ty.elem;
                }
            }
            auto &src = val[a[2]];
            val[a[1]] = std::vector<uint32_t>(src.begin() + off, src.begin() + off + words(t));
            vtype[a[1]] = a[0];
            break;
        }
        case 124: val[a[1]] = val[a[2]]; vtype[a[1]] = a[0]; break; // OpBitcast
        case 127: { // OpFNegate
            std::vector<uint32_t> r;
            for (uint32_t x : val[a[2]]) r.push_back(u(-f(x)));
            val[a[1]] = r;
            break;
        }
        case 129: fbin(a, [](float x, float y) { return x + y; }); break;
        case 131: fbin(a, [](float x, float y) { return x - y; }); break;
        case 133: fbin(a, [](float x, float y) { return x * y; }); break;
        case 136: fbin(a, [](float x, float y) { return x / y; }); break;
        case 142: { // OpVectorTimesScalar
            float s = f(val[a[3]][0]);
            std::vector<uint32_t> r;
            for (uint32_t x : val[a[2]]) r.push_back(u(f(x) * s));
            val[a[1]] = r;
            break;
        }
        case 144: { // OpVectorTimesMatrix: r[j] = dot(v, column j)
            auto &v = val[a[2]], &m = val[a[3]];
            uint32_t rows = uint32_t(v.size()), cols = uint32_t(m.size() / v.size());
            std::vector<uint32_t> r(cols);
            for (uint32_t j = 0; j < cols; j++) {
                float s = 0;
                for (uint32_t k = 0; k < rows; k++) s += f(v[k]) * f(m[j * rows + k]);
                r[j] = u(s);
            }
            val[a[1]] = r;
            break;
        }
        case 12: { // OpExtInst GLSL.std.450
            uint32_t inst = a[3];
            auto &x = val[a[4]];
            std::vector<uint32_t> r(x.size());
            for (size_t k = 0; k < x.size(); k++) {
                float X = f(x[k]);
                if (inst == 4) r[k] = u(std::fabs(X));
                else if (inst == 43) r[k] = u(std::fmin(std::fmax(X, f(val[a[5]][k])), f(val[a[6]][k])));
                else if (inst == 50) r[k] = u(std::fma(X, f(val[a[5]][k]), f(val[a[6]][k])));
                else { err = "GLSL.std.450 instruction " + std::to_string(inst); return false; }
            }
            val[a[1]] = r;
            break;
        }
        case 253: // OpReturn
            goto done;
        case 248: break;
        default:
            err = "evaluator does not know SPIR-V opcode " + std::to_string(op);
            return false;
        }
    }
done:
    for (auto &[id, v] : vars_) {
        if (v.sc != 3) continue;
        auto &d = dec_[id];
        int loc = d.count(30) ? int(d[30]) : -1;
        std::vector<Leaf> ls;
        leaves(v.type, 0, loc, d.count(11) ? int(d[11]) : -1, ls);
        for (auto &l : ls) {
            uint32_t nn = types_[l.type].k == Type::Vec ? types_[l.type].n : 1;
            std::vector<float> c(4, 0.0f);
            for (uint32_t k = 0; k < nn && k < 4; k++) {
                uint32_t x;
                std::memcpy(&x, &v.mem[l.off + 4 * k], 4);
                c[k] = f(x);
            }
            if (l.builtin == 0) out.position = c;
            else if (l.loc >= 0) out.loc[unsigned(l.loc)] = c;
        }
    }
    return true;
}

} // namespace spveval
