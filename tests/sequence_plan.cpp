#include "sequence_plan.hpp"

#include "ebi/contracts.hpp"
#include "ebi/pipeline.hpp"

#include <algorithm>
#include <iostream>

using namespace ebi;
using namespace ebi::aot;

namespace {
constexpr std::string_view source = R"ebi(-module(chains).
-check({[selected/1], [pure]}).
-spec amplify(u8()) -> 0..65025.
amplify(Item) -> Item * Item.
-spec keep(u16()) -> boolean().
keep(Value) -> Value > 9.
-spec selected(array(4,u8())) -> u32().
selected(Data) ->
    Squared=ebi_array:map(fun amplify/1,Data),
    Chosen=ebi_array:filter(fun keep/1,Squared),
    ebi_vector:sum(Chosen).
)ebi";

constexpr std::string_view examples = R"ebi(
-spec bounded(array(4096,u8())) -> 0..266342400.
bounded(A) -> ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun amplify/1,A))).
-spec varying(array(N,u8()),ebi:val(N,0..4096)) -> 0..266342400.
varying(A,_) ->
    ebi_vector:sum(ebi_array:filter(fun(X) -> X > 9 end,ebi_array:map(fun(Y) -> Y*Y end,A))).
-spec first(ebi:val(L,1..16),array(L,u8())) -> u32().
first(_,A) -> ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun amplify/1,A))).
-spec unrelated(array(N,u8()),ebi:val(M,0..16)) -> integer().
unrelated(A,_) ->
    ebi_vector:sum(ebi_array:filter(fun(_) -> true end,ebi_array:map(fun(Y) -> Y end,A))).
-spec reused(array(R,u8()),ebi:val(R,0..16)) -> u32().
reused(A,_) ->
    M=ebi_array:map(fun amplify/1,A), V=ebi_array:filter(fun keep/1,M),
    S=ebi_vector:sum(V), S + ebi_vector:length(V).
-spec twin(array(4,u8())) -> {u32(),u32()}.
twin(A) ->
    {ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun amplify/1,A))),
     ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun amplify/1,A)))}.
-spec single(array(1,u8())) -> i16().
single(A) ->
    M=ebi_array:map(fun(X) -> X-128 end,A),
    ebi_vector:sum(ebi_array:filter(fun(Y) -> Y < 0 end,M)).
-spec empty(array(0,u8())) -> 0.
empty(A) ->
    V=ebi_array:filter(fun(_) -> false end,ebi_array:map(fun(X) -> X+1 end,A)),
    ebi_vector:sum(V).
-spec direct(array(4,u8())) -> u32().
direct(A) ->
    M=ebi_array:map(fun(X) -> X*X end,A),
    V=ebi_array:filter(fun(Y) -> Y > 9 end,M),
    ebi_vector:sum(V).
-spec adjacent(array(2,u8())) -> u32().
adjacent(A) ->
    M=ebi_array:map(fun(X) -> (X+1)*X end,A),
    V=ebi_array:filter(fun(_) -> true end,M),
    S=ebi_vector:sum(V), S.
-spec local(u8()) -> u32().
local(X) ->
    Data=ebi_array:from_tuple({X,4,5}),
    ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun amplify/1,Data))).
-spec fill(u8()) -> u32().
fill(X) ->
    ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun amplify/1,ebi_array:fill(4,X)))).
-spec remote(array(4,u8())) -> u32().
remote(Data) ->
    M=ebi_array:map(fun helpers:lift/1,Data),
    V=ebi_array:filter(fun keep/1,M),
    ebi_vector:sum(V).

-spec intervening(array(4,u8())) -> u32().
intervening(A) ->
    M=ebi_array:map(fun amplify/1,A), self() ! gap,
    V=ebi_array:filter(fun keep/1,M),
    ebi_vector:sum(V).
-spec alias(array(4,u8())) -> u32().
alias(A) ->
    M=ebi_array:map(fun amplify/1,A), N=M,
    V=ebi_array:filter(fun keep/1,N),
    ebi_vector:sum(V).
-spec multi_map(array(4,u8())) -> term().
multi_map(A) ->
    M=ebi_array:map(fun amplify/1,A), V=ebi_array:filter(fun keep/1,M),
    S=ebi_vector:sum(V), {S,ebi_array:get(M,0)}.
