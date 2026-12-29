#pragma once

#include "ebi/flow.hpp"
#include "ebi/suspension.hpp"

#include <array>
#include <memory>

namespace ebi::aot {
// A private call that commits the parent's result directly. The reader and
// writer use the same source version and correlated selector. Each set gives
// physical fields to write for [evaluated choice][writer selector], with
// false at index zero regardless of source clause order.
struct RecordReuseChain {
    const RuntimeExpr *call{}, *project{}, *choice{};
    const RuntimeFunction *helper{}, *reader{};
    unsigned input{}, selector{}, payload{}, readerInput{}, readerSelector{};
    std::array<std::array<std::set<unsigned>, 2>, 2> writes;
    bool operator==(const RecordReuseChain&) const = default;
};

std::string recordWriterSymbol(const std::string& module, const RecordReuseChain& chain);

// Source progress and storage are separate obligations. The bound includes
// the final invocation at zero. Neither proof supplies target evidence.
struct RecordCountdown {
    unsigned counter{};
    uint64_t iterations{};
    const RuntimeExpr* tail{};
    bool operator==(const RecordCountdown&) const = default;
};

std::optional<RecordCountdown> recordCountdown(const RuntimeModule&, const RuntimeFunction&);
// Only for an already proven countdown with an unconditional zero row.
std::optional<unsigned> recordZeroReturn(const RuntimeFunction&);

struct RecordReuseLoop {
    RecordCountdown countdown;
    // Each next record parameter receives one current parameter's slot.
    // An update replaces the version carried by that slot on success.
    std::map<unsigned, unsigned> moves;
    std::map<const RuntimeExpr*, unsigned> updates;
    bool operator==(const RecordReuseLoop&) const = default;
};

// One entry per private update candidate. Input and physical field indices
// start at zero. All identities are borrowed from one checked runtime tree.
struct RecordReuseSite {
    const RuntimeFunction *caller{}, *callee{};
    const RuntimeExpr* origin{}; // owner of the physical storage
    unsigned input{}, point{};
    std::set<unsigned> writes;
    LogicalRefs liveAliases;
    std::string reason; // empty only for a selected call
    std::map<Edge, LogicalRefs> byEdge;
    const RuntimeExpr* version{}; // logical value on entry to this call
    std::shared_ptr<const RecordReuseChain> chain;
    std::shared_ptr<const RecordReuseLoop> loop;
};

using RecordReusePlan = std::map<const RuntimeExpr*, RecordReuseSite>;

// Broad prefilter only. The final decision also checks declaration and layout.
bool hasRecordUpdates(const RuntimeModule& module);
bool flatIntegerRecord(const Ty& type);
bool flatIntegerTuple(const Ty& type);
void bindRecordOrigins(RecordReusePlan& sites);

RecordReusePlan planRecordReuse(const RuntimeProgram& program, const RuntimeModule& owner,
                                const std::set<std::pair<std::string, Key>>& ordinary,
                                const SuspensionMap& suspension);

// Internal output only. Decisions cannot be supplied by a driver report.
struct RecordReuseResult {
    RecordReusePlan sites;
    bool applied{};
    bool analyzeOnly{};
    std::set<std::string> implementations;
    std::map<std::string, uint64_t> countdowns;
};
} // namespace ebi::aot
