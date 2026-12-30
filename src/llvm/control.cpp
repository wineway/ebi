#include "../permissions.hpp"
#include "ebi/arrays.hpp"
#include "ebi/contracts.hpp"
#include "ebi/generic_resources.hpp"
#include "ebi/heap.hpp"
#include "ebi/layout.hpp"
#include "emitter.hpp"
#include "record_reuse_ir.hpp"
#include "runtime_visit.hpp"

#include <llvm/IR/CFG.h>
#include <llvm/Support/SaveAndRestore.h>

namespace ebi::aot {
namespace {
bool exclusiveBytes(const Ty& input) {
    return writableSlice(input) ||
           (modeType(input) && input->name == "borrow_mut" && resourceBuffer(input->args.front()));
}

// Once the head tag (and any literal reason) has been tested, every
// remaining input must be a fresh binding. A specialized bind can have
// a callback argument after its status, unlike an ordinary case.
bool freshStatusBindings(const RuntimeClause& row, const Env& outer) {
    std::set<unsigned> seen;
    const auto& payload = row.patterns.front()->args[1];
    for (size_t i = 0; i < row.patterns.size(); ++i) {
        const auto& p = i ? row.patterns[i] : payload;
        if (!i && p->op == Op::Atom)
            continue;
        if (p->op != Op::Var || (p->text != "_" && (outer.names.contains(p->binding) ||
                                                    !seen.insert(p->binding).second)))
            return false;
    }
    return true;
}

// Two disjoint, exhaustive status rows can use one test. This proves
// nothing about the work performed on either arm of a custom bind.
std::optional<size_t> exhaustiveStatus(const RuntimeClauses& rows, const Env& outer) {
    if (rows.size() != 2)
        return {};
    std::optional<size_t> ok, error;
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        if (!row.guards.empty() || row.patterns.empty())
            return {};
        const auto& pat = row.patterns.front();
        if (pat->op != Op::Tuple || pat->args.size() != 2 || pat->args[0]->op != Op::Atom ||
            pat->args[1]->op != Op::Var || !freshStatusBindings(row, outer))
            return {};
        if (pat->args[0]->text == "ok")
            ok = i;
        else if (pat->args[0]->text == "error")
            error = i;
    }
    return error ? ok : std::nullopt;
}

// Only drop an entire failure row on statically known success if it
// simply forwards the error, preserving the audited resource trace.
bool forwardsError(const RuntimeClause& row) {
    if (row.body.size() != 1)
        return false;
    const auto& body = row.body.front();
    const auto& reason = row.patterns.front()->args[1];
    return body->op == Op::Tuple && !body->stack && !body->gc && body->args.size() == 2 &&
           body->args[0]->op == Op::Atom && body->args[0]->text == "error" &&
           body->args[1]->op == Op::Var && reason->binding &&
           reason->binding == body->args[1]->binding;
}

// Both exhaustive arms start with the same discarded direct call. Its
// literal arguments use no pattern bindings, and the result has no owner.
// Share its execution after evaluating the scrutinee and callback producer.
bool commonStatusCall(const RuntimeClauses& rows) {
    if (rows[0].body.size() < 2 || rows[1].body.size() < 2)
        return false;
    const auto& x = rows[0].body.front();
    const auto& y = rows[1].body.front();
    if (x->op != Op::Call || y->op != Op::Call || !x->target || !y->target || x->target->external ||
        y->target->external || x->target->module != y->target->module ||
        x->target->key != y->target->key || x->args.size() != y->args.size() || x->stack ||
        y->stack || x->gc || y->gc || x->type->kind != K::Literal || !equal(x->type, y->type))
        return false;
    for (size_t i = 0; i < x->args.size(); ++i) {
        const auto& a = x->args[i];
        const auto& b = y->args[i];
        if ((a->op != Op::Atom && a->op != Op::Int) || a->op != b->op || a->text != b->text ||
            a->stack || b->stack || a->gc || b->gc || !equal(a->type, b->type))
            return false;
    }
    return true;
}

// A finite selection can return a different literal status on each
// predecessor. Map each proven status to its first matching row. Decline
// guards, repeated bindings and any omitted row with a nontrivial body.
std::map<unsigned, size_t> knownStatuses(const RuntimeClauses& rows, const Env& outer,
                                         llvm::PHINode& tag,
                                         const std::map<std::string, unsigned>& atoms) {
    std::set<unsigned> remaining;
    for (auto& value : tag.incoming_values()) {
        auto* key = llvm::dyn_cast<llvm::ConstantInt>(value.get());
        if (!key || !remaining.insert(key->getZExtValue()).second)
            return {};
    }
    std::map<unsigned, size_t> matched;
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        if (!row.guards.empty() || row.patterns.empty())
            return {};
        const auto& pat = row.patterns.front();
        if (pat->op != Op::Tuple || pat->args.size() != 2 || pat->args[0]->op != Op::Atom ||
            !freshStatusBindings(row, outer))
            return {};
        const auto& payload = pat->args[1];
        auto& name = pat->args[0]->text;
        bool fresh = payload->op == Op::Var;
        std::optional<unsigned> key;
        if (name == "ok" && fresh)
            key = Success;
        else if (name == "error" && payload->op == Op::Atom && atoms.contains(payload->text))
            key = atoms.at(payload->text);
        else if (name == "error" && fresh) {
            for (auto status : remaining)
                if (status != Success) {
                    if (key)
                        return {};
                    key = status;
                }
        } else
            return {};
        if (key && remaining.erase(*key))
            matched.emplace(*key, i);
        else if (row.body.size() != 1 ||
                 (row.body[0]->op != Op::Atom && row.body[0]->op != Op::Int))
            return {};
    }
    if (!remaining.empty())
        return {};
    return matched;
}
} // namespace

