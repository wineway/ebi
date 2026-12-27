#include "ebi/derive.hpp"
#include "ebi/contracts.hpp"

#include <algorithm>

namespace ebi {
namespace {
Ty tagged(const std::string& tag, const Ty& t) {
    return ty(K::Product, {}, {atom(tag), t});
}

Signature signature(const Token& operation, const Ty& target) {
    auto& loc = operation.loc;
    if (operation.text == "compare")
        return Signature{loc, {target, target}, unionOf({atom("lt"), atom("eq"), atom("gt")})};
    bool encode = operation.text == "encode";
    if (!encode && operation.text != "decode")
        fail(loc, "E_DERIVE: unsupported operation " + operation.text);
    auto binary = ty(K::Binary);
    auto result = unionOf({tagged("ok", encode ? binary : target), tagged("error", ty(K::Atom))});
    return Signature{loc, {encode ? target : binary}, result};
}

enum class Tag { Integer = 1, Binary = 2, Enumeration = 3 };
struct Field {
    std::string key;
    Ty type;
    Tag tag;
    std::vector<std::string> atoms;
};
using Fields = std::vector<Field>;

bool restricted(const Ty& t) {
    return modeType(t) || t->module == "ebi_mem" ||
           (t->module == "ebi" && (t->name == "buffer" || t->name == "slice")) ||
           std::ranges::any_of(t->args, restricted);
}

Fields fieldsOf(const Ty& subject, const Function& f) {
    auto& loc = f.derived->declaration;
    if (subject->kind != K::Map || subject->args.size() > 65535)
        fail(loc,
             "E_DERIVE_TYPE: " + f.derived->alias + "/0 requires a map of at most 65535 fields");
    Fields fields;
    std::set<std::string> names;
    for (auto& field : subject->args) {
        auto& key = field->args.at(0);
        auto& t = field->args.at(1);
        auto site = key->loc.file.empty() ? loc : key->loc;
        if (field->name != ":=" || key->kind != K::Literal || key->name.size() > 65535 ||
            !names.insert(key->name).second)
            fail(site, "E_DERIVE_FIELD: expected a unique required atom key for " + f.name());
        if (restricted(t))
            fail(site, "E_DERIVE_RESOURCE: " + key->name + " contains a restricted value " +
                           show(t) + ", derivation requested at " + loc.str());
        Field out{key->name, t, Tag::Integer, {}};
        if (simpleInt(t) && t->module.empty()) {
            out.tag = Tag::Integer;
        } else if (t->kind == K::Binary && t->name.empty()) {
            out.tag = Tag::Binary;
        } else if (t->kind == K::Literal ||
                   (t->kind == K::Union &&
                    std::ranges::all_of(t->args, [](auto& x) { return x->kind == K::Literal; }))) {
            out.tag = Tag::Enumeration;
            if (t->kind == K::Literal)
                out.atoms.push_back(t->name);
            else
                for (auto& a : t->args)
                    out.atoms.push_back(a->name);
        } else {
            fail(site, "E_DERIVE_FIELD: unsupported field " + key->name + " of type " + show(t) +
                           ", derivation requested at " + loc.str());
        }
        fields.push_back(std::move(out));
    }
    return fields;
}

// Generate ordinary Core so that exports, call targets, guards and error
// paths go through the same checker and lowering as a handwritten definition.
struct Generator {
    Loc loc;
    Fields fields;

    Node var(std::string name) const { return node(Op::Var, loc, std::move(name)); }
    Node lit(std::string name) const { return node(Op::Atom, loc, std::move(name)); }
    Node num(size_t n) const { return node(Op::Int, loc, std::to_string(n)); }
    Node pair(const std::string& tag, const Node& v) const {
        return node(Op::Tuple, loc, {}, {lit(tag), v});
    }
    Node error(const std::string& reason) const { return pair("error", lit(reason)); }
    Node bif(const std::string& name, Nodes args) const {
        auto x = node(Op::Call, loc, name, std::move(args));
        x->module = "erlang";
        return x;
    }
    Node get(const Field& field, const std::string& param) const {
        return bif("map_get", {lit(field.key), var(param)});
    }
    Node op(const std::string& name, const Node& a, const Node& b) const {
        return node(Op::BinaryOp, loc, name, {a, b});
    }
    Node set(const std::string& name, const Node& rhs) const {
        return node(Op::Match, loc, {}, {var(name), rhs});
    }
    Node segment(const Node& value, const Node& size = {}, std::string spec = {}) const {
        auto x = node(Op::Segment, loc, std::move(spec), {value});
        if (size)
            x->args.push_back(size);
        return x;
    }
    void bytes(Nodes& parts, std::string_view text) const {
        for (unsigned char byte : text)
            parts.push_back(segment(num(byte)));
    }
    Node raw(std::string_view text) const {
        Nodes parts;
        bytes(parts, text);
        return node(Op::Binary, loc, {}, std::move(parts));
    }

    // EBI/1 uses network byte order. Each declared field carries its UTF-8
    // key, type tag and exact payload byte count. Integer payloads use the
    // canonical decimal representation, without a machine-word limit.
    Node frame(bool decode) const {
        Nodes parts;
        bytes(parts, "EBI");
        parts.push_back(segment(num(1)));
        parts.push_back(segment(num(fields.size()), num(16)));
        for (size_t i = 0; i < fields.size(); ++i) {
            auto& f = fields[i];
            parts.push_back(segment(num(f.key.size()), num(16)));
            bytes(parts, f.key);
            parts.push_back(segment(num(static_cast<unsigned>(f.tag))));
            auto data = "D" + std::to_string(i), size = "N" + std::to_string(i);
            auto length = decode ? var(size) : bif("byte_size", {var(data)});
            parts.push_back(segment(length, num(64)));
            parts.push_back(segment(var(data), decode ? var(size) : Node{}, "binary"));
        }
        return node(Op::Binary, loc, {}, std::move(parts));
    }

