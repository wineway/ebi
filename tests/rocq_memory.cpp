#include "ebi/rocq_memory.hpp"
#include "ebi/contracts.hpp"
#include "ebi/flow.hpp"
#include "ebi/pipeline.hpp"
#include "ebi/rocq.hpp"

#include <algorithm>
#include <iostream>

using namespace ebi;

namespace {
void expect(bool condition, const std::string& name) {
    if (!condition)
        throw Error("reserve-v1: " + name);
}

void rejected(std::string_view code, auto check) {
    try {
        check();
    } catch (const Error& e) {
        if (std::string_view(e.what()).contains(code))
            return;
        throw;
    }
    throw Error("expected " + std::string(code));
}

std::string statement(const rocq::MemoryPlan& plan) {
    rocq::Document doc;
    rocq::emitMemory(plan, doc);
    auto& claim = doc.claims.at("ebi_memory_reserve");
    expect(claim.site.source == plan.allocation, "misplaced allocation theorem");
    expect(doc.text.contains(claim.type), "missing frozen type");
    return claim.type;
}

void lowerMutants(const rocq::MemoryPlan& plan, const RuntimeProgram& runtime) {
    auto reject = [&](auto edit) {
        auto copy = runtime;
        edit(copy.modules.front().functions.front());
        rejected("E_MEMORY_LOWERING:", [&] { rocq::checkMemoryLowering(plan, copy); });
    };
    auto editCleanup = [&](auto edit) {
        reject([&](RuntimeFunction& function) {
            auto contract = std::make_shared<FunctionContract>(*function.contract);
            edit(*contract);
            function.contract = contract;
        });
    };
    auto wrongWord = runtime;
    wrongWord.wordBits = runtime.wordBits == 64 ? 32 : 64;
    rejected("E_MEMORY_LOWERING:", [&] { rocq::checkMemoryLowering(plan, wrongWord); });
    reject([](auto& f) { f.output = natural(); });
    reject([](auto& f) { f.sourceKey = {"other", 1}; });
    reject([](auto& f) { f.clauses.front().body.back().reset(); });
    editCleanup([](auto& c) { c.cleanups.clear(); });
    editCleanup([](auto& c) { c.events.pop_back(); });
    editCleanup([](auto& c) { c.events.front().resource++; });
    editCleanup([](auto& c) { c.directForward = 0; });
    editCleanup([](auto& c) { c.forwardDrops.push_back(0); });
    editCleanup([&](auto& c) { c.cleanups[plan.failure] = c.cleanups.at(plan.success); });
    editCleanup([&](auto& c) { c.cleanups.at(plan.success).front().path.front().field = 0; });
    editCleanup([&](auto& c) { c.cleanups.at(plan.success).front().exceptionOnly = true; });
    editCleanup([&](auto& c) { c.cleanups.at(plan.success).front().resource++; });
    editCleanup([&](auto& c) {
        auto& group = c.cleanups.at(plan.success);
        group.push_back(group.front());
    });
    // Rebuild the control flow after mutating the tree. Even internally
    // consistent IR must still implement the checked program.
    auto editCase = [&](auto edit) {
        reject([&](RuntimeFunction& f) {
            auto& clause = f.clauses.front();
            auto choice = std::make_shared<RuntimeExpr>(*clause.body.back());
            auto call = std::make_shared<RuntimeExpr>(*choice->args.front());
            edit(*choice, *call, *clause.patterns.front());
            choice->args.front() = call;
            clause.body.back() = choice;
            f.flow = controlFlow(f);
        });
    };
    editCase([](auto&, auto& call, auto&) { call.mayThrow = false; });
    editCase([](auto&, auto& call, auto&) { call.type = ty(K::Bottom); });
    editCase([](auto& choice, auto& call, auto&) {
        auto extra = std::make_shared<RuntimeExpr>(call);
        extra->valueId += 100;
        auto& failure = choice.clauses.back().body;
        failure.insert(failure.begin(), extra);
    });
    editCase([](auto&, auto& call, const auto& n) {
        // Replace the alloc operand with the original N, keeping its value ID.
        auto arg = std::make_shared<RuntimeExpr>(*call.args.front());
        arg->binding = n.binding;
        arg->text = n.text;
        call.args.front() = arg;
    });
    for (unsigned branch : {0, 1})
        editCase([&](auto& choice, auto&, const auto& n) {
            auto& body = choice.clauses[branch].body.front();
            auto pair = std::make_shared<RuntimeExpr>(*body);
            auto payload = std::make_shared<RuntimeExpr>(*pair->args.back());
            payload->binding = n.binding;
            payload->text = n.text;
            pair->args.back() = payload;
            body = pair;
        });
    auto omitEdge = [&](unsigned id, Edge kind) {
        reject([&](RuntimeFunction& f) {
            auto flow = std::make_shared<ControlFlow>(*f.flow);
            size_t removed{};
            for (auto& point : flow->points)
                if (point.value == id)
                    removed += std::erase_if(point.edges, [&](auto& e) { return e.kind == kind; });
            expect(removed == 1, "missing baseline control-flow edge");
            f.flow = flow;
        });
    };
    omitEdge(plan.valueId, Edge::Exception);
    omitEdge(plan.valueId, Edge::Resume);
    omitEdge(plan.success, Edge::Failure);
    omitEdge(plan.failure, Edge::Success);
    omitEdge(plan.failure, Edge::Failure);
}
} // namespace

