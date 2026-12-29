"""B05-B07. Check the same generic contract across inference and specialization."""
from pathlib import Path
import re
from tempfile import TemporaryDirectory

from module_contracts import (CONFLICT, MISMATCH, MOVED, PERMISSION, inventory,
                              invoke, package, routes, source)


FLAGS = ((), ("--no-partial-specialization",))
PICK = """-spec pick(boolean(), A, A) -> A.
pick(true,X,_) -> X;
pick(false,_,Y) -> Y.
"""
ID = """-spec id(A) -> A.
id(X) -> X.
"""


def check(root, body, error=None, flags=()):
    path = source(root, "one", "sample", body)
    try:
        return invoke(root, "check", path, "--dump-core", *flags, error=error)
    except AssertionError as exc:
        raise AssertionError(f"{body}\n{exc}") from None


def flipped(formal, value, *, inputs="i32(),f64()", result="i32() | f64()", constraint=""):
    for types, params, args in (("A," + formal, "P,_", "X," + value),
                                (formal + ",A", "_,P", value + ",X")):
        yield f"""-spec first({types}) -> A{constraint}.
first({params}) -> P.
-spec run(boolean(),{inputs}) -> {result}.
run(B,X,Y) -> first({args}).
"""


def shared(root):
    for formal, actual in (
        ("A", "Y"), ("A", "begin Y end"), ("A", "maybe Y end"),
        ("A", "if B -> X; true -> Y end"),
        ("A", "try Y catch _:_ -> X end"),
        ("{A}", "{Y}"), ("[A]", "[Y]"), ("[A]", "begin [Y] end"),
        ("#{k:=A}", "#{k=>Y}"), ("#{k:=A}", "begin #{k=>Y} end"),
        ("false | #{k:=A}", "case B of true -> false; false -> #{k=>Y} end"),
        ("false | {ok,#{k:=A}}", "{ok,#{k=>Y}}"),
        ("#{row:=false | #{k:=A}}", "#{row=>#{k=>Y}}"),
        ("#{x:=A,y:=A}", "#{y=>Y,x=>X}"),
        ("#{k:=A}", "case B of true -> #{k=>X}; false -> #{k=>Y,extra=>ok} end"),
        ("#{k:=A}", "#{k=>case B of true -> Y; false -> X end}"),
        ("{[#{k:={A}}]}", "{[#{k=>{begin Y end}}]}"),
        ("#{k:=[{A}]}", "#{k=>[{case B of true -> X; false -> Y end}]}"),
        ("#{k:=[[A]]}", "#{k=>[[X,Y]]}"),
        ("#{k:=A,x:=f32()}", "#{x=>1.1,k=>Y}"),
    ):
        for body in flipped(formal, actual):
            dump = check(root, body)
            result, = re.findall(r"specialization full A=(.+) requests=", dump)
            assert sorted(result.split(" | ")) == ["ebi:f64()", "ebi:i32()"], (body, result)
            check(root, body.replace(" -> i32() | f64().", " -> i32()."), MISMATCH)
    for formal, actual in (("A", "1.1"), ("{A}", "{1.1}"), ("[A]", "[1.1]"),
                           ("#{k:=A}", "#{k=>-1.1}")):
        for body in flipped(formal, actual, inputs="f32(),float()", result="f32()"):
            assert "specialization full A=ebi:f32() requests=" in check(root, body)
    for body in flipped("A", "Y", inputs="f32(),float()", result="f32()"):
        check(root, body, MISMATCH)
    for actual in ("#{}", "#{other=>Y}", "case B of true -> #{k=>X}; false -> #{} end"):
        for body in flipped("#{k:=A}", actual):
            check(root, body, MISMATCH)
    for body in flipped("#{k:=A}", "#{k=>Y}", constraint=" when A :: integer()"):
        check(root, body, MISMATCH)
    for body in flipped("#{k:=A,x:=i32()}", "begin #{k=>Y,x=>bad} end"):
        check(root, body, MISMATCH)
    # The old rejection of this unconstrained call depended on the first
    # parameter winning. heap_updates checks the narrower return contract.
    check(root, """-spec share(T,#{data := T}) -> T.
share(_,#{data := X}) -> X.
f() -> share(1,#{data=>wrong}).""")
    print("PASS shared domains, nested branches, contextual literals and final bounds")