-spec multi_filter(array(4,u8())) -> term().
multi_filter(A) ->
    M=ebi_array:map(fun amplify/1,A), V=ebi_array:filter(fun keep/1,M),
    S=ebi_vector:sum(V), {S,ebi_vector:length(V)}.
-spec closed(array(4,u8()),byte()) -> u32().
closed(A,K) -> ebi_vector:sum(ebi_array:filter(fun(X) -> X > K end,ebi_array:map(fun amplify/1,A))).
-spec captured(array(4,u8()),u8()) -> u32().
captured(A,K) -> ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun(X) -> X+K end,A))).
-spec floats(array(3,f32())) -> f32().
floats(A) -> ebi_vector:sum(ebi_array:filter(fun(_) -> true end,ebi_array:map(fun(X) -> X end,A))).
-spec send(u8()) -> u8().
send(X) -> self() ! X, X.
-spec fail(u16()) -> boolean().
fail(_) -> error(failed).
-spec loop(u8()) -> u8().
loop(X) -> loop(X).
-spec split(u8()) -> u8().
split(0) -> 1;
split(X) -> X.
-spec guarded(u8()) -> u8().
guarded(X) when is_integer(X) -> X.
-spec side_effect(array(4,u8())) -> u32().
side_effect(A) -> ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun send/1,A))).
-spec failed(array(4,u8())) -> u32().
failed(A) -> ebi_vector:sum(ebi_array:filter(fun fail/1,ebi_array:map(fun amplify/1,A))).
-spec recursion(array(4,u8())) -> u32().
recursion(A) -> ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun loop/1,A))).
-spec split_head(array(4,u8())) -> u32().
split_head(A) -> ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun split/1,A))).
-spec guard(array(4,u8())) -> u32().
guard(A) -> ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun guarded/1,A))).
-spec may_throw(array(4,u8())) -> u32().
may_throw(A) -> ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun(X) -> X div X end,A))).

-spec max_uint(array(1,u128())) -> u128().
max_uint(A) ->
    ebi_vector:sum(ebi_array:filter(fun(_) -> true end,ebi_array:map(fun(X) -> X end,A))).
-spec max_product(array(1,u64())) -> u128().
max_product(A) ->
    ebi_vector:sum(ebi_array:filter(fun(P) -> P > 1 end,ebi_array:map(fun(X) -> X*X end,A))).
-spec sum_overflow(array(2,u128())) -> integer().
sum_overflow(A) ->
    ebi_vector:sum(ebi_array:filter(fun(_) -> true end,ebi_array:map(fun(X) -> X end,A))).
-spec sum_underflow(array(2,i128())) -> integer().
sum_underflow(A) ->
    ebi_vector:sum(ebi_array:filter(fun(_) -> true end,ebi_array:map(fun(X) -> X end,A))).
-spec temporary_overflow(array(1,u128())) -> u128().
temporary_overflow(A) ->
    ebi_vector:sum(ebi_array:filter(fun(_) -> true end,ebi_array:map(fun(X) -> (X+1)-1 end,A))).
-spec capacity(array(2147483648,u8())) -> u64().
capacity(A) -> ebi_vector:sum(ebi_array:filter(fun keep/1,ebi_array:map(fun amplify/1,A))).
)ebi";

constexpr std::string_view helpers = R"ebi(-module(helpers).
-export_ebi([lift/1]).
-spec lift(u8()) -> u16().
lift(T) -> T * T.
)ebi";

RuntimeProgram checked(bool all) {
    TempDir tmp;
    Options options;
    options.sources = {tmp.path() / "chains.ebi"};
    writeFile(options.sources.front(), std::string(source) + (all ? std::string(examples) : ""));
    if (all) {
        options.sources.push_back(tmp.path() / "helpers.ebi");
        writeFile(options.sources.back(), helpers);
    }
    Program p;
    return lower(checkProgram(p, options));
}

void require(bool ok, const std::string& reason) {
    if (!ok)
        throw Error("C08: " + reason);
}

RuntimeFunction& find(RuntimeProgram& program, std::string_view name) {
    auto& functions = program.modules.front().functions;
    auto it = std::ranges::find_if(functions, [&](auto& fn) { return fn.key.first == name; });
    require(it != functions.end(), "missing function " + std::string(name));
    return *it;
}

