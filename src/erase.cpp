#include "ebi/arrays.hpp"
#include "ebi/contracts.hpp"
#include "ebi/driver.hpp"
#include "ebi/flow.hpp"
#include "ebi/generics.hpp"
#include "ebi/interface.hpp"
#include "ebi/layout.hpp"
#include "ebi/numbers.hpp"
#include "ebi/runtime_ir.hpp"
#include "ebi/specialize.hpp"
#include "ebi/tuple_expansion.hpp"
#include "ebi/updates.hpp"

#include <algorithm>
#include <sstream>

namespace ebi {
namespace {
// Track the defining call of a returned value. This proof selects a
// producer for expansion only. The entire checked body still executes.
struct Introductions {
    const Ty& head;
    std::set<unsigned> bindings;

    bool constructs(const Node& expr) const {
        if (expr->op != Op::Call || !expr->target || expr->target->external)
            return false;
        auto target = expr->target->instanceOf ? expr->target->instanceOf : expr->target;
        if (target->module != head->module || target->key != Key{"pure", 1})
            return false;
        const auto& result = target->sig->output->origins.selected;
        return result && result->module == head->module && result->name == head->name;
    }

    void bind(const Node& pattern) {
        if (pattern->op == Op::Var && pattern->binding)
            bindings.insert(pattern->binding);
        else if (pattern->op == Op::Match)
            for (const auto& part : pattern->args)
                bind(part);
    }

    bool sequence(const Nodes& statements) {
        bool result = false;
        for (const auto& statement : statements)
            result = value(statement);
        return result;
    }

    bool branches(const Clauses& clauses, const Node& join = {}, bool subject = false) {
        bool returns = false, all = true;
        std::set<unsigned> other;
        for (size_t n = 0; n < clauses.size(); ++n) {
            const auto& clause = clauses[n];
            if (clause.body.empty())
                return false;
            const auto& last = clause.body.back();
            if (last->type && last->type->kind == K::Bottom)
                continue;
            auto arm = *this;
            if (subject && !clause.patterns.empty())
                arm.bind(clause.patterns.front());
            returns = true;
            all &= arm.sequence(clause.body);
            if (join)
                for (const auto& merge : join->merges) {
                    auto it = merge.inputs.find(n);
                    if (it == merge.inputs.end() || !arm.bindings.contains(it->second))
                        other.insert(merge.binding);
                }
        }
        if (returns && join)
            for (const auto& merge : join->merges)
                if (!other.contains(merge.binding))
                    bindings.insert(merge.binding);
        return returns && all;
    }

    bool value(const Node& expr) {
        switch (expr->op) {
        case Op::Var:
            return bindings.contains(expr->binding);
        case Op::Match:
            if (!value(expr->args[1]))
                return false;
            bind(expr->args[0]);
            return true;
        case Op::Block:
            return sequence(expr->args);
        case Op::Case:
            return branches(expr->clauses, expr, value(expr->args.front()));
        case Op::If:
            return branches(expr->clauses, expr);
        default:
            return constructs(expr);
        }
    }
};

MonadBody staticOperation(const Function& f, bool monadResult) {
    const auto& source = f.instanceOf ? *f.instanceOf : f;
    auto& [name, arity] = source.key;
    bool operation = (arity == 1 && (name == "pure" || name == "fail")) ||
                     (arity == 2 && (name == "bind" || name == "map" || name == "ap"));
    const auto& head = f.sig->output->origins.selected;
    bool registered = operation && monadResult && head->module == source.module;
    bool selected =
        f.instanceOf && std::ranges::any_of(source.sig->interfaces, [&](auto& item) {
            return monadInterface(item.second) && f.constructorBindings.contains(item.first);
        });
    auto body = MonadBody::Operation;
    if (!registered && !selected) {
        if (f.exported || !monadResult || f.clauses.empty())
            return MonadBody::Ordinary;
        const auto& clause = f.clauses.front();
        Introductions proof{head};
        if (f.clauses.size() == 1 && clause.guards.empty() && clause.body.size() == 1 &&
            std::ranges::all_of(clause.patterns, [](const Node& p) { return p->op == Op::Var; }) &&
            proof.constructs(clause.body.front()))
            body = MonadBody::DirectIntroduction;
        else if (proof.branches(f.clauses))
            body = MonadBody::Introduction;
        else
            return MonadBody::Ordinary;
    }
    // A recursive computation needs its loop or call boundary. Keep
    // specializing the non-recursive operations it uses.
    std::set<const Function*> seen;
    auto reaches = [&](this auto&& self, const Function& node) -> bool {
        if (!seen.insert(&node).second)
            return false;
        for (auto* child : node.calls)
            if (child == &f || child == &source || self(*child))
                return true;
        return false;
    };
    return reaches(f) ? MonadBody::Ordinary : body;
}

class Lowering {
    RuntimeProgram& program;
    RuntimeFunction& function;
    VariantAnnotations variants;
    std::set<unsigned> seenBindings;
    struct LambdaScope {
        std::set<unsigned> outer, captures;
    };
    std::vector<LambdaScope> lambdas;

