#pragma once

#include "../runtime/ebi_runtime.h"
#include "ebi/updates.hpp"
#include "updates.hpp"

#include <algorithm>
#include <array>
#include <span>

namespace llvm::object {
class RelocationRef;
}

namespace ebi::aot::update {
struct Claim {
    const std::string& module;
    const RuntimeFunction& fn;
    const UpdateRelation& relation;
    const CheckedWrite& write;
    uint64_t bytes{};
    unsigned alignment{};
    std::vector<uint64_t> offsets;
    std::string shape;
    std::string name() const { return symbol(module, fn.key); }
    const Loc& location() const {
        if (relation.steps.size() == 1 && relation.steps.front().valueId == write.write)
            return relation.steps.front().loc;
        return fn.loc;
    }
    void checkReference(const llvm::object::ObjectFile& object,
                        const llvm::object::RelocationRef& relocation) const;
    bool matches(const llvm::CallInst& call) const;
    void require(bool condition, const std::string& detail) const {
        if (!condition)
            fail(location(), "E_UPDATE_ARTIFACT: " + module + ":" + label(fn.sourceKey) +
                                 " write v" + std::to_string(write.write) + " " + detail);
    }
};
std::vector<Claim> claims(const RuntimeProgram& program);

// Keep pointer provenance and the original field index, even for equal
// widths. Packed denotes complete adjacent fields in one machine move.
struct Word {
    enum Kind {
        Unknown,
        Number,
        Output,
        Context,
        Owner,
        Offset,
        Data,
        Length,
        Address,
        Remaining,
        Saved,
        Scalar,
        Packed,
        Record,
        Field,
        Descriptor
    } kind{};
    uint64_t value{};
    size_t index{};
    bool operator==(const Word&) const = default;
    bool nonnull() const { return kind == Output || kind == Context || kind == Record; }
};
inline Word number(uint64_t n) {
    return {Word::Number, n};
}

// At a checked host boundary, model precisely the predicates used to
// validate a byte span. Data, length and offset keep their provenance even
// on the empty path. A numeric zero cannot substitute for any of them.
struct ByteRange {
    bool null{}, empty{}, oversized{}, wraps{};
    bool valid() const { return !oversized && (!null || empty) && !wraps; }
};

struct Trace {
    const Claim& claim;
    unsigned status;
    bool output, context, record = true;
    std::optional<ByteRange> range{};
    bool wrote{}, dropped{}, stored{};
    std::string where;

    void require(bool ok, const std::string& message) const {
        if (!ok)
            claim.require(false,
                          where + " (write status " + std::to_string(status) + "): " + message);
    }
    uint64_t integer(Word word) const {
        require(word.kind == Word::Number, "unknown scalar or arithmetic on handle/pointer");
        return word.value;
    }

    const ByteRange& boundary() const {
        require(range.has_value(), "unexpected binary argument check");
        return *range;
    }
    bool accepted() const { return output && context && record && (!range || range->valid()); }
    Word scalar(size_t i) const { return {Word::Scalar, claim.write.bits(i), i}; }

    Word load(Word base, uint64_t offset, unsigned bits) const {
        require(accepted() && !wrote && base.kind == Word::Record && base.value <= claim.bytes &&
                    offset <= claim.bytes - base.value,
                "invalid record access");
        offset += base.value;
        auto& offsets = claim.offsets;
        auto pos = std::ranges::lower_bound(offsets, offset);
        require(pos != offsets.end() && *pos == offset, "reading padding or a partial field");
        auto index = size_t(pos - offsets.begin());
        if (bits == claim.write.bits(index))
            return scalar(index);
        unsigned covered{};
        for (auto i = index; covered < bits; ++i) {
            require(i < offsets.size() && offsets[i] == offset + covered / 8 &&
                        claim.write.bits(i) <= bits - covered,
                    "partial field or padding in merged load");
            covered += claim.write.bits(i);
        }
        return {Word::Packed, bits, index};
    }

