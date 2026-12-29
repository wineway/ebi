"""PM28. Check real captures independently of callable and argument permissions."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable

EBI = executable(sys.argv[1])
TYPES = """-module(reader).
-type cell() :: ebi_heap:cell(u32()).
-type cb() :: fun(() -> u32()).
"""
HELPERS = """-spec make(unique(cell())) -> cb().
make(C) -> fun() -> ebi_heap:load(C) end.
-spec run(cb()) -> u32().
run(F) -> F().
-spec relay(cb()) -> u32().
relay(F) -> run(F).
-spec twice(cb()) -> u32().
twice(F) -> F(), F().
-spec either(boolean(), cb()) -> u32().
either(true,F) -> F();
either(false,F) -> F().
-spec keep(cb()) -> {saved,cb()}.
keep(F) -> {saved,F}.
-spec defer(cb()) -> cb().
defer(F) -> fun() -> F() end.
-spec clone(cb()) -> {cb(),cb()}.
clone(F) -> {F,F}.
-spec called(cb()) -> cb().
called(F) -> F(), F.
-spec drop(cb()) -> ok.
drop(F) -> keep(F), ok.
-spec call(fun((cb()) -> u32()), cb()) -> u32().
call(F,G) -> F(G).
-spec rec(boolean(),cb()) -> u32().
rec(false,F) -> F();
rec(true,F) -> rec(false,F).
-spec listen(borrow(cb())) -> u32().
listen(F) -> F().
-spec forward(cb()) -> u32().
forward(F) -> listen(F).
-spec use(unique(cell())) -> u32().
use(C) ->
"""
READ = "F = fun() -> ebi_heap:load(C) end, "
WRITE = "F = fun() -> ebi_heap:store(C,2), ebi_heap:load(C) end, "
TAKE = "F = fun() -> ebi_heap:take(C) end, "
MOVED = "E_USE_AFTER_MOVE"
CONFLICT = "E_BORROW_CONFLICT"


def check(text, code=None, *opts):
    source = root / "reader.ebi"
    source.write_text(TYPES + text + "\n")
    p = subprocess.run([EBI, "check", source, "--dump-core", *opts], text=True, cwd=root,
                       capture_output=True, timeout=30)
    assert p.returncode == (code is not None), (text, code, p.stdout[-750:], p.stderr)
    if code:
        assert code in p.stderr and "reader.ebi:" in p.stderr, (text, code, p.stderr)
    return p.stdout


def receiver_positions():
    # An enclosing permission reaches the closure stored at this field.
    # It cannot modify any of the callback's own input permissions.
    for container in (False, True):
        for final in ("borrow_mut", "unique"):
            left = "borrow({r,cb()})" if container else "{r,borrow(cb())}"
            right = final + "({w,cb()})" if container else "{w," + final + "(cb())}"
            for domain in (f"{left} | {right}", f"{right} | {left}"):
                op = f"""-spec op({domain}) -> u32().
op({{r,F}}) -> F();
op({{w,G}}) -> G().
-spec relay({{r,cb()}} | {{w,cb()}}) -> u32().
relay(X) -> op(X).
-spec use(unique(cell())) -> u32().
use(C) ->
"""
                for name in ("op", "relay"):
                    for tag in ("r", "w"):
                        for body in (READ, WRITE, TAKE):
                            refused = (tag == "r" and body != READ or
                                       final == "borrow_mut" and body == TAKE)
                            check(op + body + f"{name}({{{tag},F}}).",
                                  "E_PERMISSION" if refused else None)

    # Transferring a nested borrowed receiver is invalid even if the
    # eventual client has no resource captures in the callback.
    check("""-spec escape({tag,borrow(cb())}) -> cb().
escape({tag,F}) -> F.
""", "E_PERMISSION")
    check("""-spec conflict(borrow({x,unique(cb())})) -> ok.
