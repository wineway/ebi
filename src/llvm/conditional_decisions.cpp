#include "conditional_access.hpp"
#include "if_conversion.hpp"

#include <llvm/Analysis/LazyCallGraph.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/ProfDataUtils.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Transforms/IPO/Inliner.h>
#include <llvm/Transforms/Scalar/JumpThreading.h>
#include <llvm/Transforms/Scalar/LoopUnrollPass.h>
#include <llvm/Transforms/Scalar/SROA.h>

namespace ebi::aot {
namespace {
llvm::Value* predicate(llvm::Instruction& test) {
    if (auto* branch = llvm::dyn_cast<llvm::BranchInst>(&test); branch && branch->isConditional())
        return branch->getCondition();
    if (auto* cases = llvm::dyn_cast<llvm::SwitchInst>(&test))
        return cases->getCondition();
    return nullptr;
}

// Identify the same Boolean in either polarity, including the private ABI's
// one-byte packing. Never walk into just one operand of a combined guard.
llvm::Value* subject(llvm::Value* value) {
    using namespace llvm;
    SmallPtrSet<Value*, 8> seen;
    while (value && seen.insert(value).second) {
        if (auto* phi = dyn_cast<PHINode>(value); phi && phi->getNumIncomingValues() == 1)
            value = phi->getIncomingValue(0);
        else if (auto* pack = dyn_cast<ZExtInst>(value);
                 pack && pack->getSrcTy()->isIntegerTy(1) && pack->getType()->isIntegerTy(8))
            value = pack->getOperand(0);
        else if (auto* unpack = dyn_cast<TruncInst>(value);
                 unpack && unpack->getSrcTy()->isIntegerTy(8) && unpack->getType()->isIntegerTy(1))
            value = unpack->getOperand(0);
        else if (auto* cmp = dyn_cast<ICmpInst>(value);
                 cmp && cmp->isEquality() && cmp->getOperand(0)->getType()->isIntegerTy(1) &&
                 (isa<ConstantInt>(cmp->getOperand(0)) || isa<ConstantInt>(cmp->getOperand(1))))
            value = cmp->getOperand(isa<ConstantInt>(cmp->getOperand(0)));
        else if (auto* op = dyn_cast<BinaryOperator>(value);
                 op && op->getOpcode() == Instruction::Xor && op->getType()->isIntegerTy(1) &&
                 isa<ConstantInt>(op->getOperand(1)))
            value = op->getOperand(0);
        else
            return value;
    }
    return nullptr;
}

struct Origin {
    struct Actual {
        llvm::WeakVH call, entry;
        llvm::WeakTrackingVH operand, value;
    };
    // The additional copy proof accepts a pre-existing common comparison
    // only when it originally had the exact same inputs and operation.
    llvm::WeakVH input;
    FieldSource local;
    llvm::SmallVector<llvm::WeakVH, 2> comparisons;
    llvm::ConstantInt* limit{};
    llvm::CmpInst::Predicate relation{};

    llvm::WeakVH test, owner, original;
    llvm::WeakTrackingVH result;
    llvm::SmallVector<Actual, 2> actuals;
    bool formal;

    Origin(llvm::Instruction* site, llvm::Value* value,
           llvm::SmallPtrSetImpl<llvm::Function*>& callers)
        : test(site), owner(site->getFunction()), original(value), result(value),
          formal(llvm::isa_and_nonnull<llvm::Argument>(value)) {
        using namespace llvm;
        auto* fn = site->getFunction();
        auto* arg = dyn_cast_or_null<Argument>(value);
        if (!arg || arg->getParent() != fn || !fn->hasLocalLinkage() || fn->hasAddressTaken())
            return;
        for (auto* use : fn->users()) {
            auto* call = dyn_cast<CallInst>(use);
            if (!call || call->getCalledFunction() != fn || call->arg_size() != fn->arg_size() ||
                call->getFunction() == fn) {
                actuals.clear();
                return;
            }
            auto* operand = call->getArgOperand(arg->getArgNo());
            callers.insert(call->getFunction());
            auto* condition = subject(operand);
            actuals.emplace_back(call, &call->getFunction()->getEntryBlock(), operand, condition);
            if (auto* cmp = dyn_cast_or_null<ICmpInst>(condition);
                cmp && fn->hasOneUse() && isa<LoadInst, PHINode>(cmp->getOperand(0))) {
                input = cmp->getOperand(0);
                local = FieldSource(input);
                limit = dyn_cast<ConstantInt>(cmp->getOperand(1));
                relation = cmp->getPredicate();
                for (auto* user : input->users())
                    if (auto* other = dyn_cast<ICmpInst>(user); other && cmp->isIdenticalTo(other))
                        comparisons.emplace_back(other);
            }
        }
    }

