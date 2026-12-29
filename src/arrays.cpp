#include "ebi/arrays.hpp"
#include "ebi/checker.hpp"
#include "ebi/contracts.hpp"
#include "ebi/heap.hpp"
#include "ebi/slice_loans.hpp"

#include <algorithm>

namespace ebi {
namespace {
// This private, owning result records a capacity bound and an element domain.
// Its actual length is determined by filter/2 and read from the new payload.
bool filtered(const Ty& t) {
    return t && t->kind == K::Name && t->module == "ebi_vector" && t->name == "filtered";
}
} // namespace

bool arrayContainer(const Ty& t) {
    return t && t->kind == K::Name && t->module == "ebi" &&
           (t->name == "array" || t->name == "slice");
}

bool needsArrays(const Ty& t) {
    // A cell passes one opaque resource. Its inline elements become array
    // values with their own lifetime only on load or take.
    return t && !heapCell(t) &&
           (arrayContainer(t) || filtered(t) || std::ranges::any_of(t->args, needsArrays));
}

bool containsSlice(const Ty& t) {
    return t && ((arrayContainer(t) && t->name == "slice") ||
                 std::ranges::any_of(t->args, containsSlice));
}

namespace {
// A bounded integer domain can occupy the smallest complete supported width.
// Its domain still constrains writes and is validated at ordinary entries.
std::string formatOf(const Ty& element) {
    if (element->kind == K::Float && element->module == "ebi" &&
        (element->name == "f32" || element->name == "f64"))
        return element->name;
    auto lo = lower(element), hi = upper(element);
    if (!lo || !hi)
        return {};
    bool sign = *lo < 0;
    for (unsigned bits : {8, 16, 32, 64, 128}) {
        mpz_class limit = mpz_class(1) << (bits - sign);
        if (*lo >= -limit && *hi < limit)
            return (sign ? "i" : "u") + std::to_string(bits);
    }
    return {};
}

mpz_class maxLength(const Ty& element, unsigned wordBits, const Loc& loc) {
    const auto format = arrayFormat(element, loc);
    const auto stride = std::stoul(format.substr(1)) / 8;
    return ((mpz_class(1) << wordBits) - 1) / stride;
}

void validateLength(const Ty& length, const Ty& element, unsigned wordBits, const Loc& loc) {
    if (length->kind != K::Integer)
        return;
    const auto count = *lower(length);
    if (count < 0)
        fail(loc, "E_ARRAY_LENGTH: element count cannot be negative");
    if (count > maxLength(element, wordBits, loc))
        fail(loc, "E_ARRAY_OVERFLOW: " + show(length) + " elements of " + show(element) +
                      " exceed the addressable byte length");
}

Ty tagged(const std::string& tag, Ty result) {
    return ty(K::Product, {}, {atom(tag), std::move(result)});
}

Ty checked(Ty success) {
    return unionOf({tagged("ok", std::move(success)), tagged("error", atom("bounds"))});
}

Ty inferredElement(const Types& fields, const Loc& loc) {
    Ty result;
    for (const auto& field : fields) {
        if (field->kind == K::Integer || field->kind == K::Bottom)
            continue;
        if (resourceType(field) || containsSlice(field))
            fail(loc, "E_ARRAY_COPY: cannot repeat or store a resource or borrowed view");
        if (formatOf(field).empty() || (result && formatOf(field) != formatOf(result)))
            fail(loc, "E_ARRAY_FORMAT: expected fields of one fixed numeric format");
        if (!result || subtype(result, field))
            result = field;
        else if (!subtype(field, result))
            result = range(std::min(*lower(result), *lower(field)),
                           std::max(*upper(result), *upper(field)));
    }
    if (!result)
        fail(
            loc,
            "E_ARRAY_FORMAT: give the array an explicit element type, for example array(4, u32())");
    return result;
}

bool byteElement(const Ty& t) {
    return formatOf(t) == "u8" && lower(t) == 0 && upper(t) == 255;
}

} // namespace

bool writableSlice(const Ty& t) {
    return modeType(t) && t->name == "borrow_mut" && arrayContainer(t->args[0]) &&
           t->args[0]->name == "slice" && !t->args[0]->args.empty() &&
           t->args[0]->args.size() <= 2 && byteElement(t->args[0]->args.back());
}

namespace {
void validateType(const Ty& t, unsigned wordBits, const Loc& loc, bool parameter = false) {
    if (!t)
        return;
    if (modeType(t) && (t->name == "borrow_mut" || t->name == "unique") && needsArrays(t) &&
        !(parameter && writableSlice(t)))
        fail(t->loc,
             "E_SLICE_PERMISSION: only a byte slice parameter can require an exclusive loan");
    const auto& site = t->loc.file.empty() ? loc : t->loc;
    if ((t->kind == K::Fun || t->kind == K::Pi) && needsArrays(t))
        fail(site, "E_ARRAY_CONTEXT: indirect array calls need a checked representation contract");
    if (containsSlice(t) && !arrayContainer(t) && !modeType(t) &&
        (resourceType(t) || (t->kind != K::Product && t->kind != K::Union)))
        fail(site, "E_SLICE_ESCAPE: unsupported container or resource carrying a borrowed view");
    if (arrayContainer(t)) {
        auto element = t->args.back();
        if (element->kind == K::Var)
            return; // checked at the point of concrete use
        arrayFormat(element, site);
        if (t->args.size() == 2)
            validateLength(t->args[0], element, wordBits, site);
        return;
    }
    for (const auto& child : t->args)
        validateType(child, wordBits, loc);
}
} // namespace

std::string arrayFormat(const Ty& element, const Loc& loc) {
    auto format = formatOf(element);
    if (format.empty())
        fail(loc, "E_ARRAY_FORMAT: unsupported array element type " + show(element) +
                      ", expected a bounded integer or a fixed machine float");
    return format;
}

std::optional<SequenceBound> sequenceBound(const Ty& length, const Types& inputs,
                                           unsigned wordBits) {
    if (!length || length->kind != K::Value || length->name.empty() || length->name == "_" ||
        !length->module.empty() || !length->args.empty() || length->layout ||
        (wordBits != 32 && wordBits != 64))
        return {};
    // Only the resolved signature establishes this fact for every clause.
    // A same-named local, a guard and an erased premise cannot supply space.
    bool array = false;
    std::optional<SequenceBound> result;
    for (size_t i = 0; i < inputs.size(); ++i) {
        const auto& type = inputs[i];
        if (!type || type->args.size() != 2 || !equal(type->args[0], length))
            continue;
        if (arrayContainer(type) && type->name == "array")
            array = true;
        if (type->kind != K::Val || type->module != "ebi" || type->name != "val" || type->layout)
            continue;
        const auto& scalar = type->args[1];
        if (!scalar || !simpleInt(scalar) || scalar->layout ||
            (scalar->kind == K::Range && scalar->args.size() != 2))
            continue;
        auto endpoint = [](const Ty& t, mpz_class& value) {
            return t && t->kind == K::Integer && t->args.empty() && t->module.empty() &&
                   !t->layout && t->name.size() <= 20 && value.set_str(t->name, 10) == 0 &&
                   value.get_str() == t->name;
        };
        mpz_class lo, hi;
        if (!endpoint(scalar->kind == K::Integer ? scalar : scalar->args[0], lo) ||
            !endpoint(scalar->kind == K::Integer ? scalar : scalar->args[1], hi) || lo < 0 ||
            hi < lo || hi >= (mpz_class(1) << wordBits))
            continue;
        if (!result || hi < result->capacity)
            result = SequenceBound{i, hi};
    }
    return array ? result : std::nullopt;
}

bool arraySubtype(const Ty& source, const Ty& target) {
    if (source->name != target->name)
        return false;
    if (target->args.size() == 2 &&
        (source->args.size() != 2 || !equal(source->args[0], target->args[0])))
        return false;
    auto& from = source->args.back();
    auto& to = target->args.back();
    if (equal(from, to))
        return true;
    auto format = formatOf(from);
    return !format.empty() && format == formatOf(to) && subtype(from, to);
}

Ty Checker::arrayBuiltin(const Node& e, Env& env, const Ty& hint) {
    auto& args = e->args;
    auto& name = e->text;
    bool array = e->module == "ebi_array";
    if (current->pure() || inGuard)
        fail(e->loc, "E_ARRAY_CONTEXT: array operations require a runtime expression");
    auto arity = [&](size_t expected) {
        if (args.size() != expected)
            fail(e->loc, "E_ARRAY_ARITY: expected " + e->module + ":" + name + "/" +
                             std::to_string(expected));
    };
    auto position = [&](size_t i, bool dynamic) {
        auto index = infer(args[i], env);
        require(args[i], index, range({}, {}), env);
        auto t = base(index);
        if (!dynamic && lower(t) && *lower(t) < 0)
            fail(args[i]->loc, "E_ARRAY_BOUNDS: negative index, offset or element count");
        return t;
    };
    auto limitLength = [&](const Ty& length, mpz_class maximum) {
        if (!current->sig || current->inferred)
            return maximum;
        if (auto bound = sequenceBound(length, current->sig->inputs, program.wordBits))
            maximum = std::min(maximum, bound->capacity);
        return maximum;
    };

    if (array && (name == "map" || name == "filter")) {
        arity(2);
        auto& callback = args[0];
        if (callback->op != Op::Lambda &&
            (callback->op != Op::Ref || !callback->target || callback->target->external))
            fail(callback->loc,
                 "E_ARRAY_CALLBACK: expected a checked unary function reference or lambda");
        // The callback precedes the data argument. Infer it in its original
        // lexical environment, even when the data expression introduces names.
        auto scope = env;
        auto input = base(infer(args[1], env));
        if (!arrayContainer(input) || input->name != "array")
            fail(args[1]->loc, "E_ARRAY_TYPE: " + name + "/2 requires a fixed array");
        const auto& count = input->args[0];
        const auto& item = input->args[1];
        auto capacity = limitLength(count, maxLength(item, program.wordBits, e->loc));
        validateLength(count, item, program.wordBits, e->loc);
        bool predicate = name == "filter";
        Ty expected = predicate ? boolean() : Ty{};
        if (!predicate && hint && arrayContainer(base(hint)) && base(hint)->name == "array" &&
            base(hint)->args.back()->kind != K::Var)
            expected = base(hint)->args.back();
        auto fn =
            infer(callback, scope, function({item}, expected ? expected : ty(K::Var, "Result")));
        if (fn->kind != K::Fun || fn->args.size() != 2 || !subtype(item, fn->args[0]) ||
            modeType(fn->args[0]) || callback->origin)
            fail(callback->loc,
                 "E_ARRAY_CALLBACK: callback must accept every element of " + show(item));
        const auto& output = fn->args.back();
        if (expected)
            require(callback, output, expected, scope);
        if (predicate)
            return ty(K::Name, "filtered", {count, item}, "ebi_vector", e->loc);
        auto element = expected ? expected : output;
        auto limit = maxLength(element, program.wordBits, callback->loc);
        if (count->kind != K::Integer && capacity > limit)
            fail(e->loc, "E_ARRAY_OVERFLOW: map/2 needs a bound for the wider result format");
        validateLength(count, element, program.wordBits, e->loc);
        return ty(K::Name, "array", {count, element}, "ebi", e->loc);
    }

    if (e->module == "ebi_vector") {
        if (name != "sum" && name != "length" && name != "at")
            fail(e->loc, "E_ARRAY_OPERATION: unknown operation ebi_vector:" + name);
        arity(name == "at" ? 2 : 1);
        auto input = base(infer(args[0], env));
        if (!filtered(input))
            fail(args[0]->loc, "E_ARRAY_TYPE: expected the owning sequence produced by filter/2");
        auto& element = input->args.back();
        const auto& count = input->args[0];
        auto bound =
            limitLength(count, lower(count).value_or(maxLength(element, program.wordBits, e->loc)));
        if (name == "length")
            return range(0, bound);
        if (name == "at") {
            position(1, true);
            return checked(element);
        }
        if (element->kind == K::Float)
            return element;
        // The empty selection contributes zero, including for strictly signed
        // domains. Widen every mathematical intermediate to the full bound.
        return range(std::min(mpz_class(0), *lower(element)) * bound,
                     std::max(mpz_class(0), *upper(element)) * bound);
    }

    if (array && (name == "fill" || name == "from_tuple")) {
        auto target = hint ? base(hint) : Ty{};
        bool hasTarget = arrayContainer(target) && target->name == "array";
        Ty element = hasTarget ? target->args.back() : Ty{};
        if (element && element->kind == K::Var)
            element.reset();
        Types fields;
        Nodes items;
        Ty count;
        if (name == "fill") {
            arity(2);
            count = position(0, false);
            if (count->kind != K::Integer)
                fail(args[0]->loc,
                     "E_ARRAY_LENGTH: fill/2 requires a statically known element count");
            fields.push_back(infer(args[1], env, element));
            items.push_back(args[1]);
        } else {
            arity(1);
            auto& input = args[0];
            Ty expected;
            if (element && input->op == Op::Tuple)
                expected = ty(K::Product, {}, Types(input->args.size(), element));
            auto tuple = infer(input, env, expected);
            if (tuple->kind != K::Product)
                fail(input->loc, "E_ARRAY_SHAPE: from_tuple/1 requires a known tuple shape");
            fields = tuple->args;
            items = input->op == Op::Tuple ? input->args : Nodes(fields.size(), input);
            count = integer(fields.size());
        }
        if (!element)
            element = inferredElement(fields, e->loc);
        arrayFormat(element, e->loc);
        validateLength(count, element, program.wordBits, args[0]->loc);
        if (hasTarget && target->args[0]->kind == K::Integer && !equal(count, target->args[0]))
            fail(args[0]->loc, "E_ARRAY_LENGTH: expected " + show(target->args[0]) +
                                   " elements, got " + show(count));
        for (size_t i = 0; i < fields.size(); ++i) {
            if (resourceType(fields[i]) || containsSlice(fields[i]))
                fail(items[i]->loc,
                     "E_ARRAY_COPY: cannot repeat or store a resource or borrowed view");
            require(items[i], fields[i], element, env);
        }
        return ty(K::Name, "array", {count, element}, "ebi", e->loc);
    }

    const bool exclusive = !array && name == "checked_sub_mut";
    const bool put = !array && name == "put";
    bool slice = !array && (name == "sub" || name == "checked_sub" || exclusive);
    if (!slice && !put && name != "length" && name != "get" && name != "at")
        fail(e->loc, "E_ARRAY_OPERATION: unknown operation " + e->module + ":" + name);
    arity(slice || put ? 3 : name == "length" ? 1 : 2);
    auto data = base(infer(args[0], env));
    bool buffer = slice && (name == "checked_sub" || exclusive) && byteBuffer(data);
    if ((exclusive || put) && !buffer &&
        (!arrayContainer(data) || data->name != "slice" || !byteElement(data->args.back())))
        fail(args[0]->loc, "E_SLICE_PERMISSION: expected a writable byte slice" +
                               std::string(exclusive ? " or buffer" : ""));
    if (!buffer && (!arrayContainer(data) || (!slice && data->name != (array ? "array" : "slice"))))
        fail(args[0]->loc,
             "E_ARRAY_TYPE: invalid input to " + e->module + ":" + name + ", got " + show(data));
    auto element = buffer
                       ? program.resolveType(current->module, ty(K::Name, "u8", {}, "ebi", e->loc))
                       : data->args.back();
    auto maximum = maxLength(element, program.wordBits, e->loc);
    Ty length = data->args.size() == 2 ? data->args[0] : Ty{};
    bool fixed = length && length->kind == K::Integer;
    if (fixed)
        validateLength(length, element, program.wordBits, args[0]->loc);
    if (name == "length")
        return fixed ? length : range(0, array ? limitLength(length, maximum) : maximum);

    bool dynamic = name == "at" || name == "checked_sub" || exclusive || put;
    auto offset = position(1, dynamic);
    auto end = upper(offset);
    if (put) {
        require(args[2], infer(args[2], env, element), element, env);
        return unionOf({atom("ok"), tagged("error", atom("bounds"))});
    }
    if (!slice) {
        if (dynamic)
            return checked(element);
        if (!fixed || !subtype(offset, natural()) || !end || *end >= *lower(length))
            fail(args[1]->loc, "E_ARRAY_BOUNDS: unproven array index, use at/2 for dynamic access");
        return element;
    }
    auto count = position(2, dynamic);
    auto extent = upper(count);
    // Subtract only after checking the offset. A zero-length view may start at N.
    if (!dynamic && (!fixed || !subtype(offset, natural()) || !subtype(count, natural()) || !end ||
                     !extent || *end > *lower(length) || *extent > *lower(length) - *end))
        fail(args[1]->loc,
             "E_SLICE_BOUNDS: unproven subrange, use checked_sub/3 for dynamic access");
    Types fields{element};
    if (count->kind == K::Integer && *extent >= 0 && *extent <= maximum)
        fields.insert(fields.begin(), count);
    auto result = ty(K::Name, "slice", std::move(fields), "ebi", e->loc);
    return dynamic ? checked(result) : result;
}

namespace {
// A view retains a single backing parameter or local allocation.
// Both projections matter when an argument and result contain several views.
// Intervals are relative to the incoming view, in elements. Unknown runtime
// values deliberately stay unknown across calls, never inferred as zero.
using Bound = SliceBound;
struct Region {
    unsigned argument{};
    Path input, output;
    bool view{};
    Bound begin, count;
    Loc backing;
    SliceLoan loan;
    bool fromSlice{}, unchanged{};
    bool operator==(const Region&) const = default;
};
using Regions = std::vector<Region>;
struct Variables {
    std::map<std::string, Regions> bindings;
    SliceState loans;
};
using Returns = std::map<const Function*, Regions>;

Bound constant(const Ty& type) {
    return type && type->kind == K::Integer ? lower(type) : Bound{};
}
Bound plus(const Bound& a, const Bound& b) {
    if (a && b)
        return *a + *b;
    return {};
}
Projection::Tags tagOf(const Ty& type) {
    if (type && type->kind == K::Product && !type->args.empty() &&
        type->args[0]->kind == K::Literal)
        return {type->args[0]->name};
    return {};
}
void merge(Regions& into, const Regions& values) {
    for (auto& v : values)
        if (std::ranges::find(into, v) == into.end())
            into.push_back(v);
}
bool borrowed(const Regions& values) {
    return std::ranges::any_of(values, &Region::view);
}
Regions project(const Regions& values, unsigned field, const Ty& tuple) {
    Regions result;
    auto tag = tagOf(tuple);
    for (auto r : values) {
        if (r.output.empty())
            continue;
        auto& head = r.output.front();
        if (head.field != field || (!tag.empty() && !head.tags.empty() && head.tags != tag))
            continue;
        r.output.erase(r.output.begin());
        r.loan.conditional = false;
        result.push_back(std::move(r));
    }
    return result;
}
bool sameField(const Path& path, const Path& expected) {
    if (path.size() != expected.size())
        return false;
    for (size_t i = 0; i < path.size(); ++i)
        if (path[i].arity != expected[i].arity || path[i].field != expected[i].field ||
            (!expected[i].tags.empty() && expected[i].tags != path[i].tags))
            return false;
    return true;
}
Regions containers(const Ty& type, unsigned argument = 0, const Path& path = {}) {
    if (!needsArrays(type))
        return {};
    if (modeType(type))
        return containers(type->args[0], argument, path);
    if (arrayContainer(type)) {
        auto count = type->args.size() == 2 ? constant(type->args[0]) : Bound{};
        bool view = type->name == "slice";
        return {{argument,
                 path,
                 path,
                 view,
                 mpz_class(0),
                 count,
                 {},
                 {},
                 view && argument != 0,
                 argument != 0}};
    }
    Regions result;
    if (type->kind == K::Union || type->kind == K::Product) {
        for (unsigned i = 0; i < type->args.size(); ++i) {
            auto nested = path;
            if (type->kind == K::Product)
                nested.push_back({i, unsigned(type->args.size()), tagOf(type)});
            merge(result, containers(type->args[i], argument, nested));
        }
    }
    return result;
}

// Do not erase a borrowed component into term(), a polymorphic parameter or
// the wrong alternative of a tagged result. The runtime tag is part of its path.
void explicitViews(const Node& node, const Regions& values, const Ty& type) {
    if (!borrowed(values))
        return;
    auto shape = containers(type);
    for (auto& r : values) {
        if (r.view && !std::ranges::any_of(shape, [&](const Region& d) {
                return d.view && sameField(r.output, d.output);
            }))
            fail(node->loc, "E_SLICE_ESCAPE: view requires an explicit slice parameter or result");
    }
}

class ViewAnalysis {
    const Returns& summaries;
    const std::set<const Function*>& suspending;
    SliceLoans loans;
    using Args = std::vector<Regions>;
    // Catch handlers can observe any access preceding an exceptional exit,
    // including one on a branch without a normal continuation.
    std::map<unsigned, std::vector<std::pair<SliceLoan, SliceEffect>>> accesses;

