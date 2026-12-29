#include "../projections.hpp"
#include "../runtime/ebi_runtime.h"
#include "cell_segments.hpp"
#include "ebi/heap.hpp"
#include "ebi/layout.hpp"
#include "lower.hpp"
#include "resource_specialization.hpp"
#include "update_model.hpp"

#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>

#include <algorithm>

namespace ebi::aot {
namespace {
struct Format {
    std::string operation, identity, shape;
    uint64_t size{};
    unsigned alignment{};
    auto operator<=>(const Format&) const = default;
};

using SitePath = std::vector<unsigned>;
using Expansions = std::map<std::pair<std::string, Key>, const RuntimeFunction*>;
struct Site {
    std::string function;
    Loc loc;
    Format format;
    bool finalizer{};
    unsigned binding{};
    std::vector<SitePath> releases;
    std::map<const llvm::BasicBlock*, const llvm::CallBase*> blocks;
};

// Reconstruct which checked body executes at each Apply. A Lambda only
// captures its lexical environment here. Counting its operations at the
// definition would miss repeated calls and invent work when it is skipped.
struct TracedValue;
using Scope = std::map<unsigned, TracedValue>;
struct TracedValue {
    using Bodies = std::map<const RuntimeExpr*, Scope>;
    Bodies bodies;
    std::map<Projection, TracedValue> fields;
    bool handle{};

    bool empty() const { return !handle && bodies.empty() && fields.empty(); }
    // Unexpanded calls and native parameters can still supply a checked
    // handle. Preserve the type path when no more precise source exists.
    void addHandles(const Ty& t) {
        if (!resourceType(t))
            return;
        if (modeType(t))
            addHandles(t->args.front());
        else if (t->kind == K::Union) {
            for (const auto& arm : t->args)
                addHandles(arm);
        } else if (t->kind == K::Product) {
            for (unsigned i = 0; i < t->args.size(); ++i)
                if (resourceType(t->args[i]))
                    fields[tuplePosition(t, i)].addHandles(t->args[i]);
        } else if (resourceHandle(t))
            handle = true;
    }
    void mergeBodies(const Bodies& others) {
        for (const auto& [body, captures] : others) {
            auto& scope = bodies[body];
            for (const auto& [binding, value] : captures)
                scope[binding].merge(value);
        }
    }
    void merge(const TracedValue& other) {
        handle |= other.handle;
        mergeBodies(other.bodies);
        for (const auto& [position, field] : other.fields)
            fields[position].merge(field);
    }
    void visit(const auto& each, Path prefix = {}) const {
        if (handle || !bodies.empty())
            each(prefix, *this);
        for (const auto& [step, field] : fields) {
            prefix.push_back(step);
            field.visit(each, prefix);
            prefix.pop_back();
        }
    }

    // Reconstruct the active fields from checked types, independently
    // of the LLVM column layout used by specialization.
    TracedValue narrowed(const Ty& type) const {
        if (fields.empty())
            return *this;
        TracedValue out;
        visit([&](Path path, const TracedValue& value) {
            if (!refinePath(type, path))
                return;
            auto* slot = &out;
            for (const auto& step : path)
                slot = &slot->fields[step];
            slot->handle |= value.handle;
            slot->mergeBodies(value.bodies);
        });
        return out;
    }

    TracedValue get(const Projection& position) const {
        TracedValue result;
        for (const auto& [source, field] : fields)
            if (compatibleProjections(source, position))
                result.merge(field);
        return result;
    }
};

struct Trace {
    std::map<SitePath, Site>& sites;
    std::string name;
    unsigned wordBits;
    const Expansions& expanded;
    SitePath path;
    std::set<std::pair<unsigned, unsigned>> expanding;
    std::vector<SitePath> releases;

    SitePath at(unsigned id) const {
        auto key = path;
        key.push_back(id);
        return key;
    }

