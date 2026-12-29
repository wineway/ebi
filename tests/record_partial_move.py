"""Check single-field resource versions and the limits of static projection."""

from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable


EBI = executable(sys.argv[1])
CELL = "ebi_heap:cell(u32())"
UPDATE = "R := R#r{t = f(R#r.t)}"
TAKE = "ebi_heap:take(R#r.t)"
EXPLICIT = "#r{t = T0, other = Other} = R, T1 = f(T0), S = #r{t = T1, other = Other}"
PASS = f"-spec f(unique({CELL})) -> {CELL}.\nf(C) -> C."
UPDATE_CELL = f"""-spec f(unique({CELL})) -> {CELL}.
f(C) -> N = ebi_heap:load(C), ok = ebi_heap:store(C, N div 2 + 1), C."""


def source(body, *, reverse=False, function=UPDATE_CELL):
    fields = [f"t :: {CELL}", "other :: u32()"]
    if reverse:
        fields.reverse()
    return f"""-module(field_move).
-export([run/1]).
-record(r, {{{', '.join(fields)}}}).
{function}
-spec run(u32()) -> u32().
run(N) ->
    {{ok, C}} = heap:new(N),
    R = #r{{t = C, other = 7}},
    {body}.
"""


def check(text, error=None, site=None):
    path.write_text(text)
    proc = subprocess.run([EBI, "check", path, "--dump-core", "--dump-runtime"],
                          text=True, capture_output=True, timeout=30)
    if error is None:
        assert proc.returncode == 0, (text, proc.stderr)
        return proc.stdout
    assert proc.returncode == 1 and error in proc.stderr, (text, proc.stderr)
    if site:
        line = text[:text.rindex(site)].count("\n") + 1
        assert f"{path.name}:{line}:" in proc.stderr.splitlines()[0], (text, proc.stderr)
    return proc.stderr


def versions():
    for reverse in (False, True):
        check(source(f"{EXPLICIT}, 7 = S#r.other, ebi_heap:take(S#r.t)", reverse=reverse))
        dump = check(source(f"{UPDATE}, 7 = R#r.other, {TAKE}", reverse=reverse))
        assert "version-of=R" in dump and f"update=#r.t slot={1 + reverse}" in dump
        assert f"field=#r.other slot={2 - reverse}" in dump
        assert re.search(r"Move resource=1 value=\d+ field_move:f/1", dump)
        assert re.search(r"Acquire resource=2 value=\d+ field_move:f/1", dump)
        assert re.search(r"Move resource=2 value=\d+ ebi_heap:take", dump)
        check(source(f"Old = R, {EXPLICIT}, 7 = Old#r.other, ebi_heap:take(S#r.t)", reverse=reverse))
        check(source(f"Old = R, {UPDATE}, 7 = Old#r.other, {TAKE}", reverse=reverse))
        fresh = "S = R#r{t = f(R#r.t)}"
        check(source(f"{fresh}, 7 = R#r.other, 7 = S#r.other, ebi_heap:take(S#r.t)",
                     reverse=reverse))
        check(source(f"{fresh},\n    {TAKE}", reverse=reverse), "E_USE_AFTER_MOVE", TAKE)

    check(source(f"Alias = R#r.t, {UPDATE}, {TAKE}"))
    check(source(f"_EbiRecord1 = N, {UPDATE}, {UPDATE}, N = _EbiRecord1, {TAKE}"))
    check(source(f"maybe {UPDATE}, {TAKE} end"))
    for old in ("Old#r.t", "C", "Alias"):
        for function in (PASS, UPDATE_CELL):
            check(source(f"Old = R, Alias = R#r.t, {UPDATE},\n    ebi_heap:load({old})",
                         function=function), "E_USE_AFTER_MOVE", f"load({old})")
    for expr in ("Whole = Old", "7 = erlang:element(3, Old)", "#r{other = 7} = Old",
                 "7 = erlang:element(2 + N rem 2, Old)"):
        check(source(f"Old = R, {UPDATE},\n    {expr}, {TAKE}"), "E_USE_AFTER_MOVE", expr)
    check(source(f"Parent = {{outer, R}}, {UPDATE},\n    Copy = Parent, {TAKE}"),
          "E_USE_AFTER_MOVE", "Copy = Parent")
    check(source(f"{EXPLICIT}, ebi_heap:take(T1),\n    ebi_heap:take(S#r.t)"),
          "E_USE_AFTER_MOVE", "take(S#r.t)")


