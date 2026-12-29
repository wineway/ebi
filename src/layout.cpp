#include "ebi/layout.hpp"
#include "ebi/arrays.hpp"
#include "ebi/backend.hpp"
#include "ebi/numbers.hpp"
#include "ebi/variants.hpp"
#include "runtime/cell_format.hpp"

#include <algorithm>
#include <sstream>

namespace ebi {
LayoutAbi layoutAbi(unsigned wordBits, std::string_view name) {
    if (wordBits == 64 && name == "linux-x86_64")
        return {"linux-x86_64", 64, 16, 1u << 29};
    // Used for the ABI comparison tests. This does not register an emitter.
    if (wordBits == 64 && name == "linux-s390x")
        return {"linux-s390x", 64, 8, 1u << 29};
    throw Error("E_LAYOUT_ABI: unsupported " + std::string(name) + " with " +
                std::to_string(wordBits) + "-bit words");
}

Ty layoutLength(const Ty& t) {
    if (t->kind != K::Calc)
        return t;
    Types xs;
    for (auto& x : t->args)
        xs.push_back(layoutLength(x));
    auto n = calc(t->name, std::move(xs));
    if (n->kind == K::Integer && *lower(n) < 0)
        fail(t->loc, "E_NAT_SUB: natural number subtraction underflow in array layout");
    return n;
}

Ty layoutExtents(const Ty& type) {
    if (!contains(type, K::Calc))
        return type;
    // Substitution deliberately retains arithmetic in proof obligations.
    // Use a separate view for physical types, reducing only closed lengths.
    auto visit = [](auto&& self, const Ty& t) -> Ty {
        if (!t || t->args.empty())
            return t;
        Types args = t->args;
        for (auto& arg : args)
            arg = self(self, arg);
        if (arrayContainer(t) && args.size() == 2 && args.front()->kind == K::Calc) {
            auto length = layoutLength(args.front());
            if (length->kind == K::Integer)
                args.front() = std::move(length);
        }
        return withArgs(t, std::move(args));
    };
    return visit(visit, type);
}

Types layoutAlternatives(const Ty& t, const Loc& use) {
    if (t->kind == K::Union)
        return t->args;
    if (t->kind != K::Adt || !t->layout || t->layout->constructors.empty() ||
        t->args.size() != t->layout->parameters.size())
        fail(use, "E_LAYOUT: missing concrete constructors for " + show(t));
    Subst fields;
    for (size_t i = 0; i < t->args.size(); ++i)
        fields.emplace(t->layout->parameters[i], t->args[i]);
    Types arms;
    for (const auto& ctor : t->layout->constructors)
        arms.push_back(layoutExtents(substitute(ctor, fields)));
    return arms;
}

Ty layoutBranch(const Ty& arm) {
    if (arm->kind == K::Product && arm->name.starts_with('#'))
        return arm;
    Types fields;
    if (arm->kind == K::Product && !arm->args.empty())
        fields.assign(arm->args.begin() + 1, arm->args.end());
    return ty(K::Product, {}, std::move(fields));
}

namespace {
mpz_class roundUp(const mpz_class& n, unsigned alignment) {
    return ((n + alignment - 1) / alignment) * alignment;
}

class Solver {
    const LayoutAbi& abi;
    const Loc& use;

    [[noreturn]] void reject(const Ty& t, const std::string& reason) const {
        fail(use, "E_LAYOUT: " + reason + " for " + show(t) + " on " + abi.name);
    }

    Layout aggregate(const Ty& t) const {
        const auto mode = t->layout ? t->layout->mode : "native";
        Layout result;
        size_t physical{};
        bool record = t->name.starts_with('#');
        if (record && (!t->layout || t->layout->fieldNames.size() + 1 != t->args.size() ||
                       t->layout->fieldStorage.size() + 1 != t->args.size()))
            reject(t, "missing record field layout");
        // The runtime tuple tag is the known record name. It has no payload
        // in the declared native entity.
        for (size_t i = record ? 1 : 0; i < t->args.size(); ++i) {
            auto field = solve(record ? t->layout->fieldStorage[i - 1] : t->args[i]);
            unsigned alignment = mode == "packed" ? 1 : field.alignment;
            result.size = roundUp(result.size, alignment);
            std::string name = record ? t->layout->fieldNames[i - 1] : std::to_string(i + 1);
            result.offsets.emplace_back(name, result.size);
            result.size += field.size;
            result.alignment = std::max(result.alignment, alignment);
            if (field.size != 0)
                ++physical;
        }
        if (mode == "transparent" && physical != 1)
            reject(t, "transparent layout requires exactly one storage field");
        return result;
    }

