#include "variant_audit.hpp"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>

#include <iostream>

namespace {
using namespace ebi::aot;

enum class Change {
    None,
    EarlyRead,
    SpeculativeRead,
    InvertedTest,
    WrongStatus,
    WrongProducer,
    BypassedGuard,
    LostError,
    DuplicateLoad,
    MissingLoad,
    WrongField,
    EscapedAddress,
};

void probe(Change change, bool product) {
    llvm::LLVMContext context;
    llvm::Module module("guarded", context);
    llvm::IRBuilder<> b(context);
    auto* i32 = b.getInt32Ty();
    auto* ptr = b.getPtrTy();
    auto* pair = llvm::StructType::get(context, {i32, i32});
    auto* entry = llvm::Function::Create(llvm::FunctionType::get(i32, {i32}, false),
                                         llvm::Function::ExternalLinkage, "entry", module);
    auto block = [&](const char* name) {
        return llvm::BasicBlock::Create(context, name, entry);
    };
    auto* before = block("before");
    auto* success = block("success");
    auto* join = block("join");
    b.SetInsertPoint(before);
    auto* slot = b.CreateAlloca(product ? static_cast<llvm::Type*>(pair) : i32);
    auto callee = module.getOrInsertFunction("write", i32, ptr);
    auto* status = b.CreateCall(callee, {slot});
    if (change == Change::EarlyRead)
        b.CreateLoad(i32, slot);
    llvm::Value* tested = status;
    if (change == Change::WrongStatus || change == Change::WrongProducer)
        tested = entry->getArg(0);
    auto* ok = change == Change::InvertedTest ? b.CreateIsNotNull(tested) : b.CreateIsNull(tested);
    if (change == Change::LostError)
        b.CreateBr(success);
    else if (change == Change::BypassedGuard)
        b.CreateCondBr(ok, success, success);
    else
        b.CreateCondBr(ok, success, join);
    b.SetInsertPoint(success);
    auto load = [&](unsigned i = 0) {
        b.CreateLoad(i32, product ? b.CreateStructGEP(pair, slot, i) : slot);
    };
    if (change != Change::MissingLoad)
        load();
    if (product)
        load(change == Change::WrongField ? 0 : 1);
    if (change == Change::DuplicateLoad)
        load();
    b.CreateBr(join);
    b.SetInsertPoint(join);
    if (product && change != Change::LostError && change != Change::BypassedGuard) {
        auto* address = b.CreatePHI(ptr, 2);
        address->addIncoming(slot, success);
        llvm::Value* inactive = llvm::ConstantPointerNull::get(ptr);
        address->addIncoming(change == Change::EscapedAddress ? slot : inactive, before);
    }
    if (change == Change::SpeculativeRead)
        load();
    b.CreateRet(status);
    if (llvm::verifyModule(module, &llvm::errs()))
        throw ebi::Error("invalid test fixture");
    try {
        auditResultRead({{"payload.ebi", 4, 11},
                         slot,
                         change == Change::WrongProducer ? tested : status,
                         before,
                         success,
                         join,
                         product});
    } catch (const ebi::Error& e) {
        if (change == Change::None || !std::string_view(e.what()).contains("E_LLVM_IR:"))
            throw;
        return;
    }
    if (change != Change::None)
        throw ebi::Error("accepted invalid Result read " + std::to_string(int(change)));
}
} // namespace

int main() try {
    for (bool product : {false, true})
        for (auto change :
             {Change::None, Change::EarlyRead, Change::SpeculativeRead, Change::InvertedTest,
              Change::WrongStatus, Change::WrongProducer, Change::BypassedGuard, Change::LostError,
              Change::DuplicateLoad, Change::MissingLoad})
            probe(change, product);
    probe(Change::WrongField, true);
    probe(Change::EscapedAddress, true);
    std::cout << "PASS successful, failed and malformed result edges\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