void checkExamples() {
    auto program = checked(true);
    auto chains = sequenceChains(program);
    // Every accepted call must be the original node in the expected function.
    // Matching by textual labels would miss collisions across functions.
    const std::multiset<std::string> expected{
        "adjacent", "bounded", "capacity", "direct", "empty", "fill", "local", "max_product",
        "max_uint", "remote",  "selected", "single", "twin",  "twin", "first", "varying"};
    std::map<const RuntimeExpr*, std::string> calls;
    for (const auto& fn : program.modules.front().functions) {
        RuntimeNodes pending = fn.clauses.front().body;
        while (!pending.empty()) {
            auto node = pending.back();
            pending.pop_back();
            if (node->op == Op::Call)
                calls.emplace(node.get(), fn.key.first);
            pending.insert(pending.end(), node->args.begin(), node->args.end());
        }
    }
    std::multiset<std::string> actual;
    std::set<const RuntimeExpr*> stages;
    for (const auto& [map, filter, sum] : chains) {
        const auto& owner = calls.at(sum.get());
        require(owner == calls.at(map.get()) && owner == calls.at(filter.get()) &&
                    map->text == "map" && filter->text == "filter" && sum->text == "sum" &&
                    stages.insert(map.get()).second && stages.insert(filter.get()).second &&
                    stages.insert(sum.get()).second,
                "inconsistent chain in " + owner);
        actual.insert(owner);
    }
    for (const auto& name : actual)
        require(expected.contains(name), "unexpected fusion in " + name);
    for (const auto& name : expected)
        require(actual.count(name) == expected.count(name), "wrong fusion count in " + name);
    // The input still fits in 32 bits. The mapped elements double its byte
    // extent to 2^32. Check that this disqualifies only the affected chain.
    program.wordBits = 32;
    auto narrow = sequenceChains(program);
    require(
        narrow.size() + 1 == expected.size() &&
            std::ranges::none_of(
                narrow, [&](const auto& chain) { return calls.at(chain.sum.get()) == "capacity"; }),
        "incorrect 32-bit capacity check");
}

// Mutate a private copy of each path. After each rejection, verify that
// restoring just that field reinstates the same original three calls.
auto copyNode(RuntimeNode& node) {
    auto result = std::make_shared<RuntimeExpr>(*node);
    node = result;
    return result;
}

struct Probe {
    const RuntimeProgram& program;
    SequenceChain chain;

    void check() const {
        auto actual = sequenceChains(program);
        require(actual.size() == 1 && actual[0].map == chain.map &&
                    actual[0].filter == chain.filter && actual[0].sum == chain.sum,
                "failed to restore valid chain");
    }

    void reject(auto& field, auto replacement, const std::string& label) const {
        auto before = field;
        field = std::move(replacement);
        require(sequenceChains(program).empty(), "accepted " + label);
        field = std::move(before);
        check();
    }
};

