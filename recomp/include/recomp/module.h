// Whole-module lifting (recomp/src/module.cpp).
#pragma once
#include <cstddef>
#include <set>
#include <string>

namespace recomp {

struct ModuleConfig {
    std::string name;      // module name used in C identifiers (main, sdk, ...)
    std::string image;     // loaded memory image
    std::string funcs;     // function ranges
    std::string stubs;     // PLT stubs (optional)
    std::string out;       // output directory (outside the repository)
    size_t per_file = 1500;
    bool compact = true;
    std::set<uint64_t> trace;  // function offsets that call rt_trace_enter on entry
};

int lift_module(const ModuleConfig &cfg);

}  // namespace recomp