def formats(root):
    for left, right in (("X", "Y"), ("Y", "X")):
        for test in ("", " when X =:= 1, Y =:= 1"):
            for types in ("u8(),u16()", "i32(),i64()"):
                body = f"""-spec run(boolean(),{types}) -> boolean().
run(B,X,Y){test} -> pick(B,{left},{right}) == X"""
                check(root, PICK + body + (";\nrun(_,_,_) -> false." if test else "."),
                      "E_NUMERIC_COMPARISON")
        for shape in ("@", "{@}", "[@]", "#{k=>@}"):
            values = [shape.replace("@", v) for v in (left, right, left, right)]
            body = ID + f"""-spec run(u8(),u16()) -> ok.
run(X,Y) when X =:= 1, Y =:= 1 -> {', '.join('id(' + v + ')' for v in values)}, ok;
run(_,_) -> ok.
"""
            for request in ("", "-specialize(id/1, [{A,integer()}, {A,u16()}]).\n"):
                dump = check(root, request + body)
                instances = re.findall(r"specialization full A=(.+?) requests=(\d+) reused=(\d+)", dump)
                used = [(t, int(n) + 1 - int(explicit)) for t, explicit, n in instances if n != "0"]
                assert len(used) == 2 and all(n == 2 for _, n in used), dump
                if request:
                    assert "A=integer() requests=1 reused=0" in dump, dump
                    assert f"A=ebi:u16() requests=1 reused={2 if shape == '@' else 0}" in dump, dump
    mixed = source(root, "mixed", "mixed", "-export([run/3]).\n" + PICK + """
-spec run(boolean(),i32(),f64()) -> i32() | f64().
run(C,X,Y) -> pick(C,X,Y).
""")
    invoke(root, "check", mixed)
    for n, flags in enumerate(FLAGS):
        dest = root / f"native-{n}"
        invoke(root, "build", mixed, *flags, "-o", dest)
        assert (dest / "mixed.o").stat().st_size > 0
    print("PASS narrowed formats, distinct instances and native numeric union result")


def identities(root):
    # Some distinct types deliberately have the same short display spelling.
    layouts = """-type left() :: {u8(),u8()}. -layout(left,native).
-type right() :: {u8(),u8()}. -layout(right,native).
"""
    for pair, decl in (("left(),right()", layouts),
                       ("{left()},{right()}", layouts),
                       ("#{k:=atom()},#{k=>atom()}", ""),
                       ("'a | b',a | b", ""),
                       ("{atom(),byte()},{byte(),atom()}", ""),
                       ("u8(),u16()", ""), ("f32(),f64()", "")):
        for args in ("X,Y,X,Y", "Y,X,Y,X"):
            calls = ",".join("id(" + x + ")" for x in args.split(","))
            dump = check(root, decl + ID + f"""-spec run({pair}) -> ok.
run(X,Y) -> {calls},ok.""")
            assert dump.count("requests=0 reused=1") == 2, dump
    for domain, error in (("i32()", MISMATCH), ("i32() | f64()", None), ("term()", None)):
        check(root, f"""-spec via(A,#{{k:=A}},fun((A)->ok)) -> ok.
via(X,_,F) -> F(X).
-spec allow({domain}) -> ok.
allow(_) -> ok.
-spec run(i32(),f64()) -> ok.
run(X,Y) -> via(X,#{{k=>Y}},fun allow/1).""", error)
    for domain, error in (("term()", None), ("i32() | f64()", None), ("f64()", MISMATCH)):
        for inputs, args in (("A,fun((A)->ok)", "X,F"), ("fun((A)->ok),A", "F,X")):
            check(root, f"""-spec via({inputs}) -> A.
via({args}) -> F(X), X.
-spec run(i32(),fun(({domain})->ok)) -> i32().
run(X,F) -> via({args}).""", error)
    for result, error in (("i32() | f64()", None), ("i32()", MISMATCH)):
        check(root, f"""-spec transform(A,fun((A)->A)) -> A.
transform(X,F) -> F(X).
-spec run(i32(),fun((term())->f64())) -> {result}.
run(X,F) -> transform(X,F).""", error)
    for inputs, args in (("A,fun((A)->A)", "X,F"), ("fun((A)->A),A", "F,X")):
        check(root, f"""-spec via({inputs}) -> A.
via({args}) -> F(X).
-spec run(u8(),fun((u8())->u8())) -> u8().
run(X,F) when X =:= 1 -> via({args});
run(X,_) -> X.""")
    for fn in ("fun() -> Y end", "fun get/0", "F"):
        dump = check(root, f"""-spec given(A,fun(()->A)) -> A.
given(_,F) -> F().
-spec get() -> f64().
get() -> 1.0.
-spec run(i32(),f64(),fun(()->f64())) -> i32() | f64().
run(X,Y,F) -> given(X,{fn}).""")
        assert "A=ebi:i32() | ebi:f64()" in dump, dump
    for call, error in (("F(X)", None), ("F(X), F(X)", "E_ONCE")):
        check(root, f"""-spec via(A,once(fun((A)->B))) -> B.
via(X,F) -> {call}.
-spec run(i32(),once(fun((i32())->f64()))) -> f64().
run(X,F) -> V=via(X,F), V.""", error)
    print("PASS layout and field identity, instance reuse and callback domains")


