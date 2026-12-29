#include "entry_contracts.hpp"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Transforms/Utils/Cloning.h>

namespace {
using namespace ebi;
using namespace ebi::aot;
constexpr uint64_t byteTurns = 256, wordTurns = 65536, intTurns = uint64_t{1} << 32;

void check(bool ok, const std::string& message) {
    if (!ok)
        throw Error("machine countdown: " + message);
}

// Assemble these bodies directly so an optimizer cannot repair a negative
// case. This tests the decoder in isolation. No fixture is executed.
struct Case {
    const char* name;
    const char* body;
    uint64_t expected{};
};
constexpr Case cases[]{
    {"straight", "nop", 1},
    {"byte", "1: decb %bpl; jne 1b", byteTurns},
    {"word", "1: decw %bp; jne 1b", wordTurns},
    {"integer", "1: decl %ebp; jne 1b", intTurns},
    {"rotate", "1: decb %bpl; movq (%rsp), %rax; je 2f; jmp 1b; 2:", byteTurns},
    {"borrow", "1: subl $1, %esi; jb 2f; jmp 1b; 2:", intTurns},
    {"carry", "1: subl $1, %esi; jae 1b", intTurns},
    {"saved", "1: callq helper; decb %bl; jne 1b", byteTurns},
    {"volatile", "1: callq helper; decb %al; jne 1b"},
    {"alias", "1: xorl %ebp, %ebp; decb %bpl; jne 1b"},
    {"implicit", "1: mulq %rsi; decb %al; jne 1b"},
    {"reload", "1: decb %bpl; movq (%rsp), %rbp; jne 1b"},
    {"bypass", "1: je 2f; decb %bpl; 2: movq (%rsp), %rax; jne 1b"},
    {"push", "1: pushq %rax; decb %bpl; jne 1b"},
    {"stack", "1: movb $0, %spl; decb %bpl; jne 1b"},
    {"stackstep", "1: decb %spl; jne 1b"},
    {"flags", "1: decb %bpl; testq %rax, %rax; jne 1b"},
    {"skip", "1: je 2f; decb %bpl; 2: jne 1b"},
    {"extra", "1: je 1b; decb %bpl; jne 1b"},
    {"twice", "1: decb %bpl; jne 1b; 2: decb %bl; jne 2b"},
    {"condition", "1: decb %bpl; je 1b"},
    {"stride", "1: subl $2, %esi; jne 1b"},
    {"wide", "1: decq %rbp; jne 1b"},
};

void controls(const llvm::object::ObjectFile& object) {
    RuntimeModule source{"x"};
    auto& fn = source.functions.emplace_back();
    for (auto& test : cases) {
        fn.key = {test.name, 0};
        const auto root = symbol(source.name, fn.key);
        EntryClosures allowed{{{source.name, fn.key}, {root, "helper"}}};
        auto probe = [&](const std::map<std::string, uint64_t>& bounds) {
            auto bodies = recordMachineBodies(source, allowed, object, bounds);
            return bodies ? bodies->at(root).at(root).iterations : 0;
        };
        check(probe({}) == (test.expected == 1 ? 1u : 0u), root + " without a loop proof");
        check(probe({{root, intTurns}}) == test.expected, root + " with a loop proof");
        if (test.expected > 1) {
            check(!probe({{root, test.expected - 1}}), root + " exceeds its bound");
            check(!probe({{root + ".local", intTurns}}), root + " mismatched instance");
        }
        if (test.expected == byteTurns) {
            fn.requirements["no_gc"] = {};
            bool refused = false;
            try {
                entryMachineBodies(source, allowed, object);
            } catch (const Error& e) {
                refused = std::string_view(e.what()).contains("unbounded machine path");
            }
            fn.requirements.clear();
            check(refused, root + " cannot satisfy an acyclic entry contract");
        }
    }
}

// Generate two genuine loops. The caller's body must pay for every turn
// of its private callee on every iteration, with checked multiplication.
llvm::Function* counted(llvm::Module& ir, const std::string& name, unsigned bits,
                        llvm::Function* callee = nullptr) {
    llvm::IRBuilder<> b(ir.getContext());
    auto* type = b.getIntNTy(bits);
    auto* signature = llvm::FunctionType::get(b.getVoidTy(), {b.getPtrTy(), type}, false);
    auto* fn = llvm::Function::Create(
        signature, callee ? llvm::Function::ExternalLinkage : llvm::Function::InternalLinkage, name,
        ir);
    auto* entry = llvm::BasicBlock::Create(ir.getContext(), "entry", fn);
    auto* loop = llvm::BasicBlock::Create(ir.getContext(), "loop", fn);
    auto* done = llvm::BasicBlock::Create(ir.getContext(), "done", fn);
    b.SetInsertPoint(entry);
    b.CreateCondBr(b.CreateIsNull(fn->getArg(1)), done, loop);
    b.SetInsertPoint(loop);
    auto* count = b.CreatePHI(type, 2);
    count->addIncoming(fn->getArg(1), entry);
    if (callee)
        b.CreateCall(callee, {fn->getArg(0), b.CreateTrunc(count, callee->getArg(1)->getType())});
    else
        b.CreateStore(count, fn->getArg(0), true);
    auto* next = b.CreateSub(count, llvm::ConstantInt::get(type, 1));
    count->addIncoming(next, loop);
    b.CreateCondBr(b.CreateIsNull(next), done, loop);
    b.SetInsertPoint(done);
    b.CreateRetVoid();
    return fn;
}
} // namespace

