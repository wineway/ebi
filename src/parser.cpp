#include "ebi/records.hpp"
#include "ebi/derive.hpp"
#include "maybe_choices.hpp"

#include <algorithm>
#include <ranges>

namespace ebi {
namespace {
bool placementName(std::string_view module, std::string_view operation) {
    return ((module=="stack" || module=="gc") && operation=="hint") ||
           (module=="heap" && operation=="new") ||
           ((module=="heap" || module=="arena") && (operation=="alloc" || operation=="zalloc")) ||
           (module=="ebi_mem" && operation=="alloc_uninit");
}

void rejectPlacementAlias(const Loc& loc, const std::string& module, const std::string& operation) {
    if (placementName(module,operation))
        fail(loc,"E_PLACEMENT: "+module+":"+operation+" requires a direct, qualified declaration");
}

class Parser {
    std::vector<Token> tokens;
    size_t pos{};
    int depth{};
    using Kind = syntax::MaybeChoices::Kind;
    using Scope = syntax::MaybeChoices::Scope;
    syntax::MaybeChoices choices;
    struct Depth {
        int& count;
        Depth(int& d, const Loc& loc) : count(d) {
            if (d >= 512)
                fail(loc, "syntax nesting limit exceeded");
            ++d;
        }
        ~Depth() { --count; }
    };
    Module mod;
    std::map<std::string, std::map<Key, Loc>> attrs;
    std::map<Key, int> measures;
    struct Request {
        Key key;
        Loc target;
        Token requirement;
    };
    std::vector<Request> requests;
    bool checkingAttribute{};
    std::vector<Token> allocations;
    RecordUses recordUses;
    bool hasPlacementSite{};
    std::vector<LayoutSpec> layouts;
    std::vector<Derivation> derivations;
    unsigned fresh{};
    std::set<std::string> reservedTemps;
    std::string freshName() {
        for (;;) {
            auto id="_EbiTemp"+std::to_string(++fresh);
            if (!reservedTemps.contains(id)) return id;
        }
    }

    const Token& peek(size_t n = 0) const {
        return tokens[std::min(pos + n, tokens.size() - 1)];
    }
    bool is(std::string_view s, size_t n = 0) const {
        auto& tok = peek(n);
        return (tok.kind == TokenKind::Symbol || tok.kind == TokenKind::Atom) && tok.text == s;
    }
    bool isAtom(size_t n = 0) const {
        return peek(n).kind == TokenKind::Atom || peek(n).kind == TokenKind::Quoted;
    }
    Token take() {
        if (peek().kind == TokenKind::End)
            fail(peek().loc, "unexpected end of file");
        return tokens[pos++];
    }
    bool eat(std::string_view s) {
        if (!is(s))
            return false;
        ++pos;
        return true;
    }
    [[noreturn]] void expected(const std::string& what) const {
        auto prefix = checkingAttribute ? "E_CHECK_SHAPE: " : "";
        fail(peek().loc, std::string(prefix) + "expected " + what + ", found '" + peek().text + "'");
    }
    void need(const std::string& text) {
        if (!eat(text))
            expected("'" + text + "'");
    }
    Token name() {
        if (!isAtom())
            expected("an atom");
        return take();
    }
    Token var() {
        if (peek().kind != TokenKind::Var)
            expected("a variable");
        return take();
    }
    int arity() {
        if (peek().kind != TokenKind::Integer || peek().text.size() > 3 ||
            std::stoi(peek().text) > 255)
            expected("an arity from 0 to 255");
        return std::stoi(take().text);
    }
    Key key() {
        auto fun = name();
        need("/");
        return {fun.text, arity()};
    }
    Types typeList(const std::string& end) {
        Types result;
        if (!eat(end)) {
            do {
                result.push_back(type());
            } while (eat(","));
            need(end);
        }
        return result;
    }
    Ty typePrimary() {
        auto tok = peek();
        if (eat("(")) {
            auto t = type();
            need(")");
            return t;
        }
        if (eat("[")) {
            if (eat("]"))
                return ty(K::Nil, {}, {}, {}, tok.loc);
            auto t = type();
            bool nonempty = eat(",");
            if (nonempty)
                need("...");
            need("]");
            return ty(K::Name, nonempty ? "nonempty_list" : "list", {t}, {}, tok.loc);
        }
        if (eat("{"))
            return ty(K::Product, {}, typeList("}"), {}, tok.loc);
        if (eat("#")) {
            if (isAtom()) {
                auto id=name();
                need("{");
                Types fields;
                if (!eat("}")) {
                    do {
                        auto field=name();
                        need("::");
                        fields.push_back(ty(K::Product,field.text,{type()},{},field.loc));
                    } while (eat(","));
                    need("}");
                }
                return ty(K::Record,id.text,fields,{},tok.loc);
            }
            need("{");
            Types fields;
            if (!eat("}")) {
                do {
                    auto k = type();
                    bool required = eat(":=");
                    if (!required) need("=>");
                    fields.push_back(ty(K::Product, required ? ":=" : "=>", {k, type()}));
                } while (eat(","));
                need("}");
            }
            return ty(K::Map, {}, fields, {}, tok.loc);
        }
        if (eat("<<")) {
            need(">>");
            return ty(K::Binary, "empty", {}, {}, tok.loc);
        }
        if (is("fun") && is("(", 1)) {
            take(); take();
            if (eat(")"))
                return ty(K::Fun, "any", {}, {}, tok.loc);
            need("(");
            auto params = typeList(")");
            need("->");
            params.push_back(type());
            need(")");
            return ty(K::Fun, {}, params, {}, tok.loc);
        }
        if (tok.kind == TokenKind::Var) {
            take();
            if (eat("::"))
                return type();
            if (eat("("))
                return ty(K::Hkt,tok.text,typeList(")"),{},tok.loc);
            return ty(K::Var, tok.text, {}, {}, tok.loc);
        }
        bool negative = eat("-");
        if (peek().kind == TokenKind::Integer)
            return ty(K::Integer, (negative ? "-" : "") + take().text, {}, {}, tok.loc);
        if (negative)
            expected("an integer");
        auto id = name();
        std::string module;
        if (eat(":")) {
            module = id.text;
            id = name();
        }
        if (eat("("))
            return ty(K::Name, id.text, typeList(")"), module, tok.loc);
        return ty(K::Literal, id.text, {}, module, tok.loc);
    }
    Ty type(int minPrec = 0) {
        Depth guard(depth, peek().loc);
        Ty a = typePrimary();
        for (;;) {
            int prec = is("|") ? 1 : is("..") ? 2 : (is("+") || is("-")) ? 3 : is("*") ? 4 : -1;
            if (prec < minPrec)
                break;
            auto op = take();
            Ty b = type(prec+1);
            if (op.text == "|")
                a = ty(K::Union, {}, {a,b}, {}, op.loc);
            else if (op.text == "..")
                a = ty(K::Range, {}, {a,b}, {}, op.loc);
            else
                a = ty(K::Name, op.text == "+" ? "add" : op.text == "-" ? "sub" : "mul",
                       {a,b}, "ebi", op.loc);
        }
        return a;
    }

