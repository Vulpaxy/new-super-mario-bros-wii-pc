// Translates one PowerPC instruction into C++ source.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <set>
#include <unordered_map>

namespace recomp {

struct EmitEnv {
    uint32_t func_start = 0, func_end = 0;  // [start, end) of the function being emitted
    // Returns true if addr is a known function entry (so it can be called directly).
    std::function<bool(uint32_t)> is_function;
};

struct EmitResult {
    std::string code;          // C++ statements (may be several lines)
    bool handled = true;       // false: emitted a call to ppc::unimplemented
    std::string mnemonic;      // short name, used for the coverage report
};

EmitResult emit_instruction(uint32_t addr, uint32_t raw, const EmitEnv& env);

// Branch sites whose real target differs from what the instruction encodes (REL
// branches linked out of range): site -> target. Filled before emission.
extern std::unordered_map<uint32_t, uint32_t> g_branch_override;
// Idle loops (IdleLoop entries in the --hle file): a backward branch to or at one
// of these addresses waits for an interrupt instead of spinning.
extern std::set<uint32_t> g_idle_points;

// Direct branch target of a b/bc instruction, if any (for label placement).
bool branch_target(uint32_t addr, uint32_t raw, uint32_t& target);

}  // namespace recomp