void Emitter::pattern(const RuntimeNode& pat, const Value& value, Env& env, Block* failure,
                      bool direct) {
    auto check = [&](V* matched) {
        // The only alternative is the implicit clause error. Do not
        // prune a later checked row that can contain audited operations.
        if (matchingOnlyClause && matched == b.getTrue())
            return;
        if (failure)
            branch(matched, failure, direct && pat->op == Op::Atom ? &value : nullptr);
        else
            require(matched, NoMatch);
    };
    // A materialized variant has one column per source alternative, in
    // declaration order, even when a prior pattern narrowed its domain.
    auto armType = [&](size_t index) {
        const auto& type = value.type;
        if (!type || value.fields.size() != (type->kind == K::Union ? type->args.size() : 1))
            reject(pat->loc, "inconsistent variant columns");
        return variantArm(type, index);
    };
    if (pat->op == Op::Var) {
        if (pat->text == "_")
            return;
        if (value.kind == Value::Variant && !env.names.contains(pat->binding)) {
            // A catch-all may have been narrowed to a single failure arm.
            // Carry just that arm across a change of success payload type.
            if (auto narrowed = taggedAlternative(pat->type)) {
                for (size_t i = 0; i < value.fields.size(); ++i) {
                    auto source = armType(i);
                    auto arm = taggedAlternative(source);
                    if (!arm || arm->tag != narrowed->tag || arm->tuple != narrowed->tuple ||
                        arm->fields.size() != narrowed->fields.size() ||
                        !subtype(pat->type, source))
                        continue;
                    check(b.CreateICmpEQ(value.data, b.getInt32(i)));
                    auto field = value.fields.at(i);
                    field.logical = pat->type;
                    env.names.emplace(pat->binding, std::move(field));
                    return;
                }
            }
        }
        // A matched error tuple carries no success payload. In particular,
        // forwarding an allocation error as a binary error needs no buffer.
        bool error = (value.kind == Value::Result || value.kind == Value::Command) && pat->type &&
                     pat->type->kind == K::Product && pat->type->args.size() == 2 &&
                     pat->type->args[0]->kind == K::Literal && pat->type->args[0]->name == "error";
        auto [it, fresh] =
            env.names.emplace(pat->binding, error ? Value{Value::Result, value.data} : value);
        if (fresh && !error && !owners.empty())
            checkBinding(pat, value, it->second);
        if (fresh && pat->type && !(specialized() && contains(pat->type, K::Var)))
            it->second.logical = pat->type;
        if (!fresh)
            check(compare("=:=", it->second, value, pat->loc));
        return;
    }
    if (pat->op == Op::Match) {
        for (const auto& p : pat->args)
            pattern(p, value, env, failure);
        return;
    }
    if (variantLayouts && value.kind == Value::Result && pat->op == Op::Tuple &&
        !pat->args.empty() && pat->args.front()->op != Op::Atom) {
        if (value.logical && statusUnion(value.logical))
            return pattern(pat, asVariant(value, value.logical, pat->loc), env, failure);
        return pattern(pat, logicalTuple(value, pat->loc), env, failure);
    }
    if (value.kind == Value::Variant && (pat->op == Op::Tuple || pat->op == Op::Atom)) {
        const bool tuple = pat->op == Op::Tuple;
        bool literal = !tuple || (!pat->args.empty() && pat->args.front()->op == Op::Atom);
        const auto& tag = tuple && literal ? pat->args.front()->text : pat->text;
        Ty domain = pat->type;
        if (domain && domain->kind == K::Adt)
            domain = ty(K::Union, {}, layoutAlternatives(domain, pat->loc, LayoutView::Runtime));
        std::vector<unsigned> selected;
        for (unsigned i = 0; i < value.fields.size(); ++i) {
            auto source = armType(i);
            auto alt = taggedAlternative(source);
            if (!alt || alt->tuple != tuple || (literal && tag != alt->tag) ||
                (tuple && pat->args.size() != alt->fields.size() + 1))
                continue;
            // A template variable in an expanded bind is not a disjoint
            // type. The checked call has already supplied the actual input.
            // Still require a unique tag and arity and test every field.
            if (domain && !(specialized() && contains(domain, K::Var)) &&
                meet(domain, source)->kind == K::Bottom)
                continue;
            selected.push_back(i);
        }
        if (selected.empty())
            reject(pat->loc, "no matching variant head");
        V* matched = nullptr;
        for (auto i : selected) {
            auto* test = b.CreateICmpEQ(value.data, b.getInt32(i));
            matched = matched ? b.CreateOr(matched, test) : test;
        }
        check(matched);
        if (tuple) {
            for (size_t i = literal; i < pat->args.size(); ++i) {
                const auto& arg = pat->args[i];
                if (arg->op == Op::Var && arg->text == "_")
                    continue;
                if (selected.size() == 1)
                    pattern(arg, value.fields.at(selected.front()).fields.at(i), env, failure);
                else
                    pattern(arg, tupleField(value, i, selected, pat->loc), env, failure);
            }
        }
        return;
    }
    if (pat->op == Op::Atom && value.kind == Value::Command && pat->text == "ok") {
        check(b.CreateIsNull(value.data));
        return;
    }
    if (pat->op == Op::Tuple && (value.kind == Value::Result || value.kind == Value::Command)) {
        if (pat->args.size() != 2 || pat->args[0]->op != Op::Atom)
            reject(pat->loc, "requires an explicit Result tag pattern");
        auto& tag = pat->args[0]->text;
        if (tag == "ok" && !value.fields.empty()) {
            check(b.CreateIsNull(value.data));
            pattern(pat->args[1], value.fields.front(), env, failure);
        } else if (tag == "error") {
            check(b.CreateIsNotNull(value.data));
            pattern(pat->args[1], {Value::Atom, value.data}, env, failure);
        } else
            reject(pat->loc, "cannot match this Result pattern");
        return;
    }
    if (pat->op == Op::Tuple && value.kind == Value::Aggregate) {
        if (pat->args.size() != value.fields.size())
            reject(pat->loc, "tuple arity mismatch");
        for (size_t i = 0; i < value.fields.size(); ++i)
            pattern(pat->args[i], value.fields[i], env, failure);
        return;
    }
    if (pat->op == Op::Atom && pat->text == "true" && value.kind == Value::Bool) {
        check(value.data);
        return;
    }
    if (pat->op == Op::Atom || pat->op == Op::Int || pat->op == Op::Float) {
        auto literal = expression(pat, env);
        check(compare("=:=", literal.value(), value, pat->loc));
        return;
    }
    reject(pat->loc, "unsupported pattern");
}

void Emitter::guards(const RuntimeClause& clause, Env& env, Block* failure) {
    if (clause.guards.empty())
        return;
    llvm::SaveAndRestore guard(inGuard, true);
    auto* matched = block("guard.match");
    for (const auto& conjunction : clause.guards) {
        auto* next = &conjunction == &clause.guards.back() ? failure : block("guard.next");
        for (const auto& test : conjunction) {
            auto result = expression(test, env);
            if (!result)
                break;
            if (result->kind != Value::Bool)
                reject(test->loc, "expected a boolean guard");
            branch(result->data, next, &*result);
        }
        if (!b.GetInsertBlock()->getTerminator())
            b.CreateBr(matched);
        if (next != failure)
            b.SetInsertPoint(next);
    }
    b.SetInsertPoint(matched);
}