def capabilities(root):
    for capability, code in (("copy", "E_COPY"), ("send", "E_SEND"), ("drop", "E_DROP")):
        bound = f" when A :: ebi:{capability}()"
        for a in ("X,Y", "Y,X", "X,{tag,Y}", "X,[Y]", "X,#{k=>Y}"):
            generic = f"""-spec both(A,A) -> ok{bound}.
both(_,_) -> ok.
"""
            check(root, generic + f"-spec run(atom(),i32()) -> ok.\nrun(X,Y) -> both({a}).")
            tracked = a in ("X,Y", "Y,X", "X,{tag,Y}")
            error = None if capability == "drop" and tracked else code
            check(root, generic + f"-spec run(atom(),unique(buffer())) -> ok.\nrun(X,Y) -> both({a}).",
                  error)
        if capability != "drop":
            for body in flipped("#{k:=A}", "#{k=>{tag,Y}}", inputs="atom(),unique(buffer())",
                                result="term()", constraint=bound):
                check(root, body, code)
            # Structural containment in term() or an unqualified field must
            # never erase the obligations on a single possible alternative.
            for types in ("term(),unique(buffer())", "term(),once(fun(()->ok))",
                          "fun(()->ok),once(fun(()->ok))", "atom(),borrow_mut(atom())",
                          "{atom()},{unique(atom())}", "#{k:=atom()},#{k:=unique(atom())}"):
                for a in ("X,Y", "Y,X"):
                    check(root, generic + f"-spec run({types}) -> ok.\nrun(X,Y) -> both({a}).", code)
    for inner, outer, error in (("u8()", "u8()", None), ("u32()", "u8()", MISMATCH),
                                ("u8()", "u32()", MISMATCH)):
        check(root, f"""-spec write(borrow_mut(ebi_heap:cell({outer}))) -> ok.
write(_) -> ok.
-spec run(borrow_mut(ebi_heap:cell({inner}))) -> ok.
run(C) -> write(C).""", error)
    for op, error in (("dup(C)", "E_COPY"), ("sendable(C)", "E_SEND"),
                      ("drop_it(C)", None), ("drop_it(C), drop_it(C)", MOVED)):
        check(root, f"""-spec dup(A) -> ok when A :: ebi:copy().
dup(_) -> ok.
-spec sendable(A) -> ok when A :: ebi:send().
sendable(_) -> ok.
-spec drop_it(unique(A)) -> ok when A :: ebi:drop().
drop_it(_) -> ok.
-spec run(unique(ebi_heap:cell(u8()))) -> ok.
run(C) -> {op}.""", error)
    print("PASS Copy, Drop and Send on unions and aggregates, invariant cell payloads")


def permissions(root):
    dump = check(root, """-spec both(A,A) -> ok.
both(_,_) -> ok.
-spec run(buffer(),unique(buffer())) -> ok.
run(B,C) -> both(B,C), both(C,B), ebi_mem:free(C).""")
    assert "A=ebi_mem:buffer() requests=0 reused=1" in dump, dump
    for t in ("unique({tag,buffer()})", "borrow({tag,buffer()})", "borrow_mut({tag,buffer()})",
              "{tag,unique(buffer())}"):
        for field in ("A", "buffer()"):
            check(root, f"""-spec see({{tag,{field}}}) -> ok.
see(_) -> ok.
-spec run({t}) -> ok.
run(P) -> see(P).""")
    for mode in ("buffer()", "borrow_mut(buffer())", "unique(buffer())"):
        owns = mode == "unique(buffer())"
        writable = mode != "buffer()"
        for field in ("A", "buffer()"):
            ops = f"""-spec write(borrow_mut({field})) -> ok.
write(_) -> ok.
-spec alias(borrow_mut({field}),{field}) -> ok.
alias(_,_) -> ok.
-spec take(unique({{tag,{field}}})) -> {field}.
take({{tag,X}}) -> X.
-spec run({mode}) -> ok.
"""
            for body, error in (("write(B)", None if writable else PERMISSION),
                                ("alias(B,B)", CONFLICT if writable else PERMISSION),
                                ("C=take({tag,B}), ebi_mem:free(C)", None if owns else PERMISSION),
                                ("A=B, take({tag,B}), ebi_mem:free(A)", MOVED if owns else PERMISSION)):
                check(root, ops + f"run(B) -> {body}.", error)
    for t, value, error in (("local({tag,atom()})", "P", "E_LOCAL_ESCAPE"),
                            ("unique(buffer())", "{tag,P}", "E_RESOURCE_ESCAPE")):
        check(root, f"""-spec hide(A) -> term().
hide(X) -> X.
-spec run({t}) -> term().
run(P) -> hide({value}).""", error)
    print("PASS concrete and generic permissions, whole aggregates, field moves and alias invalidation")


