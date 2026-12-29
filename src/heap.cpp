#include "ebi/heap.hpp"
#include "ebi/checker.hpp"
#include "ebi/layout.hpp"
#include "ebi/numbers.hpp"
#include "ebi/tuple_expansion.hpp"
#include "ebi/variants.hpp"
#include "runtime/cells.hpp"

#include <algorithm>

namespace ebi {
namespace {
bool machine(const Ty& t) {
    return t && (t->kind == K::Range || t->kind == K::Float) && t->module == "ebi" &&
           machineName(t->name);
}

bool nativeRecord(const Ty& t) {
    return t->kind == K::Product && t->name.starts_with('#') && t->layout &&
           t->layout->mode == "native" && t->layout->key == Key{t->name.substr(1), -1} &&
           t->args.size() == t->layout->fieldStorage.size() + 1 &&
           t->args.size() == t->layout->fieldNames.size() + 1;
}

bool array(const Ty& t) {
    return t->kind == K::Name && t->module == "ebi" && t->name == "array" && t->args.size() == 2;
}

bool sameStorage(const Ty& a, const Ty& b) {
    return equal(layoutType(a, LayoutView::Declared), layoutType(b, LayoutView::Declared));
}

// Traverse declarations, not just the surface type parameters. In particular,
// a phantom argument cannot supply a layout for an unsafe constructor field.
bool storable(const Ty& t, bool symbolic, const Loc& use) {
    if (!t || t->usageLimit != UsageLimit::None || (t->layout && t->layout->mode != "native"))
        return false;
    if (symbolic && t->kind == K::Var)
        return true;
    if (machine(t))
        return true;
    auto field = [&](const Ty& child) {
        return storable(child, symbolic, use);
    };
    if (t->kind == K::Product) {
        if (t->name.empty())
            return std::ranges::all_of(t->args, field);
        return nativeRecord(t) && equal(t->args.front(), atom(t->name.substr(1))) &&
               std::equal(t->args.begin() + 1, t->args.end(), t->layout->fieldStorage.begin(),
                          sameStorage) &&
               std::ranges::all_of(t->layout->fieldStorage, field);
    }
    if (array(t)) {
        auto length = layoutLength(t->args[0]);
        const auto& item = t->args[1];
        // The array library currently materializes contiguous machine elements.
        return ((length->kind == K::Integer && *lower(length) >= 0) ||
                (symbolic && contains(length, K::Value))) &&
               ((machine(item) && !item->layout) || (symbolic && item->kind == K::Var)) &&
               field(item);
    }
    if (t->kind != K::Union && t->kind != K::Adt)
        return false;
    if (t->kind == K::Adt &&
        (!t->layout || t->layout->constructors.empty() || !std::ranges::all_of(t->args, field)))
        return false;
    std::set<std::string> tags;
    for (const auto& arm : layoutAlternatives(t, use)) {
        auto constructor = taggedAlternative(arm);
        if (!constructor || !tags.insert(constructor->tag).second || !field(layoutBranch(arm)))
            return false;
    }
    return !tags.empty();
}

std::string hexName(std::string_view name) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (unsigned char byte : name) {
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}

std::string component(const std::string& text) {
    return std::to_string(text.size()) + "_" + text;
}

std::string nestedIdentity(const Ty& t) {
    return component(heapIdentity(t));
}

std::string identityOf(const Ty& t) {
    if (machine(t))
        return t->name;
    if (array(t))
        return "array." + layoutLength(t->args[0])->name + "." + nestedIdentity(t->args[1]);
    if (t->kind == K::Product) {
        bool record = nativeRecord(t);
        std::string result =
            record ? "record." + hexName(t->module) + "." + hexName(t->args.front()->name)
                   : "tuple";
        if (record)
            for (const auto& name : t->layout->fieldNames)
                result += "." + hexName(name);
        // Scalar kinds are already unambiguous in the shape. Save nominal
        // information at its exact path for every embedded declaration.
        for (size_t i = record; i < t->args.size(); ++i) {
            const auto& child = t->args[i];
            if (!machine(child) || child->layout)
                result += ":" + std::to_string(i) + "." + nestedIdentity(child);
        }
        return result;
    }
    std::string result = "sum";
    if (t->kind == K::Adt) {
        result += "." + hexName(t->module) + "." + hexName(t->name);
        for (const auto& param : t->args)
            result += "." + nestedIdentity(param) + "-" + component(heapShape(param));
    }
    for (const auto& arm : layoutAlternatives(t, t->loc)) {
        bool tuple = arm->kind == K::Product;
        result += tuple ? ":t" : ":a";
        result += hexName(tuple ? arm->args.front()->name : arm->name);
        result += "." + nestedIdentity(layoutBranch(arm));
    }
    return result;
}

// Only the success payload constrains allocation. A general tuple, or a union
// with two different storage formats, cannot supply an implicit width.
Ty allocationHint(const Ty& hint) {
    if (!hint)
        return {};
    auto t = base(hint);
    if (t->kind == K::Union) {
        Ty found;
        for (auto& item : t->args) {
            auto value = allocationHint(item);
            if (value && found && !equal(value, found))
                return {};
            if (value)
                found = value;
        }
        return found;
    }
    if (t->kind != K::Product || t->args.size() != 2 || !equal(t->args[0], atom("ok")))
        return {};
    auto cell = base(t->args[1]);
    return heapCell(cell) ? cell->args[0] : Ty{};
}

Ty initialStorage(const Ty& actual) {
    auto type = base(actual);
    if (type->kind == K::Union) {
        Types arms;
        for (const auto& arm : type->args)
            arms.push_back(initialStorage(arm));
        // A flow join can retain several refinements of the same record.
        if (!arms.empty() && nativeRecord(arms.front()) &&
            std::ranges::all_of(arms, [&](const Ty& arm) { return equal(arm, arms.front()); }))
            return arms.front();
        return withArgs(type, std::move(arms));
    }
    if (nativeRecord(type)) {
        Types fields{type->args.front()};
        fields.insert(fields.end(), type->layout->fieldStorage.begin(),
                      type->layout->fieldStorage.end());
        return withArgs(type, std::move(fields));
    }
    if (type->kind == K::Product && type->name.empty()) {
        Types fields;
        for (const auto& item : type->args)
            fields.push_back(initialStorage(item));
        return withArgs(type, std::move(fields));
    }
    if (auto format = numericFormat(type))
        return format;
    return type;
}
} // namespace

std::string heapIdentity(const Ty& payload) {
    auto name = identityOf(payload);
    if (payload->layout && !nativeRecord(payload))
        name += "@" + hexName(payload->layout->module) + "." + hexName(payload->layout->key.first) +
                "." + std::to_string(payload->layout->key.second);
    return name;
}

std::string heapShape(const Ty& t) {
    std::string shape;
    if (machine(t)) {
        for (const auto& item : runtime::cellScalars)
            if (item.name == t->name)
                return shape + item.code;
        fail(t->loc, "E_HEAP_STORAGE: unknown cell scalar " + show(t));
    }
    if (array(t))
        return shape + "[" + layoutLength(t->args[0])->name + ":" + heapShape(t->args[1]) + "]";
    if (t->kind == K::Product) {
        shape += '(';
        for (size_t i = nativeRecord(t); i < t->args.size(); ++i)
            shape += heapShape(t->args[i]);
        return shape + ')';
    }
    shape += '{';
    for (const auto& arm : layoutAlternatives(t, t->loc))
        shape += heapShape(layoutBranch(arm));
    return shape + '}';
}

bool heapProofFormat(const Ty& t) {
    auto field = [](const Ty& x) {
        return machine(x) && !x->layout && (x->name == "u8" || x->name == "u32");
    };
    return field(t) || (nativeRecord(t) && std::ranges::all_of(t->layout->fieldStorage, field));
}

std::string heapProofWidths(const Ty& t) {
    if (!heapProofFormat(t))
        fail(t->loc, "E_HEAP_STORAGE: no flat replacement proof for " + show(t));
    if (machine(t))
        return heapShape(t);
    std::string fields;
    for (const auto& field : t->layout->fieldStorage)
        fields += heapShape(field);
    return fields;
}

bool heapCell(const Ty& type) {
    return type && type->kind == K::Name && type->module == "ebi_heap" && type->name == "cell" &&
           type->args.size() == 1;
}

bool heapTemplate(const Ty& type) {
    return type && (contains(type, K::Var) || contains(type, K::Value));
}

void checkHeapTemplate(const Ty& type, const Loc& loc) {
    if (!storable(type, true, loc))
        fail(loc, "E_HEAP_STORAGE: invalid typed heap template " + show(type));
}

void checkHeapStorage(const Ty& payload, const Loc& loc) {
    if (!storable(payload, false, loc))
        fail(loc, "E_HEAP_STORAGE: expected a concrete, copyable fixed layout, got " +
                      show(payload) +
                      " (give the initial value or the cell result a machine type)");
}

HeapLayout heapLayout(const Ty& payload, const LayoutAbi& abi, const Loc& loc) {
    checkHeapStorage(payload, loc);
    HeapLayout result{solveLayout(payload, abi, loc), heapIdentity(payload), heapShape(payload)};
    // Independently decode the emitted format before accepting a signature
    // or operation. An unrepresentable descriptor must fail at compile time.
    const auto& layout = result.layout;
    runtime::CellLayout image;
    if (!image.initialize({EBI_RT_CELL_ABI, layout.alignment, layout.size.get_ui(),
                           result.identity.c_str(), result.shape.c_str()}))
        fail(loc, "E_HEAP_STORAGE: unrepresentable cell layout for " + show(payload));
    return result;
}

void constrainHeap(Function& f, const Ty& payload, const Loc& loc) {
    if (f.instanceOf || !f.sig || f.external || !heapTemplate(payload)) {
        checkHeapStorage(payload, loc);
        return;
    }
    checkHeapTemplate(payload, loc);
    if (std::ranges::none_of(f.cellConstraints, [&](const Ty& t) { return equal(t, payload); }))
        f.cellConstraints.push_back(payload);
}

void constrainHeapUse(Function& caller, const Node& use, const Subst& arguments) {
    if (!use->target || use->target == &caller)
        return;
    for (const auto& payload : use->target->cellConstraints)
        constrainHeap(caller, substitute(payload, arguments), use->loc);
}

namespace {
// Applying a statically bound generic fun rewrites each use to a checked
// call. Only a fresh name for the capture-free reference and its aliases
// can then disappear. Count binding tests, captures and joins as uses.
void staticReferences(const Function& f, std::set<const Expr*> unresolved) {
    std::map<unsigned, unsigned> occurrences;
    Nodes names;
    auto sequence = [&](const Nodes& body) {
        for (size_t i = 0; i + 1 < body.size(); ++i) {
            const auto& e = body[i];
            if (e->op != Op::Match || e->args.size() != 2 || !e->versionOf.empty() || e->stack ||
                e->gc)
                continue;
            const auto& lhs = e->args[0];
            const auto& rhs = e->args[1];
            if (lhs->op != Op::Var || !lhs->binding || rhs->stack || rhs->gc)
                continue;
            auto ref = genericReference(f, rhs);
            if (ref && unresolved.contains(ref.get()))
                names.push_back(e);
        }
    };
    for (const auto& c : f.clauses)
        sequence(c.body);
    walk(f.clauses, [&](const Node& e) {
        if (e->op == Op::Var && e->binding)
            ++occurrences[e->binding];
        for (const auto& merge : e->merges)
            for (const auto& [_, id] : merge.inputs)
                ++occurrences[id];
        if (e->op == Op::Block)
            sequence(e->args);
        for (const auto& c : e->clauses)
            sequence(c.body);
    });
    for (const auto& name : names) {
        const auto& rhs = name->args[1];
        if (rhs->op == Op::Var)
            --occurrences.at(rhs->binding);
        else
            unresolved.erase(rhs.get());
    }
    if (!unresolved.empty()) {
        auto first = std::ranges::min_element(unresolved, {}, [](const Expr* e) {
            return std::tie(e->loc.file, e->loc.line, e->loc.col);
        });
        fail((*first)->loc, "E_HEAP_STORAGE: unresolved generic function reference");
    }
    for (const auto& name : names) {
        const auto& lhs = name->args[0];
        if (occurrences.at(lhs->binding) != 1)
            fail(lhs->loc, "E_HEAP_STORAGE: runtime use of generic storage function " + lhs->text);
        name->erased = true;
    }
}
} // namespace

void checkHeapInstances(const Program& program) {
    std::set<const Function*> materialized;
    for (auto f : program.order)
        if (f->instanceOf)
            materialized.insert(f->instanceOf);
    // A checked library can publish a storage template before its first
    // client exists. Follow statically selected uses, including private
    // forwarding definitions. This set describes bodies retained as source
    // only. It supplies no evidence for an invocation or a native export.
    std::set<const Function*> templates;
    std::vector<const Function*> pending;
    auto retain = [&](const Function* f) {
        if (f && !f->instanceOf && !f->cellConstraints.empty() && templates.insert(f).second)
            pending.push_back(f);
    };
    for (auto f : program.order)
        if (f->checkedExport)
            retain(f);
    while (!pending.empty()) {
        auto f = pending.back();
        pending.pop_back();
        walk(f->clauses, [&](const Node& e) {
            if (!e->erased && (e->op == Op::Call || e->op == Op::Ref))
                retain(e->target);
        });
    }
    for (auto f : program.order) {
        if (!f->cellConstraints.empty()) {
            if (f->exported || (!materialized.contains(f) && !templates.contains(f)))
                fail(f->loc,
                     "E_HEAP_STORAGE: a concrete specialization is required for " + f->name());
            continue;
        }
        if (f->erased() || !f->sig->interfaces.empty() || isTupleTemplate(*f))
            continue;
        std::set<const Expr*> references;
        walk(f->clauses, [&](const Node& e) {
            if (!e->target || e->target->cellConstraints.empty())
                return;
            if (e->op == Op::Ref)
                references.insert(e.get());
            else if (e->op == Op::Call)
                fail(e->loc, "E_HEAP_STORAGE: missing specialization for " + e->target->name());
        });
        if (!references.empty())
            staticReferences(*f, std::move(references));
    }
}

Ty heapPayload(const Ty& result, const Ty& first, bool allocation) {
    if (allocation)
        return allocationHint(result);
    auto cell = base(first);
    // Joining the old record with a rebuilt version can retain both
    // unique(cell(T)) and cell(T). They have one storage layout. Keep
    // the original alternatives for the permission and ownership checks.
    if (cell->kind == K::Union) {
        Ty common;
        for (const auto& arm : cell->args) {
            auto payload = heapPayload({}, arm, false);
            if (!payload || (common && !equal(common, payload)))
                return {};
            common = common ? mergeConstructorEvidence(common, payload) : payload;
        }
        return common;
    }
    return heapCell(cell) ? cell->args[0] : Ty{};
}

Signature heapSignature(const Loc& loc, std::string_view operation, const Ty& payload) {
    auto cell = ty(K::Name, "cell", {payload}, "ebi_heap", loc);
    auto mode = [&](std::string name) {
        return ty(K::Name, std::move(name), {cell}, "ebi", loc);
    };
    if (operation == "alloc") {
        auto success = ty(K::Product, {}, {atom("ok"), mode("unique")});
        auto errors = unionOf({atom("enomem"), atom("system_limit")});
        return {loc, {payload}, unionOf({success, ty(K::Product, {}, {atom("error"), errors})})};
    }
    if (operation == "load")
        return {loc, {mode("borrow")}, payload};
    if (operation == "store")
        return {loc, {mode("borrow_mut"), payload}, atom("ok")};
    if (operation == "take")
        return {loc, {mode("unique")}, payload};
    if (operation == "free")
        return {loc, {mode("unique")}, atom("ok")};
    fail(loc, "E_HEAP_API: unknown operation ebi_heap:" + std::string(operation));
}

void checkHeapCall(const Node& e) {
    auto& op = e->text;
    if ((op != "alloc" && op != "store" && op != "load" && op != "take" && op != "free") ||
        e->args.size() != (op == "store" ? 2u : 1u))
        fail(e->loc, "E_HEAP_API: unknown operation ebi_heap:" +
                         label({op, static_cast<int>(e->args.size())}));
}

Ty Checker::heapBuiltin(const Node& e, Env& env, const Ty& hint) {
    checkHeapCall(e);
    auto& op = e->text;
    bool alloc = op == "alloc";
    if (inGuard || current->pure())
        fail(e->loc, "E_RESOURCE_EFFECT: typed heap operations require a runtime expression");

    // Determine the storage before checking a write. Evaluating an operand
    // twice would duplicate bindings, effects and proof obligations.
    auto& first = e->args.front();
    Ty expected = alloc ? allocationHint(hint) : Ty{};
    Ty actual = infer(first, env, expected);
    auto payload =
        alloc ? (expected ? expected : initialStorage(actual)) : heapPayload({}, actual, false);
    if (!payload)
        fail(first->loc, "E_HEAP_CELL: expected ebi_heap:cell(T), got " + show(actual));
    if (heapTemplate(payload))
        constrainHeap(*current, payload, first->loc);
    else
        heapLayout(payload, layoutAbi(program.wordBits, program.layoutAbiName), first->loc);
    auto sig = heapSignature(e->loc, op, payload);
    auto checkValue = [&](const Node& arg, const Ty& t) {
        // A non-returning argument never supplies a record or performs the operation.
        if (t->kind != K::Bottom &&
            ((nativeRecord(payload) && !sameStorage(initialStorage(t), payload)) ||
             (hasNativeRecord(payload) && !preservesRecords(t, payload))))
            fail(arg->loc, "E_HEAP_STORAGE: record does not have the declared cell layout");
        require(arg, t, payload, env);
    };
    if (alloc)
        checkValue(first, actual);
    else
        require(first, actual, sig.inputs.front(), env);
    if (op == "store")
        checkValue(e->args[1], infer(e->args[1], env, payload));
    return sig.output;
}
} // namespace ebi