// All inputs have already been evaluated. Share a switch only across
// consecutive literal heads, including the first field of an unpacked tuple.
// A wildcard or binding in that position is a barrier. Failure of a later
// column or a guard tries the next row for that key, then resumes at the
// first row outside the switch.
void Emitter::dispatchClauses(const RuntimeClauses& choices, const Values& inputs, const Env& outer,
                              Status miss, llvm::function_ref<void(size_t, Env&)> emit) {
    auto incoming = owners;
    const Value* column = inputs.empty() ? nullptr : &inputs.front();
    bool tuple = column && column->kind == Value::Aggregate && !column->fields.empty();
    if (tuple)
        column = &column->fields.front();

    Normal common;
    auto row = [&](size_t index, bool keyed, Block* failure, V* reason = nullptr) {
        const auto& clause = choices[index];
        if (clause.patterns.size() != inputs.size())
            reject(clause.loc, "inconsistent clause arity");
        auto local = outer;
        if (common)
            local.evaluated.emplace(clause.body.front().get(), *common);
        {
            llvm::SaveAndRestore matching(matchingOnlyClause, specialized() && choices.size() == 1);
            if (keyed && !tuple && column->kind == Value::Result) {
                const auto& pat = clause.patterns.front();
                if (pat->args[0]->text == "ok")
                    pattern(pat->args[1], column->fields.front(), local, failure);
                else if (pat->args[1]->op != Op::Atom)
                    pattern(pat->args[1], {Value::Atom, reason ? reason : column->data}, local,
                            failure);
            }
            if (keyed && tuple) {
                const auto& fields = inputs.front().fields;
                for (size_t i = 1; i < fields.size(); ++i)
                    pattern(clause.patterns.front()->args[i], fields[i], local, failure);
            }
            for (size_t i = keyed ? 1 : 0; i < inputs.size(); ++i)
                pattern(clause.patterns[i], inputs[i], local, failure, true);
        }
        guards(clause, local, failure);
        emit(index, local);
        owners = incoming;
    };

    if (column && !tuple && column->kind == Value::Bool && inputs.size() == 1 &&
        choices.size() == 2) {
        auto literal = [&](size_t index, std::string_view name) {
            const auto& clause = choices[index];
            return clause.patterns.size() == 1 && clause.guards.empty() &&
                   clause.patterns.front()->op == Op::Atom && clause.patterns.front()->text == name;
        };
        size_t yes = literal(0, "true") ? 0 : 1;
        if (literal(yes, "true") && literal(1 - yes, "false")) {
            auto* no = block("bool.false");
            branch(column->data, no, column);
            row(yes, true, nullptr);
            b.SetInsertPoint(no);
            row(1 - yes, true, nullptr);
            return;
        }
    }

    if (normalizeMonads && !tuple && column && column->kind == Value::Result &&
        !column->fields.empty()) {
        auto ok = exhaustiveStatus(choices, outer);
        if (ok && owners.empty() && afterScopes.empty() && !inGuard && outer.evaluated.empty() &&
            commonStatusCall(choices)) {
            const auto& call = choices.front().body.front();
            if (!mayWait(call) && definitions.contains({call->target->module, call->target->key})) {
                auto env = outer;
                common = expression(call, env, false);
                if (!common)
                    return;
            }
        }
        auto* status = llvm::dyn_cast<llvm::PHINode>(column->data);
        if (status && owners.empty() && afterScopes.empty() &&
            status->getNumIncomingValues() >= 2) {
            auto keys = knownStatuses(choices, outer, *status, atoms);
            if (!keys.empty()) {
                auto* first = block("status.arm");
                auto* dispatch = b.CreateSwitch(status, first, keys.size() - 1);
                localChoices.push_back(dispatch);
                for (auto [key, index] : keys) {
                    auto* arm = key == keys.begin()->first ? first : block("status.arm");
                    if (arm != first)
                        dispatch->addCase(b.getInt32(key), arm);
                    b.SetInsertPoint(arm);
                    // A unique incoming reason can be returned directly
                    // without keeping the dispatch PHI live on that arm.
                    row(index, true, nullptr, b.getInt32(key));
                }
                return;
            }
        }
        if (ok) {
            auto* success = b.CreateIsNull(column->data);
            if (success == b.getTrue() && forwardsError(choices[1 - *ok])) {
                row(*ok, true, nullptr);
                return;
            }
            // The caller still performs its usual per-arm releases and
            // joins. Only the second (complementary) tag test disappears.
            auto* other = block("status.error");
            branch(success, other);
            row(*ok, true, nullptr);
            b.SetInsertPoint(other);
            row(1 - *ok, true, nullptr);
            return;
        }
    }

    auto literalHead = [&](size_t i) -> const RuntimeExpr* {
        if (!column || choices[i].patterns.empty())
            return nullptr;
        const auto* pat = choices[i].patterns.front().get();
        if (tuple) {
            if (pat->op != Op::Tuple || pat->args.size() != inputs.front().fields.size())
                return nullptr;
            pat = pat->args.front().get();
        }
        if (pat->op == Op::Int && column->kind == Value::Int)
            return pat;
        if (pat->op != Op::Atom)
            return nullptr;
        auto kind = pat->text == "true" || pat->text == "false" ? Value::Bool : Value::Atom;
        return column->kind == kind ? pat : nullptr;
    };

    for (size_t i = 0; i < choices.size();) {
        auto* next = block("clause.next");
        std::vector<const RuntimeExpr*> heads;
        for (size_t j = i; j < choices.size(); ++j) {
            auto* pat = literalHead(j);
            if (!pat)
                break;
            heads.push_back(pat);
        }
        if (heads.size() < 2) {
            row(i++, false, next);
        } else {
            // Use the same common width as exact integer comparison. Only
            // mixed signedness needs an extra bit for an unsigned high bit.
            unsigned signedBits = 0, unsignedBits = 0;
            auto account = [&](const Value& value) {
                auto& bits = value.negative ? signedBits : unsignedBits;
                bits = std::max(bits, value.width());
            };
            account(*column);
            Values keys;
            for (const auto* pat : heads) {
                keys.push_back(pat->op == Op::Int ? constant(pat->text, pat->loc)
                                                  : atomValue(pat->text));
                account(keys.back());
            }
            auto width = std::max(signedBits, unsignedBits + (signedBits != 0));
            auto* test = b.CreateSwitch(extend(*column, width), next, keys.size());
            if (conditionalInputs && !tuple)
                decision(*test, *column);
            std::vector<Block*> entries(keys.size()), failures(keys.size(), next);
            std::map<llvm::ConstantInt*, size_t> last;
            for (size_t j = 0; j < keys.size(); ++j) {
                auto* key = llvm::cast<llvm::ConstantInt>(extend(keys[j], width));
                entries[j] = block("clause.key");
                auto [it, fresh] = last.emplace(key, j);
                if (fresh)
                    test->addCase(key, entries[j]);
                else {
                    failures[it->second] = entries[j];
                    it->second = j;
                }
            }
            for (size_t j = 0; j < entries.size(); ++j) {
                b.SetInsertPoint(entries[j]);
                row(i + j, true, failures[j]);
            }
            i += heads.size();
        }
        if (llvm::pred_empty(next)) {
            next->eraseFromParent();
            return;
        }
        // Keep each clause together. Otherwise the next test can
        // separate a fallthrough call from its propagation edge at O0.
        if (next->getNextNode())
            next->moveAfter(&next->getParent()->back());
        b.SetInsertPoint(next);
    }
    stop(b.getInt32(miss));
}