def closure_projections():
    # A delayed pattern, a whole alias or a handwritten element needs
    # the old root at invocation. The plain record projection does not.
    for body in ("Old, 7", "A = Old, A#r.other", "#r{other = Z} = Old, Z",
                 "case Old of #r{other = Z} -> Z end", "element(3, Old)"):
        create = f"F = fun() -> {body} end"
        check(source(f"Old = R, {create}, {UPDATE}, 7 = F(), {TAKE}"), "E_USE_AFTER_MOVE")
        check(source(f"Old = R, {create}, 7 = F(), {UPDATE}, {TAKE}"))
    plain = "F = fun() -> Old#r.other end"
    for prefix in (f"{plain}, {UPDATE}", f"{UPDATE}, {plain}"):
        check(source(f"Old = R, {prefix}, 7 = F(), {TAKE}"))

    # The field's function type alone cannot tell whether this is a
    # plain value, a loan or a transfer of a captured resource.
    for body in ("N", "ebi_heap:take(D)", "ebi_heap:load(D)"):
        text = source(f"Old = R, {UPDATE}, F = Old#r.other, F()")
        text = text.replace("other :: u32()", "other :: fun(() -> u32())")
        text = text.replace("R = #r", "{ok, D} = heap:new(N), R = #r")
        text = text.replace("other = 7", f"other = fun() -> {body} end")
        check(text, None if body == "N" else "E_USE_AFTER_MOVE")
        check(text.replace("F = Old#r.other", "F = R#r.other"))


def invalid_versions():
    for prefix, rhs, why in (
        ("{ok, D} = heap:new(N)", "R#r{t = f(D)}", "consume the previous field"),
        ("Q = R", "Q#r{t = f(Q#r.t)}", "update base"),
        ("Q = R", "R#r{t = f(Q#r.t)}", "consume the previous field"),
        ("Alias = R#r.t", "R#r{t = f(Alias)}", "passed explicitly"),
        ("Old = R", "R#r{t = f(erlang:element(2, R))}", "consume the previous field"),
    ):
        msg = check(source(f"{prefix},\n    R := {rhs}, {TAKE}"), "E_RESOURCE_VERSION: #r.t", ":=")
        assert why in msg and "resource acquired from ebi_heap:alloc" in msg, msg

    for rhs in ("begin R#r{t = f(R#r.t)} end", "R#r{t = R#r.t}", "R#r{other = 9}",
                "R#r{t = f(R#r.t), other = 9}", "R#r{t = f(f(C))}"):
        check(source(f"R := {rhs}, {TAKE}"), "E_RESOURCE_VERSION", ":=")
    check(source(f"R := R#r{{t = f(R#r.t), t = C}}, {TAKE}"), "E_RECORD_FIELD: repeated", ":=")
    for expr in ("ebi_heap:store(R#r.t, N)", "R#r.t + 1"):
        check(source(f"R := R#r{{t = {expr}}}, {TAKE}"), "type mismatch", expr)
    mismatch = source(f"R := R#r{{t = f(R#q.t)}}, {TAKE}")
    mismatch = mismatch.replace("-record(r,", f"-record(q, {{t :: {CELL}, other :: u32()}}).\n-record(r,")
    check(mismatch, "type mismatch", ":=")
    pair = source(f"{UPDATE}, {TAKE}").replace("other :: u32()", f"other :: {CELL}")
    check(pair.replace("other = 7", "other = C"), "E_DUPLICATE_OWNER", "other = C")
    pair = pair.replace("R = #r", "{ok, D} = heap:new(N), R = #r").replace("other = 7", "other = D")
    check(pair)
    check(pair.replace(UPDATE, "Old = R, " + UPDATE).replace(TAKE, "ebi_heap:take(Old#r.other)"),
          "E_USE_AFTER_MOVE", "take(Old#r.other)")
    check(pair.replace(TAKE, "ebi_heap:take(D), ebi_heap:take(R#r.other)"),
          "E_USE_AFTER_MOVE", "take(R#r.other)")
    steal = f"-spec steal(unique({CELL}), unique({CELL})) -> {CELL}.\nsteal(A, _) -> A."
    check(pair.replace(UPDATE_CELL, steal).replace("f(R#r.t)", "steal(R#r.t, D)"),
          "E_USE_AFTER_MOVE", ":=")