FORWARD = """-export_ebi([stage/1, loop/2, ignore/2]).
-spec need(T) -> ok when T :: ebi:copy().
need(_) -> ok.
-spec relay(A,B) -> ok.
relay(_,Y) -> F=fun need/1, F({tag,Y}).
-spec stage(S) -> ok.
stage(X) -> relay(7,X).
-spec loop(boolean(),A) -> ok.
loop(true,X) -> again(false,X);
loop(false,_) -> ok.
-spec again(boolean(),B) -> ok.
again(true,X) -> loop(false,X);
again(false,X) -> stage(X).
-spec ignore(A,B) -> ok.
ignore(X,_) -> need(X).
"""


def forwarding(root):
    for cap, code in (("copy", "E_COPY"), ("send", "E_SEND")):
        folder = root / cap
        body = FORWARD.replace("ebi:copy()", f"ebi:{cap}()")
        src = source(folder, "dep", "provider", body)
        lib = package(folder, src, "out")
        label = cap.capitalize()
        assert f"usage S requires {label}".encode() in lib.read_bytes()
        for flags in FLAGS:
            for t, op, error in (("atom()", "stage(X)", None),
                                 ("unique(atom())", "stage(X)", code),
                                 ("{borrow_mut(atom())}", "loop(true,X)", code),
                                 ("unique(atom())", "ignore(ok,X)", None)):
                caller = f"-spec run({t}) -> ok.\nrun(X) -> "
                check(folder, body + caller + op + ".", error, flags)
                client = source(folder, "app", "client", caller + "provider:" + op + ".")
                for dep in (src, lib):
                    invoke(folder, "check", client, dep, *flags, error=error)
        error = check(folder, body + "-specialize(stage/1, [{S,unique(atom())}]).",
                      "E_SPECIALIZE")
        assert code in error and "declaration here" in error, error
        for t, expected in (("atom()", None), ("unique(atom())", code),
                            ("borrow_mut(atom())", code),
                            ("borrow(atom())", code if cap == "send" else None)):
            signature = f"""-spec need(T) -> ok when T :: ebi:{cap}().
need(_) -> ok.
-spec via(A,fun((A)->ok)) -> ok.
via(X,F) -> F(X).
-spec run({t}) -> ok.
run(X) -> """
            direct = "Y=V, {V,Y}, ok" if cap == "copy" else "self() ! {tag,V}, ok"
            for fn in ("fun need/1", "fun(V) -> need(V) end",
                       "fun(V) -> case V of ok -> need(V); _ -> ok end end",
                       "fun(V) -> if V =:= ok -> need(V); true -> ok end end",
                       f"fun(V) -> {direct} end"):
                message = check(folder, signature + f"via(X,{fn}).", expected)
                if expected:
                    assert "inherited permission restrictions" in message, message
            check(folder, signature + direct.replace("V", "X") + ".", expected)
            check(folder, signature + "if X =:= ok -> need(X); true -> ok end.", expected)
            check(folder, signature + "via(X,fun(V) -> case V of ok -> need(ok); _ -> ok end end).")
    for op, consumes in (("ebi_mem:free(V)", True), ("ebi_mem:write(V,0,<<>>)", False)):
        for mode, accepted in (("buffer()", False), ("borrow(buffer())", False),
                               ("borrow_mut(buffer())", not consumes), ("unique(buffer())", True)):
            body = f"""-spec via(A,fun((A)->ok)) -> ok.
via(X,F) -> F(X).
-spec run({mode}) -> ok.
run(X) -> via(X,fun(V) -> {op}, ok end)"""
            for flags in FLAGS:
                check(root, body + ".", None if accepted else PERMISSION, flags)
                if mode == "unique(buffer())":
                    check(root, body + ", ebi_mem:free(X).", MOVED if consumes else None, flags)
    # The transitive requirement also belongs to the interface when only
    # the private helper changed its bound.
    invoke(root, "check", root / "send/dep/provider.ebi", "--require-interface",
           root / "copy/out/provider.ebii", error="E_INTERFACE_CONTRACT")
    for impl, error in (("{X,X}, ok", "E_COPY"), ("self() ! X, ok", "E_SEND")):
        check(root, f"""-spec need(A) -> ok.
need(X) -> {impl}.
-spec send_to(B) -> ok.
send_to(X) -> need(X).
-spec run(unique(atom())) -> ok.
run(X) -> send_to(X).""", error)
    print("PASS propagated usage through generic references, partial instances and recursive calls")


