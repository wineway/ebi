#include "../processes/ebi_processes.h"
#include "ebi/contracts.hpp"
#include "emitter.hpp"
#include "runtime_visit.hpp"

#include <algorithm>

namespace ebi::aot {
bool needsProcesses(const RuntimeProgram& program) {
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions) {
            bool spawns = false;
            size_t references{}, directSends{};
            visitTerms(fn.clauses, [&](const RuntimeNode& node) {
                spawns |= spawnPrimitive(*node);
                references += selfPrimitive(*node);
                if (node->op == Op::BinaryOp && node->text == "!" && node->args.size() == 2)
                    directSends += selfPrimitive(*node->args.front());
            });
            // A direct self-send never materializes a PID and keeps its
            // original mailbox-only ABI even when several sends occur.
            if (spawns || references != directSends)
                return true;
        }
    return false;
}

Value Emitter::processId(const RuntimeNode& node) {
    if (failedGuard || !runtimeContext)
        reject(node->loc, "self/0 requires an active process group");
    auto* dest = temporary(b.getInt64Ty());
    auto* status = runtimeCall("self_pid", {dest, runtimeContext});
    propagate(b.CreateSelect(b.CreateIsNull(status), b.getInt32(Success), processError(status)),
              false);
    processCalls.push_back(llvm::json::Object{
        {"operation", "self"}, {"source", node->loc.str()}, {"value_id", node->valueId}});
    return {Value::Process, b.CreateLoad(b.getInt64Ty(), dest), false, nullptr, node->type};
}

Value Emitter::spawnProcess(const RuntimeNode& node, Env& env) {
    const auto& loc = node->loc;
    if (failedGuard || !runtimeContext)
        reject(loc, "spawn/1 requires an active process group");
    const auto& source = node->args.front();
    RuntimeNode reference;
    // A named reference carries its syntactic arity as a child node. It has
    // no captured arguments to evaluate in the spawning process.
    if (source->op == Op::Ref && source->args.size() == 1 && source->args.front()->op == Op::Int &&
        source->args.front()->text == "0") {
        reference = source;
    } else if (source->op == Op::Lambda && source->clauses.size() == 1) {
        const auto& arm = source->clauses.front();
        if (arm.patterns.empty() && arm.guards.empty() && arm.body.size() == 1 &&
            arm.body[0]->op == Op::Call)
            reference = arm.body[0];
    }
    if (!reference || !reference->target || reference->target->external)
        reject(source->loc, "spawn requires a known nullary function or forwarding closure");
    const auto& child = target(reference, true);
    const auto& payload = child.payload;
    if (child.callerSlot() || child.tagged || child.variantOutput ||
        !(simpleInt(payload) || payload->kind == K::Float || booleanType(payload) ||
          payload->kind == K::Literal))
        reject(source->loc, "a spawned function must return a plain scalar");
    const auto count = reference->op == Op::Ref ? size_t{0} : reference->args.size();
    if (count != child.source.inputs.size() || child.function->arg_size() != count + 2)
        reject(source->loc, "incompatible spawn argument layout");

    // A forwarding closure may only look up already evaluated values or
    // constants. Evaluating a general argument here would move child work
    // (including failures, allocations and sends) into the parent process.
    std::vector<T*> fields;
    std::vector<V*> values;
    for (size_t i = 0; i < count; ++i) {
        const auto& arg = reference->args[i];
        auto domain = scalarDomain(child.source.inputs[i]);
        if (modeType(child.source.inputs[i]) || !(domain->kind == K::Pid || simpleInt(domain) ||
                                                  domain->kind == K::Float || booleanType(domain)))
            reject(arg->loc, "spawn accepts only independent numeric, boolean and PID arguments");
        const bool variable =
            arg->op == Op::Var && arg->binding &&
            std::ranges::find(source->captures, arg->binding) != source->captures.end();
        const bool literal = arg->op == Op::Int || arg->op == Op::Float || arg->op == Op::Atom;
        if ((!variable && !literal) || arg->stack || arg->gc || !arg->args.empty())
            reject(arg->loc, "a spawn argument must be captured or literal");
        auto value = expression(arg, env);
        auto* packed = pack(value, domain, arg->loc);
        if (packed->getType() != child.function->getArg(i + 2)->getType() ||
            (!packed->getType()->isIntegerTy() && !packed->getType()->isFloatingPointTy()))
            reject(arg->loc, "incompatible spawn scalar representation");
        fields.push_back(packed->getType());
        values.push_back(packed);
    }

    // Use a packed capture with explicit unaligned accesses. No padding or
    // process-local pointer is copied to the scheduler.
    auto* frame = llvm::StructType::get(context, fields, true);
    const auto bytes = output.getDataLayout().getTypeAllocSize(frame).getFixedValue();
    if (bytes > EBI_PROCESS_MAX_CAPTURE)
        reject(loc, "spawn arguments exceed the process capture limit");
    auto* ptr = b.getPtrTy();
    V* data = llvm::ConstantPointerNull::get(ptr);
    if (!fields.empty()) {
        data = temporary(frame);
        for (unsigned i = 0; i < fields.size(); ++i)
            b.CreateAlignedStore(values[i], b.CreateStructGEP(frame, data, i), llvm::Align(1));
    }

    // The driver has entered the child's process interval. Its first
    // argument is a fresh child-owned result slot. Use the context supplied
    // on that turn, never the caller's context or result destination.
    auto* signature = llvm::FunctionType::get(b.getInt32Ty(), {ptr, ptr, ptr}, false);
    auto* start = llvm::Function::Create(
        signature, llvm::GlobalValue::InternalLinkage,
        current->function->getName() + ".spawn." + std::to_string(node->valueId), output);
    start->addFnAttr(llvm::Attribute::NoUnwind);
    llvm::IRBuilder<> emit(llvm::BasicBlock::Create(context, "entry", start));
    std::vector<V*> args{start->getArg(0), start->getArg(1)};
    for (unsigned i = 0; i < fields.size(); ++i) {
        auto* address = emit.CreateStructGEP(frame, start->getArg(2), i);
        args.push_back(emit.CreateAlignedLoad(fields[i], address, llvm::Align(1)));
    }
    emit.CreateRet(emit.CreateCall(child.function, args));
    auto* pid = temporary(b.getInt64Ty());
    auto* status = runtimeCall("spawn", {pid, runtimeContext, data, b.getInt64(bytes), start});
    propagate(b.CreateSelect(b.CreateIsNull(status), b.getInt32(Success), processError(status)),
              false);
    processCalls.push_back(llvm::json::Object{{"operation", "spawn"},
                                              {"source", loc.str()},
                                              {"value_id", node->valueId},
                                              {"start", start->getName().str()},
                                              {"target", child.function->getName().str()},
                                              {"capture_bytes", bytes}});
    return {Value::Process, b.CreateLoad(b.getInt64Ty(), pid), false, nullptr, node->type};
}
} // namespace ebi::aot