    void bind(const RuntimeNode& pat, const TracedValue& arg, Scope& env) {
        if (arg.empty())
            return;
        if (pat->op == Op::Var && pat->binding) {
            if (!pat->type || resourceType(pat->type) || contains(pat->type, K::Fun) ||
                contains(pat->type, K::Var) || pat->type->kind == K::Any)
                env[pat->binding].merge(arg);
        } else if (pat->op == Op::Match) {
            for (auto& item : pat->args)
                bind(item, arg, env);
        } else if (pat->op == Op::Tuple) {
            for (unsigned i = 0; i < pat->args.size(); ++i)
                bind(pat->args[i], arg.get(tuplePosition(*pat, i)), env);
        }
    }

    TracedValue rows(const RuntimeClauses& clauses, const std::vector<TracedValue>& inputs,
                     const Scope& outer, bool finalizer, const RuntimeExpr* join = nullptr,
                     Scope* published = nullptr) {
        TracedValue result;
        for (size_t n = 0; n < clauses.size(); ++n) {
            auto& row = clauses[n];
            auto env = outer;
            for (size_t i = 0; i < std::min(inputs.size(), row.patterns.size()); ++i)
                bind(row.patterns[i], inputs[i], env);
            TracedValue last;
            for (auto& e : row.body)
                last = evaluate(e, env, finalizer);
            result.merge(last);
            if (join && published) {
                for (auto& item : join->merges)
                    if (auto it = item.inputs.find(n); it != item.inputs.end())
                        (*published)[item.binding].merge(env[it->second]);
            }
        }
        return result;
    }

    TracedValue invoke(const RuntimeNode& e, const RuntimeExpr* ref, const Scope& captures,
                       const std::vector<TracedValue>& operands, bool finalizer) {
        const RuntimeClauses* clauses{};
        bool literalState = false;
        Scope env;
        if (ref->op == Op::Lambda) {
            clauses = &ref->clauses;
            env = captures;
        } else if (ref->target && !ref->target->external) {
            auto callee = expanded.find({ref->target->module, ref->target->key});
            if (callee == expanded.end())
                return {};
            literalState = inlineCallbackBody(*callee->second);
            clauses = &callee->second->clauses;
        } else
            return {};
        // Nested binds can invoke different continuations at the same
        // static Apply in bind/2. A cycle also requires the same target.
        auto frame = std::pair{e->valueId, ref->valueId};
        if (!expanding.insert(frame).second)
            fail(e->loc, "E_CELL_ARTIFACT: recursive resource expansion");
        path.push_back(e->valueId);
        SpecializedInputs supplied(operands.size());
        for (size_t i = 0; i < operands.size(); ++i)
            operands[i].visit([&](const Path& fields, const TracedValue& value) {
                if (value.handle)
                    supplied[i].handles.push_back(fields);
                if (!value.bodies.empty())
                    supplied[i].callbacks.push_back(fields);
            });
        auto reduced = specializedRows(e, *clauses, supplied, literalState);
        auto result = rows(reduced ? *reduced : *clauses, operands, env, finalizer);
        path.pop_back();
        expanding.erase(frame);
        return result;
    }

    TracedValue evaluate(const RuntimeNode& e, Scope& env, bool finalizer) {
        auto value = expression(e, env, finalizer);
        if (value.empty())
            value.addHandles(e->type);
        return value;
    }