    Node enumeration(const Field& field, const Node& input, bool decode) const {
        auto x = node(Op::Case, loc, {}, {input});
        for (auto& a : field.atoms) {
            auto name = lit(a), data = raw(a);
            x->clauses.push_back({loc, {decode ? data : name}, {}, {decode ? name : data}});
        }
        // Only literal atoms in the declaration can be decoded. No operation
        // interns atoms received from an untrusted binary.
        if (decode)
            x->clauses.push_back({loc, {var("_")}, {}, {bif("error", {lit("bad_atom")})}});
        return x;
    }

    Clause encode() const {
        Nodes body;
        for (size_t i = 0; i < fields.size(); ++i) {
            auto& f = fields[i];
            auto data = get(f, "V");
            if (f.tag == Tag::Integer)
                data = bif("integer_to_binary", {data});
            if (f.tag == Tag::Enumeration)
                data = enumeration(f, data, false);
            body.push_back(set("D" + std::to_string(i), data));
        }
        body.push_back(pair("ok", frame(false)));
        auto count = bif("map_size", {var("V")});
        auto x = node(Op::Case, loc, {}, {op("=:=", count, num(fields.size()))});
        x->clauses.push_back({loc, {lit("true")}, {}, std::move(body)});
        x->clauses.push_back({loc, {lit("false")}, {}, {error("extra_field")}});
        return {loc, {var("V")}, {}, {x}};
    }

    Clause decode() const {
        Nodes body, checks, entries;
        for (size_t i = 0; i < fields.size(); ++i) {
            auto& f = fields[i];
            auto data = "D" + std::to_string(i), parsed = "P" + std::to_string(i);
            Node value = var(data);
            if (f.tag == Tag::Integer) {
                body.push_back(set(parsed, bif("binary_to_integer", {value})));
                auto canon = "C" + std::to_string(i);
                body.push_back(set(canon, bif("integer_to_binary", {var(parsed)})));
                checks.push_back(op("=:=", var(data), var(canon)));
                if (auto lo = lower(f.type))
                    checks.push_back(op(">=", var(parsed), node(Op::Int, loc, lo->get_str())));
                if (auto hi = upper(f.type))
                    checks.push_back(op("=<", var(parsed), node(Op::Int, loc, hi->get_str())));
                value = var(parsed);
            } else if (f.tag == Tag::Enumeration) {
                value = enumeration(f, value, true);
            }
            entries.push_back(node(Op::Field, loc, "=>", {lit(f.key), value}));
        }
        auto result = pair("ok", node(Op::Map, loc, {}, std::move(entries)));
        if (!checks.empty()) {
            auto test = node(Op::If, loc);
            test->clauses.push_back({loc, {}, {std::move(checks)}, {result}});
            test->clauses.push_back({loc, {}, {{lit("true")}}, {error("bad_value")}});
            result = test;
        }
        body.push_back(result);
        auto handlers = node(Op::Catch, loc);
        auto failure = node(Op::Tuple, loc, {}, {lit("error"), var("_"), var("_")});
        handlers->clauses.push_back({loc, {failure}, {}, {error("bad_value")}});
        auto parse = node(Op::Try, loc, {}, {node(Op::Block, loc, {}, std::move(body)), handlers});
        auto x = node(Op::Case, loc, {}, {var("B")});
        x->clauses.push_back({loc, {frame(true)}, {}, {parse}});
        x->clauses.push_back({loc, {var("_")}, {}, {error("bad_format")}});
        return {loc, {var("B")}, {}, {x}};
    }

    Clause compare() const {
        auto x = node(Op::If, loc);
        for (auto& field : fields) {
            for (auto sign : {"<", ">"}) {
                auto test = op(sign, get(field, "A"), get(field, "B"));
                x->clauses.push_back({loc, {}, {{test}}, {lit(sign[0] == '<' ? "lt" : "gt")}});
            }
        }
        x->clauses.push_back({loc, {}, {{lit("true")}}, {lit("eq")}});
        return {loc, {var("A"), var("B")}, {}, {x}};
    }
};
} // namespace

void declareDerived(Module& m, const std::vector<Derivation>& requests) {
    for (auto& request : requests) {
        auto& type = request.alias;
        if (!m.aliases.contains({type.text, 0}))
            fail(type.loc, "E_DERIVE_TYPE: expected a declared local type " + type.text + "/0");
        auto target = ty(K::Name, type.text, {}, m.name, type.loc);
        for (auto& op : request.operations) {
            auto sig = signature(op, target);
            Key key{op.text + "_" + type.text, static_cast<int>(sig.inputs.size())};
            auto [it, inserted] = m.functions.try_emplace(key);
            auto& f = it->second;
            if (!inserted) {
                auto site = f.sig ? f.sig->loc : f.loc;
                fail(op.loc,
                     "E_DERIVE_CONFLICT: " + label(key) + " already declared at " + site.str());
            }
            f.key = key;
            f.loc = op.loc;
            f.sig = std::move(sig);
            f.derived = DerivedFunction{op.text, type.text, type.loc};
        }
    }
}

void expandDerived(Program& program, Function& f) {
    auto& d = *f.derived;
    auto type = program.resolveType(f.module, ty(K::Name, d.alias, {}, f.module, d.declaration));
    Generator build{f.loc, fieldsOf(type, f)};
    f.clauses = {d.operation == "encode"   ? build.encode()
                 : d.operation == "decode" ? build.decode()
                                           : build.compare()};
}
} // namespace ebi