    RuntimeNodes expressions(const Nodes& source, bool sequence = false, bool tail = false) {
        Nodes retained;
        if (sequence) retained = retainedStatements(source);
        const auto& xs = sequence ? retained : source;
        RuntimeNodes out;
        for (size_t i = 0; i < xs.size(); ++i) {
            auto& e = xs[i];
            const bool last = i + 1 == xs.size();
            out.push_back(expression(e, last && tail, sequence));
        }
        return out;
    }

    RuntimeNode expression(const Node& x, bool tail = false, bool full = false) {
        if (x->erased || (x->target && x->target->erased()) || x->module == "ebi")
            fail(x->loc, "an erased expression escaped into runtime code");
        auto out = std::make_shared<RuntimeExpr>(x->op, x->loc, x->text);
        out->module = x->module;
        out->fullExpression = full;
        out->unpredictable = x->unpredictable;
        out->type = x->type ? layoutType(erasedType(x->type), LayoutView::Runtime) : Ty{};
        out->valueId = x->valueId;
        out->binding = x->binding;
        if (auto it = variants.find(x->valueId); it != variants.end())
            out->variant = it->second;
        out->stack = x->stack;
        program.sendsMessages |= x->op == Op::BinaryOp && x->text == "!";
        if (x->explicitAllocation && !program.firstAllocationSite)
            program.firstAllocationSite = x->loc;
        out->gc = x->gc;
        if (x->gc) {
            program.needsMemory = true;
            if (!program.firstGcSite) program.firstGcSite = x->gc;
        }
        // Observe only uses that reach the runtime tree. A variable read
        // solely by a proof must not become a closure capture.
        if (x->binding) {
            for (auto& scope : lambdas)
                if (scope.outer.contains(x->binding)) scope.captures.insert(x->binding);
            seenBindings.insert(x->binding);
        }
        program.needsMemory |= resourceType(x->type) || (x->op == Op::Call &&
            (x->module == "ebi_mem" || x->module == "ebi_heap" ||
             (x->module == "ebi_slice" &&
              (x->text == "put" || x->text == "checked_sub_mut" ||
               (x->text == "checked_sub" && !x->args.empty() && resourceType(x->args.front()->type))))));
        if (x->stack) function.requirements["stack"].push_back(*x->stack);
        if (auto f = x->target)
            out->target = TargetFunction{f->module, f->runtimeKey(), f->checkedExport, f->external};
        out->tail = tail && (x->op == Op::Call || x->op == Op::Apply);
        out->maySuspend = x->op == Op::Receive || x->op == Op::Apply || x->op == Op::Call;
        switch (x->op) {
        case Op::Var: case Op::Int: case Op::Float: case Op::Atom: case Op::Nil: case Op::Ref:
            break;
        default:
            out->mayThrow = true;
        }
        if (x->op == Op::Lambda) lambdas.push_back({seenBindings, {}});
        if (x->op == Op::Call && x->target) {
            for (size_t i = 0; i < x->args.size(); ++i)
                if (!ghost(x->target->sig->inputs[i])) out->args.push_back(expression(x->args[i]));
        } else if ((x->op == Op::Receive && !x->args.empty()) ||
                   (x->op == Op::BinaryOp && (x->text == "andalso" || x->text == "orelse"))) {
            out->args.push_back(expression(x->args[0]));
            out->args.push_back(expression(x->args[1], tail));
        } else if (x->op == Op::Try) {
            // Only the protected body must return to this handler. A selected
            // catch or of arm is outside it, but still owes any explicit after.
            out->args.push_back(expression(x->args[0]));
            out->args.push_back(expression(x->args[1], tail && x->args.size() == 2));
            if (x->args.size() == 3) out->args.push_back(expression(x->args[2]));
        } else if (x->op == Op::Comprehension) {
            // The element occupies slot zero in the IR but is evaluated
            // after its qualifiers. A lambda there may capture a generator.
            auto outer = seenBindings;
            out->args.resize(x->args.size());
            for (size_t i = 1; i < x->args.size(); ++i)
                out->args[i] = expression(x->args[i]);
            out->args[0] = expression(x->args[0]);
            seenBindings = std::move(outer);
        } else if (x->op == Op::Generate || x->op == Op::Match) {
            out->args.resize(2);
            out->args[1] = expression(x->args[1]);
            out->args[0] = expression(x->args[0]);
        } else {
            out->args = expressions(x->args, x->op == Op::Block, tail && x->op == Op::Block);
        }
        bool branchTail = x->op == Op::Lambda ||
                          (tail && (x->op == Op::If || x->op == Op::Case || x->op == Op::Receive ||
                                    x->op == Op::Catch || (x->op == Op::Try && x->args.size() == 2)));
        out->clauses = clauses(x->clauses, branchTail);
        if (x->op == Op::Lambda) {
            auto& scope = lambdas.back();
            out->captures.assign(scope.captures.begin(), scope.captures.end());
            seenBindings = std::move(scope.outer);
            lambdas.pop_back();
        }
        out->merges = x->merges;
        for (auto& merged : out->merges) seenBindings.insert(merged.binding);
        return out;
    }

public:
    Lowering(RuntimeProgram& runtime, RuntimeFunction& output, const Function& source)
        : program(runtime), function(output), variants(analyzeVariants(source)) {}

