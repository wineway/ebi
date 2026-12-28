#pragma once

#include "ebi/core.hpp"

namespace ebi {
// Source fields remain in evaluation order until all record declarations are
// available. The resulting checked program uses ordinary tagged tuples.
struct RecordSyntax {
    std::string name;
    bool hasBase{};
    std::optional<Token> projection;
    std::vector<Token> fields;
    std::optional<Loc> arrow;
    bool versionBinding{};
};
// A field index in the expanded tuple. Slot zero is the record tag.
// Only record expansion supplies this provenance, never a raw element/2.
struct RecordFieldAccess {
    std::string record, field;
    unsigned slot, arity;
    bool operator==(const RecordFieldAccess&) const = default;
};
using RecordUses = std::map<const Expr*, RecordSyntax>;
void expandRecords(Module& module, const RecordUses& uses, const std::vector<Token>& tokens);
void checkRecordDefaults(const RecordDecl& decl, const Ty& record);
} // namespace ebi