PROVIDER = """-export_ebi([select/2, reverse/2, stage/1, take/1, touch/1, view/1, id/1]).
-spec select(A,#{k:=A}) -> A.
select(_,#{k:=X}) -> X.
-spec reverse(#{k:=A},A) -> A.
reverse(#{k:=X},_) -> X.
-spec pair(A,B) -> {A,B} when B :: ebi:copy().
pair(X,Y) -> {X,Y}.
-spec stage(T) -> {7,T}.
stage(X) -> pair(7,X).
-spec take(unique(A)) -> A.
take(X) -> X.
-spec touch(borrow_mut(A)) -> ok.
touch(_) -> ok.
-spec view(A) -> ok.
view(_) -> ok.
""" + ID

SPECIALIZE = """-specialize(select/2, [{A,i32() | f64()}]).
-specialize(take/1, [{A,buffer()}]).
-specialize(pair/2, [[{A,7}, {B,i32()}]]).
"""


def callers():
    for call in ("@select(X,#{k=>Y})", "@reverse(#{k=>Y},X)"):
        yield "i32(),f64()", "X,Y", "i32() | f64()", call, None
        yield "i32(),f64()", "X,Y", "i32()", call, MISMATCH
        yield "i32(),f64()", "X,Y", "boolean()", call + " == X", "E_NUMERIC_COMPARISON"
    for t in ("#{k=>f64()}", "#{other:=f64()}", "#{k:=f64()} | #{}"):
        yield "i32()," + t, "X,M", "term()", "@select(X,M)", MISMATCH
    yield "i32()", "X", "{7,i32()}", "@stage(X)", None
    yield "buffer()", "B", "ok", "@touch(B)", PERMISSION
    yield "borrow_mut(buffer())", "B", "ok", "@take(B), ok", PERMISSION
    yield "borrow_mut(buffer())", "B", "ok", "@touch(B), @view(B)", None
    for mode in ("buffer()", "borrow(buffer())", "borrow_mut(buffer())"):
        yield mode, "B", "ok", "@id(B), ok", PERMISSION
    for body, error in (("@id(B), ok", None),
                        ("C=@id(B), ebi_mem:free(C)", None),
                        ("A=B, C=@id(B), ebi_mem:free(C), @view(A)", MOVED),
                        ("@view(B), @touch(B), C=@take(B), ebi_mem:free(C)", None),
                        ("A=B, C=@take(B), ebi_mem:free(C), @view(A)", MOVED),
                        ("@stage({tag,B}), ok", "E_COPY")):
        yield "unique(buffer())", "B", "ok", body, error


def packages(root):
    for request in ("", SPECIALIZE):
        folder = root / ("requested" if request else "auto")
        src = source(folder, "lib", "provider", PROVIDER + request)
        lib = package(folder, src, "package")
        before = inventory(lib.parent)
        for t, names, result, body, error in callers():
            caller = f"-spec run({t}) -> {result}.\nrun({names}) -> {body}.\n"
            local = source(folder, "local", "client", PROVIDER + request + caller.replace("@", ""))
            client = source(folder, "front", "client", caller.replace("@", "provider:"))
            for flags in FLAGS:
                for route in ((local,), *routes(client, src, lib)):
                    dump = invoke(folder, "check", *route, *flags, "--dump-core", error=error)
                    if error:
                        continue
                    if flags:
                        assert "partial specialization disabled" in dump and "specialization partial" not in dump
                    else:
                        assert "specialization partial A=7" in dump, dump
                        assert dump.count("usage B requires Copy") >= 2, dump
                    if "@take" in body:
                        assert "result inferred unique from argument 1" in dump
                        assert "parameter 1 default borrow" in dump and "parameter 1 explicit borrow_mut" in dump
                    if request and "@select" in body:
                        assert "A=ebi:i32() | ebi:f64() requests=1 reused=1" in dump, dump
        assert before == inventory(lib.parent)
    print("PASS automatic, explicit, partial and fallback calls against source and checked packages")


if __name__ == "__main__":
    with TemporaryDirectory() as directory:
        for test in (shared, formats, identities, capabilities, permissions, forwarding, packages):
            test(Path(directory))