    // Dead argument elimination can move the original branch into a new
    // private definition. Require the formal's exact replacement and match
    // each remaining caller by its entry and its actual packed operand.
    bool dispatch(llvm::Function& fn, llvm::Value* choice) const {
        using namespace llvm;
        auto* arg = dyn_cast<Argument>(choice);
        if (actuals.empty() || result != choice || !arg || arg->getParent() != &fn ||
            !fn.hasLocalLinkage() || fn.use_empty() || fn.hasAddressTaken())
            return false;
        for (auto* use : fn.users()) {
            auto* call = dyn_cast<CallInst>(use);
            if (!call || call->getCalledFunction() != &fn || call->arg_size() != fn.arg_size())
                return false;
            auto* operand = call->getArgOperand(arg->getArgNo());
            if (none_of(actuals, [&](const Actual& prior) {
                    return prior.entry == &call->getFunction()->getEntryBlock() &&
                           prior.operand == operand;
                }))
                return false;
        }
        return true;
    }

    bool matches(llvm::Instruction& site, bool existing) const {
        auto* value = subject(predicate(site));
        auto* fn = site.getFunction();
        if (!value || llvm::isa<llvm::Constant>(value))
            return false;
        if (test == &site) {
            if (!formal)
                return owner == fn && subject(result) == value;
            if (owner && (owner != fn || original != value))
                return false;
            return actuals.empty() ? owner == fn : dispatch(*fn, value);
        }

        // A new test must come from a consumed direct call. If several
        // calls shared the caller, they must agree on this Boolean.
        if (existing)
            return false;
        bool bound = false;
        for (const auto& prior : actuals) {
            if (prior.entry != &fn->getEntryBlock())
                continue;
            if (prior.call || subject(prior.value) != value)
                return false;
            bound = true;
        }
        return bound;
    }
};

using Origins = llvm::DenseMap<llvm::MDNode*, Origin>;
using namespace llvm;

// A caller can itself disappear after consuming a marked private
// dispatcher. Keep observations local to this invocation of the ordinary
// LLVM pipeline. A tag only locates a possible copy. Its use-def chain,
// owner and the operation that produced the copy must agree as well.
class Copies : public std::enable_shared_from_this<Copies> {
    static constexpr StringLiteral binding = "ebi.copy";
    struct Witness {
        MDNode* source;
        WeakVH owner, test, compare, field;
        CmpInst::Predicate predicate;
        ConstantInt* limit;
        MDNode* stamp{};
        bool testMatches() const {
            auto* br = dyn_cast_or_null<BranchInst>(test);
            auto* cmp = dyn_cast_or_null<ICmpInst>(compare);
            return br && cmp && cmp->getFunction() == owner && br->getFunction() == owner &&
                   br->isConditional() && br->getMetadata("ebi.unpredictable") == source &&
                   br->getCondition() == cmp && cmp->getPredicate() == predicate &&
                   cmp->getOperand(1) == limit;
        }

        bool current() const {
            if (!testMatches() || !field || cast<Instruction>(field)->getFunction() != owner ||
                cast<ICmpInst>(compare)->getOperand(0) != field)
                return false;
            return !stamp || (cast<ICmpInst>(compare)->getMetadata(binding) == stamp &&
                              cast<Instruction>(field)->getMetadata(binding) == stamp);
        }
    };