    bool maySuspend(const Node& expr) const {
        return expr->op == Op::Receive || expr->op == Op::Apply ||
               (expr->op == Op::Call &&
                (expr->target ? suspending.contains(expr->target)
                              : expr->module == "erlang" && expr->text == "yield"));
    }

    void access(const Node& expr, const Region& r, SliceEffect effect, Variables& vars) {
        if (!r.loan.id)
            return;
        vars.loans.access(r.loan, effect);
        accesses[expr->valueId].emplace_back(r.loan, std::move(effect));
    }

    static void requireWritable(const Node& arg, const Regions& values) {
        if (values.empty() || !std::ranges::all_of(values, [](const Region& r) {
                return r.view && r.output.empty() && r.loan.exclusive;
            }))
            fail(arg->loc, "E_SLICE_PERMISSION: expected a live exclusive byte slice");
    }

    void checkArguments(const Node& expr, const Args& args, Variables& vars) {
        const auto& inputs = expr->target->sig->inputs;
        for (size_t i = 0; i < args.size(); ++i) {
            const bool writer = writableSlice(inputs[i]);
            if (writer) {
                requireWritable(expr->args[i], args[i]);
                auto actual = base(expr->args[i]->type);
                if (!arrayContainer(actual) || !byteElement(actual->args.back()))
                    fail(expr->args[i]->loc, "E_SLICE_PERMISSION: writable elements are invariant");
            }
            for (const auto& region : args[i]) {
                if (!region.view || !region.loan.id)
                    continue;
                SliceEffect effect{expr->loc,    expr->target->name(), false,
                                   region.begin, region.count,         !writer};
                // Arguments stay borrowed together until the call returns.
                // Even the same id in both positions represents two loans.
                for (size_t j = 0; j < i; ++j) {
                    if (!writer && !writableSlice(inputs[j]))
                        continue;
                    for (const auto& prior : args[j])
                        if (region.loan.sameStorage(prior.loan) &&
                            !effect.disjoint(prior.begin, prior.count))
                            fail(expr->args[i]->loc,
                                 "E_BORROW_CONFLICT: overlapping slice arguments to " +
                                     expr->target->name() + "\n" + expr->args[j]->loc.str() +
                                     ": earlier loan");
                }
                access(expr, region, effect, vars);
            }
        }
    }