def composition():
    for helper in (PASS, UPDATE_CELL):
        text = source(f"R := R#r{{t = f(f(R#r.t))}}, {TAKE}", function=helper)
        dump = check(text)
        assert re.search(r"cleanup operand .*exit=exception .*path=root", dump)
        check(text.replace(TAKE, "ebi_heap:take(C)"), "E_USE_AFTER_MOVE", "take(C)")
    nested = source(f"""X = #x{{r = R, keep = 8}},
    P = X#x.r,
    X := X#x{{r = P#r{{t = f(P#r.t)}}}},
    7 = X#x.r#r.other, 8 = X#x.keep,
    ebi_heap:take(X#x.r#r.t)""")
    nested = nested.replace(UPDATE_CELL, "-record(x, {r :: #r{}, keep :: u32()}).\n" + UPDATE_CELL)
    check(nested)
    for rhs in ("R", "R#r{other = N}", "erlang:element(2, X)"):
        check(nested.replace("P = X#x.r", "P = " + rhs), "intermediate binding", "X :=")
    check(nested.replace("P = X#x.r", "P = X#x.r, Q = P").replace("f(P#r.t)", "f(Q#r.t)"),
          "consume the previous field", "X :=")
    check(nested.replace("X#x.r#r.t)", "P#r.t)"), "E_USE_AFTER_MOVE", "take(P#r.t)")
    check(nested.replace("X :=", "P := P#r{t = f(P#r.t)}, X :="),
          "E_USE_AFTER_MOVE", "X :=")


def adjacent():
    text = """-module(field_move).
-type cell() :: ebi_heap:cell(u32()).
-record(r, {t :: cell(), other :: u32()}).
-record(x, {left :: #r{}, right :: #r{}}).
-spec f(unique(cell())) -> cell().
f(C) -> N = ebi_heap:load(C), ok = ebi_heap:store(C,N div 2 + 1), C.
-export([run/1]).
-spec run(u32()) -> u32().
run(N) ->
    {ok,C} = heap:new(N),
    {ok,D} = heap:new(N),
    X = #x{left=#r{t=C,other=7}, right=#r{t=D,other=8}},
    Old = X,
    L = X#x.left,
    Q = X#x.right,
    X := X#x{left = L#r{t = f(L#r.t)}},
    R = X#x.right,
    X := X#x{right = R#r{t = f(R#r.t)}},
    #x{left=Left,right=Right} = X,
    7 = Old#x.left#r.other, 8 = Old#x.right#r.other,
    V = ebi_heap:take(Left#r.t),
    V = ebi_heap:take(Right#r.t), V.
"""
    check(text)
    for value in ("Saved = Old#x.left", "N = ebi_heap:load(Old#x.left#r.t)",
                  "N = ebi_heap:load(Q#r.t)", "7 = erlang:element(3, Old#x.left)",
                  "7 = (erlang:element(2, Old))#r.other"):
        check(text.replace("7 = Old#x.left#r.other", value), "E_USE_AFTER_MOVE", value)
    # An intermediate projection of another field or an older version
    # cannot stand in for the checked path even when the values alias.
    check(text.replace("R#r{t = f(R#r.t)}", "Q#r{t = f(Q#r.t)}"),
          "intermediate binding", "right = Q#r")
    check(text.replace("L#r{t = f(L#r.t)}", "Q#r{t = f(Q#r.t)}"),
          "intermediate binding", "left = Q#r")
    check(text.replace("take(Left#r.t)", "take(L#r.t)"), "E_USE_AFTER_MOVE", "take(L#r.t)")