conflict(_) -> ok.
""", "E_PERMISSION")


def shared_receiver():
    # A reader may own C even when every invocation is a shared read.
    # The visit and the explicit transfer of that reader are separate.
    for domain in ("borrow({r,cb()}) | unique({w,cb()})",
                   "{w,unique(cb())} | {r,borrow(cb())}",
                   "{r,cb()} | unique({w,cb()})"):
        for name in ("op", "relay"):
            for effect in ("load", "take"):
                prefix = f"""-spec make(unique(cell())) -> cb().
make(C) -> fun() -> ebi_heap:{effect}(C) end.
-spec op({domain}) -> u32().
op({{r,F}}) -> F();
op({{w,G}}) -> G().
-spec relay({{r,cb()}} | {{w,cb()}}) -> u32().
relay(X) -> op(X).
-spec run(unique(cell()), r | w) -> u32().
run(C,K) -> F = make(C), """
                for call in ("OP({r,F})", "OP({w,F})", "OP({K,F})",
                             "V = case K of r -> {r,F}; w -> {w,F} end, OP(V)",
                             "case K of r -> OP({r,F}); w -> OP({w,F}) end"):
                    # An owning consumer is legal on an unmarked arm,
                    # never on a reachable explicitly borrowed arm.
                    forbidden = effect == "take" and "borrow" in domain and call != "OP({w,F})"
                    source = prefix + call.replace("OP", name)
                    check(source + ".", "E_PERMISSION" if forbidden else None)
                    second = effect == "load" and call == "OP({r,F})"
                    check(source + ", F().", "E_PERMISSION" if forbidden else
                          None if second else MOVED)


def separate_parameters():
    source = """-spec run(unique(cell()), boolean()) -> u32().
run(C, B) ->
    F = fun() -> ebi_heap:take(C) end,
    G = fun(true) -> F(); (ARG) -> 7 end,
    V = G(B), LAST.
"""
    for argument in ("Other", "F", "C"):
        body = source.replace("ARG", argument)
        check(body.replace("LAST", "V"))
        check(body.replace("LAST", "G(B)"), MOVED)
        check(body.replace("LAST", "ebi_heap:take(C)"), MOVED)
        check(body.replace("take(C)", "load(C)").replace("LAST", "G(B)"))


def permissions():
    for fixed in ("cell()", "borrow(cell())", "borrow_mut(cell())", "unique(cell())"):
        reader = f"-spec f({fixed}) -> cb().\nf(C) -> fun() -> ebi_heap:load(C) end."
        writer = (f"-spec f({fixed}) -> fun((u32()) -> ok).\n"
                  "f(C) -> fun(X) -> ebi_heap:store(C,X) end.")
        if fixed.startswith("unique"):
            assert 'storage=unique invoke=borrow from "argument 1"' in check(reader)
            assert 'storage=unique invoke=borrow_mut from "argument 1"' in check(writer)
        else:
            check(reader, "E_RESOURCE_CAPTURE")
            check(writer, "E_RESOURCE_CAPTURE" if "mut" in fixed else "E_PERMISSION")
        check(f"-spec f({fixed}) -> u32().\nf(C) -> " + READ + "F().")
        check(f"-spec f({fixed}) -> u32().\nf(C) -> " + TAKE + "F().",
              None if "unique" in fixed else "E_PERMISSION")
    check("""-spec combine(unique(cell()),cell()) -> cb().
combine(A,B) -> fun() -> ebi_heap:load(A),ebi_heap:load(B) end.""", "E_RESOURCE_CAPTURE")
    check("""-export([unsafe/1]).
-spec unsafe(u32()) -> cb().
unsafe(N) -> {ok,C} = heap:new(N), fun() -> ebi_heap:load(C) end.""", "E_RESOURCE_CAPTURE")
    check("""-spec keep(cb()) -> {saved,cb()}.
keep(F) -> {saved,F}.
-spec pass(borrow(cb())) -> {saved,cb()}.
pass(F) -> keep(F).""", "E_PERMISSION")
    check("""-spec nested(unique(cell())) -> cb().
nested(C) -> F = fun() -> ebi_heap:load(C) end, fun() -> F() end.""")
    check("""-spec lost(unique(cell())) -> cb().
lost(C) -> F = fun() -> ebi_heap:load(C) end,
           G = fun() -> ebi_heap:load(C) end, F(), G.""", MOVED)


def returned_fields():
    library = """-export_ebi([wrap/1]).