int main(int argc, char** argv) try {
    const bool kernel = argc > 1;
    if (kernel && (std::string_view(argv[1]) != "--kernel" || argc > 3))
        throw Error("usage: test_rocq_memory [--kernel [diagnostic-directory]]");
    TempDir tmp;
    auto source = tmp.path() / "local.ebi";
    auto manifest = tmp.path() / "reserve.txt";
    // No dependent type. The memory guarantee alone requires verification.
    writeFile(source, R"(-module(local).
-export([reserve/1]).
-spec reserve(non_neg_integer()) -> {ok,non_neg_integer()} | {error,atom()}.
reserve(N) ->
    C = N + 1,
    case ebi_mem:alloc(C) of
        {ok,_B} -> {ok,C};
        {error,R} -> {error,R}
    end.
)");
    writeFile(manifest, "reserve-v1 local:reserve/1 6:10\n");
    Program program;
    Options options;
    options.action = "verify";
    options.sources.push_back(source);
    auto runtime = lower(checkProgram(program, options));
    options.memoryFiles = {manifest};
    VerificationUnit original(program, options);
    expect(!original.pure() && original.memory.size() == 1, "wrong verification scope");
    auto& plan = *original.memory.at(0);
    expect(plan.valueId == 8 && plan.resource == 1 && plan.success == 10 && plan.failure == 16,
           "unexpected source bindings");
    expect(statement(plan) == "forall n : nat, let v2 := (ebi_add n 1) in "
                              "EbiReserve.valid n v2 v2 1 8 true 1",
           "missing allocation, result or cleanup");
    rocq::checkMemoryLowering(plan, runtime);
    const auto& lowered = *runtime.modules.at(0).functions.at(0).contract;
    expect(!lowered.cleanups.contains(plan.failure) && lowered.cleanups.at(plan.success).size() == 1,
           "expected exactly one release on the successful acquisition");
    const auto& release = lowered.cleanups.at(plan.success).front();
    expect(release.resource == plan.resource && !release.exceptionOnly,
           "cleanup must release the acquired owner on every exit");
    lowerMutants(plan, runtime);
    auto& f = *program.lookup("local", {"reserve", 1});
    auto& failure = f.clauses.front().body.back()->clauses.back().body;
    failure.push_back(failure.front());
    rejected("E_MEMORY_UNSUPPORTED:", [&] { rocq::memoryPlan(program, manifest); });
    failure.pop_back();
    auto contract = std::make_shared<FunctionContract>(*f.contract);
    f.contract = contract;
    auto& group = contract->cleanups.at(plan.success);
    group.push_back(group.front());
    rejected("E_MEMORY_PROOF:", [&] { rocq::memoryPlan(program, manifest); });
    group.pop_back();
    group.front().resource++;
    VerificationUnit foreign(program, options);
    expect(statement(*foreign.memory.at(0)).ends_with("true 2"),
           "replaced an unrelated cleanup with the expected owner");

    // Delete the executable cleanup, leaving both the effect summary and
    // the Drop event unchanged. This must generate a no-release execution.
    contract->cleanups.clear();
    VerificationUnit leaked(program, options);
    rejected("E_MEMORY_LOWERING:", [&] { rocq::checkMemoryLowering(*leaked.memory.at(0), runtime); });
    expect(statement(*leaked.memory.at(0)).ends_with("false 0"), "inferred a release from a stale event");
    expect(statement(plan).ends_with("true 1"), "lost the original frozen plan");
    std::cout << "PASS reserve-v1 source and Runtime IR mutations\n";
    if (kernel) {
        auto dir = argc == 3 ? fs::path(argv[2]) : tmp.path();
        fs::create_directories(dir);
        if (argc == 3) {
            writeFile(dir / "local.ebi", readFile(source));
            writeFile(dir / "local.memory", readFile(manifest));
        }
        auto rejectProof = [&](const VerificationUnit& unit, const fs::path& file) {
            options.rocqFile = dir / file;
            options.dump = true;
            try {
                verify(unit, options);
                throw Error("accepted an invalid cleanup");
            } catch (const Error& e) {
                if (!std::string_view(e.what()).contains(plan.allocation.str() +
                                                         ": error: E_MEMORY_PROOF:") ||
                    !std::string_view(e.what()).contains(statement(*unit.memory.at(0))))
                    throw;
                if (argc == 3)
                    writeFile(dir / (file.stem().string() + ".log"), e.what());
            }
            expect(readFile(options.rocqFile).contains(statement(*unit.memory.at(0))),
                   "missing diagnostic model of the failed allocation proof");
        };
        rejectProof(foreign, "WrongOwner.v");
        std::cout << "PASS Rocq rejected another owner's cleanup at " << plan.allocation.str()
                  << '\n';
        rejectProof(leaked, "MissingCleanup.v");
        std::cout << "PASS Rocq rejected the deleted cleanup at " << plan.allocation.str() << '\n';
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