    Layout variant(const Ty& t) const {
        if (t->layout && (t->layout->mode == "transparent" || t->layout->mode == "c"))
            reject(t, "tagged alternatives require an explicit native tag");
        std::set<std::string> tags;
        mpz_class payload = 0;
        unsigned alignment = 1;
        bool packed = t->layout && t->layout->mode == "packed";
        for (auto& branch : t->args) {
            auto arm = taggedAlternative(branch);
            if (!arm || !tags.insert(arm->tag).second)
                reject(t, "expected distinct atom or tagged tuple alternatives");
            auto data = layoutBranch(branch);
            if (packed && !data->layout)
                data = withLayout(data, t->layout);
            auto layout = solve(data);
            payload = std::max(payload, layout.size);
            if (!packed)
                alignment = std::max(alignment, layout.alignment);
        }
        unsigned bytes = runtime::tagBytes(tags.size());
        auto start = roundUp(bytes, alignment);
        unsigned tagAlignment = packed ? 1 : bytes;
        return {
            start + payload, std::max(tagAlignment, alignment), {{"tag", 0}, {"payload", start}}};
    }

    Layout solve(const Ty& t) const {
        Layout result;
        if (t->module == "ebi" && machineName(t->name) &&
            (t->kind == K::Range || t->kind == K::Float)) {
            unsigned width =
                t->name.ends_with("size") ? abi.wordBits : std::stoul(t->name.substr(1));
            result = {width / 8, std::min(width / 8, abi.maxScalarAlignment)};
        } else if (t->kind == K::Product) {
            result = aggregate(t);
        } else if (t->kind == K::Union) {
            result = variant(t);
        } else if (t->kind == K::Adt && t->layout && !t->layout->constructors.empty()) {
            auto alternatives = layoutAlternatives(t, use);
            result = variant(withLayout(ty(K::Union, {}, std::move(alternatives)), t->layout));
        } else if (t->kind == K::Name && t->module == "ebi" && t->name == "array") {
            auto length = layoutLength(t->args[0]);
            if (length->kind != K::Integer || *lower(length) < 0)
                reject(t, "array layout requires a known non-negative length");
            if (*lower(length) >= (mpz_class(1) << abi.wordBits))
                reject(t, "array length exceeds usize()");
            auto item = solve(t->args[1]);
            result = {item.size * *lower(length), item.alignment};
        } else {
            reject(t, "no fixed representation");
        }
        if (t->layout) {
            if (t->layout->alignment > abi.maxUserAlignment)
                fail(t->layout->loc, "E_LAYOUT_ALIGN: unsupported alignment on " + abi.name);
            result.alignment = std::max(result.alignment, t->layout->alignment);
        }
        result.size = roundUp(result.size, result.alignment);
        if (result.size >= (mpz_class(1) << abi.wordBits))
            reject(t, "entity size exceeds usize()");
        return result;
    }

public:
    Solver(const LayoutAbi& a, const Loc& loc) : abi(a), use(loc) {}
    Layout operator()(const Ty& t) const { return solve(t); }
};

std::string layoutName(const LayoutSpec& spec) {
    return spec.module + ":" + (spec.key.second < 0 ? "#" + spec.key.first : label(spec.key));
}

mpz_class queryResult(const Ty& syntax, const Layout& result) {
    if (syntax->name == "sizeof")
        return result.size;
    if (syntax->name == "alignof")
        return result.alignment;
    auto& field = syntax->args[1];
    if (field->kind != K::Literal && field->kind != K::Integer)
        fail(field->loc, "E_LAYOUT_FIELD: expected a field name or index");
    auto it =
        std::ranges::find_if(result.offsets, [&](auto& pair) { return pair.first == field->name; });
    if (it == result.offsets.end())
        fail(field->loc,
             "E_LAYOUT_FIELD: unknown field " + field->name + " in " + show(syntax->args[0]));
    return it->second;
}
} // namespace

Layout solveLayout(const Ty& subject, const LayoutAbi& abi, const Loc& use) {
    return Solver(abi, use)(subject);
}

Ty queryLayout(Program& program, Module& module, const Ty& syntax, const Ty& subject, bool inType) {
    auto& loc = syntax->loc;
    auto abi = layoutAbi(program.wordBits, program.layoutAbiName);
    auto n = queryResult(syntax, solveLayout(subject, abi, loc));
    module.layoutQueries.try_emplace({loc.file, loc.line, loc.col},
                                     LayoutQuery{syntax, subject, n, inType});
    return ty(K::Integer, n.get_str(), {}, {}, loc);
}

void validateLayouts(Program& program, Module& module) {
    for (auto& [key, spec] : module.layouts) {
        auto abi = layoutAbi(program.wordBits, program.layoutAbiName);
        if (spec->alignment > abi.maxUserAlignment)
            fail(spec->loc, "E_LAYOUT_ALIGN: unsupported alignment on " + abi.name);
        if (key.second > 0) {
            auto& alias = module.aliases.at(key);
            if (alias.inductive) {
                auto generic = ty(K::Name, key.first, alias.params, {}, spec->loc);
                program.resolveType(module.name, generic);
            }
            continue; // solved for each concrete instantiation
        }
        auto target = ty(key.second < 0 ? K::Record : K::Name, key.first, {}, {}, spec->loc);
        auto subject = program.resolveType(module.name, target);
        solveLayout(subject, abi, spec->loc);
    }
}

void retainLayouts(const Program& program, const Module& module, RuntimeProgram& runtime) {
    for (auto& [_, item] : module.layoutSubjects)
        runtime.layoutSubjects.push_back(item);
    if (module.layoutQueries.empty())
        return;
    auto find = [&](const Ty& side) -> const LayoutQuery* {
        auto& loc = side->loc;
        auto it = module.layoutQueries.find({loc.file, loc.line, loc.col});
        if (it == module.layoutQueries.end() || it->second.syntax != side || !it->second.inType)
            return nullptr;
        return &it->second;
    };
    std::set<const LayoutQuery*> identities;
    std::set<const Function*> referenced;
    for (auto user : program.order)
        referenced.insert(user->calls.begin(), user->calls.end());
    for (auto& [key, f] : module.functions) {
        // A proof used elsewhere can constrain the types of its callers.
        // Only an isolated, kernel-checked reflexivity proof is independent
        // of the value chosen for the identical query on both sides.
        if (key.second || f.mode != Mode::Proof || f.exported || f.checkedExport || !f.sourceSig ||
            f.clauses.size() != 1 || f.clauses.front().body.size() != 1)
            continue;
        auto& witness = f.clauses.front().body.front();
        auto& goal = f.sourceSig->output;
        if (witness->op != Op::Call || witness->module != "ebi" || witness->text != "refl" ||
            !witness->args.empty() || goal->module != "ebi" || goal->name != "eq" ||
            goal->args.size() != 2 || !equal(goal->args[0], goal->args[1]))
            continue;
        auto left = find(goal->args[0]);
        auto right = find(goal->args[1]);
        if (!left || !right || !equal(left->subject, right->subject))
            continue;
        if (referenced.contains(&f))
            continue;
        runtime.layoutIdentities.emplace_back(*left, *right);
        identities.insert(left);
        identities.insert(right);
    }
    for (auto& [_, query] : module.layoutQueries)
        if (!identities.contains(&query))
            runtime.layoutQueries.push_back(query);
}

void validateTargetLayouts(const RuntimeProgram& program, const TargetSpec& target) {
    if (program.layoutSubjects.empty() && program.layoutQueries.empty() &&
        program.layoutIdentities.empty())
        return;
    const auto abi = layoutAbi(target.logicalWordBits, target.layoutAbi);
    const auto description = target.name + " (" + target.abi + ", " + abi.name + ")";
    auto evaluate = [&](const LayoutQuery& q) {
        return queryResult(q.syntax, solveLayout(q.subject, abi, q.syntax->loc));
    };
    for (const auto& item : program.layoutSubjects)
        solveLayout(item.subject, abi, item.loc);
    for (const auto& [left, right] : program.layoutIdentities)
        if (evaluate(left) != evaluate(right))
            fail(left.syntax->loc, "E_LAYOUT_MISMATCH: reflexivity failed for " + description);

    // Constants exposed in a type, proof or expression must agree with the
    // checked value, even if an internal offset can be changed by this ABI.
    for (const auto& q : program.layoutQueries) {
        auto n = evaluate(q);
        if (n != q.result)
            fail(q.syntax->loc, "E_LAYOUT_MISMATCH: " + show(q.syntax) +
                                    (q.inType ? " in type or proof" : " in observable expression") +
                                    " requires " + q.result.get_str() + ", " + description + " = " +
                                    n.get_str());
    }
}

std::string dumpLayouts(const Program& program) {
    std::ostringstream out;
    for (auto& [_, module] : program.modules) {
        if (module.layouts.empty() && module.layoutSubjects.empty() && module.layoutQueries.empty())
            continue;
        for (auto& [key, spec] : module.layouts) {
            out << "layout " << layoutName(*spec) << " " << spec->mode;
            if (spec->alignment)
                out << " " << spec->alignment;
            out << " at " << spec->loc.str() << "\n";
        }
        std::set<std::string> printed;
        auto abi = layoutAbi(program.wordBits, program.layoutAbiName);
        for (auto& [pos, item] : module.layoutSubjects) {
            auto& t = item.subject;
            auto name = layoutName(*t->layout);
            auto result = solveLayout(t, abi, item.loc);
            std::ostringstream row;
            row << "  " << name << " " << show(t) << " on " << abi.name << " size=" << result.size
                << " align=" << result.alignment << " stride=" << result.size;
            for (auto& [field, offset] : result.offsets)
                row << " " << field << "@" << offset;
            if (printed.insert(row.str()).second)
                out << row.str() << "\n";
        }
        for (auto& [pos, q] : module.layoutQueries)
            out << "layout query " << q.syntax->loc.str() << " " << show(q.syntax) << " = "
                << q.result << " " << (q.inType ? "type" : "observable") << " on " << abi.name
                << "\n";
    }
    return out.str();
}
} // namespace ebi