    struct Event {
        Witness original;
        WeakVH target, call;
    };

    const Origins& origins;
    DenseMap<Value*, SmallVector<MDNode*, 1>> byCaller;
    SmallVector<Witness, 4> known;
    SmallVector<Event, 4> pending;
    SmallPtrSet<MDNode*, 8> stamps;

    static CallInst* onlyCall(Function& fn) {
        if (!fn.hasLocalLinkage() || !fn.hasOneUse() || fn.hasAddressTaken())
            return nullptr;
        auto* call = dyn_cast<CallInst>(*fn.user_begin());
        return call && call->getCalledFunction() == &fn && call->getFunction() != &fn &&
                       call->getModule() == fn.getParent() && !call->isNoInline() &&
                       call->arg_size() == fn.arg_size()
                   ? call
                   : nullptr;
    }

    // Do not attribute an existing test or a second copy to this call.
    static bool fresh(Function& target, MDNode* id, MDNode* stamp = nullptr,
                      const Witness* source = nullptr) {
        return none_of(instructions(target), [&](const Instruction& i) {
            if (source && (&i == source->test || &i == source->compare || &i == source->field))
                return false;
            return i.getMetadata("ebi.unpredictable") == id ||
                   (stamp && i.getMetadata(binding) == stamp);
        });
    }

    // Capture the concrete argument before inlining. The WeakVH for the
    // comparison cannot follow a later substitution of a different test.
    void dispatch(Function& caller) {
        if (!onlyCall(caller))
            return;
        auto candidates = byCaller.find(&caller.getEntryBlock());
        if (candidates == byCaller.end())
            return;
        for (auto* id : candidates->second) {
            const auto& origin = origins.find(id)->second;
            if (origin.actuals.front().entry != &caller.getEntryBlock())
                continue;
            auto* arg = dyn_cast_or_null<Argument>(origin.result);
            if (!arg)
                continue;
            auto& fn = *arg->getParent();
            auto* call = onlyCall(fn);
            if (!call || call->getFunction() != &caller || !origin.dispatch(fn, arg))
                continue;
            auto* cmp = dyn_cast_or_null<ICmpInst>(subject(call->getArgOperand(arg->getArgNo())));
            if (!cmp || cmp->getFunction() != &caller ||
                subject(origin.actuals.front().value) != cmp)
                continue;
            auto* limit = dyn_cast<ConstantInt>(cmp->getOperand(1));
            if (!limit || origin.limit != limit || origin.relation != cmp->getPredicate() ||
                origin.input != cmp->getOperand(0) || !is_contained(origin.comparisons, cmp) ||
                !fresh(caller, id))
                continue;
            for (auto& block : fn) {
                auto* test = dyn_cast<BranchInst>(block.getTerminator());
                if (test && test->getMetadata("ebi.unpredictable") == id &&
                    subject(predicate(*test)) == arg && origin.matches(*test, true))
                    pending.push_back(
                        {{id, &fn, test, cmp, origin.input, cmp->getPredicate(), limit},
                         &caller,
                         call});
            }
        }
    }

    // The comparison object must survive. A scalar replacement must be
    // the precise stored PHI identified before promotion. Jump threading
    // may then split that same PHI into an exact partition of its edges.
    struct Step {
        unsigned index;
        WeakVH stored;
        FieldPartition incoming;
    };
    SmallVector<Step, 1> steps;

    void remember(const Function& fn, bool promotion) {
        for (auto [index, w] : enumerate(known)) {
            if (w.owner != &fn || w.stamp || !w.current())
                continue;
            auto* cmp = cast<ICmpInst>(w.compare);
            auto* load = dyn_cast<LoadInst>(w.field);
            auto* phi = dyn_cast<PHINode>(w.field);
            if (promotion ? !load : !phi)
                continue;
            DominatorTree dom(*cmp->getFunction());
            if (!dom.dominates(cast<Instruction>(w.field), cmp))
                continue;
            Step step{static_cast<unsigned>(index), {}, {}};
            if (promotion)
                step.stored = origins.find(w.source)->second.local.stored(*load, dom);
            if (step.stored || (!promotion && step.incoming.capture(*phi, dom)))
                steps.push_back(std::move(step));
        }
    }

