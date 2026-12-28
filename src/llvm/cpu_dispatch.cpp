#include "cpu_dispatch.hpp"

#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

namespace ebi::aot {
namespace {
using Builder = llvm::IRBuilder<>;
using Fn = llvm::Function;
using V = llvm::Value;

constexpr const char* names[]{"baseline", "avx2", "avx512"};

Fn* localQuery(llvm::Module& module, llvm::StringRef name) {
    auto* type = llvm::FunctionType::get(llvm::Type::getInt32Ty(module.getContext()), false);
    auto* fn = Fn::Create(type, Fn::InternalLinkage, name, module);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    return fn;
}

// CPUID is part of the x86-64 baseline. Use fixed output registers so LLVM
// saves RBX as required by the host ABI. No compiler-rt or loader dependency.
V* cpuid(Builder& b, unsigned leaf) {
    auto* i32 = b.getInt32Ty();
    auto* result = llvm::StructType::get(i32, i32, i32, i32);
    auto* type = llvm::FunctionType::get(result, {i32, i32}, false);
    auto* op = llvm::InlineAsm::get(type, "cpuid", "={ax},={bx},={cx},={dx},0,2", true);
    return b.CreateCall(op, {b.getInt32(leaf), b.getInt32(0)});
}

// CPUID: XSAVE and OSXSAVE. Keep this operation on its guarded edge even
// when the cold resolver is optimized. Only the low half of XCR0 is needed.
V* xcr0(Builder& b) {
    auto* i32 = b.getInt32Ty();
    auto* type = llvm::FunctionType::get(llvm::StructType::get(i32, i32), {i32}, false);
    auto* op = llvm::InlineAsm::get(type, "xgetbv", "={ax},={dx},{cx}", true);
    return b.CreateExtractValue(b.CreateCall(op, {b.getInt32(0)}), 0);
}

Fn* detector(llvm::Module& module, CpuLimit limit) {
    auto* fn = localQuery(module, "ebi.cpu.detect");
    fn->addFnAttr(llvm::Attribute::Cold);
    fn->addFnAttr(llvm::Attribute::NoInline);
    auto block = [&](const char* name) {
        return llvm::BasicBlock::Create(module.getContext(), name, fn);
    };
    Builder b(block("entry"));
    auto* baseline = block("baseline");
    auto require = [&](V* condition, const char* next) {
        auto* pass = block(next);
        b.CreateCondBr(condition, pass, baseline);
        b.SetInsertPoint(pass);
    };
    auto has = [&](V* bits, unsigned mask) {
        return b.CreateICmpEQ(b.CreateAnd(bits, b.getInt32(mask)), b.getInt32(mask));
    };

    require(b.CreateICmpUGE(b.CreateExtractValue(cpuid(b, 0), 0), b.getInt32(7)), "features");
    auto* ecx = b.CreateExtractValue(cpuid(b, 1), 2);
    // SSE3, SSSE3, SSE4.1, SSE4.2 (includes CRC32), POPCNT, XSAVE, OSXSAVE, AVX.
    constexpr unsigned common = (1u << 0) | (1u << 9) | (1u << 19) | (1u << 20) | (1u << 23) |
                                (1u << 26) | (1u << 27) | (1u << 28);
    require(has(ecx, common), "extended.state");
    auto* state = xcr0(b);
    auto* ebx = b.CreateExtractValue(cpuid(b, 7), 1);
    auto* ymmState = has(state, 0x6);
    auto* avx2 = has(ebx, 1u << 5);
    require(b.CreateAnd(ymmState, avx2), "avx2");
    if (limit == CpuLimit::Avx512) {
        // LLVM's +avx512f implies AVX2, FMA and F16C. Also check that the OS
        // saves opmask, ZMM_Hi256 and Hi16_ZMM before entering any EVEX code.
        auto* fmaAndF16c = has(ecx, (1u << 12) | (1u << 29));
        auto* avx512f = has(ebx, 1u << 16);
        auto* extra = b.CreateAnd(fmaAndF16c, avx512f);
        b.CreateRet(
            b.CreateSelect(b.CreateAnd(extra, has(state, 0xe6)), b.getInt32(2), b.getInt32(1)));
    } else
        b.CreateRet(b.getInt32(1));
    b.SetInsertPoint(baseline);
    b.CreateRet(b.getInt32(0));
    return fn;
}

Fn* selector(llvm::Module& module, CpuLimit limit, const std::string& name) {
    auto* select = localQuery(module, "ebi.cpu.select");
    auto& context = module.getContext();
    Builder b(llvm::BasicBlock::Create(context, "entry", select));
    if (limit == CpuLimit::Baseline)
        b.CreateRet(b.getInt32(0));
    else {
        // Cache just the tier, with no associated data to publish. A racing
        // first call can probe independently. All later paths use one load.
        auto* cache = new llvm::GlobalVariable(module, b.getInt32Ty(), false, Fn::InternalLinkage,
                                               b.getInt32(UINT32_MAX), "ebi.cpu.choice");
        auto* cold = llvm::BasicBlock::Create(context, "probe", select);
        auto* hit = llvm::BasicBlock::Create(context, "cached", select);
        auto* level = b.CreateLoad(b.getInt32Ty(), cache);
        level->setAtomic(llvm::AtomicOrdering::Monotonic);
        b.CreateCondBr(b.CreateICmpEQ(level, cache->getInitializer()), cold, hit);
        b.SetInsertPoint(hit);
        b.CreateRet(level);
        b.SetInsertPoint(cold);
        auto* detected = b.CreateCall(detector(module, limit));
        auto* race =
            b.CreateAtomicCmpXchg(cache, cache->getInitializer(), detected, llvm::Align(4),
                                  llvm::AtomicOrdering::Monotonic, llvm::AtomicOrdering::Monotonic);
        auto* installed = b.CreateExtractValue(race, 1);
        auto* previous = b.CreateExtractValue(race, 0);
        b.CreateRet(b.CreateSelect(installed, detected, previous));
    }
    // Keep internal calls independent of symbol interposition on the public
    // query. The query and all dispatch sites share the same private cache.
    auto* query = Fn::Create(select->getFunctionType(), Fn::ExternalLinkage, name, module);
    query->addFnAttr(llvm::Attribute::NoUnwind);
    b.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", query));
    b.CreateRet(b.CreateCall(select));
    return select;
}

Fn* cloneKernel(Fn& kernel, unsigned tier, llvm::json::Object& info) {
    llvm::ValueToValueMapTy map;
    auto* clone = llvm::CloneFunction(&kernel, map);
    clone->setName(kernel.getName() + "." + names[tier]);
    clone->setLinkage(Fn::InternalLinkage);
    clone->setVisibility(Fn::DefaultVisibility);
    clone->setDSOLocal(true);
    clone->addFnAttr(llvm::Attribute::NoInline);
    if (tier) {
        clone->addFnAttr("target-features", tier == 1 ? "+avx2" : "+avx512f,+evex512");
        clone->addFnAttr("prefer-vector-width", tier == 1 ? "256" : "512");
    }
    // Preserve each private symbol for inspection after linking. The bodies
    // start from the same pre-optimization IR, including all slow-path exits.
    llvm::appendToCompilerUsed(*kernel.getParent(), {clone});
    info[names[tier]] = clone->getName().str();
    return clone;
}

llvm::json::Object version(llvm::Argument& length, Fn& select, CpuLimit limit) {
    auto& kernel = *length.getParent();
    llvm::json::Object info{{"symbol", kernel.getName().str()}};
    llvm::SmallVector<Fn*, 3> bodies;
    for (unsigned tier = 0; tier <= unsigned(limit); ++tier)
        bodies.push_back(cloneKernel(kernel, tier, info));
    // Retain the existing signature, linkage, visibility, and all call sites.
    auto linkage = kernel.getLinkage();
    kernel.deleteBody();
    kernel.setLinkage(linkage);
    auto* dispatch = Fn::Create(kernel.getFunctionType(), Fn::InternalLinkage,
                                kernel.getName() + ".dispatch", kernel.getParent());
    dispatch->addFnAttr(llvm::Attribute::NoUnwind);
    // Keep the detector's register saves off the short path. With no optional
    // tier the selector is constant and the extra branch can fold away.
    if (limit != CpuLimit::Baseline)
        dispatch->addFnAttr(llvm::Attribute::NoInline);
    auto block = [](Fn& fn, const char* name) {
        return llvm::BasicBlock::Create(fn.getContext(), name, &fn);
    };
    Builder b(block(kernel, "entry"));
    auto forward = [&](Fn& from, Fn* to) {
        llvm::SmallVector<V*> args;
        for (auto& arg : from.args())
            args.push_back(&arg);
        auto* call = b.CreateCall(to, args);
        call->setTailCallKind(llvm::CallInst::TCK_Tail);
        b.CreateRet(call);
        return call;
    };
    auto* small = block(kernel, "baseline");
    auto* large = block(kernel, "dispatch");
    b.CreateCondBr(b.CreateICmpULT(&length, b.getInt64(minimumDispatchLength)), small, large);
    b.SetInsertPoint(small);
    auto* shortCall = forward(kernel, bodies.front());
    // Inline only this call site. Preserve the inspectable baseline kernel
    // reached from the long-input selector and honor --no-inline.
    if (limit != CpuLimit::Baseline && !kernel.hasFnAttribute(llvm::Attribute::NoInline))
        shortCall->addFnAttr(llvm::Attribute::AlwaysInline);
    b.SetInsertPoint(large);
    forward(kernel, dispatch);

    b.SetInsertPoint(block(*dispatch, "entry"));
    auto* level = b.CreateCall(&select);
    auto* base = block(*dispatch, names[0]);
    auto* branch = b.CreateSwitch(level, base, bodies.size() - 1);
    for (unsigned tier = 0; tier < bodies.size(); ++tier) {
        auto* choice = tier ? block(*dispatch, names[tier]) : base;
        if (tier)
            branch->addCase(b.getInt32(tier), choice);
        b.SetInsertPoint(choice);
        forward(*dispatch, bodies[tier]);
    }
    return info;
}
} // namespace

std::string cpuSelectorName(llvm::StringRef source) {
    return "ebi_cpu_v1_" + std::to_string(source.size()) + "_" + source.str();
}

llvm::json::Object dispatchReductions(llvm::Module& module, llvm::ArrayRef<llvm::Argument*> lengths,
                                      CpuLimit limit) {
    auto query = cpuSelectorName(module.getName());
    auto* select = selector(module, limit, query);
    llvm::json::Array kernels;
    for (auto* length : lengths)
        kernels.push_back(version(*length, *select, limit));
    return llvm::json::Object{{"selector", query},
                              {"limit", names[unsigned(limit)]},
                              {"minimum_length", minimumDispatchLength},
                              {"kernels", std::move(kernels)}};
}
} // namespace ebi::aot