    Nodes expressions(bool versions = false, bool conditional = false) {
        Nodes result;
        do {
            auto start = pos;
            auto item = expr(0, true);
            if (is(":=")) {
                auto op = take();
                if (!versions || start + 2 != pos || item->op != Op::Var || item->text == "_")
                    fail(op.loc, "E_VERSION_POSITION: expected a named local in a function or maybe body");
                item = node(Op::Match, op.loc, op.text, {item, expr()});
                if (!is(","))
                    fail(op.loc, "E_VERSION_POSITION: a version binding needs a following expression");
            } else if (is("?=") || (conditional && is("<-"))) {
                auto op = take();
                if (!conditional)
                    fail(op.loc, "E_MAYBE_POSITION: conditional matching requires a maybe body");
                item = node(Op::Match, op.loc, op.text, {item, expr()});
            }
            result.push_back(std::move(item));
        } while (eat(","));
        return result;
    }

    // A pattern followed by ?=, or an end that cannot belong to a
    // surrounding block, settles the common cases on the first pass.
    // Skip delimited expressions. Leave nested blocks and other possible
    // 'maybe' prefixes to the parser, which knows their actual scope.
    // No choice means that only a complete parse can decide.
    std::optional<bool> simpleMaybe() const {
        unsigned nested = 0;
        bool first = true;
        for (size_t i=1; peek(i).kind!=TokenKind::End; ++i) {
            auto token = [&](std::string_view s) { return is(s,i); };
            int group = syntax::delimiter(peek(i));
            if (group > 0) {
                ++nested;
            } else if (group < 0) {
                if (!nested) return false;
                --nested;
            } else if (!nested) {
                // #record.field and module:function() admit names such as end
                // and after. They neither open nor terminate an expression.
                if (isAtom(i) && (is("#",i-1) || is(".",i-1) || is(":",i-1)))
                    continue;
                if (((token("?=") || token("<-")) && first) || token("else"))
                    return true;
                if (token("end")) {
                    for (size_t n=1; n<=choices.openBlocks(); ++n)
                        if (!is("end",i+n)) return {};
                    return true;
                }
                if (token(",")) first = false;
                if (token(";") || token("->") || token("of") || token("when") ||
                    token("after") || (token(".") && !(i >= 2 && is("#",i-2))))
                    return false;
                if (token("maybe") || token("begin") || token("case") || token("if") ||
                    token("try") || token("receive") || token("fun") || token("arena") ||
                    token("catch"))
                    return {};
            }
        }
        return false;
    }

    bool maybePrefix() {
        if (!is("maybe")) return false;
        if (is("(",1) || is("-",1) || is("+",1) || is("catch",1)) {
            if (is("(",1) && is(")",2)) return false;
            if (choices.selected(pos)) return true;
            if (auto choice = simpleMaybe()) return *choice;
            choices.noteCall(pos);
            return false;
        }
        if (is("of",1) || is("when",1) || is("end",1) || is("after",1) ||
            is("else",1) || precedence(1) >= 0) return false;
        auto k = peek(1).kind;
        return isAtom(1) || k == TokenKind::Var || k == TokenKind::Integer ||
               k == TokenKind::Float || k == TokenKind::String || is("?",1) ||
               is("{",1) || is("[",1) || is("<<",1) || is("#",1);
    }

