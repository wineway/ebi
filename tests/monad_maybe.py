"""PM25, PM26, PM29. Select one named Monad per lexical maybe layer."""

from itertools import permutations
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable
from monad_fixtures import MONAD, RESULT


EBI = executable(sys.argv[1])
BASE = RESULT.replace("-export(", "-export_ebi(")
CAPABLE = BASE.replace("bind/2]", "bind/2, fail/1]") + """
-spec fail(atom()) -> result(A).
fail(Reason) -> {error, Reason}.
"""
HEADER = """-module(step).
-export([run/1]).
-record(r, {t :: i32(), other :: i32()}).
-spec fetch(i32()) -> result:result(i32()).
fetch(0) -> {error, missing};
fetch(N) -> {ok, N}.
-spec save(i32()) -> result:result(boolean()).
save(X) -> {ok, X > 0}.
-spec pair(i32()) -> result:result({i32(), i32()}).
pair(X) -> {ok, {X, X}}.
-spec other(i32()) -> second:result(i32()).
other(I) -> {ok, I}.
-spec valid(i32()) -> boolean().
valid(I) -> I =/= 0.
"""
LIBRARY = """-module(chain).
-export_ebi([forward/2]).
-spec choose(M(i32()), fun((i32()) -> M(B))) -> M(B) when M :: monad().
choose(X, F) ->
    maybe Y <- X, true ?= Y > 0, F(Y) end.
-spec forward(N(i32()), fun((i32()) -> N(B))) -> N(B) when N :: monad().
forward(X, F) -> choose(X, F).
"""
PRODUCERS = """-spec wrap(T) -> M(T) when M :: monad().
wrap(X) -> M:pure(X).
-spec pass(M(T)) -> M(T) when M :: monad().
pass(X) -> X.
-spec same(T) -> T.
same(X) -> X.
-spec first({T, U}) -> T.
first({X, _}) -> X.
-spec choose(T, U) -> U.
choose(_, X) -> X.
-spec from(fun(() -> T)) -> T.
from(F) -> F().
-spec boxed(M(A)) -> {boxed,M(A)} when M :: monad().
boxed(X) -> {boxed,X}.
-spec apply_to(fun((A) -> B), A) -> B.
apply_to(F, X) -> F(X).
-spec layered(i32()) -> result:result(result:result(i32())).
layered(X) -> {ok,fetch(X)}.
-spec extract(result:result(T)) -> T.
extract({ok,X}) -> X;
extract({error,Why}) -> error(Why).
-spec head([T]) -> T.
head([X|_]) -> X;
head([]) -> error(empty).
"""


def run(file, *options, error=None):
    process = subprocess.run([EBI, "check", file, *options], text=True, capture_output=True,
                             timeout=30)
    if error is None:
        assert process.returncode == 0, (file.read_text(), process.stderr)
        return process.stdout
    assert process.returncode == 1 and error in process.stderr, (file.read_text(), process.stderr)
    return process.stderr


def step(body, error=None, *, output="result:result(boolean())", extra="", args=()):
    source = root / "step.ebi"
    source.write_text(HEADER + extra + f"-spec run(i32()) -> {output}.\nrun(I) ->\n    {body}.\n")
    result = run(source, "--dump-runtime", *args, error=error)
    if error:
        return result
    return result.split("  function step:run/1 ", 1)[1].split("\n  function ", 1)[0]