void checkNamed() {
    auto program = checked(false);
    auto& caller = find(program, "selected");
    auto& body = caller.clauses.front().body;
    auto first = copyNode(body[0]);
    auto second = copyNode(body[1]);
    auto map = copyNode(first->args[1]);
    auto filter = copyNode(second->args[1]);
    auto sum = copyNode(body[2]);
    auto name = copyNode(map->args[0]);
    auto arity = copyNode(name->args[0]);
    auto data = copyNode(map->args[1]);
    auto mapped = copyNode(filter->args[1]);
    auto kept = copyNode(sum->args[0]);
    auto& fn = find(program, "amplify");
    auto contract = std::make_shared<FunctionContract>(*fn.contract);
    fn.contract = contract;
    auto& clause = fn.clauses.front();
    auto parameter = copyNode(clause.patterns.front());
    auto product = copyNode(clause.body.front());
    auto right = copyNode(product->args[1]);
    auto test = copyNode(find(program, "keep").clauses.front().body.front());
    auto threshold = copyNode(test->args[1]);
    Probe probe{program, {map, filter, sum}};
    probe.check();

    probe.reject(name->target, std::nullopt, "unresolved reference");
    probe.reject(name->target->key, Key{"absent", 1}, "missing definition");
    probe.reject(name->target->module, "foreign", "incorrect module");
    probe.reject(name->target->checked, true, "incorrect checked entry");
    probe.reject(name->target->external, true, "external callback");
    probe.reject(name->captures, std::vector<unsigned>{data->binding}, "captured reference");
    probe.reject(arity->text, "2", "wrong reference arity");
    probe.reject(fn.inputs, Types{range(0, 254)}, "narrow callback input");
    probe.reject(fn.output, range(0, 254), "narrow callback output");
    probe.reject(fn.contract, nullptr, "missing contract");
    probe.reject(contract->inputs[0].permission, Permission::Read, "borrowed callback input");
    probe.reject(contract->events, std::vector<ResourceEvent>{{Action::Move, 1, right->valueId}},
                 "hidden transfer");
    probe.reject(contract->cleanups,
                 std::map<unsigned, std::vector<Cleanup>>{{product->valueId, {{1}}}},
                 "hidden cleanup");
    probe.reject(clause.guards, std::vector<RuntimeNodes>{{test}}, "guard");
    probe.reject(parameter->op, Op::Int, "refutable head");
    probe.reject(parameter->binding, 0u, "missing parameter binding");
    probe.reject(right->binding, data->binding, "unbound operand");
    probe.reject(right->text, "Other", "renamed use without its binder");
    probe.reject(right->type, range(0, 255), "incorrect parameter type");
    probe.reject(right->mayThrow, true, "throwing variable");
    probe.reject(right->valueId, product->valueId, "duplicate value identity");
    probe.reject(product->maySuspend, true, "suspension");
    probe.reject(product->type, range(0, 65024), "unproven product bound");
    probe.reject(product->type, range(0, 65026), "stale product bound");
    probe.reject(product->args[1], nullptr, "missing operand");
    probe.reject(product->args, RuntimeNodes{right}, "wrong arithmetic arity");
    probe.reject(test->type, atom("true"), "inconsistent predicate type");
    probe.reject(threshold->text, "10", "stale literal type");
    probe.reject(threshold->type, ty(K::Integer, "garbage"), "malformed integer");
    contract->pure = true;
    contract->mayThrow = contract->mayDiverge = false;
    probe.reject(product->text, "!", "send hidden by a pure annotation");
    probe.reject(product->text, "div", "division hidden by a total annotation");
    probe.reject(product->op, Op::Apply, "unknown callback invocation");

    probe.reject(data->binding, first->args[0]->binding, "incorrect source binding");
    probe.reject(caller.inputs, Types{withArgs(data->type, {integer(5), parameter->type})},
                 "incorrect source declaration");
    probe.reject(data->type, withArgs(data->type, {integer(5), parameter->type}), "wrong length");
    probe.reject(map->target, name->target, "ordinary function named map");
    probe.reject(filter->module, "custom", "unrelated filter");
    probe.reject(sum->type, range(0, 260099), "sum one below the maximum");
    probe.reject(sum->type, range(1, 260100), "sum excluding the empty result");
    probe.reject(sum->type, range(0, {}), "unbounded sum");
    probe.reject(sum->args, RuntimeNodes{}, "missing vector");
    probe.reject(filter->stack, Loc{"chain.ebi", 1, 1}, "explicit storage");
    probe.reject(first->args[0], second->args[0], "wrong assignment");
    probe.reject(mapped->binding, kept->binding, "aliased map binding");
    probe.reject(kept->type, mapped->type, "vector replaced by an array");
    probe.reject(kept->text, "Other", "wrong consumer");
    probe.reject(mapped->valueId, kept->valueId, "aliased value identity");
    probe.reject(sum->merges, std::vector<BindingMerge>{{701, {{1, mapped->binding}}}},
                 "additional join use");
    auto extra = std::make_shared<RuntimeExpr>(*kept);
    extra->valueId = 700;
    probe.reject(body, RuntimeNodes{first, second, sum, extra}, "additional consumer");
    probe.reject(body, RuntimeNodes{first, second, sum, map}, "shared producer");
    auto duplicate = program;
    duplicate.modules[0].functions.push_back(fn);
    require(sequenceChains(duplicate).empty(), "accepted ambiguous callback");
    auto shared = program;
    auto& foreign = shared.modules[0].functions.emplace_back();
    foreign.key = foreign.sourceKey = {"unrelated", 0};
    foreign.clauses.push_back({{}, {}, {}, {map}});
    require(sequenceChains(shared).empty(), "deferred a producer shared with another function");
}

