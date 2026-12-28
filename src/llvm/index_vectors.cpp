#include "emitter.hpp"

namespace ebi::aot {
bool indexedVector(const Ty& type) {
    if (type->kind != K::Vector || type->args.size() != 2 || type->layout)
        return false;
    const auto& element = type->args[1];
    return !element->layout && equal(element, range({}, {}));
}

std::optional<uint64_t> vectorExtent(const Ty& type, const Loc& loc) {
    // Use a folded copy for the storage bound. validateIndices still sees
    // the original arithmetic and checks each count at the public entry.
    auto fold = [](this auto&& self, const Ty& term) -> Ty {
        if (term->kind != K::Calc)
            return term;
        Types args;
        for (const auto& arg : term->args)
            args.push_back(self(arg));
        return calc(term->name, std::move(args));
    };
    auto index = fold(type->args.front());
    if (index->kind == K::Value)
        return std::nullopt;
    if (index->kind != K::Integer)
        fail(loc, "E_LLVM_UNSUPPORTED: expected a constant or named vector length");
    // The pointer and count ABI limits byte offsets to a signed i64. Each
    // integer() element occupies a signed i128, including on the fixed path.
    auto count = lower(index);
    if (!count || *count < 0 || *count > INT64_MAX / 16)
        fail(loc, "E_LLVM_RANGE: vector byte extent exceeds the native ABI");
    return count->get_ui();
}

Normal Emitter::indexedLiteral(const RuntimeNode& node, const Ty& type, Env& env) {
    // Flatten only proper constructors. Keep every head in evaluation order
    // even when a list has multiple explicitly concatenated parts.
    RuntimeNodes items, pending{node};
    while (!pending.empty()) {
        auto part = pending.back();
        pending.pop_back();
        if (part->stack || part->gc)
            reject(part->loc, "a vector argument cannot erase a placement requirement");
        if (part->op == Op::Nil)
            continue;
        if (part->op == Op::Cons && part->args.size() == 2) {
            items.push_back(part->args[0]);
            pending.push_back(part->args[1]);
        } else if (part->op == Op::BinaryOp && part->text == "++" && part->args.size() == 2) {
            pending.push_back(part->args[1]);
            pending.push_back(part->args[0]);
        } else {
            reject(part->loc, "a native vector requires an explicit proper list");
        }
    }
    if (auto extent = vectorExtent(type, node->loc); extent && *extent != items.size())
        reject(node->loc, "vector literal length differs from the selected instance");
    auto* count = b.getInt64(items.size());
    if (items.empty())
        return Value{Value::View, llvm::ConstantPointerNull::get(b.getPtrTy()), false, count, type};

    const auto& element = type->args.back();
    auto* cell = storage(element, node->loc);
    auto stride = output.getDataLayout().getTypeAllocSize(cell).getFixedValue();
    auto& used = sequenceScratch[current->function];
    if (!stride || items.size() > (maxSequenceScratch - used) / stride)
        reject(node->loc, "numeric sequence temporaries exceed 32768 bytes in one native frame");
    used += items.size() * stride;
    auto* data = temporary(llvm::ArrayType::get(cell, items.size()));
    for (size_t i = 0; i < items.size(); ++i) {
        auto item = expression(items[i], env);
        if (!item)
            return {};
        auto* value = pack(*item, element, items[i]->loc);
        b.CreateStore(value, b.CreateGEP(cell, data, b.getInt64(i)));
    }
    Value view{Value::View, data, false, count, type};
    view.localSequence = true;
    return view;
}

// A simultaneous structural recursion on two vector tails can be evaluated
// from the last pair to the first. Only total integer operations may move
// past the recursive call. Check its actual target and every tail binding.
bool Emitter::indexedFold(const Values& inputs) {
    const auto& fn = current->source;
    if (fn.inputs.size() != 2 || !indexedVector(fn.inputs[0]) ||
        !equal(fn.inputs[0], fn.inputs[1]) || !equal(fn.output, fn.inputs[0]->args.back()) ||
        fn.clauses.size() != 2)
        return false;
    const RuntimeClause *empty{}, *step{};
    for (const auto& clause : fn.clauses) {
        if (clause.patterns.size() != 2 || !clause.guards.empty() || clause.body.size() != 1)
            return false;
        const auto& left = clause.patterns[0];
        const auto& right = clause.patterns[1];
        if (left->op == Op::Nil && right->op == Op::Nil && clause.body[0]->op == Op::Int)
            empty = &clause;
        if (left->op == Op::Cons && right->op == Op::Cons && left->args.size() == 2 &&
            right->args.size() == 2)
            step = &clause;
    }
    if (!empty || !step)
        return false;
    std::set<unsigned> bindings;
    for (const auto& pattern : step->patterns)
        for (const auto& var : pattern->args)
            if (var->op != Op::Var || !var->binding || !bindings.insert(var->binding).second)
                reject(var->loc, "a vector fold requires distinct head and tail bindings");

    auto* length = inputs[0].length;
    require(b.CreateICmpEQ(length, inputs[1].length), Length);
    if (auto extent = vectorExtent(fn.inputs.front(), fn.loc)) {
        auto* fixed = b.getInt64(*extent);
        require(b.CreateICmpEQ(length, fixed), Length);
        length = fixed;
    }
    const auto& seed = empty->body.front();
    auto* initial = pack(constant(seed->text, seed->loc), current->payload, seed->loc);
    auto* entry = b.GetInsertBlock();
    auto* loop = block("vector.fold");
    auto* body = block("vector.step");
    auto* done = block("vector.done");
    b.CreateBr(loop);
    b.SetInsertPoint(loop);
    auto* remaining = b.CreatePHI(length->getType(), 2, "remaining");
    auto* suffix = b.CreatePHI(initial->getType(), 2, "suffix");
    remaining->addIncoming(length, entry);
    suffix->addIncoming(initial, entry);
    b.CreateCondBr(b.CreateIsNull(remaining), done, body);

    b.SetInsertPoint(body);
    auto* index = b.CreateSub(remaining, b.getInt64(1));
    auto* cell = initial->getType();
    std::map<unsigned, Value> heads;
    for (unsigned i = 0; i < 2; ++i) {
        auto* address = b.CreateGEP(cell, inputs[i].data, index);
        auto* value = b.CreateAlignedLoad(cell, address, llvm::Align(1));
        heads.emplace(step->patterns[i]->args.front()->binding, Value{Value::Int, value, true});
    }
    bool recursive = false;
    auto emit = [&](auto&& self, const RuntimeNode& term) -> Value {
        const auto& loc = term->loc;
        const auto& args = term->args;
        const auto& op = term->text;
        if (term->stack || term->gc)
            reject(loc, "a vector fold cannot erase a placement requirement");
        if (term->op == Op::Int)
            return constant(op, loc);
        if (term->op == Op::Var && heads.contains(term->binding))
            return heads.at(term->binding);
        if (term->op == Op::Unary && args.size() == 1 && (op == "+" || op == "-")) {
            auto item = self(self, args[0]);
            return op == "+" ? item : arithmetic("-", constant("0", loc), item, loc);
        }
        if (term->op == Op::BinaryOp && args.size() == 2 && (op == "+" || op == "-" || op == "*")) {
            auto lhs = self(self, args[0]);
            return arithmetic(op, lhs, self(self, args[1]), loc);
        }
        if (!recursive && term->op == Op::Call && args.size() == 2 && term->target &&
            !term->target->external && term->target->key == fn.indexTemplate.value_or(fn.key)) {
            auto definition = definitions.find({term->target->module, fn.key});
            if (definition == definitions.end() || &definition->second != current)
                reject(loc, "a vector fold must recurse within its defining module");
            for (unsigned i = 0; i < 2; ++i)
                if (args[i]->op != Op::Var ||
                    args[i]->binding != step->patterns[i]->args.back()->binding)
                    reject(loc, "a vector fold must recurse on its tails in order");
            recursive = true;
            return {Value::Int, suffix, true};
        }
        reject(loc, "unsupported expression in an integer vector fold");
    };
    auto value = emit(emit, step->body.front());
    if (!recursive)
        reject(step->loc, "a vector fold requires a recursive call on both tails");
    // Widen the entire step before checking the original return boundary.
    // The next iteration must never see an out-of-range suffix.
    auto* result = pack(value, current->payload, step->loc);
    remaining->addIncoming(index, b.GetInsertBlock());
    suffix->addIncoming(result, b.GetInsertBlock());
    b.CreateBr(loop);
    b.SetInsertPoint(done);
    finish({Value::Int, suffix, true}, fn.loc);
    return true;
}
} // namespace ebi::aot
