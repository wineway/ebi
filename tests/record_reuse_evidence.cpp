#include "ebi/pipeline.hpp"
#include "emitter.hpp"
#include "record_reuse_ir.hpp"
#include "runtime_visit.hpp"

#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Verifier.h>

#include <iostream>

void checkMachineCountdown();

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
        if (s.loop) {
            std::cout << " max_turns=" << s.loop->countdown.iterations;
            for (auto [dest, origin] : s.loop->moves)
                std::cout << " " << dest << "<-" << origin;
        }
        if (s.chain) {
            std::cout << " via=" << label(s.chain->helper->key) << " v" << s.chain->call->valueId;
            for (unsigned side = 0; side < 2; ++side)
                for (unsigned which = 0; which < 2; ++which) {
                    std::cout << " [" << side << "][" << which << "]=";
                    for (auto field : s.chain->writes[side][which])
                        std::cout << field << ',';
                }
        }
        for (const auto& [edge, aliases] : s.byEdge) {
            std::cout << (edge == Edge::Exception ? " exception=" : " resume=");
            for (auto ref : aliases)
                std::cout << "vbp"[ref.kind] << ref.id << ',';
        }
        std::cout << ' ' << (s.reason.empty() ? "selected" : s.reason) << '\n';
    }
}

const RuntimeExpr* updateIn(const RecordReusePlan& plan, std::string_view caller) {
    auto candidates = calls(plan, caller);
    std::erase_if(candidates, [&](auto* node) {
        const auto& s = plan.at(node);
        return s.caller == s.callee;
    });
    check(candidates.size() == 1, "missing distinct update in " + std::string(caller));
    return candidates.front();
}

