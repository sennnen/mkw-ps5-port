// ARM64 -> C lifter.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>
#include <optional>
#include <set>
#include <string>

namespace recomp {

struct LiftStats {
    size_t instructions = 0;
    size_t unimplemented = 0;
};

struct FunctionSpec {
    std::string name;           // C function name
    const uint8_t *code;        // bytes of [begin, end)
    uint64_t begin;             // guest address of the first instruction
    uint64_t end;               // guest address one past the last instruction
    uint64_t image_base;        // guest address PC-relative values are expressed against (RT_PC)
    // Maps a guest address to the C name of a lifted function, if one starts there. Calls to
    // other addresses go through rt_call_indirect.
    std::function<std::optional<std::string>(uint64_t)> function_at;
    // Resolved jump tables: BR address -> possible targets (all inside [begin, end)). A BR not listed
    // here is an indirect tail jump through the runtime's function table.
    const std::map<uint64_t, std::vector<uint64_t>> *jump_tables = nullptr;
    // Emit only a short address comment per instruction (whole-module builds).
    bool compact = false;
    // Sync registers at calls, returns and tail calls by the AArch64 calling convention (D-021).
    // Off (strict): every exit stores every written register, as the snippet tests require.
    bool abi_sync = false;
    // Call rt_trace_enter(c, address) on entry (diagnostics; mkw-lift module --trace).
    bool trace = false;
};

// Emit one C function. Unsupported instructions become rt_unimplemented() calls (fail loudly
// at run time) and are counted in stats.
std::string lift_function(const FunctionSpec &spec, LiftStats &stats);

// Short mnemonic for an instruction word, or "?" if the lifter does not know it.
std::string mnemonic(uint32_t insn);

}  // namespace recomp