def permissions():
    check(source(f"{UPDATE}, {TAKE}", function=PASS.replace(f"unique({CELL})", CELL)),
          "E_PERMISSION", "f(C) -> C")
    for mode in ("#r{}", "borrow(#r{})", "borrow_mut(#r{})", "unique(#r{})"):
        text = f"""-module(field_move).
-export_ebi([run/1]).
-record(r, {{t :: {CELL}, other :: u32()}}).
{PASS}
-spec run({mode}) -> u32().
run(R) -> {UPDATE}, {TAKE}.
"""
        check(text, None if mode == "unique(#r{})" else "E_PERMISSION", ":=")
    for types, args, expected in (
        (f"u32(), unique({CELL})", "ebi_heap:load(C), R#r.t", None),
        (f"unique({CELL}), u32()", "R#r.t, ebi_heap:load(C)", "E_BORROW_CONFLICT"),
        (f"unique({CELL}), unique({CELL})", "R#r.t, C", "E_BORROW_CONFLICT"),
    ):
        params = "_, C" if types.startswith("u32") else "C, _"
        helper = f"-spec f({types}) -> {CELL}.\nf({params}) -> C."
        check(source(f"R := R#r{{t = f({args})}}, {TAKE}", function=helper), expected, ":=")


def buffers():
    template = """-module(field_move).
-ebi([arena]).
-export([run/0]).
-record(r, {t :: buffer(), other :: u32()}).
-spec f(unique(buffer())) -> buffer().
f(B) -> B.
-spec run() -> u8().
run() ->
    {ok, B} = ebi_mem:alloc(1),
    R = #r{t = B, other = 7},
    BODY,
    {ok, S} = ebi_slice:checked_sub(R#r.t, 0, 1),
    ebi_slice:get(S, 0).
"""
    loan = "{ok, View} = ebi_slice:checked_sub(R#r.t, 0, 1)"
    use = "0 = ebi_slice:get(View, 0)"
    check(template.replace("BODY", f"{loan}, {use}, {UPDATE}"))
    check(template.replace("BODY", f"{loan}, {UPDATE}, {use}"), "E_BORROW_CONFLICT", ":=")
    text = template.replace("BODY", UPDATE)
    check(text.replace("ebi_mem:alloc", "heap:alloc"), "E_UNINITIALIZED", "checked_sub")
    arena = text.replace("run() ->\n", "run() -> arena 1 of A -> maybe\n")
    arena = arena.replace("ebi_mem:alloc(1)", "arena:zalloc(A, 1)").replace("(S, 0).", "(S, 0) end end.")
    check(arena.replace("-> u8().", "-> u8() | {error,atom()}."), "E_PERMISSION", ":=")


def plain_record():
    check("""-module(field_move).
-export([run/0]).
-record(r, {t :: integer(), other :: u32()}).
-spec f(integer()) -> integer().
f(N) -> N - 40.
-spec run() -> integer().
run() ->
    R = #r{t = 82, other = 7}, Old = R,
    R := R#r{t = f(R#r.t)}, 82 = Old#r.t, 7 = R#r.other, R#r.t.
""")


def selected_owners():
    prefix = """{ok,D} = heap:new(N),
    case N of
        0 -> R = #r{t = C, other = 7}, ok;
        _ -> R = #r{t = D, other = 7}, ok
    end"""
    for function in (PASS, UPDATE_CELL):
        text = source(f"Old = R, {UPDATE}, 7 = Old#r.other, {TAKE}", function=function)
        text = text.replace("R = #r{t = C, other = 7}", prefix)
        check(text)
        for stale in ("C", "D", "Old#r.t"):
            check(text.replace(TAKE, f"ebi_heap:take({stale})"), "E_USE_AFTER_MOVE")
        check(text.replace(UPDATE, "R := R#r{t = f(C)}"), "E_RESOURCE_VERSION")