def selection():
    for op in ("?=", "<-"):
        for body in (f"X {op} fetch(I), save(X)",
                     f"Y <- I, X {op} fetch(Y), save(X)",
                     f"X {op} fetch(I), Y <- X, save(Y)",
                     f"X {op} fetch(I), X ?= X, save(X)",
                     f"{{A, B}} {op} pair(I), save(A)",
                     f"I {op} fetch(I), save(I)" if op == "<-" else
                     f"X {op} fetch(I), X := X, save(X)"):
            dump = step(f"maybe {body} end")
            assert dump.count(" lambda ") == 1 and "call fail" not in dump, dump
    for op in ("?=", "<-"):
        step(f"maybe X {op} fetch(I) end", "E_MONAD_TAIL")
        step(f"maybe X {op} fetch(I), true ?= valid(X) end", "E_MONAD_TAIL")
        step(f"maybe X {op} fetch(I), X end", "E_MONAD_RESULT", output="i32()")
        step(f"maybe X {op} fetch(I), Y <- other(X), save(Y) end", "E_HKT_MISMATCH")
        step(f"maybe X {op} fetch(I), other(X) end", "E_HKT_MISMATCH")
        step(f"maybe X {op} fetch(I), save(X) end", "E_HKT_MISMATCH",
             output="second:result(boolean())")
    step("maybe {ok, X} ?= fetch(I), save(X) end", "incompatible pattern")
    step("maybe X <- I, X end", "E_MONAD_CONTEXT", output="i32()")
    step("maybe X <- I, save(X) end", "E_MONAD_CONTEXT")
    step("maybe X <- {ok, I}, save(I) end", "E_MONAD_CONTEXT")
    step("maybe fetch(I), X <- I, save(X) end", "E_MONAD_CONTEXT")
    step("maybe X <- I, Y = fetch(X), save(I) end", "E_MONAD_CONTEXT")
    plain = step("maybe true ?= valid(I), save(I) end", output="false | result:result(boolean())")
    assert "lambda" not in plain and "case maybe" in plain
    step("maybe {ok, X} ?= {ok, I} end", output="{ok, i32()}")
    step("maybe X <- fetch(I), Y = maybe Z <- X, Z end, save(Y) end", "E_MONAD_CONTEXT")
    step("maybe X <- fetch(I), Y = maybe Z ?= X, Z end, save(Y) end")
    step("maybe X <- fetch(I), save(X) end, X", "unbound variable X")
    step("maybe X <- fetch(I), F = fun() -> I := X, I end, save(F()) end",
         "E_VERSION_BINDING")
    step("maybe X <- fetch(I), I := X, save(I) end")
    step("maybe X <- fetch(I), [Y || Y <- [X]], save(X) end")
    step("maybe X <- nested(I), Y <- X, save(Y) end", extra="""
-spec nested(i32()) -> result:result(result:result(i32())).
nested(I) -> {ok, fetch(I)}.
""")
    step("maybe X <- case I of 0 -> fetch(I); _ -> other(I) end, save(X) end",
         "E_HKT_MISMATCH")


def fields():
    r = "R = #r{t = I, other = 2}, "
    bind = "R := R#r{t <- fetch(R#r.t)}"
    plain = "R := R#r{t <- R#r.t}"
    for body in (bind, "X <- fetch(I), " + plain, plain + ", X <- fetch(I)",
                 "X <- I, " + bind):
        dump = step(r + f"maybe {body}, save(R#r.t) end")
        assert dump.count(" lambda ") == 1, dump
    step(r + f"maybe {plain}, save(R#r.t) end", "E_MONAD_CONTEXT")
    step(r + f"maybe {bind}, X <- other(I), save(X) end", "E_HKT_MISMATCH")
    step(r + f"maybe true ?= valid(I), {bind}, save(R#r.t) end", "E_MONAD_FAIL")
    step(r + bind + ", save(I)", "E_MAYBE_FIELD")
    for bad in ("R#r{t <- I}", "R := #r{t <- I}", "R := R#r{t <- I, other = I}",
                "S := R#r{t <- I}", "S = R#r{t <- I}"):
        step(r + f"maybe {bad}, save(I) end", "E_MAYBE_FIELD")
    step(r + "maybe R := R#r{t ?= I}, save(I) end", "expected '=', found '?='")
    step(r + "maybe R := R#r{t <- save(I)}, save(I) end", "expected")


def pattern_reads():
    # A key or size is a read, including when the corresponding value
    # position introduces a fresh variable with the very same spelling.
    for body in ("#{K := K} <- #{a => I}, Y <- fetch(K), save(Y)",
                 "Y <- fetch(I), #{K := K} <- #{a => Y}, save(K)"):
        dump = step(f"K = a, maybe {body} end")
        assert dump.count("var K :: a") == 2 and dump.count("var K$") == 2, dump
    step("maybe #{K := K} <- #{a => I}, Y <- fetch(K), save(Y) end", "unbound variable K")
    step("maybe <<X:K>> <- <<1>>, Y <- fetch(I), save(Y) end", "unbound variable K")
    result.write_text(CAPABLE)
    dump = step("K = 8, maybe <<K:K>> <- <<1>>, Y <- fetch(I), save(Y) end")
    assert dump.count("var K :: 8") == 2 and dump.count("var K$") == 1, dump
    assert dump.count("atom pattern_mismatch") == 1, dump
    result.write_text(BASE)