    TracedValue expression(const RuntimeNode& e, Scope& env, bool finalizer) {
        if (e->op == Op::Var) {
            auto it = env.find(e->binding);
            return it == env.end() ? TracedValue{} : it->second.narrowed(e->type);
        }
        if (e->op == Op::Ref || e->op == Op::Lambda) {
            TracedValue result;
            auto& captures = result.bodies[e.get()];
            for (auto id : e->captures)
                if (env.contains(id))
                    captures.emplace(id, env.at(id));
            return result;
        }
        if (e->op == Op::Match) {
            auto value = evaluate(e->args[1], env, finalizer);
            bind(e->args[0], value, env);
            return value;
        }
        if (e->op == Op::Call && !e->target && e->module == "ebi_heap") {
            auto t = heapPayload(e->type, e->args.front()->type, e->text == "alloc");
            if (!t)
                fail(e->loc, "E_CELL_ARTIFACT: missing checked payload");
            auto layout = solveLayout(t, layoutAbi(wordBits), e->loc);
            Format f{e->text, heapIdentity(t), heapShape(t), layout.size.get_ui(),
                     layout.alignment};
            auto& first = e->args.front();
            auto binding = e->text != "alloc" && first->op == Op::Var ? first->binding : 0;
            Site site{name, e->loc, std::move(f), finalizer, binding, releases, {}};
            if (!e->valueId || !sites.emplace(at(e->valueId), std::move(site)).second)
                fail(e->loc, "E_CELL_ARTIFACT: missing or duplicated operation identity");
        }
        // A leading free of a bound owner cannot be bypassed by an
        // exception while evaluating the finalizer or its argument.
        unsigned release = 0;
        if (e->op == Op::Try && e->args.size() == 3 && !e->args[2]->args.empty()) {
            auto& first = e->args[2]->args.front();
            if (first->op == Op::Call && !first->target && first->module == "ebi_heap" &&
                first->text == "free" && first->args.front()->op == Op::Var)
                release = first->valueId;
        }
        std::vector<TracedValue> args;
        for (size_t i = 0; i < e->args.size(); ++i) {
            if (release && i < 2)
                releases.push_back(at(release));
            args.push_back(evaluate(e->args[i], env, finalizer || (e->op == Op::Try && i == 2)));
            if (release && i < 2)
                releases.pop_back();
        }
        if (e->op == Op::Call && e->target)
            return invoke(e, e.get(), {}, args, finalizer);
        if (e->op == Op::Apply) {
            auto receiver = std::move(args.front());
            args.erase(args.begin());
            // A local choice has one checked expansion per possible
            // target. The arguments above are shared by all arms.
            TracedValue result;
            std::set<Expansions::key_type> named;
            for (const auto& [ref, captures] : receiver.bodies) {
                // Different occurrences of fun m:f/n denote one target.
                // Lambdas retain distinct capture environments by site.
                if (ref->op == Op::Ref && ref->target &&
                    !named.emplace(ref->target->module, ref->target->key).second)
                    continue;
                result.merge(invoke(e, ref, captures, args, finalizer));
            }
            return result;
        }
        if (e->op == Op::Tuple) {
            TracedValue result;
            for (unsigned i = 0; i < args.size(); ++i)
                if (!args[i].empty())
                    result.fields.emplace(tuplePosition(*e, i), std::move(args[i]));
            return result;
        }
        if (e->op == Op::Call && !e->target && e->text == "element" && args.size() == 2 &&
            e->args[0]->type && e->args[0]->type->kind == K::Integer) {
            auto index = lower(e->args[0]->type);
            if (index && *index > 0 && index->fits_uint_p())
                return args[1].get({static_cast<unsigned>(index->get_ui() - 1)});
        }
        if (e->op == Op::Block && !args.empty())
            return std::move(args.back());
        if (e->op == Op::Try) {
            // The protected expression (or its of clauses) and any
            // handler may deliver a callback. The after block has effects
            // but its value never reaches a subsequent application.
            if (release)
                releases.push_back(at(release));
            auto result = e->clauses.empty() ? std::move(args.front())
                                             : rows(e->clauses, args, env, finalizer);
            if (release)
                releases.pop_back();
            result.merge(args.at(1));
            return result;
        }
        if (!e->clauses.empty()) {
            auto outer = env;
            return rows(e->clauses, args, outer, finalizer, e.get(), &env);
        }
        return {};
    }
};

// A finalizer is emitted on the normal continuation and on unwind edges.
// The copies for a single syntactic operation must be mutually exclusive.
// Check actual control flow, independently of block names and JSON reports.
void checkCopies(unsigned id, const Site& site) {
    if (site.blocks.empty())
        fail(site.loc, "E_CELL_ARTIFACT: missing cell operation v" + std::to_string(id));
    if (site.blocks.size() == 1)
        return;
    auto reject = [&] {
        fail(site.loc, "E_CELL_ARTIFACT: repeated cell operation v" + std::to_string(id));
    };
    if (!site.finalizer)
        reject();
    std::set<const llvm::BasicBlock*> visited;
    std::vector<const llvm::BasicBlock*> work;
    for (auto& [block, _] : site.blocks)
        work.push_back(block);
    while (!work.empty()) {
        auto* block = work.back();
        work.pop_back();
        for (auto* next : llvm::successors(block)) {
            if (site.blocks.contains(next))
                reject();
            if (visited.insert(next).second)
                work.push_back(next);
        }
    }
}

// Starting at a protected operation, no return (including an exception
// status) may be reachable without executing the unconditional release.
void checkRelease(const Site& use, unsigned id, const Site& release) {
    auto index = use.format.operation == "load" || use.format.operation == "take" ? 2u : 1u;
    for (auto& [start, call] : use.blocks) {
        std::set<const llvm::BasicBlock*> visited;
        std::vector<const llvm::BasicBlock*> work{start};
        while (!work.empty()) {
            auto* block = work.back();
            work.pop_back();
            if (!visited.insert(block).second)
                continue;
            auto it = release.blocks.find(block);
            if (it != release.blocks.end() && (block != start || call->comesBefore(it->second))) {
                if (use.binding && use.binding == release.binding &&
                    call->getArgOperand(index) != it->second->getArgOperand(1))
                    fail(release.loc,
                         "E_CELL_ARTIFACT: wrong owner in after v" + std::to_string(id));
                continue;
            }
            if (llvm::succ_empty(block))
                fail(release.loc, "E_CELL_ARTIFACT: exit skips after v" + std::to_string(id));
            for (auto* next : llvm::successors(block))
                work.push_back(next);
        }
    }
}

unsigned siteId(const llvm::CallBase& call) {
    auto* id = call.getMetadata("ebi.cell");
    if (!id || id->getNumOperands() != 1)
        return 0;
    auto* number = llvm::mdconst::dyn_extract_or_null<llvm::ConstantInt>(id->getOperand(0));
    return number && number->getBitWidth() == 32 ? number->getZExtValue() : 0;
}

// Recompute the correspondence from the checked runtime tree and the actual
// immutable operands passed to the runtime. Ignore reports and global names.
Format inspect(const llvm::CallBase& call, llvm::StringRef op, const Loc& loc) {
    auto require = [&](bool ok) {
        if (!ok)
            fail(loc, "E_CELL_ARTIFACT: invalid descriptor or ABI for cell_" + op.str());
    };
    bool read = op == "load" || op == "take";
    bool write = op == "store";
    bool alloc = op == "alloc";
    require(read || write || alloc || op == "free");
    unsigned count = (read || write || alloc) ? 4 : 3;
    require(call.arg_size() == count && call.getType()->isIntegerTy(32) &&
            call.getCallingConv() == llvm::CallingConv::C && !call.getFunctionType()->isVarArg());
    for (unsigned i = 0; i < count; ++i) {
        auto* type = call.getArgOperand(i)->getType();
        require(!alloc && i == (read ? 2u : 1u) ? type->isIntegerTy(64) : type->isPointerTy());
    }
    auto* data = llvm::dyn_cast<llvm::GlobalVariable>(call.getArgOperand(read ? 3 : 2));
    require(data && data->isConstant() && data->hasLocalLinkage() && data->hasInitializer());
    auto* desc = llvm::dyn_cast<llvm::ConstantStruct>(data->getInitializer());
    require(desc && desc->getNumOperands() == 5 && !desc->getType()->isPacked());
    auto number = [&](unsigned i) {
        auto* n = llvm::dyn_cast<llvm::ConstantInt>(desc->getOperand(i));
        require(n && n->getBitWidth() == (i == 2 ? 64u : 32u));
        return n->getZExtValue();
    };
    auto text = [&](unsigned i) {
        auto* s = llvm::dyn_cast<llvm::GlobalVariable>(desc->getOperand(i));
        llvm::StringRef bytes;
        require(s && s->isConstant() && s->hasLocalLinkage() &&
                llvm::getConstantStringInfo(s, bytes, false) &&
                bytes.consume_back(llvm::StringRef("\0", 1)) && !bytes.contains('\0'));
        return bytes.str();
    };
    require(number(0) == EBI_RT_CELL_ABI);
    return {op.str(), text(3), text(4), number(2), static_cast<unsigned>(number(1))};
}
} // namespace

bool update::Claim::matches(const llvm::CallInst& call) const {
    auto format = inspect(call, "store", location());
    return write.write && siteId(call) == write.write && format.identity == write.identity &&
           format.shape == shape && format.size == bytes && format.alignment == alignment;
}

bool auditCells(const RuntimeProgram& program, const llvm::Module& ir, bool optimized,
                const LoweringOptions& options) {
    const bool specializeMonads = options.layout && options.normalize;
    // Reconstruct every static invocation from checked calls. A single
    // source operation in two specializations must occur once in each,
    // even when both invocations are inside the same native function.
    Expansions expanded;
    for (auto& module : program.modules)
        for (auto& fn : module.functions)
            if (specializeResource(fn) ||
                specializeOperation(fn, specializeMonads, options.allowInline) ||
                (!fn.exported && !fn.requested && inlineCallbackBody(fn)))
                expanded.emplace(std::pair{module.name, fn.key}, &fn);
    std::map<SitePath, Site> sites;
    for (auto& module : program.modules)
        for (auto& fn : module.functions)
            if (!expanded.contains({module.name, fn.key}))
                Trace{sites, symbol(module.name, fn.key), program.wordBits, expanded}.rows(
                    fn.clauses, {}, {}, false);
    std::set<Format> formats;
    for (auto& [_, site] : sites)
        formats.insert(site.format);
    CellSegments segments;
    if (!optimized && !sites.empty() && needsMailbox(program))
        segments = cellSegments(program, ir);
    for (const auto& fn : ir)
        for (auto& inst : llvm::instructions(fn)) {
            auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
            if (!call)
                continue;
            auto* target = call->getCalledFunction();
            auto op = target ? target->getName() : llvm::StringRef();
            bool cell = op.consume_front("ebi_rt_v1_cell_");
            if (!cell && !call->getMetadata("ebi.cell"))
                continue;
            unsigned id = siteId(*call);
            SitePath path;
            if (auto* trace = call->getMetadata("ebi.cell.path")) {
                for (const auto& operand : trace->operands()) {
                    auto* n = llvm::mdconst::dyn_extract_or_null<llvm::ConstantInt>(operand);
                    path.push_back(n && n->getBitWidth() == 32 ? n->getZExtValue() : 0);
                }
            }
            path.push_back(id);
            auto* site = sites.contains(path) ? &sites.at(path) : nullptr;
            auto& loc = site ? site->loc : program.modules.front().loc;
            auto reject = [&] {
                fail(loc,
                     "E_CELL_ARTIFACT: changed cell operation or layout at v" + std::to_string(id));
            };
            if (!cell || !target->isDeclaration())
                reject();
            auto actual = inspect(*call, op, loc);
            // Optimization can inline, merge or delete calls. If a merge
            // discards attribution, still require a known descriptor and ABI.
            if (!site && optimized && !call->getMetadata("ebi.cell") && formats.contains(actual))
                continue;
            if (!site || site->format != actual)
                reject();
            if (!optimized) {
                auto allowed = segments.find(id);
                bool matches = allowed == segments.end() ? fn.getName() == site->function
                                                         : allowed->second.contains(&fn);
                if (!matches || !site->blocks.emplace(call->getParent(), call).second)
                    reject();
            }
        }
    if (!optimized)
        for (auto& [path, site] : sites) {
            checkCopies(path.back(), site);
            for (const auto& release : site.releases)
                checkRelease(site, release.back(), sites.at(release));
        }
    return !sites.empty();
}
} // namespace ebi::aot
