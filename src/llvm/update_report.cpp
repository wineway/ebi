#include "binding.hpp"
#include "update_model.hpp"

#ifdef EBI_NATIVE_BINDINGS
#include "runtime_identity.hpp"
#endif

namespace ebi::aot {
llvm::json::Array updateReport(const RuntimeProgram& program) {
    using namespace llvm::json;
    Array updates;
    auto claims = update::claims(program);
    std::map<const CheckedWrite*, const update::Claim*> byWrite;
    for (auto& claim : claims)
        byWrite.emplace(&claim.write, &claim);
    for (auto& module : program.modules)
        for (auto& fn : module.functions) {
            if (!fn.contract || !fn.contract->update)
                continue;
            auto& relation = *fn.contract->update;
            Array sites;
            for (auto& step : relation.steps) {
                Array operands;
                for (auto id : step.arguments)
                    operands.push_back(id);
                sites.push_back(Object{{"value_id", step.valueId},
                                       {"operation", step.operation},
                                       {"source", step.loc.str()},
                                       {"object", std::string(sourceName(step.source))},
                                       {"arguments", std::move(operands)},
                                       {"snapshot_observed", step.mayCopyOld},
                                       {"allocation_observed", step.mayAllocate}});
            }
            Object properties;
            for (std::string name : {"in_place", "no_copy", "zero_alloc", "no_alloc"})
                properties[name] = fn.requirements.contains(name) ? "pending" : "not requested";
            Object entry{
                {"function", module.name + ":" + label(fn.sourceKey)},
                {"symbol", symbol(module.name, fn.key)},
                {"source", fn.loc.str()},
                {"input", relation.input + 1},
                {"result_path", "root"},
                {"resource", relation.cell ? "cell" : "buffer"},
                {"result_source", std::string(sourceName(relation.result))},
                {"storage_identity", nullptr},
                {"generation", nullptr},
                {"scope", "checked entry to all exits"},
                {"old_payload", std::string(trafficName(relation.oldPayload))},
                {"unknown_resource_calls", relation.unknownCalls},
                {"source_write_on_return", relation.writesOnReturn ? "established" : "unknown"},
                {"operations", std::move(sites)},
                {"requirements", std::move(properties)},
                {"native_allocations", nullptr},
                {"gc_heap_words", nullptr},
                {"old_payload_bytes_copied", nullptr},
                {"new_data_bytes_written", nullptr}};
            if (auto& write = relation.checkedWrite) {
                entry["evidence"] = "checked handle flow in LLVM IR before/after and x86-64 ELF";
                Object checked{{"value_id", write->write},
                               {"source", relation.steps.front().loc.str()},
                               {"success_result", write->result},
                               {"failure_drop", write->cleanup},
                               {"destructor", "ebi_rt_v1_drop"}};
                if (write->offsetInput)
                    checked["offset_input"] = *write->offsetInput + 1;
                else
                    checked["offset"] = write->offset;
                if (relation.cell) {
                    checked["operation"] = "ebi_rt_v1_cell_store";
                    checked["identity"] = write->identity;
                    auto& layout = *byWrite.at(&*write);
                    if (write->record()) {
                        checked["record_input"] = write->data + 1;
                        checked["layout_bytes"] = layout.bytes;
                        checked["alignment"] = layout.alignment;
                        Array fields;
                        uint64_t total{};
                        for (size_t i = 0; i < layout.offsets.size(); ++i) {
                            fields.push_back(Object{{"index", i + 1},
                                                    {"offset", layout.offsets[i]},
                                                    {"bits", write->bits(i)},
                                                    {"slot_offset", layout.offsets[i]}});
                            total += write->bits(i) / 8;
                        }
                        checked["fields"] = std::move(fields);
                        checked["field_bytes"] = total;
                    } else {
                        checked["scalar_input"] = write->data + 1;
                        checked["scalar_bits"] = write->bits(0);
                        checked["length"] = layout.bytes;
                    }
                    checked["validation"] = Object{
                        {"before_ir", "checked"}, {"after_ir", "checked"}, {"elf", "checked"}};
                } else {
                    checked["operation"] = "ebi_rt_v1_write";
                    checked["binary_input"] = write->data + 1;
                    checked["length"] = "byte_size(binary_input)";
                }
                entry["write"] = std::move(checked);
                entry["pending"] =
                    Array{"runtime storage, generation and copy behavior",
                          "memory and allocation proofs", "final link and load bindings"};
            } else {
                entry["evidence"] = "checked source only";
                entry["pending"] =
                    Array{"outside the audited single-write subset", "runtime behavior and costs",
                          "memory proof", "final link and load bindings"};
            }
            updates.push_back(std::move(entry));
        }
    return updates;
}

namespace {
// The declaration name is issued by Verified after checking the entire
// model. Identical templates may have distinct batch-qualified names.
const VerifiedUpdate* updateProof(const RuntimeProgram& program, const std::string& module,
                                  const RuntimeFunction& fn) {
    auto it = program.verifiedUpdates.find({module, fn.key});
    if (it == program.verifiedUpdates.end() || !it->second || !fn.contract ||
        !fn.contract->update || !fn.contract->update->checkedWrite)
        return nullptr;
    const auto& proof = *it->second;
    const auto& relation = *fn.contract->update;
    const auto* model = relation.cell                        ? "cell-replace-v1"
                        : relation.checkedWrite->offsetInput ? "write-at-v1"
                                                             : "write-v1";
    if (proof.module != module || proof.key != fn.key || proof.contract != fn.contract ||
        proof.operation != relation.checkedWrite->write || !proof.checkedSource ||
        proof.checkedSource->empty() || proof.theorem.empty() || proof.model != model)
        return nullptr;
    return &proof;
}
} // namespace

void requireUpdateProof(const RuntimeProgram& program, const RuntimeModule& module,
                        const RuntimeFunction& fn, const std::string& name, const Loc& loc,
                        const std::string& target, bool linked) {
    auto refuse = [&](const std::string& why) {
        fail(loc, "E_TARGET_CAPABILITY: llvm/" + target + " cannot verify " + name + " for " +
                      module.name + ":" + label(fn.sourceKey) + " (" + why + ")");
    };
    if (!linked)
        refuse("requires --link-runtime and --verify-memory");
    if (!fn.contract || !fn.contract->update || !fn.contract->update->checkedWrite)
        refuse("outside the audited single-write subset");
    if (!updateProof(program, module.name, fn))
        refuse("requires --verify-memory for this exact write and cleanup");
#if defined(EBI_NATIVE_BINDINGS) && defined(EBI_UPDATE_REVIEW_V1)
    if (!pinned::reviewedUpdates)
        refuse(std::string("unverified production runtime: ") + pinned::reviewFailure);
#else
    refuse("requires an independently reviewed production runtime");
#endif
}

void reportLinkedUpdates(const RuntimeProgram& program, llvm::json::Object& report,
                         const std::string& inputs) {
#if defined(EBI_NATIVE_BINDINGS) && defined(EBI_UPDATE_REVIEW_V1)
    using namespace llvm::json;
    if (!pinned::reviewedUpdates || program.verifiedUpdates.empty() || inputs.empty() ||
        report.getString("runtime_binding") != "reviewed-v1" ||
        report.getString("runtime_sha256") != llvm::StringRef(pinned::runtime))
        throw Error("E_LINK_ARTIFACT: missing verified runtime binding for update");
    Array verified;
    std::set<std::pair<std::string, Key>> required;
    for (const auto& module : program.modules)
        for (const auto& fn : module.functions)
            if (fn.requirements.contains("in_place") || fn.requirements.contains("no_copy"))
                required.emplace(module.name, fn.key);
    auto rows = updateReport(program);
    for (const auto& claim : update::claims(program)) {
        const auto& requested = claim.fn.requirements;
        bool inplace = requested.contains("in_place"), noCopy = requested.contains("no_copy");
        if (!inplace && !noCopy)
            continue;
        const auto* proof = updateProof(program, claim.module, claim.fn);
        claim.require(proof && proof->operation == claim.write.write &&
                          required.erase({claim.module, claim.fn.key}) == 1,
                      "different update selected by the proof");
        const auto symbolName = claim.name();
        auto it = std::ranges::find_if(rows, [&](const auto& row) {
            return row.getAsObject()->getString("symbol") == llvm::StringRef(symbolName);
        });
        claim.require(it != rows.end(), "missing operation report");
        // Keep the lookup table intact for later entries in this batch.
        auto row = *it->getAsObject();
        auto& properties = *row.getObject("requirements");
        if (inplace) {
            properties["in_place"] = "verified";
            row["storage_identity"] = "same backing storage on return";
            row["generation"] = "same live generation on return";
        }
        if (noCopy) {
            properties["no_copy"] = "verified";
            row["old_payload_bytes_copied"] = 0;
        }
        if (claim.relation.cell) {
            uint64_t written{};
            for (size_t i = 0; i < claim.write.widths.size(); ++i)
                written += claim.write.bits(i) / 8;
            row["new_data_bytes_written"] = written;
        } else {
            row["new_data_bytes_written"] = "byte_size(binary_input)";
            row["initialization"] = "written range only, preserving all other slots";
        }
        row["new_data_scope"] = "successful commit, excluding padding";
        row["failure"] = Object{
            {"committed_bytes", 0}, {"drops_after_acceptance", 1}, {"drops_before_acceptance", 0}};
        row["evidence"] =
            "Rocq and Iris, LLVM IR before/after, ELF, production runtime, sealed image";
        row["proof"] = Object{{"model", proof->model},
                              {"theorem", proof->theorem},
                              {"model_sha256", digest(*proof->checkedSource)},
                              {"value_id", proof->operation}};
        row["pending"] = Array{};
        row["scope"] = "checked entry in this sealed load, through return or cleanup";
        row["preconditions"] =
            Array{"exclusive context for the entire call",
                  "unassigned resource table or unsuspended process on its owning system fiber",
                  claim.relation.cell ? "independent fully initialized live owner"
                                      : "independent live buffer, including partial initialization",
                  "valid disjoint ABI input, result and owner storage"};
        verified.push_back(std::move(row));
    }
    if (verified.empty() || !required.empty())
        throw Error("E_UPDATE_ARTIFACT: missing a requested verified update");
    report["updates"] = std::move(verified);
    report["link_inputs_sha256"] = inputs;
    report["reviewed_source_sha256"] = pinned::reviewedSource;
    report["reviewed_profile"] = pinned::reviewedProfile;
#else
    (void)program;
    (void)report;
    (void)inputs;
    throw Error("E_TARGET_CAPABILITY: no reviewed update implementation");
#endif
}
} // namespace ebi::aot
