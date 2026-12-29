#pragma once

#include "ebi/core.hpp"

namespace ebi {
// Names introduced by one set of anonymous function parameters. Map
// keys and binary sizes are expressions, even inside binding patterns.
inline std::set<std::string> parameterNames(const Nodes& patterns) {
    std::set<std::string> names;
    auto collect = [&](this auto&& self, const Node& pattern) -> void {
        switch (pattern->op) {
        case Op::Var:
            if (pattern->text != "_")
                names.insert(pattern->text);
            break;
        case Op::Map:
            for (const auto& field : pattern->args)
                self(field->args.at(1));
            break;
        case Op::Segment:
            self(pattern->args.front());
            break;
        case Op::Tuple:
        case Op::Match:
        case Op::Cons:
        case Op::Binary:
            for (const auto& part : pattern->args)
                self(part);
            break;
        default:
            break;
        }
    };
    for (const auto& pattern : patterns)
        collect(pattern);
    return names;
}
} // namespace ebi
