#include "ebi/heap.hpp"
#include "ebi/checker.hpp"

#include <algorithm>

namespace ebi {
namespace {
bool machine(const Ty& t) {
    return t->kind == K::Range && t->module == "ebi" && (t->name == "u8" || t->name == "u32") &&
           !t->layout;
}

bool nativeRecord(const Ty& t) {
    return t->kind == K::Product && t->name.starts_with('#') && t->layout &&
           t->layout->mode == "native" && t->layout->key == Key{t->name.substr(1), -1} &&
           t->args.size() == t->layout->fieldStorage.size() + 1 &&
           std::ranges::all_of(t->layout->fieldStorage, machine);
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
    // Different literal field values can keep alternatives distinct after
    // a join. Forget those refinements only for a single declared record.
    if (type->kind == K::Union) {
        Ty common;
        for (const auto& arm : type->args) {
            auto storage = initialStorage(arm);
            if (!nativeRecord(storage) || (common && !equal(common, storage)))
                return type;
            common = storage;
        }
        return common ? common : type;
    }
    if (!nativeRecord(type))
        return type;
    // A constructed record may have more precise field values than its
    // declaration. Its storage is the declared record, not those singletons.
    Types fields{type->args.front()};
    fields.insert(fields.end(), type->layout->fieldStorage.begin(),
                  type->layout->fieldStorage.end());
    return withArgs(type, std::move(fields));
}
} // namespace

std::string heapIdentity(const Ty& payload) {
    if (machine(payload))
        return payload->name;
    // Encode the UTF-8 bytes so quoted atoms, separators and embedded NULs
    // cannot alias a different declaration in the C descriptor.
    std::string result = "record";
    auto append = [&](const std::string& name) {
        constexpr char digits[] = "0123456789abcdef";
        result += '.';
        for (unsigned char byte : name) {
            result += digits[byte >> 4];
            result += digits[byte & 15];
        }
    };
    append(payload->module);
    append(payload->args.front()->name);
    for (auto& field : payload->layout->fieldNames)
        append(field);
    return result;
}

std::string heapWidths(const Ty& payload) {
    if (machine(payload))
        return payload->name == "u8" ? "1" : "4";
    std::string result;
    for (const auto& field : payload->layout->fieldStorage)
        result += field->name == "u8" ? '1' : '4';
    return result;
}

bool heapCell(const Ty& type) {
    return type && type->kind == K::Name && type->module == "ebi_heap" && type->name == "cell" &&
           type->args.size() == 1;
}

void checkHeapStorage(const Ty& payload, const Loc& loc) {
    if (machine(payload))
        return;
    if (nativeRecord(payload) && equal(payload, initialStorage(payload)))
        return;
    fail(loc, "E_HEAP_STORAGE: expected u8(), u32() or a native record of these fields, got " +
                  show(payload) + " (give the initial value or the cell result a machine type)");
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
            common = payload;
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
    checkHeapStorage(payload, first->loc);
    auto sig = heapSignature(e->loc, op, payload);
    auto checkValue = [&](const Node& arg, const Ty& t) {
        // A non-returning argument never supplies a record or performs the operation.
        if (t->kind != K::Bottom && nativeRecord(payload) && !equal(initialStorage(t), payload))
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
