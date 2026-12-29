#include "record_reuse_ir.hpp"

#include "integer_domain.hpp"
#include "lower.hpp"
#include "record_reuse_ir_detail.hpp"

#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>

#include <algorithm>

namespace ebi::aot {
namespace {
using namespace record_ir;
using Block = llvm::BasicBlock;
using Tree = llvm::DominatorTree;
using Index = std::optional<unsigned>;
using Fields = std::vector<Index>;
using Arms = std::array<Fields, 2>;

const Value* incoming(const Value* v) {
    auto* phi = llvm::dyn_cast<llvm::PHINode>(v);
    return phi && phi->getNumIncomingValues() == 1 ? phi->getIncomingValue(0) : v;
}

// ABI boolean arguments are i8. Check the original operation and operands
// when the two independently evaluated selectors are not the same SSA value.
bool sameSelector(const Value* left, const Value* right) {
    if (left == right)
        return true;
    auto* a = llvm::dyn_cast<llvm::ZExtInst>(left);
    auto* b = llvm::dyn_cast<llvm::ZExtInst>(right);
    if (!a || !b || !a->getSrcTy()->isIntegerTy(1) || !b->getSrcTy()->isIntegerTy(1))
        return false;
    auto* x = a->getOperand(0);
    auto* y = b->getOperand(0);
    if (x == y)
        return true;
    auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(x);
    return cmp && cmp->isEquality() && llvm::isa<llvm::ICmpInst>(y) &&
           cmp->isIdenticalTo(llvm::cast<llvm::ICmpInst>(y));
}

bool boolean(const Value* condition, const Value* subject) {
    if (condition == subject)
        return true;
    auto* trunc = llvm::dyn_cast<llvm::TruncInst>(condition);
    return trunc && trunc->getDestTy()->isIntegerTy(1) && incoming(trunc->getOperand(0)) == subject;
}

// Recover the boolean selecting this block from a dominating edge. Clauses
// may appear in either order and lower to a branch or a switch.
Index arm(const Tree& dom, const Block* block, const Value* subject) {
    if (!dom.isReachableFromEntry(block))
        return {};
    for (auto* parent = dom.getNode(block); parent; parent = parent->getIDom()) {
        auto* from = parent->getBlock();
        auto selected = [&](const Block* to) {
            return dom.dominates(llvm::BasicBlockEdge(from, to), block);
        };
        auto* term = from->getTerminator();
        if (auto* sw = llvm::dyn_cast<llvm::SwitchInst>(term);
            sw && sw->getCondition()->getType()->isIntegerTy(1) &&
            boolean(sw->getCondition(), subject)) {
            for (auto c : sw->cases())
                if (selected(c.getCaseSuccessor()))
                    return !c.getCaseValue()->isZero();
        }
        auto* branch = llvm::dyn_cast<llvm::BranchInst>(term);
        if (!branch || !branch->isConditional())
            continue;
        auto* test = branch->getCondition();
        bool invert = false;
        if (!boolean(test, subject)) {
            auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(test);
            if (!cmp || !cmp->isEquality() || !cmp->getOperand(0)->getType()->isIntegerTy(1))
                continue;
            unsigned literal = llvm::isa<llvm::ConstantInt>(cmp->getOperand(0)) ? 0 : 1;
            auto* bit = llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(literal));
            if (!bit || !boolean(cmp->getOperand(1 - literal), subject))
                continue;
            invert = (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ) == bit->isZero();
        }
        for (unsigned i = 0; i < 2; ++i)
            if (selected(branch->getSuccessor(i)))
                return (i == 0) != invert;
    }
    return {};
}

Index read(const Value* value, const Value* base, Struct* type) {
    auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
    if (!load || !load->isSimple())
        return {};
    auto pos = field(load->getPointerOperand(), base, type);
    if (!pos || load->getType() != type->getElementType(*pos))
        return {};
    return pos;
}

bool loadsOnly(const Value* base, Struct* type) {
    return accesses(*base, type,
                    [](const auto* op, const auto*) { return llvm::isa<llvm::LoadInst>(op); });
}

// For each selector, trace a reader result to its input field. For a writer,
// an empty entry means a direct load of that very same destination position.
// Every other entry must be a direct projection from the provided payload.
bool mappings(IR& fn, const Groups& groups, Struct* table, Struct* payload, unsigned selector,
              unsigned input, Index data, Arms& fields) {
    if (groups.size() != 2 || !loadsOnly(fn.getArg(1 + input), table) ||
        (data && !loadsOnly(fn.getArg(1 + *data), payload)))
        return false;
    Tree dom(fn);
    for (const auto& group : groups) {
        auto which = arm(dom, group.front()->getParent(), fn.getArg(1 + selector));
        if (!which || !fields[*which].empty())
            return false;
        auto& row = fields[*which];
        for (const auto* store : group) {
            auto* v = store->getValueOperand();
            auto old = read(v, fn.getArg(1 + input), table);
            if (data && old == row.size()) {
                row.push_back({});
                continue;
            }
            auto pos = data ? read(v, fn.getArg(1 + *data), payload) : old;
            if (!pos)
                return false;
            row.push_back(pos);
        }
    }
    return true;
}

// Only complete, guarded preparation in a distinct stack temporary can
// supply a payload. Trace each side of a joined value independently.
bool payloadOrigins(const Call& writer, const Call& project, const Value* choice,
                    llvm::AllocaInst& scratch, Struct* type, llvm::ArrayRef<Store*> stores,
                    const Tree& dom, Arms& fields) {
    if (stores.size() != type->getNumElements() ||
        std::count(writer.arg_begin(), writer.arg_end(), &scratch) != 1 ||
        !accesses(scratch, type, [&](const auto* op, const auto*) {
            return op == &writer || llvm::is_contained(stores, op);
        }))
        return false;
    for (unsigned i = 0; i < stores.size(); ++i) {
        auto* store = stores[i];
        if (!writes(*store, scratch, type, i) || !dom.dominates(store, &writer) ||
            !dom.dominates(guard(project)->getSuccessor(0), store->getParent()))
            return false;
        auto* value = store->getValueOperand();
        auto origin = [&](const Value* v) {
            return read(v, project.getArgOperand(0), type);
        };
        auto* phi = llvm::dyn_cast<llvm::PHINode>(value);
        if (!phi) {
            for (auto& row : fields)
                row.push_back(origin(value));
            continue;
        }
        if (phi->getNumIncomingValues() != 2)
            return false;
        for (unsigned j = 0; j < 2; ++j) {
            auto side = arm(dom, phi->getIncomingBlock(j), choice);
            if (!side || fields[*side].size() != i)
                return false;
            fields[*side].push_back(origin(phi->getIncomingValue(j)));
        }
    }
    return true;
}

// Compare the proposed masks with independent SSA evidence from the
// reader, the payload join and the ordinary writer, in that order.
bool masks(const RecordReuseSite& site, const Arms& project, const Arms& payload,
           const Arms& dest) {
    std::set<unsigned> all;
    for (unsigned side = 0; side < 2; ++side)
        for (unsigned which = 0; which < 2; ++which) {
            std::set<unsigned> changed;
            for (unsigned i = 0; i < dest[which].size(); ++i) {
                auto from = dest[which][i];
                if (!from)
                    continue;
                auto projected = payload[side][*from];
                if (!projected || project[which][*projected] != i)
                    changed.insert(i);
            }
            if (changed.empty() || changed != site.chain->writes[side][which])
                return false;
            all.insert(changed.begin(), changed.end());
        }
    return all == site.writes;
}

// The private signature drops the input argument, retaining the slot at
// position zero. The evaluated choice is passed as the final i1.
unsigned position(unsigned arg, unsigned input, bool local) {
    return 1 + arg - (local && arg > input);
}

bool localWriter(IR& fn, const RecordReuseChain& chain, const Groups& groups, Struct* table,
                 Struct* payload, const Arms& dest) {
    auto* choice = fn.getArg(fn.arg_size() - 1);
    auto* selector = fn.getArg(position(chain.selector, chain.input, true));
    auto* data = fn.getArg(position(chain.payload, chain.input, true));
    if (!choice->getType()->isIntegerTy(1) || !loadsOnly(data, payload) || groups.size() != 4 ||
        !accesses(*fn.getArg(0), table,
                  [](const auto* op, const auto*) { return llvm::isa<Store, llvm::LoadInst>(op); }))
        return false;
    Tree dom(fn);
    CommitPaths paths;
    std::set<std::pair<unsigned, unsigned>> covered;
    for (const auto& group : groups) {
        if (!paths.add(group))
            return false;
        auto* block = group.front()->getParent();
        auto side = arm(dom, block, choice), which = arm(dom, block, selector);
        if (!side || !which || !covered.emplace(*side, *which).second)
            return false;
        const auto& changed = chain.writes[*side][*which];
        if (group.size() != changed.size())
            return false;
        unsigned n = 0;
        for (unsigned i : changed) {
            auto* store = group[n++];
            if (i >= dest[*which].size() || !dest[*which][i] ||
                !writes(*store, *fn.getArg(0), table, i) ||
                read(store->getValueOperand(), data, payload) != dest[*which][i])
                return false;
        }
    }
    return paths.complete(fn);
}
} // namespace

