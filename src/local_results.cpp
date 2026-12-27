#include "ebi/contracts.hpp"
#include "ebi/generic_resources.hpp"

#include <algorithm>

namespace ebi {
namespace {
// Each path identifies one local object. A local tuple's scalar fields are
// independent of its outer allocation. Fields with their own local modes
// retain distinct sources when the tuple is destructured.
using FieldPath = LocalResults::Path;
using Value = LocalResults::Fields;
using Summaries = std::map<const Function*, Value>;

std::string key(const Ty& t) {
    return "[" + show(t) + "]";
}

void collect(const Ty& type, std::set<FieldPath>& paths, FieldPath path = {},
             bool buffers = false) {
    if (!type || type->kind == K::Fun || type->kind == K::Pi)
        return;
    if (modeType(type) && type->name == "local") {
        paths.insert(path);
        buffers = true;
    }
    // A local aggregate may also borrow one or more of its buffer fields.
    // Track those leaves even when the argument itself is an ordinary owner.
    if (buffers && type->kind == K::Name && type->name == "buffer" && resourceType(type))
        paths.insert(path);
    for (size_t i = 0; i < type->args.size(); ++i) {
        auto& child = type->args[i];
        auto field = path;
        if (type->kind == K::Product)
            field.push_back("." + std::to_string(i + 1));
        if (type->kind == K::Map) {
            field.push_back(key(child->args[0]));
            collect(child->args[1], paths, std::move(field), buffers);
            continue;
        }
        if (type->kind == K::List || (type->kind == K::Cons && i == 0))
            field.push_back("[]");
        collect(child, paths, std::move(field), buffers);
    }
}

std::set<FieldPath> localFields(const Ty& type, bool buffers = false) {
    std::set<FieldPath> paths;
    collect(type, paths, {}, buffers);
    return paths;
}

void merge(Value& result, const Value& part, const std::string& field = {}) {
    for (auto& [path, sources] : part) {
        auto dest = path;
        if (!field.empty())
            dest.insert(dest.begin(), field);
        result[dest].insert(sources.begin(), sources.end());
    }
}

Value project(const Value& value, const std::string& field) {
    Value result;
    for (auto& [path, sources] : value)
        if (!path.empty() && path.front() == field)
            result.emplace(FieldPath(path.begin() + 1, path.end()), sources);
    return result;
}

std::string member(const Node& e, size_t i) {
    if (e->op == Op::Cons)
        return i == 0 ? "[]" : "";
    return "." + std::to_string(i + 1);
}

struct Flow {
    const Function& function;
    const Summaries& summaries;
    std::map<unsigned, Value> bindings;
    std::map<unsigned, Ty> domains;

    void bind(const Node& p, const Value& value) {
        if (p->op == Op::Var && p->binding) {
            merge(bindings[p->binding], value);
            domains.try_emplace(p->binding, p->type);
        } else if (p->op == Op::Match) {
            for (auto& alias : p->args)
                bind(alias, value);
        } else if (p->op == Op::Tuple || p->op == Op::Cons) {
            for (size_t i = 0; i < p->args.size(); ++i) {
                auto field = member(p, i);
                bind(p->args[i], field.empty() ? value : project(value, field));
            }
        } else if (p->op == Op::Map) {
            for (auto& field : p->args)
                bind(field->args[1], project(value, key(field->args[0]->type)));
        }
    }

    Value sequence(const Nodes& body) {
        Value value;
        for (auto& e : body)
            value = eval(e);
        return value;
    }

    // A return sourced from a formal field is substituted at each call.
    // Slots are forwarded only along paths that actually construct a local.
    Value call(const Node& e, const std::vector<Value>& args) {
        Value result;
        if (!containsLocalValue(e->type) && !resourceType(e->type))
            return result;
        const Function* target = e->target;
        size_t offset = 0;
        if (e->op == Op::Apply) {
            offset = 1;
            if (auto ref = genericReference(function, e->args[0]))
                target = ref->target;
        }
        if (target) {
            auto found = summaries.find(target);
            if (found == summaries.end())
                return result;
            for (auto& [path, sources] : found->second) {
                for (auto& source : sources) {
                    if (!source.input) {
                        result[path].insert(source);
                        continue;
                    }
                    auto i = source.input - 1 + offset;
                    if (i >= args.size())
                        continue;
                    auto it = args[i].find(source.field);
                    if (it != args[i].end()) {
                        result[path].insert(it->second.begin(), it->second.end());
                    } else if (!localFields(e->args[i]->type).contains(source.field)) {
                        result[path].insert({0, {}, "independent"});
                    }
                }
            }
        } else if (e->op == Op::Apply || e->abstractCall) {
            for (auto& path : localFields(e->type))
                result[path].insert({0, {}, "checked callback result", true});
        } else if (e->text == "element" && args.size() == 2) {
            result = project(args[1], "." + show(e->args[0]->type));
        } else if (e->text == "map_get" && args.size() == 2) {
            result = project(args[1], key(e->args[0]->type));
        } else if (e->text == "hd" && args.size() == 1) {
            result = project(args[0], "[]");
        } else {
            for (auto& arg : args)
                merge(result, arg);
        }
        return result;
    }

