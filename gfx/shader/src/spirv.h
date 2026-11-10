// Minimal SPIR-V module builder. Opcode and enum values from the SPIR-V 1.6 specification
// (Khronos, "SPIR-V Specification", section 3) and the GLSL.std.450 extended instruction set;
// only what the translator uses.
#pragma once

#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace nvsh::spv {

enum Op : uint16_t {
    OpName = 5, OpMemberName = 6, OpExtension = 10, OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14,
    OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17, OpTypeVoid = 19,
    OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeImage = 25,
    OpTypeSampler = 26, OpTypeSampledImage = 27, OpTypeArray = 28, OpTypeRuntimeArray = 29, OpTypeStruct = 30,
    OpTypePointer = 32, OpTypeFunction = 33, OpConstantTrue = 41, OpConstantFalse = 42,
    OpConstant = 43, OpSpecConstant = 50, OpSpecConstantComposite = 51, OpFunction = 54, OpFunctionEnd = 56, OpFunctionCall = 57, OpVariable = 59, OpLoad = 61,
    OpStore = 62, OpAccessChain = 65, OpDecorate = 71, OpMemberDecorate = 72,
    OpVectorExtractDynamic = 77, OpCompositeConstruct = 80, OpCompositeExtract = 81,
    OpSampledImage = 86, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88,
    OpImageSampleDrefImplicitLod = 89, OpImageSampleDrefExplicitLod = 90, OpImageFetch = 95,
    OpImageGather = 96, OpImageDrefGather = 97, OpImageRead = 98, OpImageWrite = 99, OpImage = 100, OpImageQuerySizeLod = 103, OpImageQueryLod = 105,
    OpImageQueryLevels = 106,
    OpConvertFToU = 109, OpConvertFToS = 110, OpConvertSToF = 111, OpConvertUToF = 112,
    OpUConvert = 113, OpSConvert = 114, OpBitcast = 124, OpSNegate = 126, OpFNegate = 127,
    OpIAdd = 128, OpFAdd = 129, OpISub = 130, OpFSub = 131, OpIMul = 132, OpFMul = 133,
    OpUDiv = 134, OpFDiv = 136, OpIsNan = 156, OpLogicalEqual = 164, OpLogicalNotEqual = 165,
    OpLogicalOr = 166, OpLogicalAnd = 167, OpLogicalNot = 168, OpSelect = 169, OpIEqual = 170,
    OpINotEqual = 171, OpUGreaterThan = 172, OpSGreaterThan = 173, OpUGreaterThanEqual = 174,
    OpSGreaterThanEqual = 175, OpULessThan = 176, OpSLessThan = 177, OpULessThanEqual = 178,
    OpSLessThanEqual = 179, OpFOrdEqual = 180, OpFUnordEqual = 181, OpFOrdNotEqual = 182,
    OpFUnordNotEqual = 183, OpFOrdLessThan = 184, OpFUnordLessThan = 185,
    OpFOrdGreaterThan = 186, OpFUnordGreaterThan = 187, OpFOrdLessThanEqual = 188,
    OpFUnordLessThanEqual = 189, OpFOrdGreaterThanEqual = 190, OpFUnordGreaterThanEqual = 191,
    OpShiftRightLogical = 194, OpShiftRightArithmetic = 195, OpShiftLeftLogical = 196,
    OpBitwiseOr = 197, OpBitwiseXor = 198, OpBitwiseAnd = 199, OpNot = 200,
    OpBitFieldSExtract = 202, OpBitFieldUExtract = 203, OpBitReverse = 204, OpBitCount = 205,
    OpLoopMerge = 246, OpSelectionMerge = 247, OpLabel = 248, OpBranch = 249,
    OpBranchConditional = 250, OpSwitch = 251, OpKill = 252, OpReturn = 253, OpUnreachable = 255,
    OpControlBarrier = 224, OpMemoryBarrier = 225, OpAtomicExchange = 229, OpAtomicCompareExchange = 230,
    OpAtomicIAdd = 234, OpAtomicSMin = 236, OpAtomicUMin = 237, OpAtomicSMax = 238, OpAtomicUMax = 239,
    OpAtomicAnd = 240, OpAtomicOr = 241, OpAtomicXor = 242,
    OpGroupNonUniformAll = 334, OpGroupNonUniformAny = 335, OpGroupNonUniformAllEqual = 336,
    OpGroupNonUniformBallot = 339,
    OpGroupNonUniformShuffle = 345, OpGroupNonUniformShuffleXor = 346, OpGroupNonUniformShuffleUp = 347,
    OpGroupNonUniformShuffleDown = 348, OpGroupNonUniformIAdd = 349, OpGroupNonUniformUMax = 357,
    OpExecutionModeId = 331, OpEmitMeshTasksEXT = 5294, OpSetMeshOutputsEXT = 5295,
};
enum StorageClass : uint32_t {
    UniformConstant = 0, Input = 1, Uniform = 2, Output = 3, Workgroup = 4, Private = 6, Function = 7, StorageBuffer = 12,
    TaskPayloadWorkgroupEXT = 5402,
};
enum Decoration : uint32_t {
    SpecId = 1, Block = 2, ArrayStride = 6, BuiltIn = 11, NoPerspective = 13, Flat = 14, Location = 30,
    NonWritable = 24, Component = 31, Binding = 33, DescriptorSet = 34, Offset = 35, PerPrimitiveEXT = 5271,
};
enum BuiltInKind : uint32_t {
    Position = 0, PointSize = 1, FragCoord = 15, PointCoord = 16, FrontFacing = 17,
    FragDepth = 22, NumWorkgroups = 24, WorkgroupSize = 25, WorkgroupId = 26, LocalInvocationId = 27, LocalInvocationIndex = 29,
    SubgroupSize = 36, SubgroupLocalInvocationId = 41, VertexIndex = 42, InstanceIndex = 43,
    SubgroupEqMask = 4416, SubgroupGeMask = 4417, SubgroupGtMask = 4418, SubgroupLeMask = 4419, SubgroupLtMask = 4420,
    PrimitiveTriangleIndicesEXT = 5296,
};
enum ExecModel : uint32_t { Vertex = 0, Fragment = 4, GLCompute = 5, TaskEXT = 5364, MeshEXT = 5365 };
enum ExecMode : uint32_t {
    ModeLocalSize = 17, ModeOutputVertices = 26, ModeLocalSizeId = 38, ModeOutputPrimitivesEXT = 5270, ModeOutputTrianglesEXT = 5298,
};
enum Capability : uint32_t {
    CapShader = 1, CapInt64 = 11, CapImageQuery = 50, CapStorageImageReadWithoutFormat = 55,
    CapStorageImageWriteWithoutFormat = 56, CapGroupNonUniform = 61, CapGroupNonUniformVote = 62,
    CapGroupNonUniformArithmetic = 63, CapGroupNonUniformBallot = 64, CapGroupNonUniformShuffle = 65,
    CapMeshShadingEXT = 5283,
};
enum Scope : uint32_t { ScopeDevice = 1, ScopeWorkgroup = 2, ScopeSubgroup = 3 };
enum MemorySemantics : uint32_t {
    SemAcquireRelease = 0x8, SemUniformMemory = 0x40, SemWorkgroupMemory = 0x100, SemImageMemory = 0x800,
};
enum GlslStd450 : uint32_t {
    RoundEven = 2, Trunc = 3, FAbs = 4, SAbs = 5, Floor = 8, Ceil = 9, Sin = 13, Cos = 14,
    Exp2 = 29, Log2 = 30, Sqrt = 31, InverseSqrt = 32, UMin = 38, SMin = 39, UMax = 41,
    SMax = 42, FClamp = 43, Fma = 50, PackHalf2x16 = 58, UnpackHalf2x16 = 62, FindSMsb = 74, FindUMsb = 75, NMin = 79,
    NMax = 80,
};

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
    std::vector<uint32_t> caps, exts, imports, entry, exec, debug, annot, types, vars, body;

    void capability(uint32_t c) {
        if (caps_.insert(c).second) emit(caps, OpCapability, {c});
    }
    void extension(const std::string &name) {
        if (exts_.insert(name).second) emit(exts, OpExtension, str(name));
    }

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
    uint32_t t_bool() { return type({}, OpTypeBool); }
    uint32_t t_float() { return type({32}, OpTypeFloat); }
    uint32_t t_uint() { return type({32, 0}, OpTypeInt); }
    uint32_t t_int() { return type({32, 1}, OpTypeInt); }
    uint32_t t_uint64() { capability(CapInt64); return type({64, 0}, OpTypeInt); }
    uint32_t t_vec(uint32_t e, uint32_t n) { return type({e, n}, OpTypeVector); }
    uint32_t t_ptr(uint32_t sc, uint32_t t) { return type({sc, t}, OpTypePointer); }
    uint32_t t_fn(uint32_t ret) { return type({ret}, OpTypeFunction); }

    uint32_t constant(uint32_t t, uint32_t bits) {
        auto key = std::make_pair(t, uint64_t(bits));
        auto it = consts_.find(key);
        if (it != consts_.end()) return it->second;
        uint32_t r = id();
        emit(types, OpConstant, {t, r, bits});
        consts_[key] = r;
        return r;
    }
    uint32_t constant64(uint64_t v) {
        uint32_t t = t_uint64();
        auto key = std::make_pair(t, v);
        auto it = consts_.find(key);
        if (it != consts_.end()) return it->second;
        uint32_t r = id();
        emit(types, OpConstant, {t, r, uint32_t(v), uint32_t(v >> 32)});
        consts_[key] = r;
        return r;
    }
    uint32_t c_bool(bool v) {
        uint32_t &slot = v ? true_ : false_;
        if (!slot) {
            slot = id();
            emit(types, v ? OpConstantTrue : OpConstantFalse, {t_bool(), slot});
        }
        return slot;
    }
    uint32_t c_uint(uint32_t v) { return constant(t_uint(), v); }
    uint32_t c_int(int32_t v) { return constant(t_int(), uint32_t(v)); }
    uint32_t c_float_bits(uint32_t bits) { return constant(t_float(), bits); }
    uint32_t c_float(float f) {
        uint32_t b;
        std::memcpy(&b, &f, 4);
        return c_float_bits(b);
    }

    void name(uint32_t target, const std::string &n) { emit(debug, OpName, cat({target}, str(n))); }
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
    void label(uint32_t l) { emit(body, OpLabel, {l}); }

    std::vector<uint32_t> finish(uint32_t version) const {
        std::vector<uint32_t> m = {0x07230203, version, 0, next_, 0};
        for (auto *s : {&caps, &exts, &imports, &entry, &exec, &debug, &annot, &types, &vars, &body})
            m.insert(m.end(), s->begin(), s->end());
        return m;
    }

private:
    uint32_t next_ = 1;
    uint32_t true_ = 0, false_ = 0;
    std::set<uint32_t> caps_;
    std::set<std::string> exts_;
    std::map<std::vector<uint32_t>, uint32_t> types_;
    std::map<std::pair<uint32_t, uint64_t>, uint32_t> consts_;
};

} // namespace nvsh::spv
