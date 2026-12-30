#pragma once

#include "ebi/types.hpp"

#include <functional>
#include <tuple>
#include <utility>

namespace ebi {
using Key = std::pair<std::string, int>;
inline std::string label(const Key& key) {
    return key.first + "/" + std::to_string(key.second);
}

enum class Op {
    Var, Int, Float, Atom, String, Nil, Cons, Tuple, Map, Field, Binary,
    Segment, Unary, BinaryOp, Match, Call, Apply, Ref, Lambda, Case, If,
    Receive, Try, Catch, Block, Comprehension, Generate
};
// Match, Bind and Field are unresolved source statements. A checked
// template retains the decision to match locally across specialization.
enum class MaybeStep { None, Match, Bind, Field, Local, Shadow };
struct Expr;
struct Function;
struct Signature;
struct CallbackContract;
struct FunctionContract;
struct EffectSummary;
struct RecordFieldAccess;
using Node = std::shared_ptr<Expr>;
using Nodes = std::vector<Node>;
struct Clause {
    Loc loc;
    Nodes patterns;
    std::vector<Nodes> guards; // disjunction of conjunctions
    Nodes body;
};
using Clauses = std::vector<Clause>;

// A header signature is useful for ordinary compatibility diagnostics. It is
// never a proof of the term's shape. Aliases keep this evaluation and path,
// but each independent call (including a wrapper call) gets a new valueId.
struct ValueOrigin;
using Origin = std::shared_ptr<const ValueOrigin>;
struct ValueOrigin {
    unsigned valueId{};
    Loc source;
    Ty hint;
    std::vector<std::string> path;
    std::map<std::string, Origin> fields;
    bool open{true};
    auto key() const { return std::pair{valueId,path}; }
};

// Each returning branch contributes one binding to the merged name.
struct BindingMerge {
    unsigned binding;
    std::map<size_t, unsigned> inputs;
    // The checked scope name connects a published binding to its cleanup.
    std::string name;
};
struct Expr {
    Op op;
    Loc loc;
    std::string text;
    Nodes args;
    std::string module;
    Clauses clauses;
    // Filled by resolution and bidirectional checking.
    Ty type;
    unsigned binding{};
    Function* target{};
    bool erased{};
    std::optional<Loc> stack, gc;
    // Preserve the placement spelling for target diagnostics only.
    bool explicitAllocation{};
    // Computed constants (e.g. a layout query) also use Op::Int. Only a
    // literal written in source can take a type from a comparison.
    bool numericLiteral{};
    // An opt-in on this use of a Boolean expression, never a second operation.
    bool unpredictable{};
    // Keep the expected domain when a record field or generated callback
    // moves out of the expression that originally supplied the context.
    Ty sourceConstraint, layoutQuery;
    bool arenaIntrinsic{};
    unsigned valueId{};
    Origin origin;
    bool moduleVariable{};
    std::shared_ptr<const Signature> abstractCall;
    // A discarded proof can still contain runtime argument evaluations.
    bool preserveEvaluation{};
    std::vector<BindingMerge> merges;
    // The previous lexical holder of a checked version statement.
    std::string versionOf;
    // Source projection or single-field update, kept across template copies.
    std::shared_ptr<const RecordFieldAccess> recordField;
    MaybeStep maybeStep{};
    bool finalStep{}, continuation{};
};
inline Node node(Op op, const Loc& loc, std::string text = {}, Nodes args = {}) {
    return std::make_shared<Expr>(op, loc, std::move(text), std::move(args));
}
void walk(const Node& expr, const std::function<void(const Node&)>& visit);
void walk(const Clauses& clauses, const std::function<void(const Node&)>& visit);
Nodes retainedStatements(const Nodes& body);

struct Signature {
    Loc loc;
    Types inputs;
    Ty output;
    Subst constraints;
    std::string module;
    std::map<std::string,Loc> constructors;
    std::map<std::string,std::string> interfaces;
};
enum class Mode { Runtime, Total, Proof };
enum class InstanceSource { Required, Explicit, Automatic };
struct SpecializationRequest {
    Key key;
    Loc loc;
    struct Binding {
        std::string name;
        Loc loc;
        Ty type;
    };
    std::vector<Binding> bindings;
};
struct Specialization {
    Subst arguments;
    std::vector<Loc> requests;
    std::map<std::string,unsigned> fallbacks;
    unsigned reused{};
};
struct DerivedFunction {
    std::string operation, alias;
    Loc declaration;
};
struct Function {
    Key key;
    std::string module;
    Loc loc;
    Clauses clauses;
    std::optional<Signature> sig;
    Mode mode{Mode::Runtime};
    bool exported{}, external{}, inferred{};
    int measure{-1};
    std::set<Function*> calls;
    std::optional<Signature> sourceSig;
    bool checkedExport{};
    std::map<std::string, std::vector<Loc>> explicitRequirements, requirements;
    // Additional capabilities inferred at refutable generic patterns.
    std::map<std::string, std::pair<Loc, std::string>> failureRequirements;
    std::shared_ptr<const CallbackContract> callbacks;
    std::shared_ptr<const FunctionContract> contract;
    std::shared_ptr<const EffectSummary> effects;
    const Function* instanceOf{};
    std::string instanceKey;
    Subst constructorBindings;
    Specialization specialization;
    // Requirements on each type parameter after checked calls have been
    // followed through forwarding definitions and recursive groups.
    std::map<std::pair<std::string, std::string>, Loc> usage;
    std::optional<DerivedFunction> derived;
    // Payloads whose storage depends on template arguments. Retain these
    // even when expanding an alias removes a constrained parameter.
    Types cellConstraints;
    std::string name() const { return module + ":" + label(key); }
    bool pure() const { return mode != Mode::Runtime; }
    bool erased() const;
    Key runtimeKey() const;
};
struct Constructor {
    Loc loc;
    std::string tag;
    Types fields;
    Types result;
    bool tuple{};
};
struct Alias {
    Loc loc;
    Key key;
    std::string module;
    Types params;
    Ty body;
    bool inductive{}, exported{};
    std::vector<bool> indices;
    std::vector<Constructor> constructors;
};
struct TypeBinding {
    Loc use;
    std::string spelling;
    std::string module;
    Key key;
    std::optional<Loc> declaration;
};
struct RecordField {
    Loc loc;
    std::string name;
    Ty type;
    Node defaultValue;
};
struct RecordDecl {
    Loc loc;
    std::string name;
    std::vector<RecordField> fields;
};
// A negative arity denotes a record, distinct from a same-named alias.
struct LayoutSpec {
    Loc loc;
    Key key;
    std::string mode;
    unsigned alignment{};
    std::vector<std::string> fieldNames;
    std::string module;
    // Record refinements constrain the values read from a field. They do
    // not change the storage format fixed by the field declaration.
    Types fieldStorage;
    // A named inductive retains its logical parameters in Type::args.
    // Instantiate its alternatives only when a concrete layout is needed.
    std::vector<std::string> parameters;
    Types constructors;
};
struct LayoutSubject {
    Loc loc;
    Ty subject;
};
struct LayoutQuery {
    Ty syntax, subject;
    mpz_class result;
    bool inType{};
};
struct Behaviour {
    Loc loc;
    std::string name;
    std::optional<Key> constructor;
    bool derived{};
};
struct Module {
    std::string name, path;
    Loc loc;
    std::map<Key, Function> functions;
    std::map<Key, Alias> aliases;
    std::map<Key, std::string> imports;
    std::vector<std::pair<Loc, std::string>> includes;
    bool header{};
    std::set<std::string> extensions;
    // Alias expansion can visit one source application more than once.
    std::map<std::tuple<std::string,int,int>,TypeBinding> typeBindings;
    std::map<std::string,RecordDecl> records;
    std::map<Key,std::shared_ptr<const LayoutSpec>> layouts;
    std::map<std::tuple<std::string,int,int>,LayoutSubject> layoutSubjects;
    std::map<std::tuple<std::string,int,int>,LayoutQuery> layoutQueries;
    std::map<std::string,Loc> kinds;
    std::map<Key,Signature> callbacks;
    std::vector<Behaviour> behaviours;
    // Explicit proof requests. These never supply an implementation.
    std::map<std::pair<std::string, Key>, Loc> laws;
    std::vector<SpecializationRequest> specializations;
};
Module parse(const std::string& path, std::string_view source, bool header = false);

struct Relation {
    std::string op;
    Ty lhs, rhs;
    // A finite union is one relation. Its rhs is the intact K::Union,
    // including each bound, declaration location and subtraction node.
    // Scope, substitution and quantification traverse that same tree.
    std::string disjunction(const std::string& subject,
                            const std::function<std::string(const Ty&)>& bound) const;
    bool operator==(const Relation&) const = default;
};
bool finUnion(const Ty& domain);
Relation finMembership(Ty subject,const Ty& domain);
void validateDependentUnion(const Ty& t,bool direct,bool pure,const std::string& context);
struct EvidenceSite {
    Loc loc;
    unsigned valueId{}, bindingId{};
    std::vector<std::string> path;
    bool operator==(const EvidenceSite&) const = default;
};
EvidenceSite evidenceSite(const Node& subject,const Node& condition={});
struct Fact : Relation {
    std::vector<EvidenceSite> sources;
    bool operator==(const Fact&) const = default;
};
using ObligationId = unsigned;
enum class GoalKind { Index, NatSub, Proposition, Coverage, Reflexivity };
struct Obligation {
    Loc loc;
    std::string context;
    std::vector<Fact> assumptions;
    Relation goal;
    GoalKind kind{GoalKind::Index};
    // A linked goal is checked by the actual dependent definition,
    // in its local pattern context. Other goals get individual theorems.
    const Function* definition{};
    std::vector<ObligationId> dependencies;
    Subst binders;
    Ty subtraction;
    ObligationId id{};
    EvidenceSite use;
    std::vector<std::string> parameters() const;
    std::string describe() const;
};
struct InterfaceState;
struct Program {
    std::shared_ptr<InterfaceState> packages;
    std::map<std::string, Module> modules;
    std::vector<fs::path> search;
    // Actual files opened, including implicit headers and checked packages.
    std::set<fs::path> loadedFiles;
    std::string entry;
    std::vector<Function*> order;
    std::vector<Obligation> obligations;
    ObligationId record(Obligation obligation);
    void recordProofUse(const Function& f,const Node& arg,const std::vector<Fact>& facts,Subst binders);
    void registerSignature(const Function& f,const std::vector<Types>& discarded);
    void registerAlias(const Alias& a,const Ty& type);
    void registerDeclaration(const std::string& context,const Ty& type);
    bool recordCoverage(const Function& f,const Loc& loc,const Types& inputs,
                        const Ty& remaining,const std::vector<Fact>& facts);
    bool normalizationCache{true};
    bool partialSpecialization{true};
    size_t normalizationHits{}, normalizationMisses{};
    bool hasDependentSignature{};
    unsigned nextValueId{};
    unsigned wordBits{64};
    std::string layoutAbiName{"linux-x86_64"};
    void load(const std::vector<fs::path>& files);
    void resolve();
    Function* lookup(const std::string& module, const Key& key);
    Alias* alias(const Ty& t);
    Ty resolveType(const std::string& module, const Ty& t);
    Ty reduce(const Ty& t);
    std::string dump() const;
};
}