def joined_cells():
    # A fresh unique cell and a helper's plain return can have the same
    # storage. Local modes can also survive a join as distinct alternatives.
    # Keep each path's permissions when identifying the common payload.
    template = """-module(field_move).
-type cell() :: ebi_heap:cell(u32()).
-export_ebi([run/3]).
-spec run(boolean(), FIRST, SECOND) -> u32().
run(B, C, D) ->
    X = case B of true -> C; false -> D end,
    BODY.
"""
    actions = ("ebi_heap:load(X)", "ok = ebi_heap:store(X, 3), ebi_heap:load(X)",
               "ebi_heap:take(X)")
    owner, local = "unique(cell())", "local(cell())"
    permission = "E_PERMISSION"
    read_only = (None, permission, permission)
    incompatible = ("E_HEAP_CELL",) * 3
    for left, right, results in (
        (owner, "cell()", read_only),
        (owner, "borrow(cell())", read_only),
        (owner, "borrow_mut(cell())", (None, None, permission)),
        (owner, owner, (None, None, None)),
        (local, "borrow(local(cell()))", read_only),
        (owner, "unique(ebi_heap:cell(u8()))", incompatible),
        (owner, "unique(buffer())", incompatible),
        (owner, "u32()", incompatible),
    ):
        for first, second in sorted({(left, right), (right, left)}):
            src = template.replace("FIRST", first).replace("SECOND", second)
            for action, error in zip(actions, results, strict=True):
                check(src.replace("BODY", action), error, action)


def conditional_match():
    for template in ("maybe {}, 1 end", "{}, 1"):
        for expression in ("V", "f(R#r.t)", "unknown(Unknown)"):
            rhs = f"R := R#r{{t ?= {expression}}}"
            check(source(template.format(rhs)), "expected '=', found '?='", "?=")
    check(source("maybe C1 ?= f(R#r.t), ebi_heap:take(C1) end"))
    check(source("maybe {ok, T} ?= {ok, f(R#r.t)}, ebi_heap:take(T) end"))
    src = (Path(__file__).with_name("record_moves") / "payload.ebi").read_text()
    src = src.replace("-module(payload)", "-module(field_move)")
    check(src)
    check(src.replace("7 = Next#r.other", "7 = ebi_heap:load(C)"),
          "E_USE_AFTER_MOVE", "7 = ebi_heap:load(C)")
    check(src.replace("{error, Bad} -> ebi_heap:take(Bad)",
                      "{error, Bad} -> ebi_heap:take(Bad), ebi_heap:take(Bad)"),
          "E_USE_AFTER_MOVE")
    check(src.replace("Next = #r{t = X", "Next = #r{t = N"), "type mismatch", "Next = #r{t = N")
    check(src.replace("{ok, u32()} | {error, cell()}", "{ok, u32()}"), "type mismatch")
    check(src.replace("Next = F(T)", "Next = F(T), F(Next)"), "E_ONCE")
    check(src.replace("F(X1).", "F(X0)."), "E_USE_AFTER_MOVE", "F(X0).")
    check(src.replace("twice(fun((unique(cell())) -> cell()),",
                      "twice(once(fun((unique(cell())) -> cell())),"),
          "E_ONCE", "F(X1).")
    check(src.replace("on_t(unique(#r{})", "on_t(borrow(#r{})"), "E_PERMISSION")
    check(src.replace("7 = R1#r.other", "7 = ebi_heap:load(R#r.t)"), "E_USE_AFTER_MOVE")
    check(src.replace(
        "Bad -> Bad", "Bad -> ebi_heap:load(C), Bad"), "E_USE_AFTER_MOVE", "load(C), Bad")


with TemporaryDirectory(prefix="ebi-field-move-") as tmp:
    path = Path(tmp) / "field_move.ebi"
    versions()
    closure_projections()
    invalid_versions()
    composition()
    adjacent()
    permissions()
    buffers()
    plain_record()
    selected_owners()
    joined_cells()
    conditional_match()
