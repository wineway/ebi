#pragma once

#include "ebi/core.hpp"

namespace ebi {
// A requirement belongs to a parameter, even when the eventual application
// happens in a wrapper or in a closure. Evidence belongs to a particular
// actual argument. Do not turn a function type into a guarantee of purity.
enum class CallbackEffect { Runtime, Pure, Total };
std::string_view callbackEffectName(CallbackEffect effect);

struct CallbackRequirement {
    size_t parameter; // zero-based
    CallbackEffect effect;
    Loc call;
    std::string owner;
    bool onResult{};
};
struct CallbackEvidence {
    Loc argument, call;
    CallbackEffect effect;
    std::string target;
};
// Paths use positions in the checked signature. Local variable names and
// compilation-local value IDs never identify a dependency in an interface.
struct CallbackForward {
    std::string source, operation, argument;
    bool single{};
    auto operator<=>(const CallbackForward&) const = default;
};
struct CallbackContract {
    std::vector<CallbackRequirement> requirements;
    std::vector<CallbackEvidence> evidence;
    std::set<size_t> returned, captured;
    std::map<size_t, unsigned> maximumCalls; // 2 denotes two or more
    std::map<CallbackForward, unsigned> forwards;
    bool pure{};
};

struct EffectGraph;
EffectGraph checkCallbacks(Program& program);
std::string dumpCallbacks(const Function& function);
} // namespace ebi