def skipped_steps():
    # Selecting a layer is static, including steps on a discarded edge.
    # Checking that edge must not cause the producer or its bind to run.
    suffixes = (
        "X <- begin fetch(I) end, save(X)",
        "X <- case I of 0 -> fetch(1); _ -> fetch(I) end, save(X)",
        "case I of 0 -> V = fetch(1), ok; _ -> V = fetch(I), ok end, X <- V, save(X)",
        "case I of 0 -> throw(missing); _ -> V = fetch(I) end, X <- V, save(X)",
        "X <- if I == 0 -> exit(missing); true -> fetch(I) end, save(X)",
        "X <- try fetch(I) catch _:_ -> erlang:error(missing, []) end, save(X)",
        "if I == 0 -> V = fetch(1); true -> V = fetch(I) end, X <- V, save(X)",
        "begin V = fetch(I), ok end, X <- V, save(X)",
        "X <- try V = fetch(I), I of _ -> V after I end, save(X)",
        "{A,B} = {fetch(I),I}, X <- A, save(X)",
        "X <- element(1, {fetch(I),other(I)}), save(X)",
        "X ?= element(1+1, {other(I),fetch(I)}), save(X)",
        "K = abs(-2), X <- element(K, {other(I),fetch(I)}), save(X)",
        "X <- element(length([I,I]), {other(I),fetch(I)}), save(X)",
        "X <- element(tuple_size({I,I}), {other(I),fetch(I)}), save(X)",
        "K = 2*3, X ?= map_get(K div 2, #{2 => other(I),3 => fetch(I)}), save(X)",
        "X <- map_get(2-1, #{1 => fetch(I)}), save(X)",
        "M = #{a => fetch(I),b => other(I)}, #{a := T} = M, X <- T, save(X)",
        "K = a, #{K := K} <- #{a => fetch(I)}, X <- K, save(X)",
        "M = #{1 => other(I)}, M := M#{1 := fetch(I)}, X ?= map_get(1,M), save(X)",
        "X <- case #{a => fetch(I)} of #{a := T} -> T end, save(X)",
        "R = #r{t=I,other=2}, M = #{a => fetch(I)}, R := R#r{t <- map_get(a,M)}, save(R#r.t)",
        "X <- hd([fetch(I)]), save(X)",
        "X <- wrap(I), save(X)",
        "F = fun fetch/1, X <- F(I), save(X)",
        "F = fun same/1, X <- F(fetch(I)), save(X)",
        "F = fun() -> fetch(I) end, X <- F(), save(X)",
        "X <- from(fun() -> fetch(I) end), save(X)",
        "X <- first({fetch(I), other(I)}), save(X)",
        "X <- choose(other(I), wrap(I)), save(X)",
        "X <- pass(same(fetch(I))), save(X)",
        "{boxed,V} = boxed(fetch(I)), X ?= V, save(X)",
        "X <- element(2,boxed(same(fetch(I)))), save(X)",
        "X <- apply_to(fun(V) -> V end, fetch(I)), save(X)",
        "X <- apply_to(fun({A,_}) -> A end, {fetch(I),other(I)}), save(X)",
        "X <- head([fetch(I)]), save(X)",
        "F = fun extract/1, X <- F(layered(I)), save(X)",
        "X <- apply_to(fun({ok,V}) -> V end, layered(I)), save(X)",
        "X <- extract({ok,fetch(I)}), save(X)",
        "X <- try fetch(I) after I end, save(X)",
        "X <- maybe Y ?= fetch(I), fetch(Y) end, save(X)",
        "X <- maybe {Y,_} ?= {I,I}, fetch(Y) end, save(X)",
        "R = #r{t=I,other=2}, case I of 0 -> V = fetch(1); _ -> V = fetch(I) end, "
        "R := R#r{t <- V}, save(R#r.t)",
        "R = #r{t=I,other=2}, R := R#r{t <- begin fetch(R#r.t) end}, save(R#r.t)",
        "R = #r{t=I,other=2}, R := R#r{t <- same(fetch(R#r.t))}, save(R#r.t)",
        "R = #r{t=I,other=2}, R := R#r{t <- element(2,boxed(fetch(R#r.t)))}, save(R#r.t)",
    )
    for suffix in suffixes:
        text = "maybe true ?= false, " + suffix + " end"
        step(text, "E_MONAD_FAIL", extra=PRODUCERS)
        result.write_text(CAPABLE)
        dump = step(text, extra=PRODUCERS)
        assert dump.count("atom pattern_mismatch") == 1, dump
        assert " lambda " not in dump and "call fetch" not in dump and "call wrap" not in dump, dump
        result.write_text(BASE)
    step("maybe true ?= false, X <- begin fetch(I) end, Y <- other(X), save(Y) end",
         "E_HKT_MISMATCH")
    step("maybe true ?= false, case I of 0 -> V = fetch(1); _ -> V = other(I) end, "
         "X <- V, save(X) end", "E_HKT_MISMATCH")
    for index in ("2", "1+1", "max(1,2)", "1 bsl 1", "6 div 3"):
        step(f"maybe true ?= false, X <- element({index}, {{fetch(I),other(I)}}), save(X) end",
             "E_HKT_MISMATCH")
    step("maybe true ?= false, X <- map_get(a,#{a => fetch(I),a => other(I)}), save(X) end",
         "E_HKT_MISMATCH")
    step("maybe true ?= false, X <- map_get(a,#{a => fetch(I),a => I}), save(X) end",
         "E_MONAD_CONTEXT", output="false | result:result(boolean())")
    # A name missing from one branch and an inner ordinary maybe with a
    # distinct failure alternative cannot supply a named result type.
    step("maybe true ?= false, case I of 0 -> V = fetch(I); _ -> I end, X <- V, save(X) end",
         "E_MONAD_CONTEXT", output="false | result:result(boolean())")
    step("maybe true ?= false, X ?= maybe true ?= valid(I), fetch(I) end, save(I) end",
         output="false | result:result(boolean())")
    step("maybe true ?= false, X <- pass(same(other(I))), save(X) end",
         "E_HKT_MISMATCH", extra=PRODUCERS)
    step("maybe true ?= false, X <- from(fun() -> other(I) end), save(X) end",
         "E_HKT_MISMATCH", extra=PRODUCERS)
    for rhs in ("begin wrap(I) end", "case I of 0 -> wrap(1); _ -> wrap(I) end",
                "case I of 0 -> wrap(1); _ -> fetch(I) end", "try wrap(I) after I end",
                "same(wrap(I))", "first({wrap(I), other(I)})"):
        dump = step(f"maybe X <- {rhs}, save(X) end", extra=PRODUCERS)
        assert dump.count(" lambda ") == 1, dump
    for rhs in ("element(2,boxed(fetch(I)))", "head([fetch(I)])", "extract({ok,fetch(I)})",
                "apply_to(fun(V) -> V end, fetch(I))",
                "apply_to(fun({A,_}) -> A end, {fetch(I),other(I)})"):
        dump = step(f"maybe X <- {rhs}, save(X) end", extra=PRODUCERS)
        assert dump.count("call fetch") == 1 and dump.count("call result:") == 1, dump
        step(f"maybe true ?= false, X <- {rhs.replace('fetch', 'other')}, save(X) end",
             "E_HKT_MISMATCH", extra=PRODUCERS)
    for rhs in ("apply_to(fun({ok,V}) -> V end, layered(I))", "extract(layered(I))"):
        dump = step(f"maybe X <- {rhs}, save(X) end", extra=PRODUCERS)
        assert dump.count("call layered") == 1 and dump.count("call result:") == 1, dump
    step("maybe true ?= false, X <- apply_to(fun(_) -> I end, fetch(I)), save(X) end",
         "E_MONAD_CONTEXT", output="false | result:result(boolean())", extra=PRODUCERS)
    # The assignment hides the expected result. Later step declarations
    # can select the named receiver for an earlier generic producer.
    for rhs in ("case I of 0 -> wrap(X); _ -> fetch(X) end", "same(fetch(X))",
                "choose(other(X), fetch(X))", "pass(same(fetch(X)))",
                "from(fun() -> fetch(X) end)"):
        dump = step(f"R = maybe X <- wrap(I), Y <- {rhs}, save(Y) end, R", extra=PRODUCERS)
        assert dump.count(" lambda ") == 2 + rhs.startswith("from"), dump
    # An argument or discarded statement does not select a receiver.
    step("maybe X <- begin fetch(I), I end, save(X) end", "E_MONAD_CONTEXT")
    step("maybe X <- choose(fetch(I), I), save(X) end", "E_MONAD_CONTEXT", extra=PRODUCERS)
    step("R = fetch(I), maybe F = fun(R) -> R end, X <- F(I), save(X) end", "E_MONAD_CONTEXT")
    step("maybe X <- begin wrap(I), fetch(I) end, save(X) end", "E_HKT_AMBIGUOUS", extra=PRODUCERS)
    step("maybe X <- first({I, wrap(I)}), save(X) end", "E_HKT_AMBIGUOUS", extra=PRODUCERS)
    for op in ("?=", "<-"):
        step(f"maybe true ?= false, X {op} wrap(I), save(X) end",
             "E_HKT_AMBIGUOUS", output="false | result:result(boolean())", extra=PRODUCERS)