    Value eval(const Node& e) {
        Value result;
        const auto& xs = e->args;
        if (e->op == Op::Var)
            return bindings[e->binding];
        if (e->op == Op::Lambda || e->op == Op::Ref || e->erased)
            return result;
        if (e->op == Op::Match) {
            result = eval(xs[1]);
            bind(xs[0], result);
        } else if (e->op == Op::Block) {
            result = sequence(xs);
        } else if (e->op == Op::Tuple || e->op == Op::Cons) {
            for (size_t i = 0; i < xs.size(); ++i)
                merge(result, eval(xs[i]), member(e, i));
        } else if (e->op == Op::Comprehension) {
            for (size_t i = 1; i < xs.size(); ++i) {
                auto& q = xs[i];
                if (q->op == Op::Generate)
                    bind(q->args[0], project(eval(q->args[1]), "[]"));
                else
                    eval(q);
            }
            merge(result, eval(xs[0]), "[]");
        } else if (e->op == Op::BinaryOp && (e->text == "++" || e->text == "--")) {
            result = eval(xs[0]);
            auto right = eval(xs[1]);
            if (e->text == "++")
                merge(result, right);
        } else if (e->op == Op::Map) {
            for (auto& field : xs) {
                if (field->op == Op::Field) {
                    eval(field->args[0]);
                    auto name = key(field->args[0]->type);
                    std::erase_if(result, [&](const auto& item) {
                        return !item.first.empty() && item.first.front() == name;
                    });
                    merge(result, eval(field->args[1]), name);
                } else
                    result = eval(field);
            }
        } else if (e->op == Op::Case || e->op == Op::If || e->op == Op::Try ||
                   e->op == Op::Receive) {
            auto alternative = [&](Value value, const Ty& type) {
                if (!type || type->kind == K::Bottom)
                    return;
                auto actual = localFields(type);
                for (auto& path : localFields(e->type))
                    if (!actual.contains(path))
                        value[path].insert({0, {}, "independent"});
                merge(result, value);
            };
            Value input;
            if (e->op == Op::Case || e->op == Op::Try)
                input = eval(xs[0]);
            if (e->op == Op::Try) {
                if (e->clauses.empty())
                    alternative(input, xs[0]->type);
                for (auto& c : xs[1]->clauses)
                    alternative(sequence(c.body), c.body.back()->type);
            }
            if (e->op == Op::Receive && xs.size() == 2)
                alternative(eval(xs[1]), xs[1]->type);
            for (auto& c : e->clauses) {
                for (auto& p : c.patterns)
                    bind(p, input);
                alternative(sequence(c.body), c.body.back()->type);
            }
            for (auto& join : e->merges) {
                auto& joined = bindings[join.binding];
                Types types;
                for (auto& [_, id] : join.inputs) {
                    merge(joined, bindings[id]);
                    if (auto domain = domains.find(id); domain != domains.end())
                        types.push_back(domain->second);
                }
                domains[join.binding] = unionOf(types);
                for (auto& type : types) {
                    auto fields = localFields(type);
                    for (auto& [path, sources] : joined)
                        if (!fields.contains(path))
                            sources.insert({0, {}, "independent"});
                }
            }
        } else {
            std::vector<Value> args;
            for (auto& child : xs)
                args.push_back(eval(child));
            if (e->op == Op::Call || e->op == Op::Apply)
                result = call(e, args);
        }
        if (e->stack)
            result[{}].insert({0, {}, "caller slot " + show(base(e->type))});
        return result;
    }

    Value run() {
        Value result;
        auto fields = localFields(function.sig->output);
        for (auto& c : function.clauses) {
            for (size_t i = 0; i < c.patterns.size(); ++i) {
                Value input;
                for (auto& path : localFields(function.sig->inputs[i], true))
                    input[path].insert({i + 1, path, {}});
                bind(c.patterns[i], input);
            }
            auto value = sequence(c.body);
            auto& type = c.body.back()->type;
            if (type->kind == K::Bottom)
                continue;
            auto actual = localFields(type);
            for (auto& path : fields) {
                if (auto it = value.find(path); it != value.end())
                    result[path].insert(it->second.begin(), it->second.end());
                else if (!actual.contains(path))
                    result[path].insert({0, {}, "independent"});
            }
        }
        return result;
    }
};
} // namespace

LocalResults localResultSources(const Program& program) {
    LocalResults result;
    auto& summaries = result.fields;
    for (auto f : program.order)
        if (containsLocalValue(f->sig->output))
            summaries.emplace(f, Value{});
    // A recursive group may return an input through a different member.
    // The finite domain consists of declared input paths and allocation sites.
    bool changed;
    do {
        changed = false;
        for (auto& [f, value] : summaries) {
            auto next = Flow{*f, summaries}.run();
            merge(next, value);
            if (next != value) {
                value = std::move(next);
                changed = true;
            }
        }
    } while (changed);

    for (auto& [f, value] : summaries) {
        for (auto& [path, sources] : value) {
            std::string prefix = path.empty() ? "" : "field" + join(path, "") + " via ";
            for (auto& source : sources) {
                auto label = source.input ? "argument " + std::to_string(source.input) +
                                                join(source.field, "")
                                          : source.storage;
                result.labels[f].insert(prefix + label);
            }
        }
    }
    return result;
}
} // namespace ebi