    Node maybeBlock() {
        auto loc = take().loc;
        Scope block(choices, Kind::Maybe, loc);
        auto items = expressions(true, true);
        if (is("else")) fail(peek().loc, "E_MAYBE_ELSE: maybe does not support else");
        need("end");

        // Keep the operator, source scope and final position on each edge.
        // Type checking selects local matching or a checked bind/2. A local
        // mismatch returns the whole scrutinee without evaluating it again.
        Nodes rest;
        unsigned nesting = 0;
        for (auto& item : items | std::views::reverse) {
            auto step = MaybeStep::None;
            if (item->op == Op::Match) {
                if (item->text == "?=")
                    step = MaybeStep::Match;
                if (item->text == "<-")
                    step = MaybeStep::Bind;
                if (item->text == ":=") {
                    auto use = recordUses.find(item->args[1].get());
                    if (use != recordUses.end() && use->second.arrow) {
                        auto& record = use->second;
                        auto& base = item->args[1]->args.front();
                        if (!record.hasBase || record.fields.size() != 1 || base->op != Op::Var ||
                            base->text != item->args.front()->text)
                            fail(*record.arrow,
                                 "E_MAYBE_FIELD: expected R := R#record{field <- E}");
                        record.versionBinding = true;
                        step = MaybeStep::Field;
                    }
                }
            }
            if (step == MaybeStep::None) {
                rest.push_back(item);
                continue;
            }
            if (++nesting + depth > 512) fail(item->loc, "syntax nesting limit exceeded");
            auto& at = item->loc;
            auto pattern = step == MaybeStep::Field ? node(Op::Var, at, "_") : item->args[0];
            auto branch =
                node(Op::Case, at, "?=", {step == MaybeStep::Field ? item : item->args[1]});
            branch->maybeStep = step;
            branch->finalStep = rest.empty();
            if (rest.empty()) {
                auto whole = freshName();
                pattern = node(Op::Match, at, "=", {pattern, node(Op::Var, at, whole)});
                rest.push_back(node(Op::Var, at, whole));
            }
            std::ranges::reverse(rest);
            auto miss = freshName();
            branch->clauses.push_back({at, {pattern}, {}, std::move(rest)});
            branch->clauses.push_back({at, {node(Op::Var, at, miss)}, {}, {node(Op::Var, at, miss)}});
            rest = {branch};
        }
        if (rest.size() == 1 && rest.front()->op == Op::Case && rest.front()->text == "?=") {
            rest.front()->text = "maybe";
            return rest.front();
        }
        // A prefix before the first conditional, including a plain block
        // without conditionals, has its own lexical and cleanup scope.
        std::ranges::reverse(rest);
        auto scoped = node(Op::Case, loc, "maybe", {node(Op::Atom, loc, "true")});
        scoped->clauses.push_back({loc, {node(Op::Var, loc, "_")}, {}, std::move(rest)});
        return scoped;
    }
    Nodes exprList(const std::string& end) {
        Scope list(choices, Kind::Arguments, peek().loc, pos);
        if (eat(end))
            return {};
        auto result = expressions();
        need(end);
        return result;
    }
    Node listExpr(const Loc& loc) {
        if (eat("]"))
            return node(Op::Nil, loc);
        Nodes heads{expr()};
        if (eat("||")) {
            do {
                auto p = expr();
                if (eat("<-"))
                    p = node(Op::Generate, p->loc, {}, {p, expr()});
                heads.push_back(p);
            } while (eat(","));
            need("]");
            return node(Op::Comprehension, loc, {}, heads);
        }
        while (eat(","))
            heads.push_back(expr());
        Node tail = eat("|") ? expr() : node(Op::Nil, loc);
        need("]");
        for (auto it = heads.rbegin(); it != heads.rend(); ++it)
            tail = node(Op::Cons, (*it)->loc, {}, {*it, tail});
        return tail;
    }
    Node mapExpr(const Loc& loc, Node base = {}) {
        need("{");
        Nodes members;
        if (base)
            members.push_back(base);
        if (!eat("}")) {
            do {
                auto k = expr();
                if (!is("=>") && !is(":="))
                    expected("'=>' or ':='");
                auto op = take();
                members.push_back(node(Op::Field, op.loc, op.text, {k, expr()}));
            } while (eat(","));
            need("}");
        }
        return node(Op::Map, loc, base ? "update" : "", members);
    }
    Node recordExpr(const Loc& loc,Node base={}) {
        RecordSyntax syntax{name().text,static_cast<bool>(base)};
        auto result=node(Op::Tuple,loc);
        if (base) result->args.push_back(base);
        if (eat(".")) syntax.projection=name();
        else {
            need("{");
            std::set<std::string> seen;
            if (!eat("}")) {
                do {
                    auto id=name();
                    if (!seen.insert(id.text).second)
                        fail(id.loc,"E_RECORD_FIELD: repeated field "+id.text);
                    if (is("<-"))
                        syntax.arrow = take().loc;
                    else
                        need("=");
                    syntax.fields.push_back(id);
                    result->args.push_back(expr());
                } while (eat(","));
                need("}");
            }
        }
        recordUses.emplace(result.get(),std::move(syntax));
        return result;
    }
    Node layoutQuery(const Loc& loc,const std::string& op) {
        Types args{type()};
        if (op=="offsetof") {
            need(",");
            if (peek().kind==TokenKind::Integer) args.push_back(typePrimary());
            else {
                auto field=name();
                args.push_back(ty(K::Literal,field.text,{},{},field.loc));
            }
        }
        need(")");
        auto result=node(Op::Int,loc);
        result->layoutQuery=ty(K::Name,op,args,"ebi",loc);
        return result;
    }
    Node binaryExpr(const Loc& loc) {
        Nodes parts;
        if (!eat(">>")) {
            do {
                auto start = peek().loc;
                Nodes values;
                values.reserve(2);
                values.push_back(expr(81));
                if (eat(":"))
                    values.push_back(expr(81));
                std::vector<std::string> specs;
                if (eat("/")) {
                    do {
                        auto spec = name().text;
                        if (spec == "unit") {
                            need(":");
                            if (peek().kind != TokenKind::Integer)
                                expected("a unit size");
                            spec += ":" + take().text;
                        }
                        specs.push_back(spec);
                    } while (eat("-"));
                }
                parts.push_back(node(Op::Segment, start, join(specs, "-"), values));
            } while (eat(","));
            need(">>");
        }
        return node(Op::Binary, loc, {}, parts);
    }
    void body(Clause& clause, bool ifClause = false, bool function = false) {
        if (ifClause || eat("when")) {
            do {
                clause.guards.push_back(expressions());
            } while (eat(";"));
        }
        need("->");
        clause.body = expressions(function);
    }
    Clauses branches(Op kind) {
        Clauses result;
        do {
            Clause c{peek().loc};
            if (kind == Op::Lambda) {
                need("(");
                c.patterns = exprList(")");
                if (!result.empty() && c.patterns.size() != result.front().patterns.size())
                    fail(c.loc, "inconsistent anonymous function arity");
            } else if (kind == Op::Catch) {
                auto first = expr();
                if (eat(":")) {
                    auto reason = expr();
                    auto trace = eat(":") ? expr() : node(Op::Var, c.loc, "_");
                    first = node(Op::Tuple, c.loc, {}, {first,reason,trace});
                } else {
                    first = node(Op::Tuple, c.loc, {}, {node(Op::Atom,c.loc,"throw"),first,
                                                        node(Op::Var,c.loc,"_")});
                }
                c.patterns.push_back(first);
            } else if (kind != Op::If)
                c.patterns.push_back(expr());
            body(c, kind == Op::If, kind == Op::Lambda);
            result.push_back(std::move(c));
        } while (eat(";"));
        return result;
    }
    // Only a prefix followed by a new expression can introduce a region.
    // In particular stack(...), an atom in a tuple and remote names keep
    // their ordinary Erlang interpretation, even in opted-in modules.
    bool allocationPrefix() const {
        if (!is("stack") && !is("arena")) return false;
        if (is("of",1) || is("when",1) || is("end",1) || is("after",1) ||
            is("else",1) || is("catch",1)) return false;
        auto k = peek(1).kind;
        return is("{",1) || is("[",1) || (is("#",1) && isAtom(2)) ||
               k==TokenKind::Var || k==TokenKind::Integer ||
               k==TokenKind::Float || k==TokenKind::String ||
               (is("arena") && (is("begin",1) || is("case",1) || is("if",1) || is("try",1) ||
                                is("receive",1) || is("?",1))) ||
               (isAtom(1) && precedence(1)<0 && (is("(",2) || is(":",2)));
    }
    Node allocation() {
        auto start = take();
        if (start.text=="stack")
            fail(start.loc,"E_EXTENSION: replace the stack prefix with stack:hint(Expr) and rebuild the module");
        allocations.push_back(start);
        auto size=expr();
        need("of");
        auto region=var();
        need("->");
        Scope block(choices, Kind::Arena, start.loc);
        auto bodyExpr=expressions();
        need("end");
        auto intrinsic=[&](const std::string& n,const Node& arg) {
            auto call=node(Op::Call,start.loc,n,{arg});
            call->module="ebi_mem";
            call->arenaIntrinsic=true;
            return call;
        };
        auto handle=region.text=="_" ? freshName() : region.text;
        auto handleVar=[&]{return node(Op::Var,region.loc,handle);};
        auto failure=freshName();
        auto opening=intrinsic("__arena",size);
        auto close=intrinsic("__close_arena",handleVar());
        auto run=node(Op::Try,start.loc,{}, {node(Op::Block,region.loc,{},bodyExpr),
                      node(Op::Catch,start.loc),node(Op::Block,start.loc,{}, {close})});
        auto ok=node(Op::Tuple,region.loc,{}, {node(Op::Atom,start.loc,"ok"),handleVar()});
        auto bad=node(Op::Var,start.loc,failure);
        auto result=node(Op::Case,start.loc,{}, {opening});
        result->clauses={{region.loc,{ok},{},{run}},
                         {start.loc,{bad},{},{node(Op::Var,start.loc,failure)}}};
        return result;
    }
    Node placement(const Node& call) {
        // Only qualified calls can select a placement. Normalize equal
        // operations before ownership, effects and the proof templates see
        // them. Uninitialized allocations have a distinct internal name so
        // no later pass can assume the legacy zero-fill postcondition.
        if (call->module=="ebi_mem")
            fail(call->loc,"E_PLACEMENT: use heap:alloc/1 or arena:alloc/2");
        if (call->module=="heap" || call->module=="arena") {
            size_t arity=call->module=="heap" ? 1 : 2;
            if (call->args.size()!=arity)
                fail(call->loc,"E_PLACEMENT: expected "+call->module+":"+call->text+"/"+
                               std::to_string(arity));
            call->explicitAllocation=true;
            call->module=call->text=="new" ? "ebi_heap" : "ebi_mem";
            call->text=call->text=="alloc" ? "alloc_uninit" : "alloc";
            return call;
        }
        if (call->args.size()!=1)
            fail(call->loc,"E_PLACEMENT: expected "+call->module+":hint/1");
        auto& site=call->args.front();
        if (call->module=="gc") {
            auto literalByte=[](const Node& part) {
                if (part->op!=Op::Segment || part->args.size()!=1 || !part->text.empty())
                    return false;
                const auto& value=part->args.front();
                if (value->op!=Op::Int || value->layoutQuery) return false;
                mpz_class byte(value->text);
                return byte>=0 && byte<=255;
            };
            if (site->op!=Op::Binary || site->gc || site->stack ||
                !std::ranges::all_of(site->args,literalByte))
                fail(call->loc,"E_TARGET_CAPABILITY: gc:hint/1 requires a new literal binary "
                               "with unqualified byte segments");
            hasPlacementSite=true;
            site->gc=call->loc;
            return site;
        }
        if (site->stack)
            fail(call->loc,"E_STACK_SITE: duplicate stack:hint for the construction at "+site->loc.str());
        bool builtin=site->op==Op::Call &&
            ((site->module=="ebi_mem" && site->text=="buffer" && site->args.size()==1) ||
             (site->module=="ebi_array" &&
                ((site->text=="fill" && site->args.size()==2) ||
                 (site->text=="from_tuple" && site->args.size()==1))));
        if ((site->op!=Op::Tuple && !builtin) ||
            (recordUses.contains(site.get()) && (recordUses.at(site.get()).projection ||
                                                 recordUses.at(site.get()).hasBase)))
            fail(call->loc,"E_STACK_SITE: stack:hint requires a new tuple, record, array or fixed buffer at "+
                           site->loc.str());
        hasPlacementSite=true;
        site->stack=call->loc;
        return site;
    }
    Node primary() {
        auto tok = peek();
        if (maybePrefix()) return maybeBlock();
        if (allocationPrefix()) return allocation();
        if (eat("(")) {
            auto x = expr();
            need(")");
            return x;
        }
        if (eat("[")) return listExpr(tok.loc);
        if (eat("{")) return node(Op::Tuple, tok.loc, {}, exprList("}"));
        if (eat("#")) return is("{") ? mapExpr(tok.loc) : recordExpr(tok.loc);
        if (eat("<<")) return binaryExpr(tok.loc);
        if (eat("begin")) {
            Scope block(choices, Kind::Begin, tok.loc);
            auto b = node(Op::Block, tok.loc, {}, expressions());
            need("end");
            return b;
        }
        if (eat("case")) {
            Scope block(choices, Kind::Case, tok.loc);
            auto c = node(Op::Case, tok.loc, {}, {expr()});
            need("of");
            c->clauses = branches(Op::Case);
            need("end");
            return c;
        }
        if (eat("if")) {
            Scope block(choices, Kind::If, tok.loc);
            auto c = node(Op::If, tok.loc);
            c->clauses = branches(Op::If);
            need("end");
            return c;
        }
        if (eat("receive")) {
            Scope block(choices, Kind::Receive, tok.loc);
            auto c = node(Op::Receive, tok.loc);
            if (!is("after"))
                c->clauses = branches(Op::Receive);
            if (eat("after")) {
                c->args.push_back(expr());
                need("->");
                auto first = peek().loc;
                c->args.push_back(node(Op::Block, first, {}, expressions()));
            }
            need("end");
            return c;
        }
        if (eat("try")) {
            Scope block(choices, Kind::Try, tok.loc);
            auto c = node(Op::Try, tok.loc, {}, {node(Op::Block,tok.loc,{},expressions())});
            if (eat("of"))
                c->clauses = branches(Op::Case);
            auto handlers = node(Op::Catch, peek().loc);
            if (eat("catch"))
                handlers->clauses = branches(Op::Catch);
            c->args.push_back(handlers);
            if (eat("after")) {
                auto first = peek().loc;
                c->args.push_back(node(Op::Block, first, {}, expressions()));
            } else if (handlers->clauses.empty())
                expected("'catch' or 'after'");
            need("end");
            return c;
        }
        if (eat("catch"))
            return node(Op::Catch, tok.loc, {}, {expr(5)});
        if (eat("fun")) {
            if (is("(")) {
                Scope block(choices, Kind::Lambda, tok.loc);
                auto f = node(Op::Lambda, tok.loc);
                f->clauses = branches(Op::Lambda);
                need("end");
                return f;
            }
            auto id = name();
            std::string modName;
            if (eat(":")) {
                modName = id.text;
                id = name();
            }
            need("/");
            auto f = node(Op::Ref, tok.loc, id.text, {node(Op::Int, tok.loc,std::to_string(arity()))});
            rejectPlacementAlias(tok.loc,modName,id.text);
            f->module = modName;
            return f;
        }
        if (eat("?")) {
            auto macro = var();
            if (macro.text == "MODULE" && !mod.name.empty())
                return node(Op::Atom, tok.loc, mod.name);
            if (macro.text == "LINE")
                return node(Op::Int, tok.loc, std::to_string(tok.loc.line));
            fail(tok.loc, "unsupported macro ?" + macro.text);
        }
        if (eat("-") || eat("+") || eat("not") || eat("bnot")) {
            auto x = expr(90);
            if (!x->layoutQuery && (tok.text == "-" || tok.text == "+") &&
                (x->op == Op::Int || x->op == Op::Float)) {
                if (tok.text == "-" && x->text != "0")
                    x->text = x->text.starts_with('-') ? x->text.substr(1) : "-" + x->text;
                return x;
            }
            return node(Op::Unary, tok.loc, tok.text, {x});
        }
        if (is("end") || is("when") || is("after") || is("of") || is("else"))
            expected("an expression");
        if (isAtom()) {
            take();
            return node(Op::Atom, tok.loc, tok.text);
        }
        switch (tok.kind) {
        case TokenKind::Integer: case TokenKind::Float: {
            take();
            auto literal=node(tok.kind==TokenKind::Integer ? Op::Int : Op::Float,tok.loc,tok.text);
            literal->numericLiteral=true;
            return literal;
        }
        case TokenKind::Var: take(); return node(Op::Var,tok.loc,tok.text);
        case TokenKind::String:
            take();
            while (peek().kind == TokenKind::String)
                tok.text += take().text;
            return node(Op::String,tok.loc,tok.text);
        default: expected("an expression");
        }
    }
    int precedence(size_t offset=0) const {
        auto op=[&](std::string_view s){return is(s,offset);};
        if (op("=") || op("!")) return 10;
        if (op("orelse")) return 20;
        if (op("andalso")) return 30;
        if (op("==") || op("/=") || op("=<") || op(">=") || op("<") || op(">") ||
            op("=:=") || op("=/=")) return 40;
        if (op("++") || op("--")) return 50;
        if (op("+") || op("-") || op("bor") || op("bxor") || op("bsl") || op("bsr") ||
            op("or") || op("xor")) return 60;
        if (op("*") || op("/") || op("div") || op("rem") || op("band") || op("and"))
            return 70;
        return -1;
    }
    Node expr(int minPrec = 0, bool sequence = false) {
        Depth guard(depth, peek().loc);
        std::optional<Scope> value;
        if (!sequence) value.emplace(choices, Kind::Value, peek().loc, pos);
        auto x = primary();
        for (;;) {
            if (!x->unpredictable && is(":") && isAtom(1) && is("(",2) &&
                (x->op == Op::Atom || x->op == Op::Var)) {
                take();
                auto id = take();
                take();
                if (x->text=="ebi" && (id.text=="sizeof" || id.text=="alignof" || id.text=="offsetof")) {
                    x=layoutQuery(x->loc,id.text);
                    continue;
                }
                auto remote = node(Op::Call,x->loc,id.text,exprList(")"));
                remote->module = x->text;
                remote->moduleVariable = x->op==Op::Var;
                if (!remote->moduleVariable && remote->module=="ebi" &&
                    remote->text=="unpredictable") {
                    if (remote->args.size()!=1)
                        fail(remote->loc,"expected ebi:unpredictable/1");
                    // Keep the original term and all of its ordinary checking,
                    // refinement, control-flow and evaluation obligations.
                    x=remote->args.front();
                    x->unpredictable=true;
                } else
                    x = !remote->moduleVariable && placementName(remote->module,remote->text)
                        ? placement(remote) : remote;
            } else if (eat("(")) {
                auto args = exprList(")");
                if (x->op == Op::Atom && !x->unpredictable)
                    x = node(Op::Call,x->loc,x->text,args);
                else {
                    args.insert(args.begin(),x);
                    x = node(Op::Apply,x->loc,{},args);
                }
            } else if (is("#")) {
                auto loc=take().loc;
                x = is("{") ? mapExpr(x->loc,x) : recordExpr(loc,x);
            } else
                break;
        }
        for (;;) {
            int prec = precedence();
            if (prec < minPrec)
                break;
            auto op = take();
            bool right = prec == 10 || prec == 20 || prec == 30 || prec == 50;
            auto rhs = expr(prec + !right);
            x = node(op.text == "=" ? Op::Match : Op::BinaryOp, op.loc, op.text,{x,rhs});
            if (prec == 40 && precedence() == prec)
                fail(peek().loc, "chained comparisons require parentheses");
        }
        return x;
    }
    void spec(bool callback=false) {
        bool wrapped = eat("(");
        auto id = name();
        Signature sig{id.loc};
        if (eat(":")) {
            sig.module = id.text;
            id = name();
        }
        rejectPlacementAlias(sig.loc,sig.module,id.text);
        need("(");
        sig.inputs = typeList(")");
        need("->");
        sig.output = type();
        if (eat("when")) {
            do {
                auto v = var();
                need("::");
                if (!sig.constraints.emplace(v.text,type()).second)
                    fail(v.loc,"E_KIND: repeated constraint on "+v.text);
            } while (eat(","));
        }
        if (wrapped)
            need(")");
        Key k{id.text, static_cast<int>(sig.inputs.size())};
        if (k.second > 255)
            fail(id.loc, "function has more than 255 arguments");
        if (callback) {
            if (!sig.module.empty())
                fail(id.loc,"E_BEHAVIOUR: callbacks must belong to their interface");
            if (!mod.callbacks.emplace(k,std::move(sig)).second)
                fail(id.loc,"E_BEHAVIOUR: duplicate callback "+label(k));
            return;
        }
        auto& f = mod.functions[k];
        if (f.sig)
            fail(id.loc, "duplicate specification of " + label(k));
        f.key = k;
        f.loc = id.loc;
        f.sig = std::move(sig);
    }
    void typeDecl() {
        auto id = name();
        need("(");
        Types vars;
        std::set<std::string> names;
        if (!eat(")")) {
            do {
                auto t = var();
                if (!names.insert(t.text).second || t.text == "_")
                    fail(t.loc, "invalid or repeated type parameter " + t.text);
                vars.push_back(ty(K::Var,t.text,{},{},t.loc));
            } while (eat(","));
            need(")");
        }
        Key k{id.text,static_cast<int>(vars.size())};
        need("::");
        Alias a{id.loc,k,{},vars,type()};
        if (!mod.aliases.emplace(k,a).second)
            fail(id.loc,"duplicate type " + label(k));
    }
    void recordDecl() {
        auto id=name();
        RecordDecl record{id.loc,id.text};
        need(",");
        need("{");
        std::set<std::string> seen;
        if (!eat("}")) {
            do {
                auto field=name();
                if (!seen.insert(field.text).second)
                    fail(field.loc,"E_RECORD_FIELD: repeated field "+field.text);
                auto init=eat("=") ? expr() : Node{};
                if (init) {
                    if (init->op==Op::Var)
                        fail(init->loc,"E_RECORD_DEFAULT: unbound variable "+init->text);
                    // A default is declared outside every function scope.
                    // A variable in a nested fun must not capture a caller's
                    // same-named binding after record expansion.
                    std::map<std::string,std::string> renamed;
                    walk(init,[&](const Node& e) {
                        if (e->gc)
                            fail(*e->gc,"E_GC_SITE: gc:hint/1 requires a function clause binding");
                        if (e->op!=Op::Var && !e->moduleVariable) return;
                        auto& var=e->moduleVariable ? e->module : e->text;
                        if (var=="_") return;
                        auto& freshVar=renamed[var];
                        if (freshVar.empty()) freshVar=freshName();
                        var=freshVar;
                    });
                }
                auto domain=eat("::") ? type() : ty(K::Any);
                record.fields.push_back({field.loc,field.text,domain,init});
            } while (eat(","));
            need("}");
        }
        if (!mod.records.emplace(id.text,std::move(record)).second)
            fail(id.loc,"E_RECORD: duplicate record #"+id.text);
    }
    void layoutDecl() {
        auto id=name();
        // -2 is unresolved until all record and type declarations are known.
        LayoutSpec layout{id.loc,{id.text,eat("/") ? arity() : -2}};
        need(",");
        if (eat("{")) {
            need("align");
            need(",");
            auto n=peek();
            if (n.kind!=TokenKind::Integer) expected("a positive alignment");
            mpz_class value(take().text);
            if (value==0 || !value.fits_uint_p() || mpz_popcount(value.get_mpz_t())!=1)
                fail(n.loc,"E_LAYOUT_ALIGN: alignment must be a supported power of two");
            layout.mode="align";
            layout.alignment=value.get_ui();
            need("}");
        } else {
            auto mode=name();
            if (mode.text!="native" && mode.text!="c" && mode.text!="packed" &&
                mode.text!="transparent")
                fail(mode.loc,"E_LAYOUT_MODE: unknown layout mode "+mode.text);
            layout.mode=mode.text;
        }
        layouts.push_back(std::move(layout));
    }
    void bindLayouts() {
        for (auto& layout : layouts) {
            layout.module=mod.name;
            auto& [id,arity]=layout.key;
            if (arity==-2) {
                if (mod.records.contains(id) && mod.aliases.contains({id,0}))
                    fail(layout.loc,"E_LAYOUT_TARGET: ambiguous "+id+", use "+id+"/0 to select the type");
                arity=mod.records.contains(id) ? -1 : 0;
            }
            if (arity!=-1 && !mod.aliases.contains(layout.key))
                fail(layout.loc,"E_LAYOUT_TARGET: unknown local type or record "+label(layout.key));
            auto [it,inserted]=mod.layouts.emplace(layout.key,std::make_shared<const LayoutSpec>(layout));
            if (!inserted)
                fail(layout.loc,"E_LAYOUT_TARGET: duplicate layout for "+id+" at "+it->second->loc.str());
        }
    }
    void specialize() {
        auto target=key();
        need(",");
        need("[");
        if (is("]")) fail(peek().loc,"E_SPECIALIZE_SHAPE: expected at least one instance");
        do {
            SpecializationRequest request{target,peek().loc};
            bool group=eat("[");
            if (group && is("]")) fail(peek().loc,"E_SPECIALIZE_SHAPE: empty binding group");
            do {
                need("{");
                auto variable=var();
                need(",");
                request.bindings.push_back({variable.text,variable.loc,type()});
                need("}");
            } while (group && eat(","));
            if (group) need("]");
            mod.specializations.push_back(std::move(request));
        } while (eat(","));
        need("]");
    }
    static bool requirement(const std::string& a) {
        return a=="pure" || a=="total" || a=="native" ||
               a=="zero_alloc" || a=="no_alloc" || a=="no_gc";
    }
    void check(const Token& attribute) {
        bool unified=attribute.text=="check";
        if (unified) need("{");
        std::vector<std::pair<Key,Loc>> targets;
        bool list=eat("[");
        if (!list && !unified) expected("a non-empty list of functions");
        if (list && is("]")) expected("a non-empty list of functions");
        do {
            auto loc=peek().loc;
            targets.emplace_back(key(),loc);
        } while (list && eat(","));
        if (list) need("]");
        if (unified) {
            need(",");
            need("[");
            if (is("]")) expected("a non-empty list of requirements");
            do {
                auto req=name();
                if (!requirement(req.text) && req.text!="in_place" && req.text!="no_copy")
                    fail(req.loc,"E_CHECK_UNKNOWN: unknown -check requirement " + req.text);
                for (auto& [k,loc] : targets)
                    requests.push_back({k,loc,req});
            } while (eat(","));
            need("]");
            need("}");
        } else {
            for (auto& [k,loc] : targets)
                requests.push_back({k,loc,attribute});
        }
    }
    void attr() {
        auto attrName = name();
        std::string a = attrName.text;
        checkingAttribute = a=="check" || (a!="pure" && requirement(a));
        if (mod.header && (checkingAttribute || a=="specialize" || a=="proof" || a=="export_ebi" || a=="ebi" || a=="layout" ||
                           a=="kind" || a=="callback" || a=="behaviour" || a=="behavior" ||
                           a=="derive" || a=="lawful"))
            fail(attrName.loc,"E_UNTRUSTED_INTERFACE: an external interface cannot certify -" + a);
        if (a == "spec" || a=="callback")
            spec(a=="callback");
        else if (a=="kind") {
            auto v=var();
            need("::");
            need("type"); need("("); need(")");
            need("->");
            need("type"); need("("); need(")");
            if (v.text=="_" || !mod.kinds.emplace(v.text,v.loc).second)
                fail(v.loc,"E_KIND: invalid or repeated constructor "+v.text);
        }
        else if (a == "type" || a == "opaque")
            typeDecl();
        else {
            need("(");
            if (a == "module") {
                if (!mod.name.empty())
                    fail(attrName.loc,"duplicate module declaration");
                mod.name = name().text;
                mod.loc = attrName.loc;
            } else if (a=="behaviour" || a=="behavior") {
                auto iface=name();
                Behaviour declaration{iface.loc,iface.text};
                if (eat(",")) {
                    need("[");
                    declaration.constructor=key();
                    need("]");
                }
                mod.behaviours.push_back(std::move(declaration));
            } else if (a=="lawful") {
                auto iface=name();
                need(","); need("[");
                auto subject=key();
                need("]");
                if ((iface.text!="monad" && iface.text!="tuple_all") || subject.second!=1)
                    fail(iface.loc,"E_LAW_INSTANCE: expected monad with a unary type constructor"
                                   " or tuple_all with a unary function");
                auto identity=std::pair{iface.text,subject};
                auto [prior,inserted]=mod.laws.emplace(identity,iface.loc);
                if (!inserted)
                    fail(iface.loc,"E_LAW_INSTANCE: duplicate law request at "+prior->second.str());
            } else if (a == "include") {
                if (peek().kind != TokenKind::String)
                    expected("a header filename");
                mod.includes.emplace_back(attrName.loc,take().text);
            } else if (a=="specialize") {
                specialize();
            } else if (checkingAttribute) {
                check(attrName);
            } else if (a=="record") {
                recordDecl();
            } else if (a=="layout") {
                layoutDecl();
            } else if (a=="derive") {
                Derivation request{name(),{}};
                need(",");
                need("[");
                if (is("]")) fail(peek().loc,"E_DERIVE: expected at least one operation");
                do { request.operations.push_back(name()); } while (eat(","));
                need("]");
                derivations.push_back(std::move(request));
            } else if (a=="ebi") {
                need("[");
                auto ext=name();
                if (ext.text=="stack")
                    fail(ext.loc,"E_EXTENSION: remove -ebi([stack]). and use stack:hint(Expr), then rebuild the module");
                if (ext.text!="arena")
                    fail(ext.loc,"E_EXTENSION: unknown Ebi extension " + ext.text);
                mod.extensions.insert(ext.text);
                need("]");
            } else if (a == "export" || a == "export_ebi" || a == "export_type" || a == "proof" ||
                       a == "inductive" || a == "decreases" || a == "import") {
                std::string module;
                if (a == "import") {
                    module = name().text;
                    need(",");
                }
                need("[");
                if ((a=="export_ebi" || a=="proof") && is("]"))
                    expected("a non-empty list of functions");
                if (!eat("]")) {
                    do {
                        auto loc = peek().loc;
                        if (a == "decreases")
                            need("{");
                        auto k = key();
                        if (!attrs[a].emplace(k,loc).second)
                            fail(loc,"duplicate -" + a + " for " + label(k));
                        if (a == "import") {
                            rejectPlacementAlias(loc,module,k.first);
                            mod.imports.emplace(k,module);
                        }
                        if (a == "decreases") {
                            need(",");
                            int n = arity();
                            if (n == 0 || n > k.second)
                                fail(loc,"measure argument is out of bounds");
                            measures[k] = n-1;
                            need("}");
                        }
                    } while (eat(","));
                    need("]");
                }
            } else
                fail(attrName.loc, "unknown attribute -" + a);
            need(")");
        }
        need(".");
        checkingAttribute=false;
    }
    std::pair<Key,Clauses> functionClauses() {
        Key k;
        Clauses cs;
        do {
            auto id = name();
            need("(");
            Clause c{id.loc,exprList(")")};
            Key actual{id.text, static_cast<int>(c.patterns.size())};
            if (actual.second > 255)
                fail(id.loc,"function has more than 255 arguments");
            if (!cs.empty() && k != actual)
                fail(id.loc,"expected a clause of " + label(k));
            k = actual;
            body(c, false, true);
            cs.push_back(std::move(c));
        } while (eat(";"));
        need(".");
        return {std::move(k),std::move(cs)};
    }

