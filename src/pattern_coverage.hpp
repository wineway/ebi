#pragma once

#include "ebi/checker.hpp"

namespace ebi::coverage {
bool trackable(const Ty& type);
std::set<std::string> captures(const Clauses& clauses, const Env& outer, const Node& subject,
                               bool anonymous);
Ty projectInputs(const Ty& remaining, const Ty& domain);
bool singleton(const Ty& type);
// Empty if the residual failure value can cross an exception boundary.
std::string failureCode(const Ty& input, const Ty& residual);

using Regions = std::vector<Env>;
// Each returned region is proved to match. Other paths may still be
// unresolved, for example a partial operation on the right of orelse.
struct Alternatives {
    Regions matches;
    bool complete{true};
};
using Refine = std::function<bool(const Node&, Env&, bool)>;
Alternatives alternatives(const Nodes& tests, const Env& start, const Refine& refine);
std::optional<Regions> equalities(const Nodes& patterns, const Env& outer, const Env& matched,
                                  const std::set<std::string>& captures);
bool subsumes(const Nodes& earlier, const Nodes& later, const Env& outer);
} // namespace ebi::coverage
