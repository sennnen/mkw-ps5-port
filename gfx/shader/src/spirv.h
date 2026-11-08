// Minimal SPIR-V module builder. Opcode and enum values from the SPIR-V 1.6 specification
// (Khronos, "SPIR-V Specification", sections 3.x); only what the translator uses.
#pragma once

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace nvsh::spv {

enum Op : uint16_t {
    OpName = 5, OpMemberName = 6, OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14,
    OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17, OpTypeVoid = 19,
    OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeArray = 28,
    OpTypeStruct = 30, OpTypePointer = 32, OpTypeFunction = 33, OpConstant = 43,
    OpFunction = 54, OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61, OpStore = 62,
    OpAccessChain = 65, OpDecorate = 71, OpMemberDecorate = 72, OpBitcast = 124,
    OpFNegate = 127, OpFAdd = 129, OpFMul = 133, OpFDiv = 136, OpLabel = 248, OpReturn = 253,
};
enum StorageClass : uint32_t { Input = 1, Uniform = 2, Output = 3, Function = 7 };
enum Decoration : uint32_t {
    Block = 2, ArrayStride = 6, BuiltIn = 11, NoPerspective = 13, Flat = 14, Location = 30,
    Binding = 33, DescriptorSet = 34, Offset = 35,
};
enum BuiltInKind : uint32_t { Position = 0, FragCoord = 15 };
enum ExecModel : uint32_t { Vertex = 0, Fragment = 4 };
enum GlslStd450 : uint32_t { FAbs = 4, FClamp = 43, Fma = 50 };

class Builder {
public:
    uint32_t id() { return next_++; }

    static void emit(std::vector<uint32_t> &s, uint16_t op, const std::vector<uint32_t> &args) {
        s.push_back(uint32_t(args.size() + 1) << 16 | op);
        s.insert(s.end(), args.begin(), args.end());
    }
    static std::vector<uint32_t> str(const std::string &t) {
        std::vector<uint32_t> w((t.size() + 4) / 4, 0);
        std::memcpy(w.data(), t.data(), t.size());
        return w;
    }
    static std::vector<uint32_t> cat(std::vector<uint32_t> a, const std::vector<uint32_t> &b) {
        a.insert(a.end(), b.begin(), b.end());
        return a;
    }

    // Sections, in module order.
    std::vector<uint32_t> caps, imports, entry, exec, debug, annot, types, vars, body;

    uint32_t type(const std::vector<uint32_t> &key_and_args, uint16_t op) {
        std::vector<uint32_t> key = key_and_args;
        key.insert(key.begin(), op);
        auto it = types_.find(key);
        if (it != types_.end()) return it->second;
        uint32_t r = id();
        std::vector<uint32_t> a = {r};
        a.insert(a.end(), key_and_args.begin(), key_and_args.end());
        emit(types, op, a);
        types_[key] = r;
        return r;
    }
    uint32_t t_void() { return type({}, OpTypeVoid); }
    uint32_t t_float() { return type({32}, OpTypeFloat); }
    uint32_t t_uint() { return type({32, 0}, OpTypeInt); }
    uint32_t t_int() { return type({32, 1}, OpTypeInt); }
    uint32_t t_vec(uint32_t e, uint32_t n) { return type({e, n}, OpTypeVector); }
    uint32_t t_ptr(uint32_t sc, uint32_t t) { return type({sc, t}, OpTypePointer); }
    uint32_t t_fn(uint32_t ret) { return type({ret}, OpTypeFunction); }

    uint32_t constant(uint32_t t, uint32_t bits) {
        auto key = std::make_pair(t, bits);
        auto it = consts_.find(key);
        if (it != consts_.end()) return it->second;
        uint32_t r = id();
        emit(types, OpConstant, {t, r, bits});
        consts_[key] = r;
        return r;
    }
    uint32_t c_uint(uint32_t v) { return constant(t_uint(), v); }
    uint32_t c_int(int32_t v) { return constant(t_int(), uint32_t(v)); }
    uint32_t c_float_bits(uint32_t bits) { return constant(t_float(), bits); }
    uint32_t c_float(float f) {
        uint32_t b;
        std::memcpy(&b, &f, 4);
        return c_float_bits(b);
    }

    void name(uint32_t target, const std::string &n) {
        emit(debug, OpName, cat({target}, str(n)));
    }
    void decorate(uint32_t target, uint32_t dec, std::vector<uint32_t> extra = {}) {
        emit(annot, OpDecorate, cat({target, dec}, extra));
    }
    void member_decorate(uint32_t t, uint32_t m, uint32_t dec, std::vector<uint32_t> extra = {}) {
        emit(annot, OpMemberDecorate, cat({t, m, dec}, extra));
    }

    uint32_t op(uint16_t opc, uint32_t result_type, std::vector<uint32_t> args) {
        uint32_t r = id();
        emit(body, opc, cat({result_type, r}, args));
        return r;
    }
    void op_void(uint16_t opc, std::vector<uint32_t> args) { emit(body, opc, args); }

    std::vector<uint32_t> finish(uint32_t version) const {
        std::vector<uint32_t> m = {0x07230203, version, 0, next_, 0};
        for (auto *s : {&caps, &imports, &entry, &exec, &debug, &annot, &types, &vars, &body})
            m.insert(m.end(), s->begin(), s->end());
        return m;
    }

private:
    uint32_t next_ = 1;
    std::map<std::vector<uint32_t>, uint32_t> types_;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> consts_;
};

} // namespace nvsh::spv