-type pair() :: {pair,cell(),cell()}.
-spec make(unique(cell())) -> cb().
make(C) -> fun() -> ebi_heap:load(C) end.
-spec wrap(unique(pair())) -> {saved,cb()}.
wrap({pair,A,B}) -> {saved,make(A)}.
"""
    ifc = root / "lib" / "reader.ebii"
    check(library, None, "--emit-interface", "-o", ifc.parent)
    assert b'environment result.2/2[saved] storage=unique invoke=borrow' in ifc.read_bytes()
    assert b'from "argument 1".2/3[pair]' in ifc.read_bytes()
    check(library.replace("make(A)", "make(B)"), "E_INTERFACE_CONTRACT", "--require-interface", ifc)
    check(library.replace("A", "Left"), None, "--require-interface", ifc)


def uses():
    for prefix, body, error in (
        (READ, "F(), ebi_heap:take(C)", None),
        (READ, "ebi_heap:take(C), F()", MOVED),
        (READ, "G = F, ebi_heap:store(C,2), G()", CONFLICT),
        (READ, "G = fun() -> F() end, G(), G(), ebi_heap:take(C)", None),
        (READ, "G = fun() -> F() end, ebi_heap:store(C,2), G()", CONFLICT),
        (READ, "G = defer(F), ebi_heap:take(C), G()", MOVED),
        (READ, "{A,B} = clone(F), A(), B(), ebi_heap:take(C)", None),
        (READ, "listen(F), forward(F), ebi_heap:take(C)", None),
        (WRITE, "ebi_heap:load(C), F()", CONFLICT),
        (WRITE, "relay(F), F(), twice(F), ebi_heap:take(C)", None),
        (WRITE, "{A,B} = clone(F), A(), B()", "E_COPY"),
        (WRITE, "forward(F)", "E_PERMISSION"),
        (TAKE, "relay(F), F()", MOVED),
        (TAKE, "ebi_heap:load(C)", MOVED),
        (TAKE, "twice(F)", "E_ONCE"),
        (TAKE, "{saved,G} = keep(F), G()", None),
        (TAKE, "{saved,G} = keep(F), F()", MOVED),
        (TAKE, "G = fun() -> F() end, G(), F()", MOVED),
        (TAKE, "G = fun() -> F() end, G(), G()", MOVED),
        (TAKE, "G = defer(F), G(), G()", MOVED),
        (TAKE, "G = called(F), G()", "E_ONCE"),
        (TAKE, "either(false,F)", None),
        (TAKE, "rec(true,F)", None),
        (TAKE, "call(fun run/1,F)", None),
        (TAKE, "call(fun twice/1,F)", "E_ONCE"),
        (TAKE, "call(fun run/1,F), F()", MOVED),
        (TAKE, "try F() catch _:_ -> F() end", MOVED),
        (TAKE, "try F() after F() end", MOVED),
        (TAKE, "listen(F)", "E_PERMISSION"),
        ("F = make(C), ", "relay(F), F()", None),
        ("F = make(C), ", "{saved,G} = keep(F), run(G), G()", None),
        ("F = make(C), ", "{saved,G} = keep(F), run(G), F()", MOVED),
        ("F = make(C), ", "{A,B} = clone(F), A(), B()", "E_COPY"),
        ("F = make(C), ", "A = called(F), A()", None),
        ("F = make(C), ", "drop(F), F()", MOVED),
    ):
        check(HELPERS + "    " + prefix + body + ".", error)


def alternatives():
    # Each loan is created on its own arm. A write before the last use
    # still conflicts through any alias or independently selected loan.
    base = """-spec use(boolean(),boolean(),unique(cell()),u32()) -> u32().
use(B,Other,C,Default) ->
    F = case B of
        true -> fun() -> ebi_heap:load(C) end;
        false -> fun() -> ebi_heap:store(C,17), ebi_heap:load(C) end
    end,
    BODY.
