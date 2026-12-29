#pragma once

#include "ebi/core.hpp"

namespace ebi {
// A usage capability is a constraint on a substitution, never a value type.
bool usageConstraint(const Ty& bound);
bool containsRestrictedValue(const Ty& type);
Ty preserveUsage(const Ty& source, const Ty& narrowed);
bool containsLocalValue(const Ty& type);
void requireUsage(const Node& at, const Ty& actual, const Ty& bound);
// Retain the original substitution separately from the data arguments of
// an instance. A null caller denotes an explicit specialization request.
class GenericUsage {
    struct Site {
        Function* caller;
        Function* target;
        Node call;
        Subst types;
    };
    std::vector<Site> sites;

public:
    void add(Function* caller, const Node& call, const Subst& types);
    void resolve(Program& program) const;
};
enum class InstanceNeed { Optional, Required, PendingStorage };
InstanceNeed instanceNeed(const Node& call, const Signature& signature, const Subst& types);
Subst instanceArguments(const Subst& types);
Node genericReference(const Function& caller, Node value);
void checkGenericUsage(Program& program);
// Keep the substitution table as data. Display labels are never parsed as
// ownership evidence. Paths use the same field keys as local result flow.
struct LocalResults {
    using Path = std::vector<std::string>;
    struct Source {
        size_t input{}; // One-based. Zero denotes independent storage.
        Path field;
        std::string storage;
        bool callback{};
        auto operator<=>(const Source&) const = default;
    };
    using Fields = std::map<Path, std::set<Source>>;
    std::map<const Function*, Fields> fields;
    std::map<const Function*, std::set<std::string>> labels;
};
LocalResults localResultSources(const Program& program);
std::vector<std::pair<std::string, std::string>> usageRequirements(const Function& f);
std::string dumpGenericUsage(const Function& function);
} // namespace ebi