def projected_receivers():
    # Equal runtime shapes can call different operations. Check both
    # branch orders and projections with reordered fields and alternatives.
    option = (Path(__file__).parent / "variants/bind_option.ebi").read_text()
    for name in ("left", "right"):
        (root / f"{name}.ebi").write_text(option.replace("bind_option", name))

    src = root / "join_step.ebi"

    def project(first, second, rhs, *, skipped=False, error="E_HKT_MISMATCH"):
        for yes, no in (("C", "D"), ("D", "C")):
            previous = "true ?= false, " if skipped else ""
            src.write_text(f"""-module(join_step).
-export_ebi([run/3]).
-spec run(boolean(), {first}, {second}) -> left:option(u32()).
run(B,C,D) ->
    V = case B of true -> {yes}; false -> {no} end,
    maybe {previous}X ?= {rhs}, left:pure(X) end.
""")
            return_text = run(src, "--dump-runtime", error=error)
            if error is None:
                assert "call left:" in return_text, return_text
            elif error == "E_HKT_MISMATCH":
                assert "left:option" in return_text and "right:option" in return_text, return_text

    left, right = ("left:option(u32())", "right:option(u32())")
    load = "ebi_heap:load(V)"
    cell = "ebi_heap:cell({})"
    for template, rhs in (
        ("{}", "V"), ("{{tag,{}}}", "element(2,V)"), ("[{}]", "hd(V)"),
        ("#{{a := {}}}", "map_get(a,V)"),
        ("fun(() -> {})", "V()"), (cell, load), ("borrow(" + cell + ")", load),
        ("unique(" + cell + ")", "ebi_heap:take(V)"),
        ("ebi_heap:cell({{u32(),{}}})", "element(2,ebi_heap:load(V))"),
        ("ebi_heap:cell({{tag,{}}} | missing)",
         "case ebi_heap:load(V) of {tag,Q} -> Q; missing -> left:pure(1) end"),
        ("ebi_heap:cell(left:option({}))",
         "case ebi_heap:load(V) of {ok,Q} -> Q; none -> left:pure(1) end"),
    ):
        project(template.format(left), template.format(right), rhs)
    project(cell.format(left), "unique(" + cell.format(right) + ")", load)
    project(cell.format(left), cell.format(right), load, skipped=True)
    project(cell.format(left), cell.format(left), load, skipped=True, error="E_MONAD_FAIL")
    project(cell.format(left), cell.format(left), load, error=None)
    owner = "unique(" + cell.format(left) + ")"
    project(owner, owner, "ebi_heap:take(V)", skipped=True, error="E_MONAD_FAIL")
    a = "#{a := " + left + ", b := " + left + "}"
    b = "#{b := " + left + ", a := " + right + "}"
    project(a, b, "map_get(a,V)")
    project(a, b, "map_get(b,V)", error=None)
    # The named argument of the selected alternative can be buried
    # in a sum whose other arms and declaration order differ.
    field = "case element(2,V) of {tag,Q} -> Q; {n,I} -> left:pure(I) end"
    project("{box,{tag," + left + "}|{n,u32()}}",
            "{box,{n,u32()}|{tag," + right + "}}", field)

    # The first binary join may see only a named and an anonymous arm.
    # Keep that origin for the outer join without selecting it yet.
    plain = "none | {ok,u32()}"
    for shape, projection in (
        ("{}", "V"), ("{{tag,{}}}", "element(2,V)"), ("[{}]", "hd(V)"),
        ("#{{a := {}}}", "map_get(a,V)"), ("fun(() -> {})", "V()"),
        (cell, load), ("ebi_heap:cell({{u32(),{}}})", "element(2,ebi_heap:load(V))"),
    ):
        types = ", ".join(shape.format(t) for t in (left, right, plain))

        def check_join(choice, pattern, error=None):
            src.write_text(f"""-module(join_step).
-export_ebi([run/4]).
-spec run(a | b | c, {types}) -> left:option(u32()).
run(K,L,R,P) ->
    V = {choice},
    maybe {pattern} ?= {projection}, left:pure(X) end.
""")
            dump = run(src, "--dump-runtime", error=error)
            if error:
                assert "left:option" in dump and "right:option" in dump, dump
            else:
                body = dump.split("  function join_step:run/4 ", 1)[1].split("\n  function ", 1)[0]
                assert (" lambda " in body) == (pattern == "X"), body

        for x, y, z in permutations("LRP"):
            check_join(f"case K of a -> {x}; b -> {y}; c -> {z} end", "X", "E_HKT_MISMATCH")
            check_join(f"case K of a -> {x}; _ -> case K of b -> {y}; c -> {z} end end",
                       "X", "E_HKT_MISMATCH")
        for x, y, z in ("LLP", "LPL", "PLL", "LLL"):
            check_join(f"case K of a -> {x}; _ -> case K of b -> {y}; c -> {z} end end",
                       "X" if x == y == z else "{ok,X}")

    # The receiver decision must already be correct in the abstract template.
    # A later call may instantiate M and N with either equal or different types.
    for shape, projection in (("{}", "V"), ("{{box,{}}}", "element(2,V)"),
                              ("#{{k := {}}}", "map_get(k,V)"), ("[{}]", "hd(V)"),
                              ("fun(() -> {})", "V()")):
        for second in ("M", "N", "left:option"):
            params = ", ".join(shape.format(f"{m}(u32())") for m in ("M", second))
            bounds = "M :: monad()" + (", N :: monad()" if second == "N" else "")
            src.write_text(f"""-module(join_step).
-export_ebi([run/3]).
-spec run(boolean(), {params}) -> M(boolean()) when {bounds}.
run(K,L,R) ->
    V = case K of true -> L; false -> R end,
    maybe X ?= {projection}, M:pure(K) end.
""")
            if second == "M":
                assert "M:bind/2" in run(src, "--dump-core")
            else:
                message = run(src, error="E_HKT_MISMATCH")
                assert second in message, message