void Emitter::clauses(const RuntimeClauses& choices, const Values& inputs, const Env& outer,
                      Status miss) {
    dispatchClauses(choices, inputs, outer, miss, [&](size_t i, Env& local) {
        // Dispatch has already matched this literal selector. Use its
        // value, independently of the source order of the two rows.
        if (current->writer && &choices == &current->source.clauses)
            recordSelector = choices[i].patterns.at(current->writer->selector)->text == "true";
        sequence(choices[i].body, local);
    });
}

const Definition& Emitter::target(const RuntimeNode& node, bool resumable) const {
    if (!node->target || node->target->external)
        reject(node->loc, "cannot call an unverified external function");
    auto it = definitions.find({node->target->module, node->target->key});
    if (it == definitions.end())
        reject(node->loc, "missing direct target");
    if (!resumable && mayWait(node))
        reject(node->loc, "a call that may wait requires a complete statement or a result binding");
    return it->second;
}

std::optional<Emitter::PreparedCall>
Emitter::arguments(const RuntimeNode& node, const Definition& callee, Env& env, CallSite site) {
    PreparedCall prepared;
    auto& values = prepared.values;
    const bool isLoop = site == CallSite::Loop;
    struct Input {
        Value value;
        size_t index, operand;
    };
    std::vector<Input> consumed;
    std::vector<V*> complete;
    const bool legacy =
        activeContract() && activeContract()->initializedCalls.contains(node->valueId);
    bool borrowedStorage = false, borrowedHandle = false;
    for (size_t i = 0; i < node->args.size(); ++i) {
        const auto& x = node->args[i];
        auto type = scalarDomain(callee.source.inputs.at(i));
        bool list =
            x->op == Op::Cons || x->op == Op::Nil || (x->op == Op::BinaryOp && x->text == "++");
        auto operand =
            indexedVector(type) && list ? indexedLiteral(x, type, env) : expression(x, env);
        if (!operand)
            return {};
        auto& value = *operand;
        if (value.data && (value.kind == Value::Aggregate || value.kind == Value::View))
            borrowedStorage |=
                std::ranges::find(owners, value.data, &Owner::identity) != owners.end();
        if (writableSlice(callee.source.inputs[i])) {
            if (value.kind != Value::BufferView || !value.writableBytes || !value.offset ||
                !value.length || callee.boundary || !node->target ||
                node->target->checked != callee.source.checkedExport)
                reject(x->loc, "an exclusive slice argument requires a writable buffer view");
            if (type->args.size() == 2)
                require(compare("=:=", {Value::Int, value.length},
                                constant(type->args.front()->name, x->loc), x->loc),
                        Length);
            values.insert(values.end(), {value.data, value.offset, value.length});
        } else if (const auto& image = callee.imageInputs.at(i)) {
            // Self-loop arguments are materialized together from decoded
            // fields. Reusing a temporary across a rotation could overwrite
            // another live input. Other synchronous calls can borrow a whole
            // unchanged argument, subject to the final tail lifetime audit.
            bool reuse = !isLoop && value.physical && value.imageType &&
                         sameNativeType(value.imageType, image->type);
            values.push_back(reuse ? value.physical : prepareImage(*image, value, x->loc));
        } else if (const auto& layout = callee.variantInputs.at(i)) {
            values.push_back(packVariant(value, *layout, x->loc));
        } else if (numericUnion(type)) {
            auto encoded = encodeNumeric(value, type, x->loc);
            values.push_back(encoded.tag);
            values.push_back(encoded.bits);
        } else if (type->kind == K::Binary && value.kind == Value::Bytes) {
            values.push_back(value.data);
            values.push_back(value.length);
            borrowedStorage |=
                std::ranges::find(owners, value.data, &Owner::identity) != owners.end();
        } else if ((resourceBuffer(type) && value.kind == Value::Buffer) ||
                   (heapCell(type) && value.kind == Value::Cell && equal(type, value.type))) {
            values.push_back(value.data);
            if (legacy && value.kind == Value::Buffer)
                complete.push_back(value.data);
            if (takes(callee.source.inputs[i]))
                consumed.push_back({value, i, values.size() - 1});
            else if (node->tail && !specialized() &&
                     std::ranges::any_of(
                         owners, [&](const auto& held) { return held.names(value.data); })) {
                const auto access = resourceAccess(callee.source.inputs[i], {});
                if (!callee.source.contract || access.conditional ||
                    (access.permission != Permission::Read &&
                     access.permission != Permission::Write))
                    reject(x->loc, "missing checked borrow for a local owner");
                borrowedHandle = true;
            }
        } else if (view(type) && value.kind == Value::View) {
            if (value.localSequence && isLoop)
                reject(x->loc, "a numeric sequence temporary cannot outlive a tail transfer");
            if (!equal(value.type->args.back(), type->args.back()) &&
                !arraySubtype(value.type, type))
                reject(x->loc, "view format differs from the callee");
            values.push_back(value.data);
            values.push_back(value.length);
        } else if (type->kind == K::Product && value.kind == Value::Aggregate && value.data &&
                   value.type &&
                   (equal(value.type, type) ||
                    (subtype(value.type, type) &&
                     storage(value.type, x->loc) == storage(type, x->loc)))) {
            values.push_back(value.data);
        } else if (type->kind == K::Product && value.kind == Value::Aggregate) {
            auto* slot = temporary(storage(type, x->loc));
            auto stores = storeFields(prepareFields(value, type, x->loc), slot);
            if (recordTrace && record(type))
                recordTrace->noteArgument(current->source, *node, i, stores);
            values.push_back(slot);
        } else {
            values.push_back(pack(value, type, x->loc));
            if (conditionalInputs && x->unpredictable && value.kind == Value::Bool)
                markedOperands[x.get()] = values.back();
        }
    }
    // An older callee can assume its complete buffer arguments are readable.
    // Evaluate all arguments first. On failure unwind the caller's owners.
    for (auto* handle : complete)
        resourceStatus(runtimeCall("require_initialized", {runtimeContext, handle}), false, false);
    // Reservation can fail. No owned argument is committed until all entry
    // preparations, including the caller's output space, have succeeded.
    if (callee.callerSlot()) {
        if (!isLoop)
            prepared.resultSlot = stackDestination(node, callee.payload);
        else if (!current->callerSlot() || !current->slots->forwarded.contains(node.get()))
            reject(node->loc, "a recursive stack result must reuse the incoming slot");
    }
    for (const auto& [value, i, pos] : consumed) {
        const auto& arg = node->args[i];
        auto* loop = &callee == current && pos < loopArgs.size() ? loopArgs[pos] : nullptr;
        values[pos] = transfer(value, arg->loc, values[pos], callee.function->getName().str(),
                               pos + 2, arg->valueId, loop);
    }
    if (node->tail && !specialized() && !owners.empty()) {
        // A direct call that borrows a byte range returns to finish() or
        // stop() for cleanup. A jump back to this function's own loop has
        // no such continuation and cannot carry the caller's owners.
        if (!borrowedHandle && std::ranges::any_of(callee.source.inputs, exclusiveBytes)) {
            if (isLoop)
                reject(node->loc, "a recursive byte view cannot retain a local owner");
            return prepared;
        }
        if (std::ranges::find(owners, Value::Arena, &Owner::kind) != owners.end())
            reject(node->loc, "a tail call cannot bypass arena cleanup");
        if (borrowedStorage)
            reject(node->loc, "tail call retains a borrowed native owner");
        if (borrowedHandle) {
            // The checked callee cannot publish the loan as an owner. A
            // local result could still carry it back to the caller. Keep
            // finish()/stop() as the sole cleanup continuation and verify
            // the call edge once all callback targets have been emitted.
            if (site != CallSite::Terminal || current->callerSlot() || callee.callerSlot() ||
                containsLocalValue(callee.source.output) || containsSlice(callee.source.output) ||
                mayWait(node))
                reject(node->loc, "tail call retains a borrowed native owner");
            return prepared;
        }
        unwind();
        owners.clear();
    }
    return prepared;
}