bool RecordReuseIR::chain(const RuntimeModule& owner, const llvm::Module& ir,
                          const RecordReuseSite& site, llvm::StructType* table, bool local) const {
    using namespace record_ir;
    const auto& c = *site.chain;
    if (!c.call || !c.project || !c.choice || !c.helper || !c.reader ||
        site.input >= site.callee->inputs.size() || c.helper->inputs.size() != 3 ||
        c.reader->inputs.size() != 2 || c.helper->exported || c.reader->exported ||
        c.helper->checkedExport || c.reader->checkedExport || c.helper->requested ||
        c.reader->requested ||
        std::set<unsigned>{c.input, c.selector, c.payload} != std::set<unsigned>{0, 1, 2} ||
        std::set<unsigned>{c.readerInput, c.readerSelector} != std::set<unsigned>{0, 1} ||
        !sameNativeType(c.helper->inputs[c.input], site.callee->output) ||
        !sameNativeType(c.helper->output, site.callee->output) ||
        !sameNativeType(c.reader->inputs[c.readerInput], site.callee->output) ||
        !flatIntegerRecord(c.reader->output) ||
        !sameNativeType(c.helper->inputs[c.payload], c.reader->output))
        return false;
    auto* parent = ir.getFunction(symbol(owner.name, site.callee->key) + (local ? ".local" : ""));
    auto* get = ir.getFunction(symbol(owner.name, c.reader->key));
    auto* put = ir.getFunction(symbol(owner.name, c.helper->key));
    auto checkedTarget = [&](const RuntimeExpr* node, const RuntimeFunction* fn, bool terminal) {
        return calls.contains({site.callee, node, parent}) && node->op == Op::Call &&
               node->target && node->target->module == owner.name && node->target->key == fn->key &&
               !node->target->checked && !node->target->external &&
               node->args.size() == fn->inputs.size() && node->tail == terminal && !node->stack &&
               !node->gc;
    };
    if (!checkedTarget(c.project, c.reader, false) || !checkedTarget(c.call, c.helper, true))
        return false;
    auto* implementation = local ? ir.getFunction(recordWriterSymbol(owner.name, c)) : put;
    if (!parent || parent->arg_size() != site.callee->inputs.size() + !local || !get || !put ||
        !implementation || !get->hasLocalLinkage() || !put->hasLocalLinkage() ||
        !implementation->hasLocalLinkage() || get->arg_size() != 3 || put->arg_size() != 4 ||
        implementation->arg_size() != 4 || !commits.contains(get) || !commits.contains(put) ||
        !commits.contains(implementation))
        return false;
    auto* project = calls.at({site.callee, c.project, parent});
    auto* writer = calls.at({site.callee, c.call, parent});
    auto choice = choices.find({site.callee, c.choice, parent});
    auto arg = arguments.find({{site.callee, c.call, parent}, c.payload});
    auto* base = parent->getArg(local ? 0 : 1 + site.input);
    if (!project || !writer || project->getCalledFunction() != get ||
        writer->getCalledFunction() != implementation || project->arg_size() != 3 ||
        writer->arg_size() != 4 || incoming(project->getArgOperand(1 + c.readerInput)) != base ||
        incoming(writer->getArgOperand(local ? 0 : 1 + c.input)) != base ||
        !sameSelector(project->getArgOperand(1 + c.readerSelector),
                      writer->getArgOperand(position(c.selector, c.input, local))) ||
        choice == choices.end() || c.choice->op != Op::Case || !choice->second ||
        !choice->second->getType()->isIntegerTy(1) || arg == arguments.end() || !guard(*project) ||
        project->isTailCall() || writer->isTailCall())
        return false;
    auto* scratch = llvm::dyn_cast<llvm::AllocaInst>(
        writer->getArgOperand(position(c.payload, c.input, local)));
    auto* origin = llvm::dyn_cast<llvm::AllocaInst>(project->getArgOperand(0));
    auto* small = scratch ? llvm::dyn_cast<Struct>(scratch->getAllocatedType()) : nullptr;
    if (!origin || !scratch || origin == scratch || !matches(*scratch, small, c.reader->output) ||
        !matches(*origin, small, c.reader->output) || !received(*project, small) ||
        !definition(*get, small, commits.at(get)) || !definition(*put, table, commits.at(put)))
        return false;

    Tree dom(*parent);
    Arms projections, payload, dest;
    if (!dom.isReachableFromEntry(writer->getParent()) ||
        !mappings(*get, commits.at(get), table, small, c.readerSelector, c.readerInput, {},
                  projections) ||
        !mappings(*put, commits.at(put), table, small, c.selector, c.input, c.payload, dest) ||
        !payloadOrigins(*writer, *project, choice->second, *scratch, small, arg->second, dom,
                        payload) ||
        !masks(site, projections, payload, dest))
        return false;
    if (!accesses(*base, table, [&](const llvm::Instruction* op, const Value* ptr) {
            if (auto* call = llvm::dyn_cast<Call>(op))
                return call == writer || reader(*call, ptr, table);
            return llvm::isa<llvm::LoadInst>(op);
        }))
        return false;
    if (!local) {
        auto* result = llvm::dyn_cast<llvm::AllocaInst>(writer->getArgOperand(0));
        if (!result || !matches(*result, table, site.callee->output) || !received(*writer, table) ||
            !commits.contains(parent) || commits.at(parent).size() != 1 ||
            !definition(*parent, table, commits.at(parent), nullptr, false, arg->second))
            return false;
        const auto& final = commits.at(parent).front();
        for (unsigned i = 0; i < final.size(); ++i)
            if (read(final[i]->getValueOperand(), result, table) != i)
                return false;
        return true;
    }

    // The caller cannot inspect the newly written result, fail, or perform
    // cleanup after the writer. Its only normal action is status delivery.
    auto* ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(writer->getNextNode());
    if (!writer->isNoTailCall() || !ret || ret->getReturnValue() != writer ||
        writer->getArgOperand(3) != choice->second || writer->hasFnAttr(llvm::Attribute::Memory) ||
        writer->getAttributes().getParamAttrs(0).hasAttributes() ||
        !localWriter(*implementation, c, commits.at(implementation), table, small, dest))
        return false;
    CommitPaths paths;
    paths.permitted.insert(arg->second.begin(), arg->second.end());
    return paths.complete(*parent, writer);
}
} // namespace ebi::aot