"""
    check(base.replace("BODY", "F(), F(), ebi_heap:take(C)"))
    check(base.replace("BODY", "G = fun() -> F() end, G(), G(), ebi_heap:take(C)"))
    check(base.replace("BODY", "G = F, ebi_heap:load(C), G()"), CONFLICT)
    check(base.replace("BODY", "F(), ebi_heap:store(C,8), F()"), CONFLICT)
    check(base.replace("BODY", "ebi_heap:take(C), F()"), MOVED)
    other = "G = case Other of true -> fun() -> ebi_heap:load(C) end; _ -> fun() -> Default end end"
    check(base.replace("BODY", f"{other}, F(), G()"), CONFLICT)
    before = base.replace("F = case", "G = fun() -> ebi_heap:load(C) end, F = case")
    check(before.replace("BODY", "F(), G()"), CONFLICT)
    mixed = base.replace("ebi_heap:load(C) end;", "ebi_heap:take(C) end;")
    check(mixed.replace("BODY", "F()"))
    check(mixed.replace("BODY", "F(), F()"), MOVED)
    check(mixed.replace("BODY", "F(), ebi_heap:take(C)"), MOVED)
    check(mixed.replace("BODY", "ebi_heap:take(C), F()"), MOVED)

    # The captured C and the returned C have different obligations.
    # Only on the borrowing edge can X be the owner behind F.
    pair = """-spec use(boolean(),unique(cell()),unique(cell())) -> u32().
use(B,C,D) ->
    {F,X} = case B of
        true -> {fun() -> ebi_heap:take(C) end,D};
        false -> {fun() -> ebi_heap:load(C) end,C}
    end,
    TAIL.
"""
    check(pair.replace("TAIL", "F(), ebi_heap:take(X)"))
    check(pair.replace("TAIL", "ebi_heap:take(X), F()"), MOVED)
    check(pair.replace("TAIL", "ebi_heap:store(X,2), F()"), CONFLICT)
    check(pair.replace("TAIL", "F(), ebi_heap:take(C)"), MOVED)


def scope_loans():
    local = """-spec use(boolean(),u32(),unique(cell())) -> u32().
use(B,N,E) ->
    F = case B of
        true ->
            {ok,C} = heap:new(N),
            G = fun() -> ebi_heap:load(E), ebi_heap:load(C) end,
            G;
        false ->
            {ok,D} = heap:new(N),
            fun() -> ebi_heap:store(D,N), ebi_heap:load(D) end
    end,
    F(), F(), ebi_heap:take(E).
"""
    # Only C and D expire on the branch. Move at closure creation, even
    # when a subsequent forwarding closure is what leaves the branch.
    check(local)
    check(local.replace("G;", "fun() -> G() end;"))
    check(local.replace("G;", "ebi_heap:load(C), G;"), MOVED)
    check(local.replace("G;", "H = fun() -> G() end, G(), H;"), MOVED)
    check(local.replace("F(), F(), ebi_heap:take(E)", "ebi_heap:take(E), F()"), MOVED)
    check(local.replace("F(), F()", "F(), ebi_heap:store(E,N), F()"), CONFLICT)
    check(local.replace("unique(cell())", "borrow(cell())")
          .replace("F(), F(), ebi_heap:take(E)", "F(), F()"))
    check(local.replace("G;", "{G,G};")
          .replace("fun() -> ebi_heap:store(D,N), ebi_heap:load(D) end",
                   "H = fun() -> ebi_heap:load(D) end, {H,H}")
          .replace("F = case", "{F,K} = case"), "E_DUPLICATE_OWNER")
    pair = """-spec use(boolean(),u32()) -> u32().
use(B,N) ->
    {F,X} = case B of
        true -> {ok,C} = heap:new(N), {fun() -> ebi_heap:load(C) end, C};
        false -> {ok,D} = heap:new(N), {fun() -> ebi_heap:load(D) end, D}
    end,
    TAIL.
"""
    # When the owner leaves with the closure, a loan still suffices.
    check(pair.replace("TAIL", "F(), ebi_heap:take(X)"))
    check(pair.replace("TAIL", "ebi_heap:take(X), F()"), MOVED)
    check(pair.replace("TAIL", "ebi_heap:store(X,5), F()"), CONFLICT)


def factories():
    common = """-spec get(unique(cell())) -> cb().