std::pair<Value, V*> Emitter::readPayload(const Ty& payload, T* type, V* dest, V* status,
                                          const Loc& loc, const NativeImage* image) {
    // A user error is a normal return with no initialized output. Even a
    // speculative load followed by a select would read an unwritten slot.
    V* success = status ? b.CreateIsNull(status) : b.getTrue();
    auto* before = b.GetInsertBlock();
    auto* done = status ? block("result.join") : nullptr;
    if (done) {
        auto* valid = block("result.success");
        resultReads.push_back(
            {loc, dest, status, before, valid, done, !image && payload->kind == K::Product});
        b.CreateCondBr(success, valid, done);
        b.SetInsertPoint(valid);
    }
    auto decode = [&] {
        if (image) {
            // Keep the status audit's single guarded load. A prepared native
            // image includes initialized padding and every inactive byte.
            if (status) {
                auto* copy = imageSlot(*image, loc);
                b.CreateStore(b.CreateLoad(type, dest), copy);
                dest = copy;
            }
            return readImage(*image, dest, b.getTrue(), loc, ImageSource::Prepared);
        }
        V* scalar = payload->kind == K::Product ? dest : b.CreateLoad(type, dest);
        return unpack(payload, scalar, nullptr, loc);
    };
    auto result = decode();
    // Newly allocated children and transferred buffers are writable. A
    // borrowed function input gets its permission from its mode instead.
    if (result.kind == Value::Buffer)
        result.writableBytes = true;
    if (done) {
        auto* valid = b.GetInsertBlock();
        b.CreateBr(done);
        b.SetInsertPoint(done);
        mergeGuarded(result, before, valid);
    }
    return {std::move(result), success};
}

std::optional<Value> Emitter::directCall(const RuntimeNode& node, const Definition& callee,
                                         Env& env, bool terminal) {
    const auto& loc = node->loc;
    if (terminal && &callee == current) {
        loopBack(node, env);
        return {};
    }
    auto prepared =
        arguments(node, callee, env, terminal ? CallSite::Terminal : CallSite::Ordinary);
    if (!prepared)
        return {};
    auto& args = prepared->values;
    auto* dest = prepared->resultSlot;
    if (terminal && current->update && current->update->chain) {
        if (!dest && forwardRecord(node, callee, args))
            return {};
    } else if (terminal && forwardTail(node, callee, args, dest))
        return {};
    if (terminal || specialization.through(node) != ReturnPath::Value) {
        // A specialized body may still need to release its inputs on
        // return. Its final call participates in the same cycle checks
        // as a named call, including when resolved from a callback.
        tailEdges[current->function].push_back(
            {.callee = callee.function, .loc = loc, .retainsOwners = !owners.empty()});
    }
    if (terminal) {
        // Keep the original argument values. A returning adapter must
        // never repeat argument effects or reserve the result slot twice.
        reportOperation(node, false);
    }
    const auto* image = callee.imageOutput ? &*callee.imageOutput : nullptr;
    auto* slot = image ? imageSlot(*image, loc) : nullptr;
    if (slot)
        dest = slot;
    auto* type = callee.callerSlot()    ? nullptr
                 : slot                 ? slot->getAllocatedType()
                 : callee.variantOutput ? callee.variantOutput->storage
                                        : storage(callee.payload, loc);
    auto* targetFn = callee.function;
    if (recordPlan && !terminal && !dest)
        targetFn = localUpdate(node, callee, args, dest, type);
    if (!dest)
        dest = temporary(type);
    if (runtimeContext)
        args.insert(args.begin(), runtimeContext);
    args.insert(args.begin(), dest);
    auto* status = b.CreateCall(targetFn, args);
    if (conditionalInputs)
        noteMarkedCall(node, *status);
    if (targetFn != callee.function)
        status->setTailCallKind(llvm::CallInst::TCK_NoTail);
    if (recordTrace)
        recordTrace->noteCall(current->source, *node, *status);
    propagate(status, callee.tagged);
    if (callee.callerSlot())
        return stackValue(callee.payload, dest, loc);
    if (callee.command)
        return Value{Value::Command, status};
    if (callee.variantOutput)
        return unpackVariant(b.CreateLoad(type, dest), *callee.variantOutput, loc);

    auto [result, success] =
        readPayload(callee.payload, type, dest, callee.tagged ? status : nullptr, loc, image);
    acquire(result, success, dest, node.get());
    return callee.tagged ? Value::ok(status, result) : result;
}

