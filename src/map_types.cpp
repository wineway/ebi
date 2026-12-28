#include "map_types.hpp"

#include <algorithm>

namespace ebi {
namespace {
// A literal starts with a finite set of writes. A signature is open to
// additional keys, including keys absent from its list of constraints.
bool closed(const Ty& map) {
    return map->name == "closed";
}

bool singleton(const Ty& key) {
    return key->kind == K::Literal || key->kind == K::Integer;
}

bool unknown(const Ty& key) {
    return contains(key, K::Var) || contains(key, K::Meta) || contains(key, K::Hkt);
}

} // namespace

bool mapKeysOverlap(const Ty& a, const Ty& b) {
    if (singleton(a) && singleton(b))
        return equal(a, b);
    if (unknown(a) || unknown(b))
        return true;
    return meet(a, b)->kind != K::Bottom;
}

namespace {
Ty lookup(const Ty& map, const Ty& key) {
    for (const auto& field : map->args)
        if (equal(field->args[0], key))
            return field;
    return {};
}

// Computed writes can supply a value for an otherwise absent key, but
// they do not prove presence. A later literal write supersedes all of
// them for that particular key.
Ty possibleValue(const Ty& map, const Ty& key) {
    if (key->kind == K::Bottom)
        return key;
    if (key->kind == K::Union) {
        Types alternatives;
        for (const auto& arm : key->args)
            alternatives.push_back(possibleValue(map, arm));
        return unionOf(std::move(alternatives));
    }
    if (singleton(key))
        if (auto field = lookup(map, key))
            return field->args[1];

    Types values, literals, domains;
    for (const auto& field : map->args) {
        const auto& domain = field->args[0];
        if (!singleton(domain))
            domains.push_back(field);
        else if (mapKeysOverlap(domain, key)) {
            literals.push_back(domain);
            values.push_back(field->args[1]);
        }
    }
    if (closed(map) && domains.empty())
        return unionOf(std::move(values));

    // Each literal already accounts for later writes to its key. Check
    // whether the overlap extends beyond these keys, without rebuilding
    // a growing difference for each entry in a large map.
    auto known = unionOf(std::move(literals));
    Types covered{known};
    for (const auto& field : domains) {
        const auto& domain = field->args[0];
        if (!unknown(domain) && !unknown(key) && subtype(meet(domain, key), known))
            continue;
        values.push_back(field->args[1]);
        // A computed write to an open map gives no guarantee for other
        // keys of the same type. Only declarations constrain the rest.
        if (!closed(map) && field->name != "write")
            covered.push_back(domain);
    }
    if (!closed(map) && !subtype(key, unionOf(std::move(covered))))
        return ty(K::Any);
    return unionOf(std::move(values));
}

bool satisfies(const Ty& actual, const Ty& field) {
    const auto& key = field->args[0];
    // An inferred write is evidence about a possible last value, never
    // a declaration that every key of that type carries this value.
    if (field->name == "write")
        return false;
    if (field->name == ":=") {
        auto matching = lookup(actual, key);
        if (!matching || matching->name != ":=")
            return false;
    }
    return subtype(possibleValue(actual, key), field->args[1]);
}
} // namespace

Ty mapValueType(const Ty& domain, const Ty& key) {
    auto map = base(domain);
    if (map->kind == K::Difference)
        return mapValueType(map->args[0], key);
    if (map->kind == K::Union) {
        Types values;
        for (const auto& branch : map->args)
            values.push_back(mapValueType(branch, key));
        return unionOf(std::move(values));
    }
    if (map->kind == K::Bottom)
        return map;
    if (map->kind != K::Map)
        return ty(K::Any);
    return possibleValue(map, key);
}

Ty mapWithFields(const Ty& source, const Types& writes) {
    auto map = source ? base(source) : ty(K::Map, "closed");
    if (map->kind == K::Bottom)
        return map;
    if (map->kind == K::Difference)
        return mapWithFields(map->args[0], writes);
    if (map->kind == K::Union) {
        Types results;
        for (const auto& branch : map->args)
            results.push_back(mapWithFields(branch, writes));
        return unionOf(std::move(results));
    }
    if (map->kind != K::Map)
        map = ty(K::Map);
    auto fields = map->args;
    for (const auto& write : writes) {
        const auto& key = write->args[0];
        const auto& value = write->args[1];
        if (singleton(key)) {
            std::erase_if(fields, [&](const Ty& f) { return equal(f->args[0], key); });
            fields.push_back(write);
            continue;
        }
        // Widen only individual keys. Computed domains can overlap on a
        // proper subset of keys, so keep their contributions separate.
        for (auto& field : fields)
            if (singleton(field->args[0]) && mapKeysOverlap(field->args[0], key))
                field = withArgs(field, {field->args[0], unionOf({field->args[1], value})});
        fields.push_back(ty(K::Product, "write", {key, value}));
    }
    return ty(K::Map, map->name, std::move(fields));
}

bool mapSubtype(const Ty& actual, const Ty& expected) {
    // A closed map can be the target of a containment test during union
    // simplification. Do not drop additional or potentially written keys.
    if (closed(expected)) {
        if (!closed(actual))
            return false;
        for (const auto& field : actual->args)
            if (!singleton(field->args[0]) || !lookup(expected, field->args[0]))
                return false;
        for (const auto& field : expected->args)
            if (!singleton(field->args[0]))
                return false;
    }
    return std::ranges::all_of(expected->args,
                               [&](const Ty& field) { return satisfies(actual, field); });
}

// Compare complete rows to preserve correlations between fields. A
// column is either absent or a one-field product containing the value.
// These are disjoint even if the value itself is an empty tuple. The
// products exist only during the coverage check.
bool mapUnionCovers(const Ty& actual, const Types& alternatives) {
    Types maps, keys;
    auto find = [&](const Ty& key) {
        return std::ranges::find_if(keys, [&](const Ty& k) { return equal(k, key); });
    };
    for (const auto& alternative : alternatives) {
        auto map = base(alternative);
        if (map->kind != K::Map || closed(map))
            continue;
        // A domain constraint applies to every matching key. Require it
        // independently before using this row to cover singleton keys.
        if (!std::ranges::all_of(map->args, [&](const Ty& field) {
                return singleton(field->args[0]) || satisfies(actual, field);
            }))
            continue;
        maps.push_back(map);
        for (const auto& field : map->args) {
            const auto& key = field->args[0];
            if (singleton(key) && find(key) == keys.end())
                keys.push_back(key);
        }
    }
    if (maps.empty() || keys.empty())
        return false;

    auto absent = ty(K::Product);
    auto column = [&](const Ty& value, bool required) {
        auto present = value->kind == K::Bottom ? value : ty(K::Product, {}, {value});
        return required ? present : unionOf({absent, present});
    };
    Types values, rows;
    for (const auto& key : keys) {
        auto field = lookup(actual, key);
        values.push_back(column(possibleValue(actual, key), field && field->name == ":="));
    }
    for (const auto& map : maps) {
        Types row(keys.size(), ty(K::Any));
        for (const auto& field : map->args) {
            const auto& key = field->args[0];
            if (!singleton(key))
                continue;
            auto& cell = row[find(key) - keys.begin()];
            cell = meet(cell, column(field->args[1], field->name == ":="));
        }
        rows.push_back(ty(K::Product, {}, std::move(row)));
    }
    return subtype(ty(K::Product, {}, std::move(values)), unionOf(std::move(rows)));
}

Ty intersectMaps(const Ty& a, const Ty& b) {
    if (!closed(a) && closed(b))
        return intersectMaps(b, a);
    auto fields = a->args;
    for (const auto& field : b->args) {
        const auto& key = field->args[0];
        auto found =
            std::ranges::find_if(fields, [&](const Ty& f) { return equal(f->args[0], key); });
        if (!singleton(key)) {
            if (!closed(a) && field->name != "write")
                fields.push_back(field);
            continue;
        }
        auto value = meet(possibleValue(a, key), field->args[1]);
        bool required = field->name == ":=" || (found != fields.end() && (*found)->name == ":=");
        if (required && value->kind == K::Bottom)
            return value;
        auto constraint = ty(K::Product, required ? ":=" : "=>", {key, value});
        if (found == fields.end())
            fields.push_back(constraint);
        else
            *found = constraint;
    }
    for (auto& field : fields) {
        const auto& key = field->args[0];
        if (!singleton(key) || lookup(b, key))
            continue;
        auto value = meet(field->args[1], possibleValue(b, key));
        if (field->name == ":=" && value->kind == K::Bottom)
            return value;
        field = withArgs(field, {key, value});
    }
    return withArgs(a, std::move(fields));
}
} // namespace ebi