    std::array<Word, 6> arguments() const {
        std::array<Word, 6> args{};
        args[0] = output ? Word{Word::Output} : number(0);
        args[1] = context ? Word{Word::Context} : number(0);
        if (claim.relation.cell) {
            args[2 + claim.relation.input] = Word{Word::Owner};
            args[2 + claim.write.data] =
                claim.write.record() ? (record ? Word{Word::Record} : number(0)) : scalar(0);
            return args;
        }
        if (claim.write.offsetInput) {
            args[2] = Word{Word::Owner};
            args[3] = Word{Word::Offset};
            args[4] = Word{Word::Data};
            args[5] = Word{Word::Length};
            return args;
        }
        args[claim.relation.input ? 4 : 2] = Word{Word::Owner};
        args[claim.write.data ? 3 : 2] = Word{Word::Data};
        args[claim.write.data ? 4 : 3] = Word{Word::Length};
        return args;
    }

    Word call(llvm::StringRef target, std::span<const Word> args, std::span<const Word> fields = {}) {
        require(accepted() && args.size() >= 2 && args[0].kind == Word::Context &&
                    args[1].kind == Word::Owner,
                "call did not receive the entry context and owner");
        if (target == "ebi_rt_v1_cell_store") {
            require(claim.relation.cell && !wrote && args.size() == 4 &&
                        args[2].kind == Word::Descriptor && args[3].kind == Word::Field &&
                        fields.size() == claim.offsets.size(),
                    "changed cell write count, descriptor or field array");
            for (size_t i = 0; i < fields.size(); ++i)
                require(fields[i] == scalar(i), "changed source of field " + std::to_string(i+1));
            wrote = true;
            return number(status);
        }
        if (target == "ebi_rt_v1_write") {
            auto offset = claim.write.offsetInput ? Word{Word::Offset} : number(claim.write.offset);
            require(!claim.relation.cell && !wrote && args.size() == 5 && args[2] == offset &&
                        args[3].kind == Word::Data && args[4].kind == Word::Length,
                    "changed write count, byte range or data origin");
            wrote = true;
            return number(status);
        }
        require(target == "ebi_rt_v1_drop" && args.size() == 2 && wrote && status != EBI_RT_OK &&
                    !dropped,
                "unexpected operation or cleanup " + target.str());
        dropped = true;
        return {};
    }
    void store(Word address, Word value) {
        require(wrote && status == EBI_RT_OK && !stored && address.kind == Word::Output &&
                    value.kind == Word::Owner,
                "unexpected store or changed result origin");
        stored = true;
    }
    void finish(Word code) const {
        static constexpr std::array<unsigned, EBI_RT_WAITING + 1> expected{
            Success,  OutOfMemory, SystemLimit,  NoMatch,     BadArgument,
            NotOwner, Closed,      ResourceTrap, AbiMismatch, AbiMismatch};
        require(wrote == accepted() && stored == (accepted() && status == EBI_RT_OK) &&
                    dropped == (accepted() && status != EBI_RT_OK),
                "missing write, result or failure cleanup");
        auto codeForStatus =
            claim.relation.cell && status == EBI_RT_BOUNDS ? BadArgument : expected.at(status);
        require(code == number(accepted() ? codeForStatus : BadArgument), "wrong return status");
    }
};

template <class Run>
void eachExit(const Claim& claim, bool boundary, Run run) {
    auto check = [&](std::optional<ByteRange> range) {
        const bool record = claim.write.record();
        for (unsigned mask = 0; mask < (record ? 8u : 4u); ++mask) {
            Trace entry{claim, 0, bool(mask & 1), bool(mask & 2), !record || bool(mask & 4), range};
            // The runtime can produce a write status only after owner transfer.
            const unsigned last = entry.accepted() ? EBI_RT_WAITING : 0;
            for (entry.status = 0; entry.status <= last; ++entry.status)
                run(entry);
        }
    };
    if (!boundary || claim.relation.cell) {
        check(std::nullopt);
        return;
    }
    // Empty spans never wrap. A null base cannot wrap at any length.
    for (bool null : {false, true}) {
        check(ByteRange{.null = null, .empty = true});
        for (bool oversized : {false, true}) {
            check(ByteRange{.null = null, .oversized = oversized});
            if (!null)
                check(ByteRange{.oversized = oversized, .wraps = true});
        }
    }
}
} // namespace ebi::aot::update