Normal Emitter::call(const RuntimeNode& node, Env& env) {
    auto& name = node->text;
    const auto& loc = node->loc;
    if (node->yields())
        reject(loc, "erlang:yield/0 requires a complete statement or a result binding");
    if (node->target) {
        if (node->target->external)
            return hostCall(node);
        if (listLookups.contains({node->target->module, node->target->key}))
            return listLookup(node, env);
        if (inlineBodies.contains({node->target->module, node->target->key}))
            return callback(node, env);
        return directCall(node, target(node), env);
    }
    if (processes && spawnPrimitive(*node))
        return spawnProcess(node, env);
    if (processes && selfPrimitive(*node))
        return processId(node);
    if (node->module == "ebi_num" && name == "checked") {
        if (node->args.size() != 2 || node->args.front()->op != Op::Atom)
            reject(loc, "requires a literal conversion format");
        return expression(node->args.at(1), env).transform([&](const Value& value) {
            return cast(node, value);
        });
    }
    auto evaluated = operands(node->args, env);
    if (!evaluated)
        return {};
    auto& args = *evaluated;
    if (node->stack)
        return stackArray(node, args);
    if ((node->module == "ebi_array" && (name == "map" || name == "filter" ||
                                        name == "fill" || name == "from_tuple")) ||
        node->module == "ebi_vector")
        return numericSequence(node, args);
    if (node->module == "ebi_array" || node->module == "ebi_slice")
        return collection(node, args);
    if (node->module == "ebi_heap")
        return cell(node, args);
    if (node->module == "ebi_mem")
        return memory(node, args);
    if (node->module.empty() || node->module == "erlang") {
        if (name == "byte_size" && args.size() == 1 && args[0].kind == Value::Bytes)
            return Value{Value::Int, args[0].length};
        if (name == "byte_size" && args.size() == 1 && args[0].kind == Value::ByteRoot)
            return byteRootSize(args[0]);
        if (name == "min" && args.size() == 2 && args[0].kind == Value::Int &&
            args[1].kind == Value::Int && !args[0].negative && !args[1].negative) {
            auto width = std::max(args[0].width(), args[1].width());
            return Value{Value::Int,
                         b.CreateSelect(compare("<", args[0], args[1], loc), extend(args[0], width),
                                        extend(args[1], width))};
        }
        if (name == "element" && node->args.size() == 2 && node->args[0]->op == Op::Int &&
            (args[1].kind == Value::Aggregate ||
             (variantLayouts && (args[1].kind == Value::Result || args[1].kind == Value::Variant)))) {
            mpz_class i(node->args[0]->text);
            if (i > 0 && i.fits_ulong_p())
                return tupleField(args[1], i.get_ui() - 1, {}, loc);
            reject(loc, "invalid projection");
        }
        if (args.size() == 1) {
            auto kind = args[0].kind;
            if (kind == Value::Variant && (name == "is_atom" || name == "is_boolean")) {
                V* matched = b.getFalse();
                for (size_t i = 0; i < args[0].fields.size(); ++i) {
                    auto arm = args[0].fields[i].kind;
                    if (arm == Value::Bool || (name == "is_atom" && arm == Value::Atom))
                        matched = b.CreateOr(matched, b.CreateICmpEQ(args[0].data, b.getInt32(i)));
                }
                return Value{Value::Bool, matched};
            }
            if (kind == Value::Numeric && (name == "is_integer" || name == "is_float"))
                return Value{Value::Bool, name == "is_integer" ? b.CreateIsNull(args[0].data)
                                                               : b.CreateIsNotNull(args[0].data)};
            if (name == "is_integer")
                return Value{Value::Bool, b.getInt1(kind == Value::Int)};
            if (name == "is_float")
                return Value{Value::Bool, b.getInt1(kind == Value::Float)};
            if (name == "is_boolean")
                return Value{Value::Bool, b.getInt1(kind == Value::Bool)};
            if (name == "is_atom")
                return Value{Value::Bool, b.getInt1(kind == Value::Atom || kind == Value::Bool)};
            if (name == "is_number")
                return Value{Value::Bool, b.getInt1(kind == Value::Int || kind == Value::Float ||
                                                    kind == Value::Numeric)};
            if (name == "tuple_size" && kind == Value::Aggregate)
                return constant(std::to_string(args[0].fields.size()), loc);
            if (variantLayouts && name == "tuple_size" && kind == Value::Result)
                return constant("2", loc);
            if (name == "tuple_size" && kind == Value::Variant) {
                V* arity = b.getInt32(0);
                for (size_t i = 0; i < args[0].fields.size(); ++i) {
                    const auto& arm = args[0].fields[i];
                    if (arm.kind == Value::Aggregate)
                        arity = b.CreateSelect(b.CreateICmpEQ(args[0].data, b.getInt32(i)),
                                               b.getInt32(arm.fields.size()), arity);
                }
                require(b.CreateIsNotNull(arity), BadArgument);
                return Value{Value::Int, arity};
            }
        }
    }
    reject(loc, "cannot lower " + node->module + ":" + name + "/" + std::to_string(args.size()));
}

std::optional<Values> Emitter::operands(llvm::ArrayRef<RuntimeNode> nodes, Env& env) {
    Values values;
    values.reserve(nodes.size());
    for (const auto& node : nodes) {
        auto value = expression(node, env);
        if (!value)
            return {};
        values.push_back(std::move(*value));
    }
    return values;
}

bool Emitter::emitStatement(const RuntimeNode& node, Env& env) {
    auto result = expression(node, env, false);
    if (!result)
        return false;
    // A discarded try can have a different result on each normal exit.
    if (node->op != Op::Try)
        discard(node, *result);
    return true;
}

