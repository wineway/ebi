#include "ebi/rocq.hpp"

#include "ebi/rocq_config.hpp"
#include "ebi/rocq_memory.hpp"
#include "ebi/rocq_process.hpp"
#include "rocq_model.hpp"
#include "rocq_vectors.hpp"

#include <algorithm>
#include <charconv>
#include <sstream>

namespace ebi::rocq {
void Document::add(std::string code, Loc loc, std::string errorCode) {
    // A library starts a new region too. Without this boundary, a missing
    // Iris import after the pure goals is blamed on the last Ebi expression.
    locations[line] = {std::move(loc), std::move(errorCode)};
    line += 1 + static_cast<int>(std::ranges::count(code, '\n'));
    text += code;
    text += '\n';
}

void Document::claim(std::string name, std::string fullType, Loc loc, std::string errorCode,
                     std::string universes) {
    if (name.empty() || fullType.empty() ||
        name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") !=
            std::string::npos)
        fail(loc, "E_PROOF_EVIDENCE: invalid Rocq declaration");
    if (!claims
             .emplace(name,
                      Claim{std::move(fullType), line, {loc, std::move(errorCode)}, text.size(),
                            std::move(universes)})
             .second)
        fail(loc, "E_PROOF_EVIDENCE: duplicate Rocq declaration " + name);
}

namespace {
using Lines = std::vector<std::string>;
Lines lines(const std::string& output) {
    Lines result;
    std::istringstream stream(output);
    for (std::string row; std::getline(stream, row);) {
        auto first = row.find_first_not_of(" \t\r");
        if (first != std::string::npos)
            result.push_back(row.substr(first, row.find_last_not_of(" \t\r") - first + 1));
    }
    return result;
}

void checkVersion(const fs::path& cwd, const std::string& binary, const Lines& expected) {
    auto result = runTool(cwd, {binary, "--version"});
    if (result.status || lines(result.output) != expected)
        throw Error("E_ROCQ_TOOL: expected " + expected.front() + " at " + binary +
                    " (set EBI_ROCQ and EBI_ROCQCHK)\n" + result.output);
}

// The expected types live in memory before the first invocation. Never read
// them back from an exported .v or infer them from the checker transcript.
Document auditSource(const Document& model, const std::string& module,
                     std::size_t pureEnd) {
    // A value of the right type could still implement a different function.
    // Re-elaborate the frozen arithmetic and transparent Ebi definitions in
    // separate namespaces. Check conversion of their bodies as well as the
    // types of the original, fully qualified declarations. Opaque memory
    // theorems are checked against the trace in their statement.
    Document audit;
    audit.add(config::arithmetic);
    if (model.vectors)
        audit.add(config::vectors);
    audit.add("Require " + module + ".");
    for (std::string name :
         {"ebi_add", "ebi_mul", "ebi_sub", "ebi_index_sub", "ebi_div", "ebi_rem"})
        audit.add("Definition same_" + name + " : @" + module + "." + name + " = @" + name +
                  " := eq_refl.");
    if (model.vectors)
        for (std::string name : {"Fields", "ETuple", "tuple", "fields", "ebi_tuple_fields",
                                 "ebi_tuple_eqb"})
            audit.add("Definition same_" + name + " : @" + module + "." + name + " = @" + name +
                      " := eq_refl.");
    audit.add("Import " + module + ".");
    // A fresh scope per declaration keeps references to its dependencies
    // identical to the ones in the original. Rebinding earlier functions
    // inside a common scope can change the order of hypotheses chosen by
    // lia, giving distinct proof terms for the same checked expression.
    // Each dependency is itself checked against its own frozen body below.
    std::map<std::size_t, std::string> starts;
    for (const auto& [name, claim] : model.claims)
        if (!model.memory.contains(name) &&
            (claim.offset >= pureEnd || !starts.emplace(claim.offset, name).second))
            fail(claim.site.source, "E_PROOF_EVIDENCE: invalid Rocq declaration boundary");
    for (auto it = starts.begin(); it != starts.end(); ++it) {
        const auto& [offset, name] = *it;
        auto next = std::next(it);
        auto end = next == starts.end() ? pureEnd : next->first;
        auto scope = "Frozen_" + name;
        audit.add("Module " + scope + ".\n" + model.text.substr(offset, end - offset) + "End " +
                      scope + ".",
                  model.claims.at(name).site.source, "E_ROCQ_AUDIT");
    }
    bool reserve{}, storage{};
    for (auto& [name, kind] : model.memory) {
        auto& loaded = kind == MemoryModel::Reserve ? reserve : storage;
        if (loaded)
            continue;
        audit.add(kind == MemoryModel::Reserve ? config::reserveAudit : config::storageAudit,
                  model.claims.at(name).site.source, "E_ROCQ_AUDIT");
        loaded = true;
    }
    for (auto& [name, claim] : model.claims) {
        std::string binder = claim.universes.empty() ? "Definition " : "Polymorphic Definition ";
        auto code = binder + "checked_" + name + claim.universes + " : " + claim.type + " := @" +
                    module + "." + name + ".\nGoal 0 = 0. idtac \"EBI_AUDIT " + name +
                    "\". reflexivity. Qed.\n" + "Print Assumptions checked_" + name + ".";
        if (!model.memory.contains(name))
            code += "\nDefinition same_" + name + " : @" + module + "." + name + " = @Frozen_" +
                    name + "." + name + " := eq_refl.";
        audit.add(std::move(code), claim.site.source, "E_ROCQ_AUDIT");
    }
    audit.add("Goal 0 = 0. idtac \"EBI_AUDIT_DONE\". reflexivity. Qed.");
    // Model data comes last and is never consumed as an axiom report.
    if (!model.model.empty())
        audit.add(modelQuery(model));
    return audit;
}

void auditDeclarations(const Document& model, const std::string& output, ProofReport& report) {
    auto rows = lines(output);
    size_t i = 0;
    for (auto& [name, claim] : model.claims) {
        if (i + 1 >= rows.size() || rows[i] != "EBI_AUDIT " + name ||
            rows[i + 1] != "Closed under the global context")
            fail(claim.site.source,
                 "E_ROCQ_AUDIT: missing or unclosed assumptions for " + name + "\n" + output);
        i += 2;
        report.declarations.emplace(name, ProofDeclaration{claim.line, claim.site.source});
    }
    if (i == rows.size() || rows[i++] != "EBI_AUDIT_DONE")
        throw Error("E_ROCQ_AUDIT: incomplete Rocq assumption report\n" + output);
    if (!model.model.empty())
        report.model = decodeModel(model, rows, i);
    if (i != rows.size())
        throw Error("E_ROCQ_AUDIT: unexpected Rocq output\n" + output);
}

void checkContext(const Result& checked) {
    // The allowed report is pinned to the versioned checker. A successful
    // exit alone, or a truncated list of the unsafe categories, is not proof.
    static const Lines expected{"CONTEXT SUMMARY",
                                "===============",
                                "* Theory: Set is predicative",
                                "* Theory: Rewrite rules are not allowed",
                                "* Axioms: <none>",
                                "* Constants/Inductives relying on type-in-type: <none>",
                                "* Constants/Inductives relying on unsafe (co)fixpoints: <none>",
                                "* Inductives whose positivity is assumed: <none>"};
    if (checked.status || lines(checked.output) != expected)
        throw Error("E_ROCQ_CHECK: rocqchk did not certify the full context\n" + checked.output);
}

[[noreturn]] void rejected(const Document& model, const std::string& module, const Result& result,
                           bool auditing) {
    // Only errors in the actual generated file have a source position. A
    // missing library, an aborted process or a bad audit is never E_REFL.
    std::string prefix = "File \"./" + module + ".v\", line ";
    int line = 0;
    for (auto& row : lines(result.output)) {
        if (row.starts_with("File ")) {
            line = 0;
            if (!row.starts_with(prefix))
                continue;
            auto end = row.data() + row.size();
            auto parsed = std::from_chars(row.data() + prefix.size(), end, line);
            if (parsed.ec != std::errc{} || parsed.ptr == end || *parsed.ptr != ',')
                line = 0;
        }
        if (!row.starts_with("Error:") || !line || result.status != 1)
            continue;
        auto site = model.locations.upper_bound(line);
        if (site == model.locations.begin())
            break;
        --site;
        const auto& [loc, code] = site->second;
        if (code.empty() || loc.file.empty()) {
            if (result.output.contains("Cannot find a physical path bound to logical path"))
                throw Error("E_ROCQ_LIBRARY: cannot load proof libraries" +
                            std::string(model.memory.empty()
                                            ? " (check the Rocq standard library)"
                                            : " (memory verification requires Iris and std++)") +
                            "\n" + result.output);
            break;
        }
        if (auditing)
            fail(loc,
                 "E_ROCQ_AUDIT: expected definition or type was not certified\n" + result.output);
        std::string reason = "cannot establish source obligation";
        if (code == "E_LAW_PROOF") {
            for (const auto& [law, name] : model.laws)
                if (model.claims.at(name).line == site->first)
                    reason = "cannot establish " + law;
        }
        if (code == "E_MEMORY_PROOF") {
            const bool reserve = std::ranges::any_of(model.memory, [&](auto& claim) {
                return claim.second == MemoryModel::Reserve &&
                       model.claims.at(claim.first).site.source == loc;
            });
            reason = reserve ? "cannot establish reserve-v1" : "cannot establish storage operation";
        }
        std::string msg = "Rocq verification failed\n";
        auto add = [&](const Loc& origin) {
            msg += origin.str() + ": error: " + code + ": " + reason + "\n";
        };
        add(loc);
        // Rocq stops at the first failure. Multiple identical subtraction
        // preconditions can occur at separate, independently recorded sites.
        if (code == "E_NAT_SUB") {
            for (auto& [_, claim] : model.claims) {
                if (claim.site.source != loc || claim.site.errorCode != code)
                    continue;
                for (auto& [name, other] : model.claims)
                    if (other.site.errorCode == code && other.type == claim.type &&
                        other.site.source != loc)
                        add(other.site.source);
                break;
            }
        }
        throw Error(msg + result.output);
    }
    if (auditing)
        throw Error("E_ROCQ_AUDIT: cannot check generated definitions and types\n" + result.output);
    throw Error("E_ROCQ_COMPILE: cannot compile generated program\n" + result.output);
}

// Modules use a fresh logical name, so a .vo copied from an earlier request
// cannot be loaded under the expected name. The exported source is stable.
struct Module {
    fs::path source, object;
    std::string text, bytes;