    static void use(const Regions& regions, const Variables& vars, const Loc& loc) {
        for (auto& r : regions)
            vars.loans.use(r.loan, r.begin, r.count, loc);
    }

    void bind(const Node& p, const Regions& values, Variables& vars) {
        if (p->op == Op::Var && p->text != "_") {
            auto& binding = vars.bindings[p->text];
            use(binding, vars, p->loc);
            merge(binding, values);
        } else if (p->op == Op::Match) {
            for (auto& q : p->args)
                bind(q, values, vars);
        } else if (p->op == Op::Tuple) {
            for (unsigned i = 0; i < p->args.size(); ++i)
                bind(p->args[i], project(values, i, p->type), vars);
        }
    }

    // A failed match on a borrowed alternative would publish it
    // inside the badmatch exception. A fresh binding cannot fail.
    bool accepts(const Node& p, const Path& path, size_t depth, const Variables& vars,
                 std::set<std::string>& fresh) {
        if (p->op == Op::Var)
            return p->text == "_" ||
                   (!vars.bindings.contains(p->text) && fresh.insert(p->text).second);
        if (p->op == Op::Match)
            return std::ranges::all_of(
                p->args, [&](const Node& q) { return accepts(q, path, depth, vars, fresh); });
        if (p->op != Op::Tuple || depth >= path.size())
            return false;
        auto& step = path[depth];
        if (step.arity != p->args.size())
            return false;
        for (unsigned i = 0; i < p->args.size(); ++i) {
            auto& q = p->args[i];
            if (!i && q->op == Op::Atom && step.tagged(q->text))
                continue;
            if (i != step.field && q->op != Op::Var)
                return false;
            if (!accepts(q, path, depth + 1, vars, fresh))
                return false;
        }
        return true;
    }