Normal Emitter::blockValue(const RuntimeNodes& body, Env& env) {
    if (body.empty())
        reject(current->source.loc, "empty expression block");
    for (size_t i = 0; i + 1 < body.size(); ++i)
        if (!emitStatement(body[i], env))
            return {};
    return expression(body.back(), env);
}

Normal Emitter::expression(const RuntimeNode& node, Env& env, bool resultUsed) {
    if (!env.evaluated.empty()) {
        auto found = env.evaluated.extract(node.get());
        if (found)
            return std::move(found.mapped());
    }
    if (literalError(node)) {
        if (recordTrace && !current->update)
            recordTrace->recordStatus(current->source, *node);
        return {};
    }
    auto value = emitExpression(node, env, resultUsed);
    if (value && value->kind == Value::Numeric)
        value = narrowNumeric(std::move(*value), node->type, node->loc);
    // A variable use carries the checked domain on this control-flow path.
    // Keep it local to the use. Other clauses can still see the original.
    if (value && node->type && (node->op == Op::Var || booleanType(node->type)))
        refineValue(*value, node->type, node->loc);
    if (value && !value->logical)
        value->logical = node->type;
    if (conditionalInputs && value && value->kind == Value::Bool)
        value->decisionUse = node.get();
    return value;
}

void Emitter::reportOperation(const RuntimeNode& node, bool tail) {
    const auto& loc = node->loc;
    if (node->op == Op::Call || node->op == Op::BinaryOp || node->op == Op::Unary) {
        auto name = node->module.empty() ? node->text : node->module + ":" + node->text;
        operations.push_back(
            llvm::json::Object{{"function", current->function->getName().str()},
                               {"source", loc.str()},
                               {"value_id", node->valueId},
                               {"operation", name},
                               {"tail", tail},
                               {"loop", active ? "bounded" : "checked"},
                               {"type", node->type ? show(node->type) : "unknown"}});
    }
}

Normal Emitter::emitExpression(const RuntimeNode& node, Env& env, bool resultUsed) {
    const auto& loc = node->loc;
    auto& args = node->args;
    reportOperation(node, specialization.through(node) == ReturnPath::Direct);
    switch (node->op) {
    case Op::Binary:
        return bytes(node);
    case Op::Var: {
        auto it = env.names.find(node->binding);
        if (it == env.names.end())
            reject(loc, "missing runtime binding for " + node->text);
        return it->second;
    }
    case Op::Int:
        return constant(node->text, loc);
    case Op::Float: {
        // A pattern can intersect several float formats. Without one
        // contextual format the literal keeps ordinary float precision.
        auto* type = node->type->kind == K::Union ? b.getDoubleTy() : storage(node->type, loc);
        // Parse at the selected precision to avoid a second rounding at
        // a binary32 midpoint. Patterns still carry their source spelling.
        return Value{Value::Float, llvm::ConstantFP::get(type, node->text)};
    }
    case Op::Atom:
        return atomValue(node->text);
    case Op::Match: {
        auto rhs = expression(args[1], env);
        if (!rhs)
            return {};
        pattern(args[0], *rhs, env, nullptr);
        // The failure path has already exited. The value of "ok = write(...)"
        // is now the atom, including when it feeds a selection or return.
        // A discarded match checks the status without interning an unused
        // atom, which would otherwise renumber later ABI error tags.
        if (resultUsed && rhs->kind == Value::Command && args[0]->op == Op::Atom &&
            args[0]->text == "ok")
            return atomValue("ok");
        return rhs;
    }
    case Op::BinaryOp:
    case Op::Unary:
        return operation(node, env);
    case Op::Call:
    case Op::Apply: {
        const auto first = acquisitions.size();
        auto value = node->op == Op::Call ? call(node, env) : callback(node, env);
        if (!value || first == acquisitions.size() || !activeContract())
            return value;
        // Exception edges already unwind their live owners. On a normal
        // return, also end a borrowed temporary's lifetime before the
        // next operand runs. Named operands have separate scope plans.
        const auto& plans = activeContract()->argumentCleanups;
        for (const auto& arg : node->args) {
            auto it = plans.find(arg->valueId);
            if (it == plans.end() || std::ranges::all_of(it->second, &Cleanup::exceptionOnly))
                continue;
            releaseLocals(first, *value);
            break;
        }
        return value;
    }
    case Op::Ref:
    case Op::Lambda:
        return callback(node, env);
    case Op::Tuple: {
        // A one-field record named ok or error has a declared layout,
        // even though its logical tuple has the shape of a tagged result.
        bool declaredRecord = node->type && record(node->type);
        if (!node->stack && !declaredRecord && args.size() == 2 && args[0]->op == Op::Atom) {
            if (args[0]->text == "ok")
                return expression(args[1], env).transform([&](Value payload) {
                    return Value::ok(b.getInt32(Success), std::move(payload));
                });
            if (args[0]->text == "error") {
                auto error = expression(args[1], env);
                if (!error)
                    return {};
                if (error->kind == Value::Atom)
                    return Value{Value::Result, error->data};
                if (!variantLayouts && !resourceType(node->type))
                    reject(loc, "error reasons must be atoms");
                return Value{Value::Aggregate, nullptr,    false,
                             nullptr,          node->type, {atomValue("error"), std::move(*error)}};
            }
        }
        Value tuple{Value::Aggregate};
        if (declaredRecord)
            tuple.type = node->type;
        auto fields = operands(args, env);
        if (!fields)
            return {};
        tuple.fields = std::move(*fields);
        if (node->stack)
            return stackTuple(node, tuple.fields);
        tuple.construction = node.get();
        if (recordTrace && !current->update && !current->writer)
            recordTrace->recordTuple(current->source, *node);
        return tuple;
    }
    case Op::Block:
        return blockValue(args, env);
    case Op::Try:
        return protectedValue(node, env, resultUsed);
    case Op::Case:
    case Op::If:
        return selection(node, env);
    case Op::Receive:
        reject(loc, "receive requires a terminal position");
    default:
        reject(loc, "unsupported expression in " + label(current->source.sourceKey));
    }
}