void checkLengthWitness() {
    auto program = checked(true);
    auto varying = find(program, "varying");
    program.modules.resize(1);
    program.modules.front().functions = {varying};
    auto& fn = program.modules.front().functions.front();
    auto& clause = fn.clauses.front();
    auto sum = copyNode(clause.body.front());
    auto filter = copyNode(sum->args[0]);
    auto map = copyNode(filter->args[1]);
    auto contract = std::make_shared<FunctionContract>(*fn.contract);
    fn.contract = contract;
    const auto& length = fn.inputs[0]->args[0];
    const auto& element = map->type->args[1];
    auto witness = nativeSequenceBound(length, fn, program.wordBits);
    require(witness && witness->capacity == 4096 && witness->parameter == 1,
            "lost checked length witness");
    Probe probe{program, {map, filter, sum}};
    probe.check();
    probe.reject(map->type, withArgs(map->type, {value("M"), element}), "wrong mapped index");
    probe.reject(filter->type, withArgs(filter->type, {integer(4096), element}),
                 "capacity substituted for the actual length");
    probe.reject(sum->type, range(0, 266342399), "short dynamic prefix bound");
    probe.reject(fn.contract, nullptr, "missing caller contract");
    probe.reject(contract->inputs[1].permission, Permission::Read, "borrowed length witness");
    probe.reject(contract->inputs[0].type,
                 withArgs(fn.inputs[0], {value("M"), fn.inputs[0]->args[1]}),
                 "stale array contract");
    auto& scalar = fn.inputs[1];
    probe.reject(scalar, withArgs(scalar, {length, range(0, 4095)}), "stale scalar contract");
    for (const auto& replacement : Types{
             range(0, 4096), withArgs(scalar, {value("M"), range(0, 4096)}),
             withArgs(scalar, {length, range(-1, 4096)}), withArgs(scalar, {length, range(0, {})}),
             withArgs(scalar, {length, ty(K::Index, "index", {length}, "ebi")}),
             withArgs(scalar, {length, ty(K::Range, "u8", {integer(0), integer(4096)}, "ebi")}),
             withArgs(scalar, {length, ty(K::Range, {}, {integer(0), ty(K::Integer, "4096x")})})}) {
        auto before = scalar;
        contract->inputs[1].type = scalar = replacement;
        require(!nativeSequenceBound(length, fn, program.wordBits) &&
                    sequenceChains(program).empty(),
                "accepted a forged length witness");
        contract->inputs[1].type = scalar = before;
        probe.check();
    }
}

void checkLambdas() {
    auto program = checked(true);
    auto direct = find(program, "direct");
    program.modules.resize(1);
    program.modules.front().functions = {direct};
    auto& body = program.modules.front().functions.front().clauses.front().body;
    auto map = copyNode(copyNode(body[0])->args[1]);
    auto filter = copyNode(copyNode(body[1])->args[1]);
    auto lambda = copyNode(map->args[0]);
    auto pred = copyNode(filter->args[0]);
    auto product = copyNode(lambda->clauses.front().body.front());
    auto use = copyNode(product->args[0]);
    auto binding = map->args[1]->binding;
    Probe probe{program, {map, filter, body[2]}};
    probe.check();
    probe.reject(lambda->captures, std::vector<unsigned>{binding}, "captured map");
    probe.reject(pred->captures, std::vector<unsigned>{binding}, "captured filter");
    probe.reject(use->binding, binding, "hidden capture");
    probe.reject(lambda->type, function({range(0, 254)}, product->type), "narrow lambda input");
    probe.reject(lambda->clauses, RuntimeClauses{}, "missing lambda");
    probe.reject(pred->type, function({product->type}, atom("true")), "narrow predicate");
}
} // namespace

int main() try {
    checkExamples();
    checkNamed();
    checkLengthWitness();
    checkLambdas();
    std::cout << "PASS checked integer sequence chains\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