    Regions subrange(const Node& expr, Regions values, Variables& vars, bool buffer = false) {
        if (values.empty())
            fail(expr->loc, "E_SLICE_ORIGIN: cannot establish the source of the subrange");
        auto offset = constant(expr->args[1]->type);
        auto count = constant(expr->args[2]->type);
        if (offset && *offset < 0)
            offset.reset();
        if (count && *count < 0)
            count.reset();
        const bool checked = expr->text != "sub";
        const bool exclusive = expr->text == "checked_sub_mut";
        if (exclusive && !buffer)
            requireWritable(expr->args[0], values);
        for (auto& r : values) {
            r.view = true;
            r.unchanged = false;
            r.begin = plus(r.begin, offset);
            r.count = count;
            if (!buffer && r.loan.exclusive) {
                access(expr, r,
                       {expr->loc, "ebi_slice:" + expr->text, false, r.begin, r.count, !exclusive,
                        checked ? expr->valueId : 0},
                       vars);
                r.loan = loans.reborrow(r.loan, expr, vars.loans, checked, exclusive);
            }
            if (checked)
                r.output = {{1, 2, {"ok"}}};
        }
        return values;
    }

    Regions call(const Node& expr, const Args& args, Variables& vars) {
        if (expr->module == "ebi_array")
            return containers(expr->type);
        if (expr->module == "ebi_slice") {
            const bool checked = expr->text == "checked_sub" || expr->text == "checked_sub_mut";
            if (checked && byteBuffer(expr->args.front()->type)) {
                Regions source;
                for (auto loan : loans.borrow(expr, expr->args.front(), vars.loans, true))
                    source.push_back(
                        {loan.argument, {}, {}, false, mpz_class(0), {}, loan.created, loan});
                return subrange(expr, std::move(source), vars, true);
            }
            if (expr->text == "sub" || checked)
                return subrange(expr, args[0], vars);
            const bool put = expr->text == "put";
            if (put)
                requireWritable(expr->args[0], args[0]);
            if (put || expr->text == "at" || expr->text == "get")
                for (const auto& r : args[0]) {
                    auto index = constant(expr->args[1]->type);
                    if (index && (*index < 0 || (r.count && *index >= *r.count)))
                        continue;
                    access(expr, r,
                           {expr->loc, "ebi_slice:" + expr->text, false,
                            index ? plus(r.begin, index) : r.begin, index ? Bound{1} : r.count,
                            !put},
                           vars);
                }
            return {};
        }
        auto target = expr->target;
        if (!target || target->external) {
            if (!target && expr->text == "element" && args.size() == 2) {
                auto index = constant(expr->args[0]->type);
                if (index && *index > 0 && index->fits_uint_p())
                    return project(args[1], index->get_ui() - 1, expr->args[1]->type);
            }
            if (std::ranges::any_of(args, borrowed) || containsSlice(expr->type))
                fail(expr->loc, "E_SLICE_ESCAPE: borrowed view may escape through " + expr->text);
            return containers(expr->type);
        }
        for (size_t i = 0; i < args.size(); ++i) {
            explicitViews(expr->args[i], args[i], target->sig->inputs[i]);
            if (target->exported && !target->checkedExport && !expr->module.empty() &&
                std::ranges::any_of(
                    args[i], [](const Region& r) { return r.view && (r.loan.id || r.fromSlice); }))
                fail(expr->args[i]->loc,
                     "E_SLICE_ESCAPE: use a checked entry to pass a borrowed view");
        }
        checkArguments(expr, args, vars);
        if (!needsArrays(expr->type))
            return {};
        Regions result;
        if (auto it = summaries.find(target); it != summaries.end()) {
            for (auto& r : it->second) {
                if (!r.argument) {
                    result.push_back(r);
                    continue;
                }
                if (r.loan.id && !r.fromSlice) {
                    auto& arg = expr->args.at(r.argument - 1);
                    for (auto loan : loans.borrow(expr, arg, vars.loans, !r.output.empty())) {
                        auto mapped = r;
                        mapped.loan = loan;
                        mapped.argument = loan.argument;
                        mapped.backing = loan.created;
                        result.push_back(std::move(mapped));
                    }
                    continue;
                }
                for (auto a : args.at(r.argument - 1)) {
                    if (!sameField(a.output, r.input))
                        continue;
                    a.output = r.output;
                    a.view = r.view;
                    a.begin = plus(a.begin, r.begin);
                    // An identity wrapper with a dynamic formal length must
                    // preserve the concrete caller's proven interval.
                    if (!r.unchanged) {
                        a.count = r.count;
                        a.unchanged = false;
                    }
                    if (a.loan.exclusive)
                        a.loan = loans.reborrow(a.loan, expr, vars.loans, !r.output.empty(), false);
                    else
                        a.loan.conditional = false;
                    result.push_back(std::move(a));
                }
            }
        } else {
            // A recursive call cannot yet have a checked return summary.
            // Any parameter container may be the source of each result view.
            for (auto& dst : containers(expr->type)) {
                if (!dst.view) {
                    result.push_back(dst);
                    continue;
                }
                for (auto& arg : expr->args)
                    if (resourceType(arg->type))
                        fail(expr->loc,
                             "E_SLICE_ORIGIN: recursive buffer views require a checked source");
                for (auto& input : args)
                    for (auto r : input) {
                        r.view = true;
                        r.output = dst.output;
                        r.begin.reset();
                        r.count = dst.count;
                        r.unchanged = false;
                        if (r.loan.exclusive)
                            r.loan = loans.reborrow(r.loan, expr, vars.loans, false, false);
                        else
                            r.loan.conditional = false;
                        result.push_back(std::move(r));
                    }
            }
        }
        return result;
    }