    void recheck(const Function& fn, bool promotion) {
        for (auto& step : steps) {
            auto& w = known[step.index];
            if (w.owner != &fn || !w.testMatches() || w.current())
                continue;
            auto* cmp = cast<ICmpInst>(w.compare);
            auto* phi = dyn_cast<PHINode>(cmp->getOperand(0));
            DominatorTree dom(*cmp->getFunction());
            if (phi && dom.dominates(phi, cmp) && dom.dominates(cmp, cast<Instruction>(w.test)) &&
                (promotion ? (!w.field && step.stored == phi) : step.incoming.matches(*phi, dom)))
                w.field = phi;
            else
                w.test = nullptr;
        }
    }

    // Run after scalar promotion. The original predicate object and
    // consumed branch must still be intact. Track their actual local PHI.
    void bind(Function& fn) {
        if (known.empty() || !onlyCall(fn))
            return;
        // A PHI can feed two marked decisions, even through the same
        // comparison. Count all claims before attaching any witness.
        DenseMap<Value*, unsigned> claims;
        for (const auto& w : known)
            if (w.owner == &fn && w.current())
                ++claims[w.field];
        for (auto& w : known) {
            if (w.owner != &fn || w.stamp || !w.current() || claims.lookup(w.field) != 1)
                continue;
            auto* cmp = cast<ICmpInst>(w.compare);
            auto* phi = dyn_cast<PHINode>(cmp->getOperand(0));
            auto& origin = origins.find(w.source)->second;
            if (!phi || phi->getFunction() != &fn || phi->hasMetadata() || cmp->hasMetadata() ||
                !origin.matches(*cast<Instruction>(w.test), false))
                continue;
            w.field = phi;
            w.stamp = MDNode::getDistinct(fn.getContext(), {});
            stamps.insert(w.stamp);
            cmp->setMetadata(binding, w.stamp);
            phi->setMetadata(binding, w.stamp);
        }
    }

    struct Bind : PassInfoMixin<Bind> {
        std::weak_ptr<Copies> state;
        explicit Bind(std::weak_ptr<Copies> observer) : state(observer) {}
        PreservedAnalyses run(Function& fn, FunctionAnalysisManager&) {
            if (auto observer = state.lock())
                observer->bind(fn);
            return PreservedAnalyses::all();
        }
    };

    static bool watched(StringRef name) {
        return name == InlinerPass::name() || name == LoopFullUnrollPass::name() ||
               name == JumpThreadingPass::name() || name == SROAPass::name();
    }

    static bool contains(const Loop& loop, const Witness& w) {
        return loop.contains(cast<Instruction>(w.test)) &&
               loop.contains(cast<Instruction>(w.compare)) &&
               loop.contains(cast<Instruction>(w.field));
    }

    void before(StringRef name, const Any& unit) {
        pending.clear();
        steps.clear();
        if (name == JumpThreadingPass::name() || name == SROAPass::name()) {
            if (auto* p = any_cast<const Function*>(&unit))
                remember(**p, name == SROAPass::name());
        } else if (name == InlinerPass::name()) {
            auto* p = any_cast<const LazyCallGraph::SCC*>(&unit);
            if (!p || (*p)->size() != 1)
                return;
            auto& caller = (*p)->begin()->getFunction();
            dispatch(caller);
            for (auto& w : known) {
                if (!w.stamp || !w.current())
                    continue;
                auto* call = onlyCall(*cast<Function>(w.owner));
                if (call && call->getFunction() == &caller && fresh(caller, w.source, w.stamp))
                    pending.push_back({w, &caller, call});
            }
        } else if (name == LoopFullUnrollPass::name()) {
            auto* p = any_cast<const Loop*>(&unit);
            if (!p)
                return;
            for (auto& w : known)
                if (w.stamp && w.current() && contains(**p, w) &&
                    fresh(*cast<Function>(w.owner), w.source, w.stamp, &w))
                    pending.push_back({w, w.owner, {}});
        }
    }

