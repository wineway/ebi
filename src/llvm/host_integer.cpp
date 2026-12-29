#include "emitter.hpp"

#include <algorithm>

namespace ebi::aot {
HostInteger hostInteger(std::string_view selection) {
    auto plain = [](std::string_view name) {
        return !name.empty() && 'a' <= name.front() && name.front() <= 'z' &&
               std::ranges::all_of(name, [](char c) {
                   return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') ||
                          ('0' <= c && c <= '9') || c == '_';
               });
    };
    auto split = selection.find(':');
    if (split == std::string_view::npos || !selection.ends_with("/0"))
        throw Error("E_LLVM_OPTION: expected --host-integer module:function/0");
    auto module = std::string(selection.substr(0, split));
    auto name = std::string(selection.substr(split + 1, selection.size() - split - 3));
    if (!plain(module) || !plain(name))
        throw Error("E_LLVM_OPTION: --host-integer requires unquoted identifiers");
    return {module, name,
            "ebi_host_integer_v1_" + std::to_string(module.size()) + "_" + module + "_" + name +
                "_0"};
}

Value Emitter::hostCall(const RuntimeNode& node) {
    const auto& target = *node->target;
    if (!host || !target.external || target.checked || target.module != host->module ||
        target.key != Key{host->name, 0} || !node->args.empty() || contextual || inGuard)
        reject(node->loc, "cannot call an unverified external function");
    // The adapter is effectful. Neither the header nor a previous successful
    // call justifies a range, reordering, or reuse of this result.
    auto* type = b.getInt128Ty();
    auto* dest = temporary(type);
    auto callee = output.getOrInsertFunction(host->symbol, b.getInt32Ty(), b.getPtrTy());
    auto* status = b.CreateCall(callee, {dest}, "host.status");
    status->setDoesNotThrow();
    auto [result, success] = readPayload(range({}, {}), type, dest, status, node->loc);
    require(success, AbiMismatch);
    // Only the i128 carrier was checked here. A use of this result cannot
    // inherit facts from a handwritten signature.
    result.integerFacts.reset();
    hostCalls.push_back(llvm::json::Object{{"function", current->function->getName().str()},
                                           {"symbol", host->symbol},
                                           {"source", node->loc.str()},
                                           {"value_id", node->valueId},
                                           {"target", host->module + ":" + host->name + "/0"},
                                           {"abi", "host-integer-v1"},
                                           {"payload", "i128"},
                                           {"failure", "abi_mismatch"}});
    return result;
}
} // namespace ebi::aot