    Regions sequence(const Nodes& body, Variables& vars) {
        Regions result;
        for (auto& expr : body)
            result = eval(expr, vars);
        return result;
    }

    Regions eval(const Node& expr, Variables& vars) {
        Regions result = evalNode(expr, vars);
        // Instantiation can expose a concrete array in a previously polymorphic
        // result. A missing owner is local to this expression. Never silently
        // drop it when another possible result already has an input lifetime.
        for (auto& shape : containers(expr->type)) {
            if (std::ranges::any_of(result, [&](const Region& r) {
                    return shape.view == r.view && sameField(r.output, shape.output);
                }))
                continue;
            if (shape.view)
                fail(expr->loc, "E_SLICE_ORIGIN: cannot establish the lifetime of this view");
            result.push_back(shape);
        }
        for (auto& r : result)
            if (!r.argument && r.backing.file.empty())
                r.backing = expr->loc;
        loans.cleanup(expr, vars.loans, true);
        use(result, vars, expr->loc);
        return result;
    }

    void closeScope(const Nodes& body, Variables& vars, const Nodes& patterns = {}) const {
        // Scope exits precede delivery to the enclosing expression.
        // Exception-only plans cannot end a loan on this path.
        auto close = [&](const Node& x) {
            loans.cleanup(x, vars.loans, false);
        };
        for (auto& p : patterns)
            close(p);
        for (auto& x : body)
            walk(x, close);
    }

