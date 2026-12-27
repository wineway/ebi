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
// widths. Packed denotes adjacent u32 fields in a single machine move.
struct Word {
    enum Kind {
        Unknown,
        Number,
        Output,
        Context,
        Owner,
        Data,
        Length,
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

struct Trace {
    const Claim& claim;
    unsigned status;
    bool output, context, record = true;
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

    bool accepted() const { return output && context && record; }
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
        if (bits <= 32) {
            require(bits == claim.write.bits(index), "wrong field width");
            return scalar(index);
        }
        require(bits % 32 == 0 && bits / 32 <= offsets.size() - index, "oversize load");
        for (size_t i = 0; i < bits / 32; ++i)
            require(offsets[index + i] == offset + i * 4 && claim.write.bits(index + i) == 32,
                    "noncontiguous fields in merged load");
        return {Word::Packed, bits, index};
    }

    std::array<Word, 5> arguments() const {
        std::array<Word, 5> args{};
        args[0] = output ? Word{Word::Output} : number(0);
        args[1] = context ? Word{Word::Context} : number(0);
        if (claim.relation.cell) {
            args[2 + claim.relation.input] = Word{Word::Owner};
            args[2 + claim.write.data] =
                claim.write.record() ? (record ? Word{Word::Record} : number(0)) : scalar(0);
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
            require(!claim.relation.cell && !wrote && args.size() == 5 &&
                        args[2] == number(claim.write.offset) && args[3].kind == Word::Data &&
                        args[4].kind == Word::Length,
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
void eachExit(const Claim& claim, Run run) {
    for (unsigned raw = 0; raw <= EBI_RT_WAITING; ++raw)
        run(Trace{claim, raw, true, true});
    // All remaining combinations reject at the ABI, before owner transfer.
    unsigned valid = claim.write.record() ? 7 : 3;
    for (unsigned mask = 0; mask < valid; ++mask)
        run(Trace{claim, 0, bool(mask & 1), bool(mask & 2), valid == 3 || (mask & 4)});
}
} // namespace ebi::aot::update
