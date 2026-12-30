#pragma once

#include "ebi/core.hpp"
#include "ebi/generic_resources.hpp"

namespace ebi {
struct Binding {
    Ty type;
    unsigned id;
    Ty value, length;
    bool erased{};
    Origin origin;
    // value and length retain the actual source terms used in proofs.
    // These optional reductions are only for type inference.
    Ty inferredValue, inferredLength;
    // The immutable aggregate that supplied this binding, when it is known.
    Node aggregate;
    bool operator==(const Binding&) const = default;
};
struct Env {
    std::map<std::string, Binding> bindings;
    // Source lookup uses only bindings. A checked operand inside a saved
    // expression may still refer to an older version of the same spelling.
    std::map<unsigned, Binding> priorVersions;
    const Binding* operand(const Node& x) const {
        if (auto it=bindings.find(x->text); it!=bindings.end() &&
            (!x->binding || it->second.id==x->binding)) return &it->second;
        auto old=priorVersions.find(x->binding);
        return old==priorVersions.end() ? nullptr : &old->second;
    }
    Subst indices;
    std::vector<Fact> facts;
    bool reachable{true};
    std::map<std::pair<unsigned,std::vector<std::string>>,Ty> refinements;
    bool operator==(const Env&) const = default;
};
// Project a tuple field or list cell consistently during pattern checks.
Ty patternField(const Ty& input, size_t index);
Ty tupleSizeType(const Ty& input);
bool openPatternType(const Ty& type);
// Applies to both bound patterns and statically discarded continuations.
void checkPatternUse(const Node& pattern);

class Checker {
    Program& program;
    Function* current{};
    GenericUsage genericUsage;
    unsigned fresh{}, captureLimit{};
    std::set<unsigned> privateBindings;
    std::map<Node,unsigned> versions;
    void nameVersions();
    static bool scopedMatch(const Node& x) {
        return x && x->op==Op::Case && (x->text=="maybe" || x->text=="?=");
    }
    struct StepDeclarations;
    struct MaybeContext {
        Ty head, expected;
        Loc selected;
        std::optional<Loc> arrow;
        Node tail;
        std::set<Node> checked;
        std::map<Node, std::set<std::string>> producers;
        std::map<Node, Types> declaredInputs;
    };
    MaybeContext* maybe{};
    Ty maybeBlock(const Node& e, Env& outer, const Ty& hint);
    Ty maybeStatement(const Node& e, Env& env, const Ty& hint);
    Ty monadApplication(const Ty& type, const Loc& at) const;
    void selectMonad(const Ty& application, const Loc& at);
    void maybeOperation(const Node& call, const std::string& missing = {});
    void maybeFailure(const Node& e, const std::string& missing);
    Ty maybeStepHint(const Node& input) const;
    void checkMaybeResult(const Node& e, const Ty& result);
    Ty conditionalMatch(const Node& e, Env& env, const Ty& hint);
    Subst solutions;
    int inGuard{}, inProof{};
    // Scoped to one function. Keep the complete context for the last
    // normalization of each immutable source term, never a proof result.
    struct Normalization {
        unsigned wordBits;
        Env env;
        Subst solutions;
        Ty original, result;
    };
    std::map<Ty,Normalization> normalizations;
    // Keep the caller's original instantiated index separate from the
    // reduced type needed for ordinary inference, even with caching off.
    std::map<Node,Ty> originalResults;
    // Terms common to returning arms, or the identity of the selected
    // value when branches return different evaluations.
    struct JoinedTerms { Ty value, length; };
    std::map<Node,JoinedTerms> joinedTerms;
    Ty originalResult(const Node& expr,const Ty& inferred) const;

    // A checked function may pass an unverified value through an ordinary
    // signature. Keep its actual domain separate from its declaration.
    struct ExternalResult { Loc source; Ty domain; };
    std::map<const Function*,ExternalResult> externalResults;
    std::map<const Function*,Origin> forwardedResults;
    void recordForwarding(const Function& f);
    Origin forward(const Node& call,const std::vector<Origin>& args,Ty result = {});
    void seedExternalResults();
    void recordResult(const Function& f,const Ty& output);
    Ty callResult(const Node& e,Ty result,const Subst& subst);
    Ty recordOrigin(const Node& e,Ty type,const Env& env);
    Ty mapMember(const Ty& input,const Ty& matched,const Node& key,const Node& source,
                 const Env& env) const;
    Ty mapResult(const Node& expr,const Env& env,bool hints=false) const;
    Node aggregateSource(const Node& expr,const Env& env) const;
    Node commonField(const Node& tuple,size_t index,const Env& env) const;
    Node tupleProjection(const Node& expr,const Env& env) const;
    void rememberAggregate(const Node& pattern,const Node& source,Env& env);
    void rememberValue(Binding& binding,const Node& source,Env& env);
    Node tupleField(const Node& expr,size_t index,const Ty& field,const Env& env);
    struct AggregateArm { Node source; std::shared_ptr<const Env> scope; };
    std::map<Node,std::vector<AggregateArm>> aggregateArms;
    std::map<unsigned,std::vector<AggregateArm>> aggregateJoins;
    std::map<Node,Ty> checkedAggregates;
    void rememberAggregates(const Node& control,const Ty& expected,const std::vector<size_t>& returning,
                        const Env& outer,std::vector<Env>& exits);
    bool requireAggregateArms(const Node& expr,const Ty& expected,const Env& env);
    void requirePair(const Node& expr,const Ty& actual,const Ty& expected,Env& env);
    Origin project(const Origin& origin,const std::string& field);
    Ty refined(Ty type,const Origin& origin,const Env& env);
    void refineAliases(Env& env,const Origin& origin,const Ty& type);
    [[noreturn]] void missingEvidence(const Node& e,const Ty& needed);
    static std::string mapKey(const Ty& key);
    static Ty symbol(const Origin& origin,const std::string& role);