    static void checkBindings(const Node& expr, const Variables& vars) {
        if (vars.loans.effects.empty())
            return;
        walk(expr, [&](const Node& x) {
            if (x->op == Op::Var)
                if (auto it = vars.bindings.find(x->text); it != vars.bindings.end())
                    use(it->second, vars, x->loc);
        });
    }

    void rememberEffects(const Node& expr, Variables& vars) const {
        if (vars.loans.active.empty())
            return;
        walk(expr, [&](const Node& x) {
            if (x->op == Op::Call || x->op == Op::Apply)
                loans.call(x, vars.loans);
            if (auto it = accesses.find(x->valueId); it != accesses.end())
                for (const auto& [source, effect] : it->second)
                    vars.loans.access(source, effect);
            if (maySuspend(x))
                vars.loans.suspend(x->loc);
        });
    }

    Regions branches(const Clauses& alternatives, const Regions& source, Variables& vars) {
        Regions result;
        auto joined = vars;
        // Join only paths that actually return. The input state can contain
        // a tentative loan which every returning clause has ruled out.
        joined.loans = {};
        for (auto& clause : alternatives) {
            auto local = vars;
            for (auto& p : clause.patterns) {
                auto inputs = source;
                auto tag = tagOf(p->type);
                if (p->op == Op::Tuple && !p->args.empty() && p->args[0]->op == Op::Atom)
                    tag = {p->args[0]->text};
                if (!tag.empty())
                    std::erase_if(inputs, [&](const Region& r) {
                        if (r.output.empty() || r.output[0].tags.empty() || r.output[0].tags == tag)
                            return false;
                        local.loans.exclude(r.loan);
                        return true;
                    });
                bind(p, inputs, local);
            }
            for (auto& guard : clause.guards)
                for (auto& test : guard)
                    checkBindings(test, local);
            auto output = sequence(clause.body, local);
            if (clause.body.back()->type && clause.body.back()->type->kind == K::Bottom)
                continue;
            closeScope(clause.body, local, clause.patterns);
            use(output, local, clause.body.back()->loc);
            // A conditional result selected from an existing variable
            // need not agree with that variable on other paths. Its tag
            // cannot rule out the original loan outside this branch.
            auto independent = [&](Regions& values) {
                for (auto& r : values)
                    if (vars.loans.active.contains(r.loan.id))
                        r.loan.conditional = false;
            };
            independent(output);
            merge(result, output);
            joined.loans.join(local.loans);
            for (auto& [name, values] : local.bindings) {
                if (!vars.bindings.contains(name))
                    independent(values);
                merge(joined.bindings[name], values);
            }
        }
        vars = std::move(joined);
        return result;
    }

