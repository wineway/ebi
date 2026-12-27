#include "frame_audit.hpp"
#include "ebi/source.hpp"

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <iostream>

namespace {
using namespace ebi::aot;
void check(bool condition, const std::string& detail) {
    if (!condition)
        throw ebi::Error(detail);
}

void probe(const llvm::Module& input, const llvm::Target& target, bool split) {
    auto module = llvm::CloneModule(input);
    llvm::TargetOptions options;
    options.EmitStackSizeSection = true;
    options.FunctionSections = split;
    auto level = split ? llvm::CodeGenOptLevel::Aggressive : llvm::CodeGenOptLevel::None;
    std::unique_ptr<llvm::TargetMachine> machine(target.createTargetMachine(
        module->getTargetTriple(), "x86-64", "", options, llvm::Reloc::PIC_, std::nullopt, level));
    check(bool(machine), "target machine unavailable");
    module->setDataLayout(machine->createDataLayout());
    llvm::SmallVector<char> bytes;
    {
        llvm::raw_svector_ostream stream(bytes);
        llvm::legacy::PassManager passes;
        check(!machine->addPassesToEmitFile(passes, stream, nullptr,
                                            llvm::CodeGenFileType::ObjectFile, false),
              "ELF emission unavailable");
        passes.run(*module);
    }
    auto buffer = llvm::MemoryBufferRef(llvm::StringRef(bytes.data(), bytes.size()), "frames.o");
    auto object = llvm::cantFail(llvm::object::ObjectFile::createObjectFile(buffer));
    auto sizes = machineFrameSizes(*object);
    check(sizes.at("zero") == 0, "lost zero-sized frame");
    check(sizes.at("red_alias") == sizes.at("redzone"), "incorrect alias identity");
    check(sizes.at("nested") >= 256, "truncated multi-byte ULEB");
    check(!sizes.contains("dynamic"), "dynamic alloca given a fixed size");
    check(!sizes.contains("libcall"), "codegen-inserted libcall missed");

    auto expect = [&](std::string_view root, uint64_t size) {
        auto bound = nativeFrameBound(input, sizes, root);
        check(bound.bytes == size, std::string(root) + " wrong bound " + bound.reason);
    };
    auto reject = [&](std::string_view root, std::string_view part) {
        auto bound = nativeFrameBound(input, sizes, root);
        check(!bound.bytes && bound.reason.find(part) != std::string::npos,
              std::string(root) + " wrong refusal " + bound.reason);
    };
    expect("zero", 8);
    expect("redzone", sizes.at("redzone") + 8 + 128);
    expect("nested", sizes.at("nested") + 8 + 8);
    expect("entry", sizes.at("entry") + sizes.at("nested") + 24);
    expect("many", sizes.at("many") + 8 + 7 * 16);
    expect("realign", sizes.at("realign") + 8 + 8 + 2 * 64);
    reject("dynamic", "dynamic");
    reject("unverified", "external");
    reject("indirect", "indirect");
    reject("recursive", "recursive call");
    reject("libcall", "machine helper");
    reject("private_user", "private_helper -> no fixed");
    reject("absent", "missing entry");
    sizes.erase("nested");
    reject("entry", "entry -> nested -> no fixed");
    sizes["nested"] = UINT64_MAX;
    reject("entry", "overflow");

    // Damage a relocated address or the size itself. Neither record can be
    // mistaken for a genuine zero frame, including with per-function sections.
    bool corrupted = false;
    for (const auto& section : object->sections()) {
        if (llvm::cantFail(section.getName()) != ".stack_sizes" || section.getSize() < 9)
            continue;
        auto offset = llvm::object::ELFSectionRef(section).getOffset();
        check(offset + 8 < bytes.size(), "stack section outside object");
        for (unsigned field : {0, 8}) {
            auto& byte = bytes[offset + field];
            auto original = byte;
            byte = char(0x80);
            bool failed = false;
            try {
                machineFrameSizes(*object);
            } catch (const ebi::Error&) {
                failed = true;
            }
            byte = original;
            check(failed, "accepted malformed stack record");
        }
        corrupted = true;
        break;
    }
    check(corrupted, "no mutable records");
}
} // namespace

int main(int argc, char** argv) try {
    check(argc == 2, "expected path to frame_audit.ll");
    check(!llvm::InitializeNativeTarget() && !llvm::InitializeNativeTargetAsmPrinter(),
          "missing x86-64 backend");
    llvm::LLVMContext context;
    llvm::SMDiagnostic diagnostic;
    auto input = llvm::parseAssemblyFile(argv[1], diagnostic, context);
    check(bool(input), diagnostic.getMessage().str());
    std::string error;
    auto* target = llvm::TargetRegistry::lookupTarget(input->getTargetTriple(), error);
    check(target != nullptr, error);
    for (bool split : {false, true})
        probe(*input, *target, split);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
