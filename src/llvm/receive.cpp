#include "../runtime/ebi_mailbox.h"
#include "continuation.hpp"

namespace ebi::aot {
void Emitter::yield(const RuntimeNode& node, const RuntimeNode& match, const RuntimeNodes& rest,
                    const Env& env) {
    if (!runtimeContext || failedGuard)
        reject(node->loc, "erlang:yield/0 requires an active process");
    Continuation saved(*this, node, env);
    saved.pack();
    auto* ptr = b.getPtrTy();
    auto* next = saved.callback(node, ".yield.", {ptr, ptr, ptr, b.getInt32Ty()});
    yields.push_back(saved.report(llvm::json::Object{{"source", node->loc.str()},
                                                     {"value_id", node->valueId},
                                                     {"callback", next->getName().str()},
                                                     {"after_depth", saved.scopes.size()}}));
    auto* result =
        runtimeCall("yield", {runtimeContext, saved.state, b.getInt64(saved.bytes), next});
    auto* parked = block("yield.waiting");
    auto* failed = block("yield.failed");
    b.CreateCondBr(b.CreateICmpEQ(result, b.getInt32(EBI_RT_WAITING)), parked, failed);
    b.SetInsertPoint(parked);
    b.CreateRet(b.getInt32(Waiting));
    b.SetInsertPoint(failed);
    stop(processError(result));
    saved.resume(next, [&](Env& bindings) {
        auto value = atomValue("true");
        if (match)
            pattern(match, value, bindings, nullptr);
        if (rest.empty())
            finish(value, node->loc);
        else
            sequence(rest, bindings);
    });
}

void Emitter::receive(const RuntimeNode& node, const Env& env) {
    const auto& loc = node->loc;
    if (!runtimeContext || failedGuard)
        reject(loc, "receive requires an active process");
    auto* ptr = b.getPtrTy();
    auto* status = b.getInt32Ty();
    std::vector<llvm::Constant*> patternTable;
    llvm::json::Array patterns;
    for (const auto& clause : node->clauses) {
        if (clause.patterns.size() != 1 || !clause.guards.empty() ||
            clause.patterns[0]->op != Op::Atom ||
            clause.patterns[0]->text.find('\0') != std::string::npos)
            reject(clause.loc, "receive requires literal atoms without guards");
        const auto& name = clause.patterns[0]->text;
        patterns.push_back(name);
        patternTable.push_back(b.CreateGlobalString(name, "mail.atom"));
    }
    V* names = llvm::ConstantPointerNull::get(ptr);
    if (!patternTable.empty()) {
        auto* table = llvm::ArrayType::get(ptr, patternTable.size());
        names =
            new llvm::GlobalVariable(output, table, true, llvm::GlobalValue::PrivateLinkage,
                                     llvm::ConstantArray::get(table, patternTable), "mail.atoms");
    }
    uint64_t timeout = UINT64_MAX;
    if (!node->args.empty()) {
        const auto& limit = node->args[0];
        if (node->args.size() != 2 || limit->op != Op::Int)
            reject(limit->loc, "receive requires a literal timeout in milliseconds");
        mpz_class n(limit->text, 10);
        if (n < 0 || n > UINT32_MAX)
            reject(limit->loc, "receive timeout outside the supported range");
        timeout = n.get_ui();
    }

    Continuation saved(*this, node, env);
    saved.pack();
    auto* next = saved.callback(node, ".resume.", {ptr, ptr, ptr, status});
    next->getArg(3)->setName("selected");
    waits.push_back(saved.report(
        llvm::json::Object{{"source", loc.str()},
                           {"value_id", node->valueId},
                           {"callback", next->getName().str()},
                           {"patterns", std::move(patterns)},
                           {"timeout_ms", timeout == UINT64_MAX ? llvm::json::Value(nullptr)
                                                                : llvm::json::Value(timeout)},
                           {"after_depth", saved.scopes.size()}}));
    auto* index = temporary(status);
    auto* result =
        runtimeCall("receive", {index, runtimeContext, names, b.getInt32(node->clauses.size()),
                                b.getInt64(timeout), saved.state, b.getInt64(saved.bytes), next});
    auto* parked = block("waiting");
    auto* selected = block("selected");
    auto* failed = block("receive.failed");
    auto* dispatch = b.CreateSwitch(result, failed, 2);
    dispatch->addCase(b.getInt32(EBI_RT_OK), selected);
    dispatch->addCase(b.getInt32(EBI_RT_WAITING), parked);
    b.SetInsertPoint(parked);
    b.CreateRet(b.getInt32(Waiting)); // Responsibility moved into the saved continuation.
    b.SetInsertPoint(failed);
    stop(processError(result));
    b.SetInsertPoint(selected);
    b.CreateRet(b.CreateCall(next, {current->function->getArg(0), runtimeContext, saved.state,
                                    b.CreateLoad(status, index)}));

    // Both the fast and resumed cases execute exactly this body. The
    // runtime passes a fresh destination and may use a different thread.
    saved.resume(next, [&](Env& bindings) {
        auto remaining = owners;
        auto* invalid = block("bad.index");
        auto* select = b.CreateSwitch(next->getArg(3), invalid, node->clauses.size() + 1);
        auto emit = [&](uint32_t i, const RuntimeNodes& body) {
            auto* arm = block("receive.arm");
            select->addCase(b.getInt32(i), arm);
            b.SetInsertPoint(arm);
            auto local = bindings;
            owners = remaining;
            sequence(body, local);
        };
        for (uint32_t i = 0; i < node->clauses.size(); ++i)
            emit(i, node->clauses[i].body);
        if (!node->args.empty())
            emit(node->clauses.size(), {node->args[1]});
        b.SetInsertPoint(invalid);
        owners = remaining;
        stop(b.getInt32(ResourceTrap));
    });
}
} // namespace ebi::aot