void checkMachineCountdown() {
    check(!llvm::InitializeNativeTarget() && !llvm::InitializeNativeTargetAsmPrinter() &&
              !llvm::InitializeNativeTargetAsmParser(),
          "missing x86-64 backend");
    llvm::Triple triple("x86_64-unknown-linux-gnu");
    std::string why;
    auto* target = llvm::TargetRegistry::lookupTarget(triple, why);
    check(target, why);
    llvm::TargetOptions options;
    options.EmitStackSizeSection = true;
    std::unique_ptr<llvm::TargetMachine> machine(
        target->createTargetMachine(triple, "x86-64", "", options, llvm::Reloc::PIC_));
    check(bool(machine), "target machine unavailable");

    llvm::LLVMContext context;
    llvm::Module ir("bounds", context);
    ir.setTargetTriple(triple);
    ir.setDataLayout(machine->createDataLayout());
    ir.appendModuleInlineAsm(".text\n.type helper,@function\nhelper: retq\n.size helper,.-helper");
    for (auto& test : cases) {
        auto name = symbol("x", {test.name, 0});
        ir.appendModuleInlineAsm(".globl " + name + "\n.type " + name + ",@function\n" + name +
                                 ":\n" + test.body + "\nretq\n.size " + name + ",.-" + name);
    }
    for (auto bits : {8, 32}) {
        auto suffix = std::to_string(bits);
        counted(ir, symbol("x", {"outer" + suffix, 2}), 32, counted(ir, "inner" + suffix, bits));
    }
    llvm::SmallVector<char> bytes;
    {
        auto copy = llvm::CloneModule(ir);
        llvm::raw_svector_ostream stream(bytes);
        llvm::legacy::PassManager passes;
        check(!machine->addPassesToEmitFile(passes, stream, nullptr,
                                            llvm::CodeGenFileType::ObjectFile),
              "ELF emission unavailable");
        passes.run(*copy);
    }
    auto object = llvm::cantFail(llvm::object::ObjectFile::createObjectFile(
        llvm::MemoryBufferRef(llvm::StringRef(bytes.data(), bytes.size()), "bounds.o")));
    controls(*object);
    for (auto bits : {8, 32}) {
        const auto suffix = std::to_string(bits), inner = "inner" + suffix;
        RuntimeModule source{"x"};
        auto& fn = source.functions.emplace_back();
        fn.key = {"outer" + suffix, 2};
        fn.exported = true;
        const auto root = symbol(source.name, fn.key);
        EntryClosures allowed{{{source.name, fn.key}, {root, inner}}};
        std::map<std::string, uint64_t> limits{{root, intTurns}, {inner, uint64_t{1} << bits}};
        auto machineBodies = recordMachineBodies(source, allowed, *object, limits);
        check(bool(machineBodies), "missing nested loop bodies");
        const auto& bodies = machineBodies->at(root);
        const auto& caller = bodies.at(root);
        const auto& callee = bodies.at(inner);
        check(caller.iterations == intTurns && callee.iterations == limits.at(inner) &&
                  caller.calls == std::vector{inner},
              "unexpected nested machine loop");
        auto rows = recordReuseBounds(source, {inner}, limits, ir, ir, *object);
        if (bits == 32) {
            check(!rows, "accepted overflowing nested work");
            continue;
        }
        const auto cost = (caller.instructions + byteTurns * callee.instructions) * intTurns;
        check(rows && rows->size() == 1 &&
                  rows->front().getAsObject()->getInteger("instruction_bound") == int64_t(cost),
              "wrong nested instruction bound");
        auto stale = llvm::CloneModule(ir);
        auto* body = stale->getFunction(inner)->getEntryBlock().getTerminator()->getSuccessor(1);
        auto* count = llvm::cast<llvm::PHINode>(&body->front());
        auto* step = llvm::cast<llvm::BinaryOperator>(count->getIncomingValue(1));
        step->setOperand(1, llvm::ConstantInt::get(count->getType(), 0));
        check(!recordReuseBounds(source, {inner}, limits, ir, *stale, *object),
              "lost progress in optimized IR");
        limits[inner] = 1;
        check(!recordReuseBounds(source, {inner}, limits, ir, ir, *object),
              "source count does not cover the emitted loop");
    }
}
