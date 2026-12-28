#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {
namespace {
[[noreturn]] void lost(const Loc& loc, std::string_view detail) {
    fail(loc, "E_TRANSFER_ORIGIN: " + std::string(detail));
}
} // namespace

// The ledger is local to one translation unit. In particular an acquisition
// number denotes a holder, not a runtime handle or an allocation ordinal.
// A call returning its input gives the caller a new holder.
void Emitter::noteHandoff(const Owner& held, const Loc& loc, unsigned valueId,
                          std::string_view kind, std::string_view target, unsigned operand,
                          const std::string& path) {
    if (!held.origin || held.origin > acquisitions.size())
        lost(loc, "missing acquisition");
    const auto& source = acquisitions[held.origin - 1];
    handoffReport.push_back(
        llvm::json::Object{{"symbol", current->function->getName().str()},
                           {"source", loc.str()},
                           {"value_id", valueId},
                           {"holder", held.origin},
                           {"acquired_at", source.loc.str()},
                           {"producer", source.valueId},
                           {"kind", std::string(kind)},
                           {"target", std::string(target)},
                           {"operand", operand},
                           {"path", path.empty() ? "root" : path},
                           {"transfer", llvm::json::Object{{"gc_heap_words", 0},
                                                           {"native_allocations", 0},
                                                           {"payload_bytes_copied", 0},
                                                           {"resource_table_updates", 0}}}});
}

// Pattern binding only changes the compiler environment. Check that every
// owned projection still names the exact input operand, including aliases
// of an entire tagged tuple. A borrowed input has no destruction obligation.
void Emitter::checkBinding(const RuntimeNode& pat, const Value& input, const Value& bound,
                           const std::string& path) {
    if (input.kind != bound.kind || input.fields.size() != bound.fields.size())
        lost(pat->loc, "binding changed representation");
    if (input.kind == Value::Cell || input.kind == Value::Buffer) {
        if (input.data != bound.data)
            lost(pat->loc, "binding changed handle");
        for (const auto& held : owners)
            if (held.names(input.data))
                noteHandoff(held, pat->loc, pat->valueId, "binding", pat->text, pat->binding, path);
    }
    for (size_t i = 0; i < input.fields.size(); ++i) {
        auto pos = i + (input.kind == Value::Result ? 2 : 1);
        checkBinding(pat, input.fields[i], bound.fields[i], path + "." + std::to_string(pos));
    }
}

// Prepare a single, side-effect-free SSA witness. There is no runtime
// ownership API. Until every argument and entry check has succeeded the
// caller retains its ordinary exception cleanup.
V* Emitter::transfer(const Value& value, const Loc& loc, V* physical, std::string target,
                     unsigned operand, unsigned valueId, llvm::PHINode* loop) {
    bool handle = value.kind == Value::Cell || value.kind == Value::Buffer;
    if (!handle && value.kind != Value::Bytes)
        return physical;
    auto owns = [&](const Owner& held) {
        return held.names(value.data);
    };
    if (std::ranges::none_of(owners, owns)) {
        // A statically absent variant arm contains an inert zero column.
        // No source operation or ABI parameter can construct this handle.
        // The tag check excludes this edge before any observation.
        auto* constant = llvm::dyn_cast<llvm::ConstantInt>(value.data);
        if (handle && value.inactiveHandle && physical == value.data && constant &&
            constant->isZero())
            return physical;
        reject(loc, "cannot transfer a borrowed value or an untracked native allocation");
    }
    if (handle) {
        if (physical != value.data || !physical->getType()->isIntegerTy(64))
            lost(loc, "handle or representation changed at handoff");
        auto kind = target.empty()                     ? "result"
                    : target.starts_with("ebi_rt_v1_") ? "consume"
                                                       : "argument";
        for (const auto& held : owners) {
            if (!owns(held))
                continue;
            if (held.kind != value.kind)
                lost(loc, "incompatible conditional owner");
            noteHandoff(held, loc, valueId, kind, target, operand);
        }
        auto* marker = b.Insert(new llvm::FreezeInst(physical));
        handoffs.push_back({marker, physical, loc, std::move(target), operand, loop});
        physical = marker;
    }
    std::erase_if(owners, owns);
    return physical;
}

// Validate actual uses after the CFG (including recursive backedges) is
// complete. A witness may feed only its intended ABI slot. Replacing it by
// the original SSA value erases the entire handoff before any LLVM pass.
void Emitter::eraseHandoffs() {
    for (const auto& site : handoffs) {
        auto* marker = site.marker;
        if (marker->getOperand(0) != site.input || !marker->hasOneUse())
            lost(site.loc, "missing or duplicated handle");
        const auto& use = *marker->use_begin();
        auto* user = use.getUser();
        if (site.target.empty()) {
            auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
            if (!store || !store->isSimple() || store->getValueOperand() != marker ||
                store->getPointerOperand() != marker->getFunction()->getArg(0))
                lost(site.loc, "result does not reach its caller slot");
        } else if (auto* call = llvm::dyn_cast<llvm::CallBase>(user)) {
            if (!call->getCalledFunction() || call->getCalledFunction()->getName() != site.target ||
                site.operand >= call->arg_size() || call->getArgOperand(site.operand) != marker)
                lost(site.loc, "wrong call or argument");
        } else if (!site.loop || user != site.loop ||
                   site.loop->getIncomingBlock(use.getOperandNo()) != marker->getParent()) {
            lost(site.loc, "unexpected handoff consumer");
        }
    }
    for (const auto& site : handoffs) {
        site.marker->replaceAllUsesWith(site.input);
        site.marker->eraseFromParent();
    }
    handoffs.clear();
}
} // namespace ebi::aot