    RuntimeClauses clauses(const Clauses& cs, bool tail, const Signature* signature = nullptr) {
        RuntimeClauses out;
        for (auto& c : cs) {
            RuntimeClause result{c.loc};
            for (size_t i = 0; i < c.patterns.size(); ++i)
                if (!signature || !ghost(signature->inputs[i]))
                    result.patterns.push_back(expression(c.patterns[i]));
            for (auto& guard : c.guards) result.guards.push_back(expressions(guard));
            result.body = expressions(c.body, true, tail);
            out.push_back(std::move(result));
        }
        return out;
    }
};

// Walk the actual backend input. Neither the source AST nor an independent
// approximation of erasure should supply nodes for this report.
struct RuntimeDump {
    std::ostringstream out;
    std::ostringstream variants;
    std::string functionName;

    void projection(const Path& fields) {
        out << "root";
        for (const auto& field : fields) {
            out << "[" << field.field + 1 << "/" << field.arity;
            for (const auto& tag : field.tags)
                out << " tag=" << tag;
            out << "]";
        }
    }

    void resources(const FunctionContract& contract) {
        if (contract.update) out << dumpUpdate(*contract.update);
        auto showPlans = [&](std::string_view kind, const auto& plans) {
            for (const auto& [id, group] : plans) {
                for (const auto& cleanup : group) {
                    out << "    cleanup " << kind << " v" << id << " resource=" << cleanup.resource
                        << " exit=" << (cleanup.exceptionOnly ? "exception" : "normal+exception")
                        << " immediate=" << cleanup.immediate << " path=";
                    projection(cleanup.path);
                    if (!cleanup.binding.empty()) out << " binding=" << cleanup.binding;
                    for (const auto& path : cleanup.forwarded) {
                        out << " unless-forwarded=";
                        projection(path);
                    }
                    for (const auto& existing : cleanup.existing) {
                        out << " unless-existing=" << existing.binding << '.';
                        projection(existing.path);
                    }
                    out << '\n';
                }
            }
        };
        showPlans("scope", contract.cleanups);
        showPlans("operand", contract.argumentCleanups);
        showPlans("binding", contract.boundCleanups);
        showPlans("pending", contract.pendingCleanups);
    }

    void terms(const RuntimeNodes& nodes, const std::string& indent, const std::string& role) {
        static constexpr std::string_view names[]{
            "var", "int", "float", "atom", "string", "nil", "cons", "tuple", "map", "field",
            "binary", "segment", "unary", "binary_op", "match", "call", "apply", "ref",
            "lambda", "case", "if", "receive", "try", "catch", "block", "comprehension", "generate"
        };
        static_assert(std::size(names) == static_cast<size_t>(Op::Generate) + 1);
        for (size_t i = 0; i < nodes.size(); ++i) {
            auto& e = *nodes[i];
            out << indent << role << "[" << i << "] " << names[static_cast<size_t>(e.op)];
            if (!e.module.empty()) out << " " << e.module << ":";
            if (!e.text.empty()) {
                if (e.module.empty()) out << " ";
                for (char c : e.text) {
                    if (c == '\n') out << "\\n";
                    else if (c == '\r') out << "\\r";
                    else out << c;
                }
            }
            if (e.target) out << " -> " << e.target->module << ":" << label(e.target->key);
            if (e.stack) out << " stack=" << e.stack->str();
            if (e.gc) out << " gc=" << e.gc->str();
            out << " :: " << show(e.type) << " value=" << e.valueId << " binding=" << e.binding
                << " tail=" << e.tail << " throw=" << e.mayThrow << " suspend=" << e.maySuspend
                << " full=" << e.fullExpression << " captures=[";
            for (size_t j = 0; j < e.captures.size(); ++j) out << (j ? "," : "") << e.captures[j];
            out << "] " << e.loc.str() << '\n';
            if (e.variant) {
                variants << "  variant " << functionName << " v" << e.valueId << " "
                         << describeVariant(*e.variant);
                if (e.binding) variants << " binding=b" << e.binding;
                variants << '\n';
            }
            terms(e.args, indent + "  ", "arg");
            clauses(e.clauses, indent + "  ");
        }
    }