void loopDecisions(const RecordReusePlan& plan, const SuspensionMap& ordinary,
                   const SuspensionMap& actual) {
    const auto bound = uint64_t{1} << 32;
    auto selected = [&](std::string caller, unsigned input, std::map<unsigned, unsigned> moves) {
        auto* node = updateIn(plan, caller);
        const auto& s = plan.at(node);
        check(s.reason.empty() && s.liveAliases.empty() && s.writes == std::set<unsigned>{1} &&
                  s.loop && s.loop->moves == moves && s.loop->updates.size() == 1 &&
                  s.loop->updates.at(node) == input && s.loop->countdown.counter == 0 &&
                  s.loop->countdown.iterations == bound && s.version == s.origin &&
                  s.origin == s.caller->clauses.back().patterns[input].get(),
              "wrong update or slot permutation in " + caller);
        const KeyedFunction key{"turns", s.caller->key};
        const auto& before = ordinary.at(key);
        check(before.noSuspend && actual.at(key).noSuspend && before.work &&
                  before.work == actual.at(key).work && *before.work > bound &&
                  *before.work % bound == 0,
              "missing whole-loop work for " + caller);
    };
    selected("advance", 1, {{1, 1}});
    selected("exchange", 1, {{1, 2}, {2, 1}});
    selected("ring", 1, {{1, 2}, {2, 3}, {3, 1}});
    selected("earlier", 2, {{2, 2}});
    selected("checked", 1, {{1, 1}});
    check(recordZeroReturn(*plan.at(updateIn(plan, "exchange")).caller) == 1 &&
              !recordZeroReturn(*plan.at(updateIn(plan, "earlier")).caller),
          "mistook an updated zero result for an input binding");
    for (std::string caller :
         {"later", "shared", "joined", "duplicate", "pause", "rescued", "pending", "paths"}) {
        auto sites = calls(plan, caller);
        check(!sites.empty() &&
                  llvm::all_of(sites, [&](auto* node) { return !plan.at(node).reason.empty(); }),
              "unexpected selection in " + caller);
    }
    const auto& later = plan.at(updateIn(plan, "later"));
    check(!later.liveAliases.empty() && ordinary.at({"turns", later.caller->key}).work,
          "bounded work suppressed a live old value");
    for (std::string caller : {"pause", "paths"}) {
        const auto& suspended = ordinary.at({"turns", {caller, 3}});
        check(suspended.noSuspend && !suspended.work,
              "inferred work from suspension or tail recursion alone");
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
    } else if (module == "weave") {
        selected("woven", 1, {0, 1, 2, 3});
        const auto& c = single("woven").chain;
        check(c && c->input == 2 && c->selector == 0 && c->payload == 1 && c->readerInput == 1 &&
                  c->readerSelector == 0 && c->writes[0][0] == std::set<unsigned>{3} &&
                  c->writes[0][1] == std::set<unsigned>{2} &&
                  c->writes[1][0] == std::set<unsigned>{0, 3} &&
                  c->writes[1][1] == std::set<unsigned>{1, 2},
              "wrong reversed selector or payload mapping");
        for (std::string caller : {"selector", "index", "version", "late"})
            check(!single(caller).reason.empty() && !single(caller).chain,
                  "accepted unrelated fields or a late failure in " + caller);
    } else {
        check(module == "live", "unknown fixture");
        for (std::string caller : {"latest", "saved", "both", "alias_old"}) {
            auto put = calls(plan, caller);
            check(put.size() == 2, "lost table updates in " + caller);
            const auto& start = plan.at(put.front());
            const auto& next = plan.at(put.back());
            bool last = caller == "latest" || caller == "saved";
            check(start.reason.empty() && start.liveAliases.empty() && start.origin &&
                      next.version == put.front() && next.reason.empty() == last &&
                      next.liveAliases.empty() == last && (!last || start.origin == next.origin),
                  "wrong table observations in " + caller);
            const auto& c = start.chain;
            check(start.input == 0 && start.writes == std::set<unsigned>{0, 1, 2, 3, 4, 5} && c &&
                      next.chain && *c == *next.chain && c->input == 0 && c->selector == 1 &&
                      c->payload == 2 && c->readerInput == 0 && c->readerSelector == 1 &&
                      c->writes[0][0] == std::set<unsigned>{0, 1, 2} &&
                      c->writes[0][1] == std::set<unsigned>{3, 4, 5} &&
                      c->writes[1][0] == std::set<unsigned>{2} &&
                      c->writes[1][1] == std::set<unsigned>{5},
                  "wrong path-specific table fields in " + caller);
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

// Each change remains type-correct. Verify the ordinary and private paths
// against the same source evidence and restore each independent mutation.
void corruptChain(const RuntimeProgram& runtime, const RuntimeModule& owner,
                  const RecordReusePlan& plan, const RecordReuseIR& trace, llvm::Module& ir,
                  bool local) {
    auto* site = calls(plan, "latest").front();
    const auto& s = plan.at(site);
    const auto& chain = *s.chain;
    auto* parent = ir.getFunction(symbol(owner.name, s.callee->key) + (local ? ".local" : ""));
    auto* helper = ir.getFunction(local ? recordWriterSymbol(owner.name, chain)
                                        : symbol(owner.name, chain.helper->key));
    auto* reader = ir.getFunction(symbol(owner.name, chain.reader->key));
    auto* locate = ir.getFunction(symbol(owner.name, {"locate", 3}));
    auto callTo = [&](llvm::Function* target) -> llvm::CallInst* {
        for (auto& inst : llvm::instructions(parent))
            if (auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
                call && call->getCalledFunction() == target)
                return call;
        throw Error("missing direct call in private update");
    };
    auto valid = [&] {
        return trace.valid(owner, ir, plan, local);
    };
    auto stale = plan;
    auto forged = std::make_shared<RecordReuseChain>(chain);
    stale.at(site).chain = forged;
    forged->writes[1][0] = {1};
    check(!trace.valid(owner, ir, stale, local), "accepted stale path-specific mask");
    *forged = chain;
    forged->choice = chain.project;
    check(!trace.valid(owner, ir, stale, local), "accepted unrelated choice identity");

    auto* writer = callTo(helper);
    auto change = [&](llvm::Use& use, llvm::Value* replacement, const char* error) {
        auto* saved = use.get();
        use.set(replacement);
        check(!valid(), error);
        use.set(saved);
    };
    llvm::IRBuilder<> builder(writer);
    change(writer->getArgOperandUse(local ? 1 : 2), builder.getInt8(0),
           "accepted mismatched reader and writer selectors");
    change(writer->getArgOperandUse(local ? 2 : 3), writer->getArgOperand(local ? 0 : 1),
           "accepted aliased preparation and working slots");
    auto* firstPhi = llvm::cast<llvm::PHINode>(&writer->getParent()->front());
    auto* secondPhi = llvm::cast<llvm::PHINode>(firstPhi->getNextNode());
    change(firstPhi->getOperandUse(0), secondPhi->getIncomingValue(0),
           "accepted unrelated field at a payload join");
    auto& store = first<llvm::StoreInst>(*reader);
    change(store.getOperandUse(0), builder.getInt64(0), "accepted a lost projection");

    if (local) {
        change(writer->getArgOperandUse(3), builder.getFalse(), "accepted fabricated choice");
        change(writer->getNextNode()->getOperandUse(0), builder.getInt32(BadArgument),
               "accepted failure after a nested commit");
        auto* branch = llvm::cast<llvm::BranchInst>(*helper->getArg(3)->user_begin());
        branch->swapSuccessors();
        check(!valid(), "accepted inverted writer choice");
        branch->swapSuccessors();
        auto& committed = first<llvm::StoreInst>(*helper);
        change(committed.getOperandUse(0), builder.getInt64(0),
               "accepted unprepared value in writer");
    }

    auto losesTuple = [&](const RecordReuseIR& witness) {
        auto effects = witness.suspension(runtime, ir);
        for (const Key& key : std::vector<Key>{{"locate", 3}, {"put", 3}}) {
            const auto& effect = effects.at({owner.name, key});
            check(!effect.noSuspend && !effect.work, "retained invalid tuple preflight evidence");
        }
    };
    auto duplicate = trace;
    visitTerms(s.callee->clauses, [&](const RuntimeNode& node) {
        if (node->target && node->target->key == Key{"locate", 3})
            duplicate.noteCall(*s.callee, *node, *callTo(locate));
    });
    losesTuple(duplicate);
    auto& tuple = first<llvm::StoreInst>(*locate);
    auto* dest = llvm::cast<llvm::GetElementPtrInst>(tuple.getPointerOperand());
    dest->setOperand(2, builder.getInt32(1));
    losesTuple(trace);
    dest->setOperand(2, builder.getInt32(0));
    auto* status = llvm::cast<llvm::ICmpInst>(callTo(locate)->getNextNode());
    status->setPredicate(llvm::ICmpInst::ICMP_NE);
    losesTuple(trace);
    status->setPredicate(llvm::ICmpInst::ICMP_EQ);
    check(valid() && trace.suspension(runtime, ir).at({owner.name, s.callee->key}).noSuspend,
          "unable to restore nested evidence");
}

// Two updates form a single permutation. Check both a source rejection
// and loss of just one witness between planning and emission.
RecordReusePlan partlyRejectedLoop(const RecordReusePlan& plan, const SuspensionMap& effects) {
    auto pair = [&](std::string caller) {
        auto nodes = calls(plan, caller);
        std::erase_if(nodes, [&](auto* node) { return !plan.at(node).loop; });
        check(nodes.size() == 2, "lost pair of updates in " + caller);
        const auto& first = plan.at(nodes[0]);
        const auto& second = plan.at(nodes[1]);
        check(first.loop == second.loop && first.loop->countdown.counter == 1 &&
                  first.loop->countdown.iterations == 65536 &&
                  first.loop->moves == std::map<unsigned, unsigned>{{0, 2}, {2, 0}} &&
                  first.loop->updates.at(nodes[0]) == 2 && first.loop->updates.at(nodes[1]) == 0,
              "wrong simultaneous exchange in " + caller);
        return nodes;
    };
    auto held = pair("held");
    check(!plan.at(held[0]).liveAliases.empty() && !plan.at(held[0]).reason.empty() &&
              plan.at(held[1]).liveAliases.empty() && !plan.at(held[1]).reason.empty(),
          "retained a partial exchange with a live old argument");
    const auto& wide = effects.at({"rotations", {"wide", 2}});
    check(wide.noSuspend && !wide.work && !plan.at(updateIn(plan, "wide")).reason.empty(),
          "accepted an overflowing turn count");

    auto exchange = pair("exchange");
    check(plan.at(exchange[0]).reason.empty() && plan.at(exchange[1]).reason.empty(),
          "rejected independent updates");
    auto broken = plan;
    broken.at(exchange[0]).reason = "missing storage proof";
    return broken;
}

void corruptLoop(const RuntimeProgram& runtime, const RuntimeModule& owner,
                 const RecordReusePlan& plan, const RecordReuseIR& trace, llvm::Module& ir,
                 bool local) {
    auto* node = updateIn(plan, "exchange");
    const auto& selected = plan.at(node);
    const KeyedFunction key{owner.name, selected.caller->key};
    auto valid = [&] {
        return trace.valid(owner, ir, plan, local);
    };
    auto work = [&] {
        return trace.suspension(runtime, ir).at(key).work;
    };
    auto bound = work();
    auto stale = plan;
    auto forged = std::make_shared<RecordReuseLoop>(*selected.loop);
    stale.at(node).loop = forged;
    --forged->countdown.iterations;
    check(!trace.valid(owner, ir, stale, local), "accepted a shortened countdown");
    *forged = *selected.loop;
    forged->moves = {{1, 1}, {2, 2}};
    check(!trace.valid(owner, ir, stale, local), "accepted a stale permutation");
    *forged = *selected.loop;
    forged->updates[node] = 2;
    check(!trace.valid(owner, ir, stale, local), "accepted the wrong working argument");

    auto* fn = ir.getFunction(symbol(owner.name, key.second));
    auto* counter = &first<llvm::PHINode>(*fn);
    auto* head = counter->getParent();
    auto* left = llvm::cast<llvm::PHINode>(counter->getNextNode());
    auto* right = llvm::cast<llvm::PHINode>(left->getNextNode());
    auto* latch = counter->getIncomingBlock(1);
    auto* test = llvm::cast<llvm::BranchInst>(head->getTerminator());
    auto* writer = &first<llvm::CallInst>(*fn);
    auto* guard = llvm::cast<llvm::BranchInst>(writer->getParent()->getTerminator());
    llvm::IRBuilder<> builder(writer);

    auto* step = counter->getIncomingValue(1);
    counter->setIncomingValue(1, counter);
    check(!valid() && !work(), "accepted an unchanged countdown");
    counter->setIncomingValue(1, step);
    auto* sub = llvm::cast<llvm::BinaryOperator>(llvm::cast<llvm::TruncInst>(step)->getOperand(0));
    auto* one = sub->getOperand(1);
    sub->setOperand(1, llvm::ConstantInt::get(one->getType(), 2));
    check(!valid() && !work(), "accepted an underflowing countdown");
    sub->setOperand(1, one);
    test->swapSuccessors();
    check(!valid() && !work(), "accepted a countdown backedge at zero");
    test->swapSuccessors();

    auto* failure = guard->getSuccessor(1);
    auto* other = llvm::BasicBlock::Create(ir.getContext(), "extra.cycle", fn);
    auto* extra = llvm::BranchInst::Create(other, other);
    guard->setSuccessor(1, other);
    check(!valid() && !work(), "accepted a second cycle on failure");
    guard->setSuccessor(1, failure);
    extra->eraseFromParent();
    other->eraseFromParent();
    auto duplicate = trace;
    duplicate.noteBackedge(*selected.caller, *selected.loop->countdown.tail, *latch);
    check(!duplicate.valid(owner, ir, plan, local) &&
              !duplicate.suspension(runtime, ir).at(key).work,
          "accepted duplicate edge evidence");

    auto* next = left->getIncomingValue(1);
    left->setIncomingValue(1, right->getIncomingValue(1));
    check(!valid() && work() == bound, "aliased transfer or conflated work with storage");
    left->setIncomingValue(1, next);
    auto* previous = left->getIncomingValue(0);
    left->setIncomingValue(0, right->getIncomingValue(0));
    check(!valid(), "accepted two inputs sharing an initial position");
    left->setIncomingValue(0, previous);

    auto* done = test->getSuccessor(0);
    auto* finish = llvm::cast<llvm::ReturnInst>(done->getTerminator());
    auto* last = llvm::cast<llvm::StoreInst>(finish->getPrevNode());
    auto* initial =
        llvm::cast<llvm::StoreInst>(&*llvm::find_if(*done, llvm::IsaPred<llvm::StoreInst>));
    auto* load = llvm::cast<llvm::LoadInst>(initial->getValueOperand());
    auto change = [&](llvm::Use& use, llvm::Value* replacement, const char* message) {
        auto* saved = use.get();
        use.set(replacement);
        check(!valid(), message);
        use.set(saved);
    };
    change(last->getOperandUse(0), load, "returned a neighboring field at zero");
    if (local) {
        auto* seed = counter->getIncomingBlock(0);
        auto* gate = llvm::cast<llvm::BranchInst>(seed->getSinglePredecessor()->getTerminator());
        auto* joined = llvm::cast<llvm::PHINode>(&done->front());
        change(joined->getOperandUse(joined->getBasicBlockIndex(gate->getParent())), fn->getArg(3),
               "returned another argument at zero");
        change(joined->getOperandUse(joined->getBasicBlockIndex(head)), right,
               "returned another carried record");
        change(finish->getOperandUse(0), builder.getInt32(BadArgument),
               "returned failure after publishing at zero");
        auto* cmp = llvm::cast<llvm::ICmpInst>(gate->getCondition());
        change(cmp->getOperandUse(1), builder.getInt32(1), "skipped one positive turn");
        gate->swapSuccessors();
        check(!valid(), "seeded at zero and skipped positive turns");
        gate->swapSuccessors();
        auto* duplicateLoad = load->clone();
        duplicateLoad->insertBefore(finish->getIterator());
        check(!valid(), "accepted another use of the result after publication");
        duplicateLoad->eraseFromParent();
        // R is unused by the zero clause. Its boundary check is still mandatory.
        auto uses = fn->getArg(3)->users();
        auto* nonnull =
            llvm::cast<llvm::ICmpInst>(*llvm::find_if(uses, llvm::IsaPred<llvm::ICmpInst>));
        nonnull->setPredicate(llvm::ICmpInst::ICMP_EQ);
        check(!valid(), "skipped validation of an unused input at zero");
        nonnull->setPredicate(llvm::ICmpInst::ICMP_NE);

        left->setIncomingValue(0, fn->getArg(2));
        check(!valid(), "accepted mutable host storage");
        left->setIncomingValue(0, previous);
        auto& store = first<llvm::StoreInst>(*fn);
        auto* dest = llvm::cast<llvm::GetElementPtrInst>(store.getPointerOperand());
        dest->setOperand(2, builder.getInt32(2));
        check(!valid(), "accepted partial initial record");
        dest->setOperand(2, builder.getInt32(0));
        auto* end = builder.CreateLifetimeEnd(previous);
        check(!valid(), "accepted expired loop storage");
        end->eraseFromParent();
    } else {
        auto* lastStore = llvm::cast<llvm::StoreInst>(latch->getTerminator()->getPrevNode());
        auto* firstStore = llvm::cast<llvm::StoreInst>(lastStore->getPrevNode());
        auto* secondLoad = llvm::cast<llvm::LoadInst>(lastStore->getValueOperand());
        firstStore->moveBefore(secondLoad->getIterator());
        check(!valid(), "accepted a sequential copy of simultaneous arguments");
        firstStore->moveBefore(lastStore->getIterator());
        auto* old = secondLoad->getPointerOperand();
        secondLoad->setOperand(0, left);
        check(!valid(), "accepted an old result on the backedge");
        secondLoad->setOperand(0, old);
    }
    auto* early = builder.CreateStore(builder.getInt16(1), fn->getArg(0));
    check(!valid(), "accepted early publication in a loop");
    early->eraseFromParent();
    guard->swapSuccessors();
    check(!valid(), "advanced after a failed update");
    guard->swapSuccessors();

    auto* checked = ir.getFunction(symbol(owner.name, {"checked", 4}));
    auto* divisor = ir.getFunction(symbol(owner.name, {"divisor", 2}));
    auto* late = llvm::cast<llvm::CallInst>(*divisor->user_begin());
    for (auto* use : divisor->users())
        if (llvm::cast<llvm::CallInst>(use)->getFunction() == checked)
            late = llvm::cast<llvm::CallInst>(use);
    check(late->getFunction() == checked, "missing fallible final operand");
    auto* branch = llvm::cast<llvm::BranchInst>(late->getParent()->getTerminator());
    auto* ret = llvm::cast<llvm::ReturnInst>(branch->getSuccessor(1)->getTerminator());
    ret->setOperand(0, builder.getInt32(BadArgument));
    check(!valid(), "discarded a later operand's error status");
    ret->setOperand(0, late);
    auto* repeated = late->clone();
    repeated->insertBefore(late->getIterator());
    check(!valid() && !trace.suspension(runtime, ir).at({owner.name, {"checked", 4}}).work,
          "accepted extra unaccounted work per turn");
    repeated->eraseFromParent();
    check(valid() && work() == bound && !llvm::verifyModule(ir, &llvm::errs()),
          "unable to restore loop proofs");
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
    const std::map<std::string, Key> roots{
        {"word", {"latest", 2}}, {"lanes", {"fragile", 3}},   {"live", {"put", 3}},
        {"weave", {"woven", 2}}, {"cascade", {"initial", 1}}, {"wide", {"run", 3}},
        {"turns", {"step", 2}},  {"rotations", {"revise", 2}}};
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
    if (owner.name != "turns" && owner.name != "rotations")
        decisions(owner.name, plan);
    check(trace.valid(owner, baseline, plan, false), "unverified ordinary plan");
    RecordReuseIR actual;
    Emitter(runtime, owner, candidate, false, false, {.allowInline = false})
        .generate(&actual, &plan);
    check(!llvm::verifyModule(candidate, &llvm::errs()), "invalid local IR");
    check(actual.valid(owner, candidate, plan, true), "unverified private implementation");
    if (owner.name == "rotations") {
        auto broken = partlyRejectedLoop(plan, effects);
        check(!trace.valid(owner, baseline, broken, false) &&
                  !actual.valid(owner, candidate, broken, true),
              "accepted a partial update set");
        // Exercise the emitter directly with that incomplete selection.
        // The unresolved backedge must preserve both simultaneous copies.
        llvm::Module incomplete(owner.name, context);
        configure(incomplete);
        RecordReuseIR attempt;
        Emitter(runtime, owner, incomplete, false, false, {.allowInline = false})
            .generate(&attempt, &broken);
        auto* exchange = incomplete.getFunction(symbol(owner.name, {"exchange", 3}));
        const auto copies = llvm::count_if(llvm::instructions(exchange), [](const auto& inst) {
            auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst);
            return store && store->getValueOperand()->getType()->isStructTy();
        });
        check(copies == 2 && !llvm::verifyModule(incomplete, &llvm::errs()) &&
                  !attempt.valid(owner, incomplete, broken, true),
              "accepted an incomplete backedge or dropped a required copy");
        bindRecordOrigins(broken);
        check(std::ranges::none_of(broken,
                                   [](const auto& item) { return item.second.reason.empty(); }) &&
                  !actual.valid(owner, candidate, broken, true),
              "retained a private implementation after rollback");
        llvm::Module fallback(owner.name, context);
        configure(fallback);
        RecordReuseIR copy;
        auto report = Emitter(runtime, owner, fallback, false, false, {.allowInline = false})
                          .generate(&copy, &broken);
        check(copy.valid(owner, fallback, broken, false) && report == before &&
                  assembly(fallback) == assembly(baseline),
              "partial rejection did not restore ordinary tail lowering");
    }
    if (owner.name == "turns") {
        loopDecisions(plan, effects, actual.suspension(runtime, candidate));
        corruptLoop(runtime, owner, plan, trace, baseline, false);
        corruptLoop(runtime, owner, plan, actual, candidate, true);
    }
    if (owner.name == "live") {
        auto actualEffects = actual.suspension(runtime, candidate);
        for (const Key& fn : std::vector<Key>{{"locate", 3}, {"group", 2}, {"put", 3}}) {
            const KeyedFunction target{owner.name, fn};
            check(!generic.at(target).noSuspend && !generic.at(target).work &&
                      effects.at(target).noSuspend && effects.at(target).work &&
                      actualEffects.at(target).noSuspend &&
                      actualEffects.at(target).work == effects.at(target).work,
                  "wrong fixed construction evidence in " + label(fn));
        }
        corruptChain(runtime, owner, plan, trace, baseline, false);
        corruptChain(runtime, owner, plan, actual, candidate, true);
    }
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
    check(argc == 9,
          "expected word, lanes, live, cascade, wide, weave, turns and rotations fixtures");
    checkMachineCountdown();
    for (int i = 1; i < argc; ++i)
        probe(argv[i]);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