get(X) -> fun() -> ebi_heap:take(X) end.
-spec other(u32()) -> cb().
other(X) -> {ok,C} = heap:new(X),fun() -> ebi_heap:take(C) end.
-spec apply_to(A,fun((A) -> B)) -> B.
apply_to(X,K) -> K(X).
-spec call(fun(() -> cb())) -> cb().
call(F) -> F().
-spec keep(cb()) -> cb().
keep(F) -> F.
-spec use(unique(cell())) -> u32().
use(C) -> BODY.
"""
    for source, error in (
        ("G = apply_to(C,fun get/1), G()", None),
        ("G = apply_to(C,fun get/1), G(), G()", MOVED),
        ("G = apply_to(C,fun(X) -> fun() -> ebi_heap:take(X) end end), G(), G()", MOVED),
        ("G = apply_to(C,fun(X) -> fun() -> ebi_heap:load(X) end end), G(), G()", None),
        ("G = apply_to(C,fun(X) -> fun() -> ebi_heap:load(X) end end), ebi_heap:take(C)", MOVED),
        ("G = call(fun() -> get(C) end), G(), G()", MOVED),
        ("G = call(fun() -> fun() -> ebi_heap:take(C) end end), G(), G()", MOVED),
        ("F = fun() -> get(C) end, G = F(), H = F(), G(), H()", MOVED),
        ("F = fun() -> other(6) end, G = F(), H = F(), G(), H()", None),
        ("F = fun() -> other(6) end, G = F(), G(), G()", MOVED),
    ):
        check(common.replace("BODY", source), error)
    borrowed = "F = fun() -> fun() -> ebi_heap:load(C) end end, G = F(), "
    check(common.replace("BODY", borrowed + "G(), ebi_heap:take(C)"))
    check(common.replace("BODY", borrowed + "ebi_heap:take(C), G()"), MOVED)
    check(common.replace("BODY", borrowed + "ebi_heap:store(C,8), G()"), CONFLICT)

    # The receiver can use the produced value without returning it, or
    # forward it in another closure. Verify each instantiated body.
    code = """-spec use_factory(A,fun((A) -> cb())) -> RET.
use_factory(X,F) -> G = F(X), BODY.
-spec take(unique(cell())) -> cb().
take(X) -> fun() -> ebi_heap:take(X) end.
-spec reader(unique(cell())) -> cb().
reader(X) -> fun() -> ebi_heap:load(X) end.
-spec keep(cb()) -> cb().
keep(F) -> F.
-spec twice(cb()) -> u32().
twice(F) -> F(), F().
-spec use(unique(cell())) -> u32().
use(C) -> DEST = use_factory(C, fun FUNC/1), CALL.
"""

    def user(body, output="u32()", call="H", target="take", pattern="H"):
        return (code.replace("RET", output).replace("BODY", body).replace("DEST", pattern)
                .replace("FUNC", target).replace("CALL", call))

    check(user("G()"))
    check(user("G(), G()"), MOVED)
    check(user("G(), G()", target="reader"))
    check(user("twice(G)"), "E_ONCE")
    check(user("twice(G)", target="reader"))
    check(user("G(), G", "cb()", "H()"), MOVED)
    check(user("G(), keep(G)", "cb()", "H()"), MOVED)
    check(user("J = keep(G), J()"))
    check(user("J = keep(G), G(), J()"), MOVED)
    check(user("J = keep(G), G(), J()", target="reader"), MOVED)
    check(user("{G,G}", "{cb(),cb()}", "H(), I()", pattern="{H,I}"), "E_DUPLICATE_OWNER")
    check(user("fun() -> G() end", "cb()", "H(), H()"), MOVED)
    check(user("fun() -> G() end", "cb()", "H(), H()", "reader"))


with TemporaryDirectory(prefix="ebi-closure-") as tmp:
    root = Path(tmp)
    receiver_positions()
    shared_receiver()
    separate_parameters()
    permissions()
    returned_fields()
    uses()
    alternatives()
    scope_loans()
    factories()