    Module(const fs::path& cwd, const std::string& name, std::string input)
        : source(cwd / (name + ".v")), object(cwd / (name + ".vo")), text(std::move(input)) {}

    Result compile(const std::string& binary) {
        if (fs::exists(source) || fs::exists(object))
            throw Error("E_ROCQ_AUDIT: unexpected pre-existing Rocq artifact");
        writeFile(source, text);
        auto result = runTool(source.parent_path(), {binary, "compile", "-q", "-color", "no",
                                                     source.filename().string()});
        if (!fs::is_regular_file(fs::symlink_status(source)) || readFile(source) != text)
            throw Error("E_ROCQ_AUDIT: generated Rocq source changed during verification");
        if (!result.status) {
            if (!fs::is_regular_file(fs::symlink_status(object)) || !fs::file_size(object))
                throw Error("E_ROCQ_AUDIT: missing full Rocq object " + object.filename().string());
            bytes = readFile(object);
        }
        return result;
    }

    void unchanged() const {
        if (!fs::is_regular_file(fs::symlink_status(source)) ||
            !fs::is_regular_file(fs::symlink_status(object)) || readFile(source) != text ||
            readFile(object) != bytes)
            throw Error("E_ROCQ_AUDIT: Rocq artifacts changed during verification");
    }
};
} // namespace

ProofReport discharge(const VerificationUnit& unit, const Options& opts) {
    Document model;
    model.add(config::arithmetic);
    model.vectors = needsVectors(unit);
    if (model.vectors)
        model.add(config::vectors);
    emitPure(unit, opts, model);
    for (const auto& plan : unit.laws)
        emitLaws(plan, model);
    const auto pureEnd = model.text.size();
    bool reserve{}, storage{};
    for (size_t i = 0; i < unit.memory.size(); ++i) {
        const auto& plan = *unit.memory[i];
        if (plan.model == MemoryModel::Reserve) {
            if (!reserve)
                model.add(config::reserve);
            reserve = true;
        } else if (!storage) {
            for (auto section : config::storage)
                model.add(section);
            storage = true;
        }
        emitMemory(plan, model, memoryDeclaration(unit.memory, i));
    }
    if (!opts.rocqFile.empty())
        writeFile(opts.rocqFile, model.text);

    auto binary = executable("EBI_ROCQ", config::rocq);
    auto checker = executable("EBI_ROCQCHK", config::rocqchk);
    TempDir dir;
    auto cwd = fs::absolute(dir.path());
    auto suffix = cwd.filename().string().substr(4);
    auto generated = "EbiModel_" + suffix;
    auto audit = "EbiAudit_" + suffix;
    Module program(cwd, generated, model.text);
    auto checks = auditSource(model, generated, pureEnd);
    Module verifier(cwd, audit, std::move(checks.text));
    checkVersion(cwd, binary, {"The Rocq Prover, version 9.2", "compiled with OCaml 5.5.2"});
    checkVersion(cwd, checker, {"The Rocq Proof Checker, version 9.2"});
    auto result = program.compile(binary);
    if (result.status)
        rejected(model, generated, result, false);
    if (!lines(result.output).empty())
        throw Error("E_ROCQ_COMPILE: unexpected compiler output\n" + result.output);
    auto inspection = verifier.compile(binary);
    if (inspection.status)
        rejected(checks, audit, inspection, true);
    ProofReport report;
    auditDeclarations(model, inspection.output, report);
    program.unchanged();
    checkContext(runTool(cwd, {checker, "-silent", "-o", audit}));
    program.unchanged();
    verifier.unchanged();
    report.goals = std::move(model.goals);
    report.definitions = std::move(model.definitions);
    report.laws = std::move(model.laws);
    for (const auto& [name, _] : model.memory)
        report.memory.insert(name);
    if (!unit.memory.empty() && opts.nativeOptions.contains("--link-runtime"))
        report.checkedMemorySource = std::make_shared<const std::string>(std::move(model.text));
    return report;
}
} // namespace ebi::rocq