def projected_producers():
    extra = PRODUCERS + """
-spec sides(M(A), N(B)) -> {M(A), N(B)} when M :: monad(), N :: monad().
sides(X, Y) -> {X, Y}.
"""
    record = "R = #r{t = I, other = 0}, "
    forms = (("", "X ?= {}", "X"), ("", "X <- {}", "X"),
             (record, "R := R#r{{t <- {}}}", "R#r.t"))
    result.write_text(CAPABLE)
    # The selected result can be inferred before the step runs. In particular,
    # a discarded step cannot silently turn ?= back into ordinary matching.
    for rhs in ("map_get(a, #{b => other(I), a => wrap(I)})",
                "element(2, boxed(same(wrap(I))))",
                "apply_to(fun({A,_}) -> A end, {wrap(I),other(I)})"):
        for prefix, form, value in forms:
            body = form.format(rhs) + f", save({value}) end"
            dump = step(prefix + "maybe " + body, extra=extra)
            assert dump.count(" lambda ") == 1 + rhs.startswith("apply_to"), dump
            skipped = prefix + "maybe true ?= false, " + body
            dump = step(skipped, extra=extra)
            assert dump.count("atom pattern_mismatch") == 1, dump
            assert " lambda " not in dump and "call wrap" not in dump, dump
            message = step(skipped, "E_HKT_AMBIGUOUS", extra=extra,
                           output="false | result:result(boolean())")
            assert "$Step" not in message, message
            # No result hint. A later step supplies the constructor.
            body = form.format(rhs) + f", Y <- fetch({value}), save(Y) end"
            step(prefix + "B = maybe " + body + ", B", extra=extra)
    for rhs in ("map_get(a, (#{a => other(I)})#{a := wrap(I)})",
                "map_get(a, #{a => case I of 0 -> wrap(I); _ -> wrap(1) end})",
                "element(1, sides(wrap(I), other(I)))",
                "element(2, sides(other(I), wrap(I)))", "pass(same(wrap(I)))"):
        step(f"maybe X <- {rhs}, save(X) end", extra=extra)
    for rhs in ("element(1, case I of 0 -> {wrap(I),other(I)}; _ -> {fetch(I),other(I)} end)",
                "map_get(a, #{a => case I of 0 -> wrap(I); _ -> fetch(I) end})",
                "map_get(a, #{a => pass(same(fetch(I)))})", "element(2, boxed(same(fetch(I))))"):
        step(f"B = maybe X <- {rhs}, save(X) end, B", extra=extra)
        step(f"maybe true ?= false, X <- {rhs.replace('fetch', 'other')}, save(X) end",
             "E_HKT_MISMATCH", extra=extra)
    # Unrelated, overwritten and nested applications do not inherit the hint.
    for rhs in ("element(1, sides(wrap(I), wrap(I)))",
                "map_get(a, #{a => fetch(I), b => wrap(I)})",
                "map_get(a, (#{a => wrap(I)})#{a := fetch(I)})",
                "apply_to(fun({A,_}) -> A end, {fetch(I),wrap(I)})",
                "maybe V <- wrap(I), fetch(V) end"):
        step(f"maybe X <- {rhs}, save(X) end", "E_HKT_AMBIGUOUS", extra=extra)
    result.write_text(BASE)


