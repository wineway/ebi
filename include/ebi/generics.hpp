#pragma once

#include "ebi/core.hpp"

namespace ebi {
struct Env;
// Interface declarations are resolved before any implementation is checked.
// Dispatch only considers named constructor applications from typed contexts.
Ty applyConstructor(Program& program, const Ty& head, const Ty& element);
bool owningApplicative(const Program& program);
bool monadInterface(std::string_view name);
bool registeredMonad(const Program& program, const Ty& application);
void prepareBehaviours(Program& program);
void collectKinds(Program& program, Module& module, Signature& sig);
std::set<std::string> moduleCandidates(const Function& f, const std::string& receiver);
void resolveOperation(Program& program, Function& f, const Node& e);
// Declared result with any receiver fixed by the call arguments. This
// does not instantiate a generic function or check/evaluate its body.
// With a program, also expand the selected constructors inside aggregates.
// A declaration pass may track an unresolved result using an opaque variable.
Ty declaredCallType(const Node& call, const Env& env, const Types& arguments = {},
                    Program* program = nullptr, const Subst& pending = {});
void requireMonadFail(Program& program, const Ty& head, const Loc& loc, const std::string& missing);
void validateBehaviours(Program& program);
void checkSelectedHeads(const Node& call, const Subst& heads, const Types& arguments);
void sortInstances(Program& program);
std::string dumpGenerics(const Function& f);
} // namespace ebi