    // A failed interpretation can leave record syntax keyed by discarded
    // node addresses, allocation sites and temporary names. Rewind all three.
    std::pair<Key,Clauses> resolveMaybes() {
        auto start = pos;
        auto names = fresh;
        auto sites = allocations.size();
        RecordUses prior;
        prior.swap(recordUses);
        choices = {};
        std::optional<Error> best;
        size_t farthest{};
        for (;;) {
            try {
                auto result = functionClauses();
                prior.merge(recordUses);
                prior.swap(recordUses);
                return result;
            } catch (const Error& error) {
                bool advanced = !best || pos > farthest;
                if (advanced) {
                    best = error;
                    farthest = pos;
                }
                if (!choices.retry(tokens, start, pos)) throw *best;
                recordUses.clear();
                allocations.resize(sites);
                fresh = names;
                pos = start;
            }
        }
    }
    void definition() {
        if (mod.header)
            fail(peek().loc, "interfaces may contain signatures and type declarations only");
        auto [k,cs] = resolveMaybes();
        auto& f = mod.functions[k];
        if (!f.clauses.empty())
            fail(cs.front().loc,"duplicate definition of " + label(k));
        f.key = k;
        f.loc = cs.front().loc;
        f.clauses = std::move(cs);
    }
    void finish() {
        if (mod.name.empty()) {
            if (!mod.header)
                fail({mod.path},"missing -module attribute");
            mod.name = fs::path(mod.path).stem().string();
        }
        for (auto& allocation : allocations) {
            if (!mod.extensions.contains(allocation.text))
                fail(allocation.loc,"E_EXTENSION: enable -ebi([" + allocation.text + "]). to use " +
                                    allocation.text + " allocation");
        }
        bindLayouts();
        if (hasPlacementSite || !recordUses.empty()) expandRecords(mod,recordUses,tokens);
        declareDerived(mod,derivations);
        for (auto& [k,loc,req] : requests) {
            auto target=mod.functions.find(k);
            if (target==mod.functions.end() || (!target->second.derived && target->second.clauses.empty()))
                fail(loc,"E_CHECK_TARGET: missing definition of " + label(k));
            auto& f=target->second;
            auto& sites=f.explicitRequirements[req.text];
            // Repeating a target in the same batch does not introduce
            // another spelling of the requirement at that source location.
            if (!sites.empty() && sites.back()==req.loc) continue;
            sites.push_back(req.loc);
            f.requirements[req.text].push_back(req.loc);
            if (req.text=="total") f.requirements["pure"].push_back(req.loc);
            if (req.text=="no_alloc") f.requirements["zero_alloc"].push_back(req.loc);
        }
        for (auto& [a, names] : attrs) {
            for (auto& [k, loc] : names) {
                if (a == "inductive" || a == "export_type") {
                    if (!mod.aliases.contains(k))
                        fail(loc,"unknown type " + label(k));
                } else if (a != "import" && !mod.functions.contains(k))
                    fail(loc,"unknown function " + label(k));
            }
        }
        for (auto& [k,t] : mod.aliases) {
            t.module = mod.name;
            t.inductive = attrs["inductive"].contains(k);
            t.exported = mod.header || attrs["export_type"].contains(k);
        }
        for (auto& [k,f] : mod.functions) {
            rejectPlacementAlias(f.loc,mod.name,k.first);
            f.module = mod.name;
            f.sourceSig = f.sig;
            f.exported = mod.header || attrs["export"].contains(k);
            f.checkedExport = attrs["export_ebi"].contains(k);
            if (f.checkedExport && f.exported)
                fail(attrs["export_ebi"].at(k),"E_EXPORT_CONFLICT: " + label(k) +
                     " already has an ordinary export at " + attrs["export"].at(k).str());
            f.external = mod.header;
            if (f.requirements.contains("total"))
                f.mode = Mode::Total;
            if (attrs["proof"].contains(k)) {
                for (auto req : {"total","native"})
                    if (f.requirements.contains(req))
                        fail(attrs["proof"].at(k),"E_CHECK_CONFLICT: -proof for " + label(k) +
                             " conflicts with " + req + " at " + f.requirements.at(req).front().str());
                f.mode = Mode::Proof;
            }
            if (measures.contains(k))
                f.measure = measures[k];
            if (mod.imports.contains(k))
                fail(f.loc,"local function conflicts with import " + label(k));
            if (!mod.header && !f.derived && f.clauses.empty())
                fail(f.loc,"missing definition of " + label(k));
            if (f.sig && !f.sig->module.empty()) {
                if (!mod.header)
                    fail(f.loc, "remote specifications belong in .hrl interfaces");
                f.module = f.sig->module;
            }
        }
    }

public:
    Parser(const std::string& path, std::string_view source, bool header) : tokens(lex(path, source)) {
        // Source variables also reserve their spellings in replayed scopes.
        for (const auto& token : tokens)
            if (token.kind == TokenKind::Var && token.text.starts_with("_EbiTemp"))
                reservedTemps.insert(token.text);
        mod.path = path;
        mod.loc = {path};
        mod.header = header;
    }
    Module run() {
        while (peek().kind != TokenKind::End) {
            if (eat("-"))
                attr();
            else
                definition();
        }
        finish();
        return std::move(mod);
    }
};
} // namespace
Module parse(const std::string& path, std::string_view source, bool header) {
    return Parser(path,source,header).run();
}
} // namespace ebi