    void clauses(const RuntimeClauses& rows, const std::string& indent) {
        for (size_t i = 0; i < rows.size(); ++i) {
            auto& c = rows[i];
            out << indent << "clause[" << i << "] " << c.loc.str() << '\n';
            terms(c.patterns, indent + "  ", "pattern");
            for (size_t j = 0; j < c.guards.size(); ++j)
                terms(c.guards[j], indent + "  ", "guard[" + std::to_string(j) + "]");
            terms(c.body, indent + "  ", "body");
        }
    }
};
} // namespace

std::string RuntimeProgram::dump() const {
    RuntimeDump report;
    report.out << "runtime-core entry=" << entry << " wordBits=" << wordBits << '\n';
    for (auto& module : modules) {
        for (auto& f : module.functions) {
            Types inputs;
            for (auto& t : f.inputs) inputs.push_back(erasedType(t));
            report.functionName = module.name + ":" + label(f.key);
            report.out << "  function " << report.functionName
                       << " (" << display(inputs) << ") -> " << show(erasedType(f.output))
                       << " " << f.loc.str() << '\n';
            for (const auto& [parameter, head] : f.constructorBindings) {
                report.variants << "  selected " << report.functionName << " " << parameter << "=";
                if (head->module.empty()) report.variants << head->name;
                else report.variants << head->module << ":" << head->name << "/1";
                report.variants << '\n';
            }
            report.clauses(f.clauses, "    ");
            if (f.contract) report.resources(*f.contract);
            if (f.flow) report.out << f.flow->dump();
        }
    }
    if (!report.variants.view().empty()) report.out << "variants\n" << report.variants.view();
    return report.out.str();
}

RuntimeProgram lower(Verified checked) {
    const auto& p = checked.get();
    RuntimeProgram out;
    out.entry = p.entry;
    out.wordBits = p.wordBits;
    for (auto& [name, m] : p.modules) {
        if (m.header) continue;
        retainLayouts(p,m,out);
        RuntimeModule module{name, m.loc};
        module.exportedContracts = exportedContracts(p, m);
        for (auto& [key, f] : m.functions) {
            // Behaviour dispatch requires a statically selected instance.
            if (f.erased() || !f.sig->interfaces.empty() || isTupleTemplate(f) ||
                !f.cellConstraints.empty()) continue;
            RuntimeFunction function{f.runtimeKey(), f.loc, f.exported, {}, key, f.checkedExport,
                                     f.requirements};
            for (auto& t : f.sig->inputs)
                if (!ghost(t))
                    function.inputs.push_back(layoutType(t, LayoutView::Runtime));
            // An exclusive view carries a runtime handle even in a module
            // that only reads it and never creates the original loan.
            out.needsMemory |= std::ranges::any_of(function.inputs, writableSlice);
            function.output = layoutType(f.sig->output, LayoutView::Runtime);
            function.requested = !f.specialization.requests.empty();
            function.instance = f.instanceOf != nullptr;
            function.monadBody =
                staticOperation(f, registeredMonad(p, f.sig->output->origins.selected));
            if (auto* source = lengthTemplate(p, f))
                function.indexTemplate = source->runtimeKey();
            function.constructorBindings = f.constructorBindings;
            if (f.instanceOf && isTupleTemplate(*f.instanceOf)) {
                const auto& op = f.instanceOf->clauses.front().body.front();
                function.tupleExpansion = op->text == "tuple_all" ? TupleExpansion::All
                                                                  : TupleExpansion::Sequence;
            }
            if (f.contract && (!f.contract->cleanups.empty() || !f.contract->argumentCleanups.empty() ||
                               !f.contract->pendingCleanups.empty() || !f.contract->boundCleanups.empty()))
                out.needsMemory = true;
            function.contract = f.contract;
            function.clauses = Lowering(out, function, f).clauses(f.clauses, true, &*f.sig);
            function.flow = controlFlow(function);
            module.functions.push_back(std::move(function));
        }
        out.modules.push_back(std::move(module));
    }
    checked.checkLowering(out);
    return out;
}
} // namespace ebi
