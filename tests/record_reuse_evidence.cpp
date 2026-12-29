#include "ebi/pipeline.hpp"
#include "emitter.hpp"
#include "record_reuse_ir.hpp"

#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Verifier.h>

#include <iostream>

namespace {
using namespace ebi;
using namespace ebi::aot;

void check(bool condition, const std::string& message) {
    if (!condition)
        throw Error(message);
}

void configure(llvm::Module& ir) {
    ir.setTargetTriple(llvm::Triple("x86_64-unknown-linux-gnu"));
    ir.setDataLayout(
        "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128");
}

std::string assembly(const llvm::Module& ir) {
    std::string text;
    llvm::raw_string_ostream stream(text);
    ir.print(stream, nullptr);
    return text;
}

using Sites = std::vector<const RuntimeExpr*>;
Sites calls(const RecordReusePlan& plan, std::string_view caller = {}) {
    Sites sites;
    for (const auto& [node, site] : plan)
        if (caller.empty() || site.caller->key.first == caller)
            sites.push_back(node);
    std::ranges::sort(sites, {}, &RuntimeExpr::valueId);
    return sites;
}

// Keep site diagnostics internal to this test. Printed identities belong
// to this checked runtime tree and cannot be supplied as compiler input.
void diagnose(const std::string& module, const RecordReusePlan& plan) {
    for (auto* node : calls(plan)) {
        const auto& s = plan.at(node);
        std::cout << module << ':' << label(s.caller->key) << " line " << node->loc.line << " v"
                  << node->valueId << " point " << s.point << " -> " << label(s.callee->key)
                  << " arg=" << s.input << " version=" << (s.version ? s.version->valueId : 0)
                  << " origin=" << (s.origin ? s.origin->valueId : 0) << " writes=";
        for (auto field : s.writes)
            std::cout << field << ',';
        for (const auto& [edge, aliases] : s.byEdge) {
            std::cout << (edge == Edge::Exception ? " exception=" : " resume=");
            for (auto ref : aliases)
                std::cout << "vbp"[ref.kind] << ref.id << ',';
        }
        std::cout << ' ' << (s.reason.empty() ? "selected" : s.reason) << '\n';
    }
}

void decisions(const std::string& module, const RecordReusePlan& plan) {
    auto single = [&](const std::string& caller) -> const RecordReuseSite& {
        auto sites = calls(plan, caller);
        check(sites.size() == 1, "expected one candidate in " + caller);
        return plan.at(sites.front());
    };
    auto selected = [&](const std::string& caller, unsigned input, std::set<unsigned> writes) {
        const auto& s = single(caller);
        check(s.reason.empty() && s.input == input && s.writes == writes && s.liveAliases.empty() &&
                  s.version && s.version == s.origin,
              "wrong selection in " + caller + " " + s.reason);
    };
    if (module == "word") {
        selected("latest", 0, {5});
        selected("swapped", 0, {0, 5});
        check(single("swapped").origin->op == Op::Tuple, "lost fresh construction");
        check(!single("both").liveAliases.empty() && !single("both").reason.empty(),
              "lost old word");
    } else if (module == "lanes") {
        selected("saved", 1, {1});
        selected("checked", 0, {1, 2});
        selected("shadow", 1, {0, 1});
        for (std::string caller : {"alias_old", "branch", "captured", "caught", "cleanup",
                                   "delivered", "joined", "pending", "rescued", "reversed"})
            check(!single(caller).liveAliases.empty() && !single(caller).reason.empty(),
                  "missed alias in " + caller);
        check(single("pending").liveAliases.begin()->kind == LogicalRef::Value &&
                  single("delivered").liveAliases.begin()->kind == LogicalRef::Pending,
              "lost previously evaluated operand or pending delivery");
        const auto& rescue = single("rescued").byEdge;
        check(rescue.at(Edge::Resume).empty() && !rescue.at(Edge::Exception).empty(),
              "exception-only observation lost");
        check(single("repeated").reason == "overlapping arguments" && !single("from_host").origin &&
                  !single("from_host").reason.empty(),
              "bad overlap or borrowed storage decision");
        auto chain = calls(plan, "chained"), kept = calls(plan, "kept");
        check(chain.size() == 2 && kept.size() == 2, "lost update chain");
        const auto& second = plan.at(chain[1]);
        check(plan.at(chain[0]).reason.empty() && second.reason.empty() &&
                  second.version == chain[0] && second.origin == plan.at(chain[0]).origin,
              "wrong version or physical origin");
        check(plan.at(kept[0]).reason.empty() && !plan.at(kept[1]).liveAliases.empty() &&
                  !plan.at(kept[1]).reason.empty(),
              "saved intermediate overwritten");
    } else if (module == "cascade") {
        selected("changed", 2, {0, 1});
        auto chain = calls(plan, "afterbad"), split = calls(plan, "distinct");
        check(chain.size() == 2 && split.size() == 2, "missing conditional updates");
        const auto& second = plan.at(chain[1]);
        check(!plan.at(chain[0]).reason.empty() && second.reason.empty() &&
                  second.version == chain[0] && second.origin == chain[0],
              "retained obsolete slot after missing initialization proof");
        check(plan.at(split[0]).reason.empty() && plan.at(split[1]).reason.empty() &&
                  plan.at(split[0]).origin == plan.at(split[1]).origin,
              "mutually exclusive calls lost their shared origin");
    } else if (module == "wide") {
        selected("run", 0, {1});
    } else {
        check(module == "live", "unknown fixture");
        for (std::string caller : {"latest", "saved", "both", "alias_old"}) {
            auto put = calls(plan, caller);
            check(put.size() == 2 && !plan.at(put.front()).reason.empty() &&
                      !plan.at(put.back()).reason.empty() &&
                      plan.at(put.front()).liveAliases.empty() &&
                      plan.at(put.back()).liveAliases.empty() ==
                          (caller == "latest" || caller == "saved"),
                  "wrong SwissTable observations in " + caller);
        }
    }
}

template <class T>
T& first(llvm::Function& fn) {
    for (auto& instruction : llvm::instructions(fn))
        if (auto* inst = llvm::dyn_cast<T>(&instruction))
            return *inst;
    throw Error("missing instruction in " + fn.getName().str());
}

// Disturb one independent proof at a time, keeping the module well typed.
void corrupt(const RuntimeProgram& runtime, const RuntimeModule& owner, const RecordReusePlan& plan,
             const RecordReuseIR& trace, llvm::Module& ir, bool local) {
    auto valid = [&] {
        return trace.valid(owner, ir, plan, local);
    };
    auto* fn = ir.getFunction(symbol(owner.name, {"set_last", 2}) + (local ? ".local" : ""));
    auto& store = first<llvm::StoreInst>(*fn);
    auto* dest = llvm::cast<llvm::GetElementPtrInst>(store.getPointerOperand());
    auto* latest = ir.getFunction(symbol(owner.name, {"latest", 2}));
    auto user = llvm::find_if(fn->users(), [&](auto* use) {
        return llvm::cast<llvm::CallInst>(use)->getFunction() == latest;
    });
    check(user != fn->user_end(), "missing selected update");
    auto* call = llvm::cast<llvm::CallInst>(*user);
    auto* input = llvm::cast<llvm::AllocaInst>(call->getArgOperand(local ? 0 : 1));
    auto* test = llvm::cast<llvm::BranchInst>(call->getParent()->getTerminator());
    auto lateRead = [&](llvm::Instruction* before) {
        llvm::IRBuilder<> builder(before);
        auto* address = builder.CreateStructGEP(input->getAllocatedType(), input, 5);
        auto* load = builder.CreateLoad(builder.getInt64Ty(), address);
        check(!valid(), "accepted a stale, unguarded or unreachable read");
        load->eraseFromParent();
        llvm::cast<llvm::Instruction>(address)->eraseFromParent();
    };
    lateRead(test);
    auto* failure = test->getSuccessor(1);
    lateRead(failure->getTerminator());
    if (local) {
        auto* loop = llvm::BasicBlock::Create(ir.getContext(), "loop.test", latest);
        auto* backedge = llvm::BranchInst::Create(loop, loop);
        lateRead(backedge);
        test->setSuccessor(1, loop);
        check(!valid(), "accepted reachable backedge on failure");
        test->setSuccessor(1, failure);
        backedge->eraseFromParent();
        loop->eraseFromParent();
        auto stale = plan;
        stale.at(calls(plan, "latest").front()).reason = "revoked";
        check(!trace.valid(owner, ir, stale, true), "accepted an unselected private body");
        fn->addParamAttr(0, llvm::Attribute::ReadOnly);
        check(!valid(), "accepted readonly working slot");
        fn->removeParamAttr(0, llvm::Attribute::ReadOnly);
        call->setTailCallKind(llvm::CallInst::TCK_Tail);
        check(!valid(), "accepted tail transfer of a local temporary");
        call->setTailCallKind(llvm::CallInst::TCK_NoTail);
        llvm::IRBuilder<> before(call);
        auto* end = before.CreateLifetimeEnd(call->getArgOperand(0), before.getInt64(48));
        check(!valid(), "accepted reuse after lifetime.end");
        end->eraseFromParent();
        auto* index = dest->getOperand(2);
        dest->setOperand(2, llvm::ConstantInt::get(index->getType(), 0));
        check(!valid(), "accepted write to neighboring field");
        dest->setOperand(2, index);
        auto* ret = store.getParent()->getTerminator();
        auto* status = ret->getOperand(0);
        ret->setOperand(0, llvm::ConstantInt::get(status->getType(), BadArgument));
        check(!valid(), "accepted failure after commit");
        ret->setOperand(0, status);
    } else {
        lateRead(test->getSuccessor(0)->getTerminator());
        auto changed = plan;
        auto* site = calls(plan, "latest").front();
        changed.at(site).writes = {4};
        std::set<const RuntimeExpr*> failed;
        check(!trace.valid(owner, ir, changed, false, &failed) &&
                  failed == std::set<const RuntimeExpr*>{site},
              "wrong rejection for forged field set");
        changed = plan;
        auto& both = changed.at(calls(plan, "both").front());
        both.reason.clear();
        both.liveAliases.clear();
        check(!trace.valid(owner, ir, changed, false), "ignored original edge evidence");
        auto* source = store.getValueOperand();
        store.setOperand(0, llvm::ConstantInt::get(source->getType(), 7));
        check(!valid(), "accepted fictitious unchanged field");
        store.setOperand(0, source);
        auto& init = first<llvm::CallInst>(*ir.getFunction(symbol(owner.name, {"latest", 2})));
        auto* cmp = llvm::cast<llvm::ICmpInst>(init.getNextNode());
        cmp->setPredicate(llvm::ICmpInst::ICMP_NE);
        check(!valid(), "accepted use on producer failure");
        cmp->setPredicate(llvm::ICmpInst::ICMP_EQ);
    }
    ir.setDataLayout("e-p:32:32");
    check(!valid(), "accepted evidence for a different layout");
    configure(ir);
    check(valid(), "unable to restore evidence");
    llvm::IRBuilder<> builder(&store);
    auto external = ir.getOrInsertFunction("unknown", builder.getVoidTy());
    builder.CreateCall(external);
    check(!valid(), "unchecked external helper");
    check(!trace.suspension(runtime, ir).at({owner.name, {"latest", 2}}).noSuspend,
          "target fact survived unknown helper");
}

void probe(const char* file) {
    Program program;
    Options options;
    options.sources = {file};
    const auto runtime = lower(checkProgram(program, options));
    const auto& owner = runtime.modules.front();
    llvm::LLVMContext context;
    llvm::Module baseline(owner.name, context), analysis(owner.name, context),
        candidate(owner.name, context);
    for (auto* ir : {&baseline, &analysis, &candidate})
        configure(*ir);
    RecordReuseIR trace;
    auto before =
        Emitter(runtime, owner, baseline, false, false, {.allowInline = false}).generate(&trace);
    check(!llvm::verifyModule(baseline, &llvm::errs()), "invalid ordinary IR");
    std::set<KeyedFunction> ordinary;
    for (const auto& fn : owner.functions)
        if (baseline.getFunction(symbol(owner.name, fn.key)))
            ordinary.emplace(owner.name, fn.key);
    auto generic = analyzeSuspension(runtime);
    auto rejected = planRecordReuse(runtime, owner, ordinary, generic);
    check(!rejected.empty() &&
              std::ranges::none_of(rejected,
                                   [](const auto& item) { return item.second.reason.empty(); }),
          "missing facts authorized reuse");
    const std::map<std::string, Key> roots{{"word", {"latest", 2}},
                                           {"lanes", {"fragile", 3}},
                                           {"live", {"group", 2}},
                                           {"cascade", {"initial", 1}},
                                           {"wide", {"run", 3}}};
    const KeyedFunction key{owner.name, roots.at(owner.name)};
    auto effects = trace.suspension(runtime, baseline);
    check(!generic.at(key).noSuspend && !generic.at(key).work && effects.at(key).noSuspend &&
              effects.at(key).work,
          "missing target distinction in " + label(key.second) + " " + effects.at(key).reason);
    RecordReuseIR none;
    none.bind(baseline);
    check(!none.suspension(runtime, baseline).at(key).noSuspend &&
              !trace.suspension(runtime, analysis).at(key).noSuspend &&
              !trace.suspension(RuntimeProgram(runtime), baseline).at(key).noSuspend,
          "target facts escaped the checked emission or instance");
    RecordReuseResult result{.analyzeOnly = true};
    auto after = translate(runtime, owner, analysis, false, false,
                           {.allowInline = false, .recordReuse = &result});
    check(!result.applied && before == after && assembly(baseline) == assembly(analysis),
          "analysis changed emitted IR or report");
    const auto& plan = result.sites;
    diagnose(owner.name, plan);
    decisions(owner.name, plan);
    check(trace.valid(owner, baseline, plan, false), "unverified ordinary plan");
    if (owner.name == "live") {
        check(!effects.at({"live", {"locate", 3}}).noSuspend &&
                  !effects.at({"live", {"put", 3}}).noSuspend,
              "fixed record witnesses covered an ordinary tuple");
        return;
    }
    RecordReuseIR actual;
    Emitter(runtime, owner, candidate, false, false, {.allowInline = false})
        .generate(&actual, &plan);
    check(!llvm::verifyModule(candidate, &llvm::errs()), "invalid local IR");
    check(actual.valid(owner, candidate, plan, true), "unverified private implementation");
    if (owner.name == "word") {
        auto* latest = calls(plan, "latest").front();
        auto refusal = [&] {
            return planRecordReuse(runtime, owner, ordinary, effects).at(latest).reason;
        };
        effects.at(key).work.reset();
        check(refusal() == "unknown work bound", "unbounded synchronous update selected");
        effects.at(key) = {false, 1, "erlang:yield/0"};
        check(refusal().contains("erlang:yield/0"), "known suspension ignored");
        effects.erase(key);
        check(refusal() == "missing suspension evidence", "missing proof treated as a bound");
        corrupt(runtime, owner, plan, trace, baseline, false);
        corrupt(runtime, owner, plan, actual, candidate, true);
    }
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 6, "expected word, lanes, live, cascade and wide fixtures");
    for (int i = 1; i < argc; ++i)
        probe(argv[i]);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