    void after(const Event& event, const Loop* loop) {
        auto& w = event.original;
        auto* fn = dyn_cast_or_null<Function>(event.target);
        if (!fn || event.call || (loop && (!w.current() || !contains(*loop, w))))
            return;
        Witness copy{w.source, fn, {}, {}, {}, w.predicate, w.limit, w.stamp};
        if (!w.stamp) {
            copy.compare = w.compare;
            copy.field = w.field;
        }
        for (auto& inst : instructions(*fn)) {
            if (&inst == w.test || &inst == w.compare || &inst == w.field)
                continue;
            if (inst.getMetadata("ebi.unpredictable") == w.source) {
                if (copy.test)
                    return;
                copy.test = &inst;
            }
            if (w.stamp && inst.getMetadata(binding) == w.stamp) {
                if (isa<ICmpInst>(inst) && !copy.compare)
                    copy.compare = &inst;
                else if (isa<PHINode>(inst) && !copy.field)
                    copy.field = &inst;
                else
                    return;
            }
        }
        if (!copy.current() || (loop && (loop->contains(cast<Instruction>(copy.test)) ||
                                         loop->contains(cast<Instruction>(copy.compare)) ||
                                         loop->contains(cast<Instruction>(copy.field)))))
            return;
        if (!w.stamp &&
            !origins.find(w.source)->second.matches(*cast<Instruction>(copy.test), false))
            return;
        known.push_back(copy);
    }

public:
    explicit Copies(const Origins& source) : origins(source) {
        for (const auto& [id, origin] : origins)
            if (origin.formal && origin.actuals.size() == 1 && !origin.comparisons.empty() &&
                origin.limit)
                byCaller[origin.actuals.front().entry].push_back(id);
    }
    void observe(PassBuilder& builder) {
        auto* events = builder.getPassInstrumentationCallbacks();
        if (!events || byCaller.empty())
            return;
        // PassBuilder and its callbacks can outlive this one compilation.
        auto state = weak_from_this();
        builder.registerScalarOptimizerLateEPCallback(
            [state](FunctionPassManager& manager, OptimizationLevel) {
                manager.addPass(Bind(state));
            });
        events->registerBeforeNonSkippedPassCallback([state](StringRef name, Any unit) {
            if (!watched(name))
                return;
            if (auto observer = state.lock())
                observer->before(name, unit);
        });
        events->registerAfterPassCallback(
            [state](StringRef name, Any unit, const PreservedAnalyses&) {
                if (!watched(name))
                    return;
                if (auto observer = state.lock()) {
                    if (name == JumpThreadingPass::name() || name == SROAPass::name())
                        if (auto* f = any_cast<const Function*>(&unit))
                            observer->recheck(**f, name == SROAPass::name());
                    observer->steps.clear();
                    auto* loop = any_cast<const Loop*>(&unit);
                    auto* scc = any_cast<const LazyCallGraph::SCC*>(&unit);
                    for (auto& event : observer->pending) {
                        if (loop && name == LoopFullUnrollPass::name() &&
                            event.original.owner == event.target)
                            observer->after(event, *loop);
                        if (scc && name == InlinerPass::name() && (*scc)->size() == 1 &&
                            event.target == &(*scc)->begin()->getFunction() &&
                            event.original.owner != event.target)
                            observer->after(event, nullptr);
                    }
                    observer->pending.clear();
                }
            });
        events->registerAfterPassInvalidatedCallback([state](StringRef, const PreservedAnalyses&) {
            if (auto observer = state.lock()) {
                observer->pending.clear();
                observer->steps.clear();
            }
        });
    }
    SmallPtrSet<Value*, 8> finish(Module& module) const {
        SmallPtrSet<Value*, 8> live;
        if (stamps.empty())
            return live;
        SmallPtrSet<Instruction*, 16> expected;
        SmallPtrSet<MDNode*, 8> invalid;
        DenseMap<MDNode*, MDNode*> sites;
        for (auto& w : known)
            if (w.stamp && w.current()) {
                sites.try_emplace(w.source, w.stamp);
                live.insert(w.test);
                expected.insert(cast<Instruction>(w.compare));
                expected.insert(cast<Instruction>(w.field));
            }
        for (auto& fn : module)
            for (auto& inst : instructions(fn)) {
                if (!inst.hasMetadata())
                    continue;
                if (auto* id = sites.lookup(inst.getMetadata("ebi.unpredictable"));
                    id && !live.contains(&inst))
                    invalid.insert(id);
                auto* stamp = inst.getMetadata(binding);
                if (stamps.contains(stamp)) {
                    if (!expected.contains(&inst))
                        invalid.insert(stamp);
                    inst.setMetadata(binding, nullptr);
                }
            }
        for (auto& w : known)
            if (invalid.contains(w.stamp))
                live.erase(w.test);
        return live;
    }
};
} // namespace

bool FieldPartition::edges(llvm::PHINode& phi, const llvm::DominatorTree& dom,
                           std::vector<Entry>& rows) {
    using namespace llvm;
    SmallPtrSet<BasicBlock*, 8> seen;
    auto* dest = phi.getParent();
    if (pred_size(dest) != phi.getNumIncomingValues() || !dom.isReachableFromEntry(dest))
        return false;
    for (auto& use : phi.incoming_values()) {
        auto* pred = phi.getIncomingBlock(use);
        auto* br = dyn_cast<BranchInst>(pred->getTerminator());
        if (!br || !seen.insert(pred).second || !dom.isReachableFromEntry(pred) ||
            dom.dominates(dest, pred) ||
            (br->isConditional() && br->getSuccessor(0) == br->getSuccessor(1)) ||
            !dom.dominates(use.get(), use))
            return false;
        unsigned edge = br->getSuccessor(0) == dest ? 0 : 1;
        if (edge >= br->getNumSuccessors() || br->getSuccessor(edge) != dest)
            return false;
        rows.push_back({pred, br, predicate(*br), use.get(), edge});
    }
    return true;
}

bool FieldPartition::capture(llvm::PHINode& phi, const llvm::DominatorTree& dom) {
    prior.clear();
    original = edges(phi, dom, prior) ? &phi : nullptr;
    return original;
}

bool FieldPartition::matches(llvm::PHINode& phi, const llvm::DominatorTree& dom) const {
    using namespace llvm;
    std::vector<Entry> incoming;
    if (!original || original == &phi || !edges(phi, dom, incoming) || incoming.size() != 2)
        return false;
    std::vector<Entry> parts;
    bool found = false;
    for (auto& item : incoming) {
        auto* part = dyn_cast<PHINode>(item.value);
        if (!part || part->getParent() != item.block || !edges(*part, dom, parts))
            return false;
        found |= original == part;
    }
    if (!found || parts.size() != prior.size())
        return false;
    DenseMap<Value*, const Entry*> entries;
    for (auto& e : parts)
        if (!entries.try_emplace(e.block, &e).second)
            return false;
    for (auto& e : prior) {
        auto* now = entries.lookup(e.block);
        if (!now || now->terminator != e.terminator || now->condition != e.condition ||
            now->edge != e.edge || now->value != e.value)
            return false;
        entries.erase(e.block);
    }
    return true;
}

llvm::Instruction* ConditionalInputs::Decision::current() const {
    auto* site = llvm::dyn_cast_or_null<llvm::Instruction>(test);
    if (!site || site->getFunction() != owner || !input || predicate(*site) != input)
        return nullptr;
    if (limit) {
        auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(input);
        if (!cmp || cmp->getPredicate() != relation || !field || cmp->getOperand(0) != field ||
            cmp->getOperand(1) != limit)
            return nullptr;
    }
    return site;
}

// This private token is issued by checked Ebi lowering. A serialized IR
// annotation or a generic LLVM predictability hint cannot supply it.
void ConditionalInputs::mark(llvm::Instruction& decision) {
    if (!token)
        token = llvm::MDNode::getDistinct(decision.getContext(), {});
    decision.setMetadata("ebi.unpredictable", token);
    decisions.push_back({&decision, decision.getFunction(), predicate(decision)});
}

// LLVM may retain the annotation on a branch while changing its condition,
// for example when merging two adjacent guards. Use a private ID for each
// decision during the pipeline and independently track its SSA result.
void ConditionalInputs::optimize(llvm::Module& module, llvm::function_ref<void()> pipeline,
                                 llvm::PassBuilder* builder) {
    using namespace llvm;
    if (empty())
        return pipeline();

    DenseMap<MDNode*, Decision> restricted;
    Origins origins;
    SmallPtrSet<Function*, 8> callers;
    for (const auto& decision : decisions) {
        auto* test = decision.current();
        if (!test || test->getMetadata("ebi.unpredictable") != token)
            continue;
        auto* id = MDNode::getDistinct(module.getContext(), {});
        test->setMetadata("ebi.unpredictable", id);
        origins.try_emplace(id, test, subject(decision.input), callers);
        if (decision.limit)
            restricted.try_emplace(id, decision);
    }

    // An inlined copy can only introduce a new test at a consumed
    // call. An existing unrelated branch must never inherit its authority.
    SmallVector<WeakVH> oldTests;
    for (auto* caller : callers)
        for (auto& block : *caller)
            oldTests.emplace_back(block.getTerminator());

    decisions.clear();
    auto copies = std::make_shared<Copies>(origins);
    if (builder && !callers.empty())
        copies->observe(*builder);
    pipeline();
    auto live = copies->finish(module);

    SmallPtrSet<Value*, 16> existing;
    for (const auto& test : oldTests)
        if (test)
            existing.insert(test);

    for (auto& fn : module)
        for (auto& inst : instructions(fn)) {
            if (!inst.hasMetadata())
                continue;
            auto it = origins.find(inst.getMetadata("ebi.unpredictable"));
            if (it == origins.end())
                continue;
            inst.setMetadata("ebi.unpredictable", token);
            if (auto prior = restricted.find(it->first); prior != restricted.end()) {
                if (prior->second.current() == &inst)
                    decisions.push_back(prior->second);
            } else if (it->second.matches(inst, existing.contains(&inst))) {
                decisions.push_back({&inst, &fn, predicate(inst)});
            } else if (live.contains(&inst)) {
                auto* cmp = cast<ICmpInst>(predicate(inst));
                decisions.push_back({&inst, &fn, cmp, cmp->getOperand(0),
                                     cast<ConstantInt>(cmp->getOperand(1)), cmp->getPredicate()});
            }
        }
}

bool ConditionalInputs::selected(const llvm::BranchInst& branch, bool fields) const {
    if (!token || branch.getMetadata("ebi.unpredictable") != token ||
        llvm::none_of(decisions, [&](const auto& item) {
            return (!item.limit || fields) && item.current() == &branch;
        }))
        return false;
    llvm::SmallVector<std::pair<unsigned, llvm::MDNode*>, 2> metadata;
    branch.getAllMetadata(metadata);
    for (auto [kind, node] : metadata) {
        if (kind == branch.getContext().getMDKindID("ebi.unpredictable"))
            continue;
        // Frequencies describe the removed branch. Profile counters remain
        // real operations in the arms and must still pass the effect check.
        if (kind != llvm::LLVMContext::MD_prof || !llvm::hasValidBranchWeightMD(branch))
            return false;
    }
    return true;
}

} // namespace ebi::aot