    Regions protectedBody(const Node& expr, Variables& vars) {
        const auto& xs = expr->args;
        const auto& handlers = xs[1]->clauses;
        auto normal = vars;
        auto result = eval(xs[0], normal);
        closeScope(xs[0]->args, normal);
        use(result, normal, xs[0]->loc);
        if (!expr->clauses.empty())
            result = branches(expr->clauses, result, normal);

        // A handler can see writes and moves that precede an exception.
        // It cannot see a loan whose creation failed to deliver a view.
        auto exceptional = vars;
        rememberEffects(xs[0], exceptional);
        if (!handlers.empty()) {
            auto caught = exceptional;
            merge(result, branches(handlers, {}, caught));
            normal.loans.join(caught.loans);
        }

        if (xs.size() == 3) {
            // after runs on exceptional exits too. Check outer references on
            // those paths without mixing their effects into delivered values.
            rememberEffects(xs[1], exceptional);
            for (auto& c : expr->clauses)
                for (auto& x : c.body)
                    rememberEffects(x, exceptional);
            checkBindings(xs[2], exceptional);
            auto after = vars;
            after.loans = std::move(normal.loans);
            eval(xs[2], after);
            closeScope(xs[2]->args, after);
            normal.loans = std::move(after.loans);
        }
        for (auto& r : result)
            if (vars.loans.active.contains(r.loan.id))
                r.loan.conditional = false;
        vars.loans = std::move(normal.loans);
        return result;
    }