def failure():
    for body in ("I ?= fetch(I), save(I)", "{X, X} <- pair(I), save(X)",
                 "true ?= valid(I), X <- fetch(I), save(X)",
                 "X <- fetch(I), true <- valid(X), save(X)"):
        message = step(f"maybe {body} end", "E_MONAD_FAIL")
        assert "coverage not proved" in message or "uncovered input" in message, message
        assert f"step.ebi:{HEADER.count(chr(10)) + 3}:" in message, message
    step("R = fetch(I), maybe true ?= false, X <- R, save(X) end", "E_MONAD_FAIL")
    result.write_text(CAPABLE)
    for body in ("true ?= valid(I), X <- fetch(I), save(X)",
                 "X <- fetch(I), true <- valid(X), save(X)",
                 "I ?= fetch(I), save(I)", "{I, I} <- pair(I), save(I)",
                 "true ?= false, X <- fetch(I), save(X)"):
        dump = step(f"maybe {body} end")
        assert dump.count("atom pattern_mismatch") == 1, dump


def generic():
    # The assignment leaves the continuation result open. A failed branch
    # contributes no successful payload, whichever row is visited first.
    failure = "false -> result:fail(pattern_mismatch)"
    success = "true -> save(X)"
    for arms in (f"{failure}; {success}", f"{success}; {failure}"):
        step(f"R = result:bind(fetch(I), fun(X) -> case valid(X) of {arms} end end), R")
    step("R = maybe X <- fetch(I), true ?= valid(X), save(X) end, R")
    # A template with an unconstrained T has already chosen local matching.
    plain = """-spec whole(T) -> T.
whole(X) -> maybe V ?= X, V end.
"""
    step("whole(fetch(I))", output="result:result(i32())", extra=plain)
    # Only the receiver is supplied by the result, never the payload.
    step("maybe X <- wrap(I), save(X) end", extra=PRODUCERS)
    step("maybe X <- wrap(I), Y <- fetch(X), save(Y) end", extra=PRODUCERS)
    step("maybe X <- wrap(I), X end", "E_HKT_AMBIGUOUS", output="i32()", extra=PRODUCERS)
    library = root / "chain.ebi"
    library.write_text(LIBRARY)
    run(library, "--emit-interface", "-o", root / "pkg")
    package = root / "pkg" / "chain.ebii"
    data = package.read_bytes()
    assert b'operation "N" fail/1' in data
    library.unlink()
    (root / "monad.ebi").unlink()
    use = "chain:forward(fetch(I), fun save/1)"
    include = ("-I", root / "pkg")
    step(use, args=include)
    package.write_bytes(data.replace(b'operation "N" fail/1', b'operation "N" void/1'))
    step(use, "E_INTERFACE_CONTRACT", args=include)
    package.write_bytes(data)
    result.write_text(BASE)
    step(use, "E_MONAD_FAIL", args=include)


with TemporaryDirectory(prefix="ebi-monad-maybe-") as tmp:
    root = Path(tmp)
    (root / "monad.ebi").write_text(MONAD)
    (root / "second.ebi").write_text(BASE.replace("-module(result)", "-module(second)"))
    result = root / "result.ebi"
    result.write_text(BASE)
    selection()
    fields()
    pattern_reads()
    skipped_steps()
    projected_receivers()
    projected_producers()
    failure()
    generic()