void Emitter::finish(const Value& value, const Loc& loc) {
    if (!afterScopes.empty())
        return completeScope(&value, nullptr, loc);
    if (current->variantOutput) {
        auto* packed = packVariant(value, *current->variantOutput, loc);
        unwind();
        b.CreateAlignedStore(packed, current->function->getArg(0), llvm::Align(1));
        returnStatus(b.getInt32(Success));
        return;
    }
    if (current->callerSlot()) {
        if (value.data != current->function->getArg(0) || !value.type ||
            !equal(value.type, current->payload))
            reject(loc, "local result was not constructed directly in its caller's slot");
        unwind();
        returnStatus(b.getInt32(Success));
        return;
    }
    if (value.kind == Value::Command && current->command)
        return finish(Value::ok(value.data, atomValue("ok")), loc);
    if (value.kind == Value::Atom && current->command)
        return finish(Value::ok(b.getInt32(Success), value), loc);
    if (current->tagged && (value.kind == Value::Variant || value.kind == Value::Aggregate))
        return finish(asResult(value, loc), loc);
    auto* result = &value;
    if (value.kind == Value::Result && (current->tagged || !current->imageOutput)) {
        if (!current->tagged)
            reject(loc, "unexpected tagged result");
        if (value.fields.empty()) {
            stop(value.data);
            return;
        }
        if (auto* code = llvm::dyn_cast<llvm::ConstantInt>(value.data); !code || !code->isZero()) {
            auto* failed = block("error.result");
            branch(b.CreateIsNull(value.data), failed);
            failBlock(failed, value.data);
        }
        result = &value.fields.front();
    } else if (current->tagged)
        reject(loc, "missing Result tag");
    if (const auto& image = current->imageOutput) {
        auto* source = prepareImage(*image, *result, loc);
        const auto bytes = image->layout.size.get_ui();
        if (bytes)
            b.CreateMemCpyInline(current->function->getArg(0), llvm::Align(1), source,
                                 llvm::Align(image->layout.alignment), b.getInt64(bytes));
        unwind();
        returnStatus(b.getInt32(Success));
        return;
    }
    if (current->payload->kind == K::Product) {
        const auto fields = prepareFields(*result, current->payload, loc);
        auto commit = [&](const std::set<unsigned>* writes) {
            auto stores = storeFields(fields, current->function->getArg(0), writes);
            if (recordTrace)
                recordTrace->noteCommit(current->source, *current->function, stores,
                                        result->construction);
            unwind();
            returnStatus(b.getInt32(Success));
        };
        if (const auto* writer = current->writer) {
            // Every field has passed ordinary packing and range checks.
            // Both paths from this point contain only stores and success.
            auto* choice = current->function->getArg(current->function->arg_size() - 1);
            auto* other = block("choice.false");
            branch(choice, other);
            commit(&writer->writes[true][recordSelector]);
            b.SetInsertPoint(other);
            commit(&writer->writes[false][recordSelector]);
        } else
            commit(current->update ? &current->update->writes : nullptr);
        return;
    }
    auto* physical = pack(*result, current->payload, loc);
    physical = transfer(*result, loc, physical, {}, 0);
    unwind();
    b.CreateAlignedStore(physical, current->function->getArg(0), llvm::Align(1));
    returnStatus(b.getInt32(Success));
}

void Emitter::sequence(const RuntimeNodes& body, Env& env) {
    if (body.empty())
        reject(current->source.loc, "empty body");
    for (size_t i = 0; i < body.size(); ++i) {
        const auto& term = body[i];
        const bool last = i + 1 == body.size();
        const bool match = term->op == Op::Match;
        const auto& call = match ? term->args.at(1) : term;
        if (call->yields() || mayWait(call)) {
            RuntimeNodes rest(body.begin() + i + 1, body.end());
            auto pattern = match ? term->args.at(0) : RuntimeNode{};
            if (call->yields())
                return yield(call, pattern, rest, env);
            return bindOperands(call->args, env,
                                [&](Env& local) { invoke(call, pattern, rest, local); });
        }
        if (last)
            return emitTail(term, env);
        if (resumableTries.contains(term.get())) {
            RuntimeNodes rest(body.begin() + i + 1, body.end());
            return bindExpression(
                term, env,
                [&](const Value& value, Env& local) {
                    if (term->op != Op::Try)
                        discard(term, value);
                    sequence(rest, local);
                },
                true);
        }
        if (!emitStatement(term, env))
            return;
    }
}

void Emitter::emitTail(const RuntimeNode& tail, Env& env) {
    if (tail->op == Op::Block)
        return sequence(tail->args, env);
    if (tail->op == Op::Receive)
        return receive(tail, env);
    if (tail->op == Op::Try)
        return protectedSequence(tail, env);
    if (tail->op == Op::BinaryOp && (tail->text == "andalso" || tail->text == "orelse")) {
        // Only the left side needs to return to the decision. The selected
        // right side can use the enclosing result and exception paths.
        reportOperation(tail, false);
        const auto& left = tail->args.front();
        return bindExpression(left, env, [&](const Value& lhs, Env& local) {
            if (lhs.kind != Value::Bool)
                reject(left->loc, "expected a boolean condition");
            auto* right = block("rhs");
            auto* skip = block("short.return");
            bool conjunction = tail->text == "andalso";
            b.CreateCondBr(lhs.data, conjunction ? right : skip, conjunction ? skip : right);
            auto incoming = owners;
            b.SetInsertPoint(skip);
            finish({Value::Bool, b.getInt1(!conjunction)}, tail->loc);
            owners = std::move(incoming);
            b.SetInsertPoint(right);
            sequence({tail->args.back()}, local);
        });
    }
    if (tail->op == Op::Case) {
        return bindExpression(tail->args.at(0), env, [&](const Value& subject, Env& local) {
            if (auto bind = recognizeBind(tail, local)) {
                lowerBind(*bind, {subject}, local, true);
                return;
            }
            clauses(tail->clauses, {subject}, local, CaseClause);
        });
    }
    if (tail->op == Op::If)
        return clauses(tail->clauses, {}, env, IfClause);
    bool tailCall = tail->op == Op::Call && tail->target && tail->tail && !tail->target->external &&
                    !listLookups.contains({tail->target->module, tail->target->key}) &&
                    !inlineBodies.contains({tail->target->module, tail->target->key});
    bool expand = tail->op == Op::Call && tail->target && tail->tail &&
                  inlineBodies.contains({tail->target->module, tail->target->key});
    if (tailCall || expand || (tail->op == Op::Apply && tail->tail)) {
        return bindOperands(tail->args, env, [&](Env& local) {
            if (expand)
                reportOperation(tail, true);
            auto result = tailCall ? directCall(tail, target(tail), local, true)
                                   : emitCallback(tail, local, true);
            if (result) {
                if (!result->logical)
                    result->logical = tail->type;
                finish(*result, tail->loc);
            }
        });
    }
    bindExpression(tail, env, [&](const Value& result, Env&) { finish(result, tail->loc); });
}
} // namespace ebi::aot