    Regions evalNode(const Node& expr, Variables& vars) {
        auto& xs = expr->args;
        switch (expr->op) {
        case Op::Var:
            if (auto it = vars.bindings.find(expr->text); it != vars.bindings.end())
                return it->second;
            if (containsSlice(expr->type))
                fail(expr->loc, "E_SLICE_ORIGIN: unresolved view binding " + expr->text);
            return containers(expr->type);
        case Op::Block:
            return sequence(xs, vars);
        case Op::Match: {
            auto values = eval(xs[1], vars);
            for (auto& r : values) {
                std::set<std::string> fresh;
                if (r.view && !accepts(xs[0], r.output, 0, vars, fresh))
                    fail(expr->loc, "E_SLICE_ESCAPE: match failure may expose a view, use case");
            }
            bind(xs[0], values, vars);
            return values;
        }
        case Op::Tuple: {
            Regions result;
            for (unsigned i = 0; i < xs.size(); ++i)
                for (auto r : eval(xs[i], vars)) {
                    r.output.insert(r.output.begin(), {i, unsigned(xs.size()), tagOf(expr->type)});
                    r.loan.conditional = false;
                    result.push_back(std::move(r));
                }
            return result;
        }
        case Op::Case:
        case Op::If: {
            auto source = xs.empty() ? Regions{} : eval(xs[0], vars);
            return branches(expr->clauses, source, vars);
        }
        case Op::Try:
            return protectedBody(expr, vars);
        case Op::Catch: {
            auto inner = vars;
            auto value = eval(xs[0], inner);
            if (borrowed(value))
                fail(expr->loc, "E_SLICE_ESCAPE: catch may hide a borrowed result");
            rememberEffects(xs[0], vars);
            vars.loans.join(inner.loans);
            return {};
        }
        case Op::Lambda:
        case Op::Ref:
        case Op::Receive:
        case Op::Comprehension:
            if (expr->op == Op::Receive)
                vars.loans.suspend(expr->loc);
            walk(expr, [&](const Node& x) {
                if (containsSlice(x->type))
                    fail(x->loc, "E_SLICE_ESCAPE: cannot establish the lifetime of the view here");
                if (x->op == Op::Call || x->op == Op::Apply)
                    loans.call(x, vars.loans);
            });
            return containers(expr->type);
        default:
            break;
        }
        Args args;
        for (auto& x : xs)
            args.push_back(eval(x, vars));
        if (expr->op == Op::Call || expr->op == Op::Apply) {
            loans.call(expr, vars.loans);
            if (maySuspend(expr))
                vars.loans.suspend(expr->loc);
            for (auto& values : args)
                use(values, vars, expr->loc);
        }
        if (expr->op == Op::Call)
            return call(expr, args, vars);
        if (std::ranges::any_of(args, borrowed) || containsSlice(expr->type))
            fail(expr->loc, "E_SLICE_ESCAPE: cannot send, capture or store this borrowed view");
        return containers(expr->type);
    }

public:
    ViewAnalysis(const Returns& previous, const Function& f, const std::set<const Function*>& waits)
        : summaries(previous), suspending(waits), loans(f) {}

    Regions run(Function& f) {
        auto c = std::make_shared<FunctionContract>(*f.contract);
        for (auto& input : c->inputs)
            if (containsSlice(input.type))
                input.permission = writableSlice(input.type) ? Permission::Write : Permission::Read;
        if (containsSlice(c->output.type))
            c->output.permission = Permission::Read;
        Regions result;
        for (auto& clause : f.clauses) {
            Variables vars;
            for (unsigned i = 0; i < clause.patterns.size(); ++i) {
                auto values = containers(f.sig->inputs[i], i + 1);
                if (writableSlice(f.sig->inputs[i]))
                    for (auto& r : values)
                        r.loan = loans.parameter(i + 1, clause.patterns[i]->loc, vars.loans);
                bind(clause.patterns[i], values, vars);
            }
            auto delivered = sequence(clause.body, vars);
            auto& last = clause.body.back();
            explicitViews(last, delivered, f.sig->output);
            for (auto& r : delivered) {
                if (!r.view)
                    continue;
                if (r.loan.exclusive)
                    fail(last->loc, "E_SLICE_ESCAPE: cannot return an exclusive byte view");
                if (!r.argument)
                    fail(last->loc, "E_SLICE_ESCAPE: result borrows local storage from " +
                                        r.backing.str() + " with no input lifetime");
                auto& sourceMode = c->inputs.at(r.argument - 1).permission;
                if (sourceMode == Permission::Value)
                    sourceMode = Permission::Read;
                auto end = plus(r.begin, r.count);
                std::string source = "argument " + std::to_string(r.argument);
                for (auto& step : r.input)
                    source += "." + std::to_string(step.field + 1);
                c->resultSources.insert(source + " [" + (r.begin ? r.begin->get_str() : "?") + "," +
                                        (end ? end->get_str() : "?") + ")");
            }
            merge(result, delivered);
        }
        f.contract = std::move(c);
        return result;
    }
};
} // namespace

void checkSlices(const Program& program) {
    for (const auto& [_, module] : program.modules) {
        for (const auto& [key, f] : module.functions) {
            if (!f.sig)
                continue;
            for (const auto& t : f.sig->inputs)
                validateType(t, program.wordBits, f.sig->loc, true);
            validateType(f.sig->output, program.wordBits, f.sig->loc);
            if (f.external &&
                (needsArrays(f.sig->output) || std::ranges::any_of(f.sig->inputs, needsArrays)))
                fail(
                    f.sig->loc,
                    "E_UNTRUSTED_INTERFACE: external signatures cannot establish array invariants");
        }
    }
    // Propagate actual waits through direct calls, including recursive groups.
    std::set<const Function*> suspending;
    std::map<const Function*, std::set<const Function*>> callers;
    std::vector<const Function*> pending;
    for (auto* f : program.order)
        walk(f->clauses, [&](const Node& x) {
            if (x->op == Op::Call && x->target)
                callers[x->target].insert(f);
            if (x->op == Op::Receive || x->op == Op::Apply ||
                (x->op == Op::Call && !x->target && x->module == "erlang" && x->text == "yield"))
                if (suspending.insert(f).second)
                    pending.push_back(f);
        });
    while (!pending.empty()) {
        auto* f = pending.back();
        pending.pop_back();
        for (auto* caller : callers[f])
            if (suspending.insert(caller).second)
                pending.push_back(caller);
    }
    Returns summaries;
    for (auto* f : program.order) {
        bool active =
            needsArrays(f->sig->output) || std::ranges::any_of(f->sig->inputs, needsArrays);
        if (!active)
            walk(f->clauses, [&](const Node& x) { active |= needsArrays(x->type); });
        if (active)
            summaries.emplace(f, ViewAnalysis(summaries, *f, suspending).run(*f));
    }
}
} // namespace ebi
