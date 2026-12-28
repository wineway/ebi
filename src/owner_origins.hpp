#pragma once

#include "ebi/contracts.hpp"

namespace ebi {
// Temporary edges collected while checking ownership. A resource identity
// is meaningful only inside its function. Crossing a call substitutes the
// actual holder at the matching parameter and field.
struct OwnerFlow {
    struct Source {
        size_t parameter{};
        Path path;
        std::string operation;
        auto operator<=>(const Source&) const = default;
    };
    struct Field {
        ResourceId identity;
        Path path;
    };
    struct Argument {
        size_t parameter;
        Field field;
    };
    struct Call {
        const Function* target{};
        std::vector<Argument> arguments;
        std::vector<Field> results;
    };

    std::shared_ptr<FunctionContract> contract;
    std::map<ResourceId, std::set<Source>> sources;
    std::vector<Call> calls;
    std::vector<Field> results;
};

using OwnerFlows = std::map<const Function*, OwnerFlow>;
// Keep owner delivery, closure environments and generic input requirements
// comparable, including equal field indices on distinct tuple alternatives.
std::string ownerPosition(const Path& path);
void inferOwnerOrigins(OwnerFlows& flows);
void checkCallbackResults(const Function& f, const LocalResults& locals);
} // namespace ebi