    Ty meta();
    Ty zonk(const Ty& t);
    Ty instantiate(const Ty& t, const Env& env, Ty* original=nullptr);
    Ty generalize(const Ty& t, Subst& vars);
    Ty domain(const Clauses& cs, size_t i);
    Ty valueOf(const Node& expr, const Env& env, bool original=true);
    Ty sizeOf(const Node& expr, const Env& env, bool original=true);
    Ty adtSpace(const Ty& t, const Node& pattern = {});
    // A scalar inside a Rocq container can have a weaker carrier than the
    // source field. Its refinement needs a theorem of its own.
    enum class IndexCheck { InContext, Standalone };
    bool requireContainer(const Node& expr, const Ty& actual, const Ty& expected, Env& env,
                          IndexCheck indexCheck);
    void obligation(const Node& e, const Env& env, const std::string& op, Ty lhs, Ty rhs,
                    IndexCheck check = IndexCheck::InContext);
    void indices(const Ty& formal, const Ty& actual, const Node& expr,
                 Subst& args, Env& env, bool calling, IndexCheck check = IndexCheck::InContext);
    void require(const Node& e, const Ty& actual, const Ty& expected, Env& env,
                 bool allowHint = false, IndexCheck check = IndexCheck::InContext);
    void unify(const Ty& formal, const Ty& actual, const Node& expr, Subst& subst, Env& env,
               Subst* callbackInputs = nullptr);
    std::vector<const Function*> instanceStack;
    std::map<Function*, Types> payloadParameters;
    Ty genericCall(const Node& e, Env& env, const Ty& hint);
    Ty moduleCall(const Node& e, Env& env, const Ty& hint);
    Ty tupleCall(const Node& e, Env& env, const Ty& hint);
    Ty tupleBuiltin(const Node& e, Env& env, const Ty& hint);
    void bindInstance(const Node& e, const Signature& sig, const Subst& types, const Subst& heads,
                      InstanceSource source = InstanceSource::Required);
    void explicitInstances(Function& function);
    void automaticInstance(const Node& call, const Signature& signature, const Subst& types,
                           const Env& env);
    Ty apply(const Node& e, const Signature& sig, const Nodes& args, Env& env, Ty hint,
             const Subst* heads = nullptr);
    Ty builtin(const Node& e, Env& env, Ty hint);
    Ty heapBuiltin(const Node& e, Env& env, const Ty& hint);
    Ty arrayBuiltin(const Node& e, Env& env, const Ty& hint);
    void checkComparison(const Node& e, const Ty& lhs, const Ty& rhs, const Env& env);
    Ty operation(const Node& e, Env& env, const Ty& hint);
    void checkSourceConstraints(const Node& e, Env& env);
    Ty infer(const Node& e, Env& env, Ty hint = {});
    Ty inferNode(const Node& e, Env& env, Ty hint);
    Ty sequence(const Nodes& body, Env& env, Ty expected = {});
    Ty lambda(const Node& e, Env& env, Ty hint);
    Ty construct(const Node& e, Env& env, const Ty& hint);
    Ty binary(const Node& e, Env& env, bool pattern);
    void bind(const Node& pat, Ty type, Env& env, bool& linear, bool erased = false,
              Origin origin = {}, bool scoped = false, const Node& source = {});
    Ty shape(const Node& pat, const Env& env, bool refined);
    bool narrow(const Node& test, Env& env, bool truth);
    Env merge(const std::vector<Env>& branches, const Env& fallback);
    Ty clauses(const Clauses& cs, const Types& inputs, Env& outer, Ty expected,
               bool exhaustive, bool publish = false, bool conditional = false,
               Origin origin = {}, const Node& control = {});
    void check(Function& function);
public:
    explicit Checker(Program& input) : program(input) {}
    void run();
};
} // namespace ebi
