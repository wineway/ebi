#!/usr/bin/env python3
"""Check source obligations, closed Rocq evidence and native proof erasure."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile
import textwrap

from frontend_cases import require, run_scalar
from repair.check import evidence


EBI = Path(sys.argv[1]).resolve()


def run(*args, status=0, timeout=45):
    p = subprocess.run([EBI, *args], cwd=work, capture_output=True, text=True, timeout=timeout)
    diagnostic = p.stdout + p.stderr
    require(p.returncode == status, f"{args}: exit {p.returncode}\n{diagnostic}")
    require(not re.search(r"internal (?:compiler )?error|AddressSanitizer|runtime error:|"
                          r"terminate called|out_of_range|bad_optional_access", diagnostic, re.I),
            diagnostic)
    return diagnostic if status else p.stdout.strip()


def case(name, source):
    path = work / (name + ".ebi")
    path.write_text(f"-module({name}).\n" + textwrap.dedent(source).lstrip(), encoding="utf-8")
    return path


def verified(*paths, expected=None, native=False, cache=True):
    """Batch independent modules in one kernel audit."""
    model = work / "Model.v"
    model.unlink(missing_ok=True)
    args = ["build" if native else "verify", *(path.name for path in paths),
            "--dump-core", "--dump-runtime", "--emit-rocq", model.name]
    if expected is not None:
        args.append("--model")
    if not cache:
        args.append("--no-normalization-cache")
    if native:
        args.extend(("-o", "native"))
    core = run(*args, timeout=300)
    if expected is not None:
        require(core.splitlines()[0] == expected, core)
    source = model.read_text()
    evidence(core, source)
    print("PASS", ", ".join(path.stem for path in paths), flush=True)
    return core, source


def unsupported(path, reason):
    out = work / "unpublished"
    diagnostic = run("build", path.name, "--dump-core", "-o", out.name, status=1)
    require(re.search(rf"{path.name}:\d+:\d+: error: E_ROCQ_UNSUPPORTED: {re.escape(reason)}",
                      diagnostic), diagnostic)
    require("rocq verified" not in diagnostic and not list(out.glob("*")), diagnostic)
    return diagnostic


def entries(name, source, result, *calls):
    """Expose each scalar of an example separately for the native ABI."""
    exports = ",".join(f"value{i}/0" for i in range(len(calls)))
    source = textwrap.dedent(source).replace("-export([main/0]).", f"-export([{exports}]).")
    for i, (expression, _) in enumerate(calls):
        source += f"\n-spec value{i}() -> {result}.\nvalue{i}() -> {expression}.\n"
    path = case(name, source)
    native_inputs.append((path, result, [value for _, value in calls]))


def reject(path, code, token):
    site = path.read_text(encoding="utf-8").split(token, 1)
    require(len(site) == 2, (path, token))
    line = site[0].count("\n") + 1
    col = len(site[0].rsplit("\n", 1)[-1]) + 1
    out = work / "published"
    out.mkdir(exist_ok=True)
    sentinel = out / "previous.o"
    sentinel.write_bytes(b"prior release")
    error = run("build", path.name, "--dump-core", "--emit-rocq", path.with_suffix(".v").name,
                "-o", out.name, status=1, timeout=300 if code == "E_EXPORT" else 45)
    require(f"{path.name}:{line}:{col}: error: {code}:" in error, error)
    require(list(out.iterdir()) == [sentinel] and sentinel.read_bytes() == b"prior release", error)
    print("PASS", path.name, code)
    return error


ALIASES = """
    -export([main/0]).
    -total([main/0]).
    -proof([l/1, r/1]).
    -type l(N) :: ebi:eq(ebi:add(0,N), N).
    -type r(N) :: ebi:eq(ebi:add(N,0), N).
    -spec l(ebi:nat(N)) -> l(N).
    l(_) -> ebi:auto().
    -spec r(ebi:nat(N)) -> r(N).
    r(_) -> ebi:refl().
    -spec main() -> non_neg_integer().
    main() -> l(0), r(0), 42.
"""

NESTED = """
    -export([main/0]).
    -total([main/0]).
    -proof([twice/1]).
    -type pred(N) :: ebi:sub(N, 1).
    -spec twice(ebi:nat(N)) -> ebi:eq(pred(pred(ebi:add(N,2))),N).
    twice(_) -> ebi:auto().
    -spec main() -> non_neg_integer().
    main() -> twice(0), 42.
"""

PREMISE = """
    -export([main/0]).
    -total([main/0]).
    -proof([pred/2]).
    -spec pred(ebi:nat(N), ebi:le(1, N)) -> ebi:eq(ebi:add(ebi:sub(N,1),1),N).
    pred(_,_) -> ebi:auto().
    -spec main() -> non_neg_integer().
    main() -> pred(2, ebi:auto()), 42.
"""

VECTORS = """
    -export([main/0]).
    -spec zip(ebi:vec(N,A), ebi:vec(N,B)) -> ebi:vec(N,{A,B}).
    zip([],[]) -> [];
    zip([X|Xs],[Y|Ys]) -> [{X,Y}|zip(Xs,Ys)].
    -spec dot(ebi:vec(N,integer()), ebi:vec(N,integer())) -> integer().
    dot([],[]) -> 0;
    dot([X|Xs],[Y|Ys]) -> X * Y + dot(Xs,Ys).
    -spec main() -> {[{integer(),atom()}],integer()}.
    main() -> {zip([1,2],[a,b]),dot([1,2],[3,4])}.
"""

SCOPES = """
    -export([main/0]).
    -spec ident(ebi:nat(N)) -> ebi:nat(ebi:add(N,0)).
    ident(X) -> X.
    -spec choose(ebi:nat(N), ebi:fin(ebi:add(N,0))) -> integer().
    choose(_,I) -> I.
    -spec within(ebi:nat(N), ebi:nat(I)) -> integer().
    within(N,I) when I < N -> choose(N,I);
    within(_,_) -> -1.
    -spec main() -> {integer(),integer(),integer()}.
    main() -> {ident(3),within(5,2),within(4,4)}.
"""

ERASE = """
    -export([main/0]).
    -proof([witness/2]).
    -spec witness(ebi:nat(N),ebi:nat(M)) -> ebi:eq(ebi:add(N,M),ebi:add(N,M)).
    witness(_,_) -> ebi:refl().
    -spec log(non_neg_integer()) -> non_neg_integer().
    log(X) -> self() ! X, X.
    -spec read() -> non_neg_integer().
    read() -> receive X when is_integer(X), X >= 0 -> X after 1 -> 99 end.
    -spec main() -> {integer(),integer(),integer(),integer(),integer()}.
    main() ->
        X = log(0),
        witness(log(1),log(2)),
        witness(X,42),
        witness(Y=log(3),Y),
        {read(),read(),read(),read(),read()}.
"""

EXCEPTION = """
    -export([main/0]).
    -proof([witness/2]).
    -spec witness(integer(),integer()) -> ebi:eq(0,0).
    witness(_,_) -> ebi:refl().
    -check({quot/2,[pure]}).
    -spec quot(integer(),integer()) -> integer().
    quot(X,Y) -> X div Y.
    -spec log(integer()) -> integer().
    log(X) -> self() ! X, X.
    -spec test() -> ok.
    test() -> witness(quot(1,0),log(9)),ok.
    -spec main() -> {atom(),integer()}.
    main() ->
        A = try test() of ok -> missing catch error:badarith -> caught end,
        {A,receive 9 -> 9 after 1 -> 0 end}.
"""

RUNTIME_PREMISE = """
    -export([main/0]).
    -check({choose/2,[total]}).
    -spec choose(ebi:nat(N), ebi:le(1,N)) -> ebi:nat(N).
    choose(X,_) -> X.
    -spec safe(ebi:nat(I)) -> ebi:nat().
    safe(I) when I > 0 -> choose(I,ebi:auto());
    safe(_) -> 0.
    -spec main() -> {integer(),integer()}.
    main() -> {safe(0),safe(2)}.
"""


def test_goals():
    dump, code = verified(case("aliases", ALIASES), expected="42")
    require("((ebi_add 0 k_N) = k_N)" in code and "((ebi_add k_N 0) = k_N)" in code, code)
    require("ebi:add(0, N) = N" in dump and "ebi:add(N, 0) = N" in dump, dump)
    reject(case("wrong_refl", ALIASES.replace("ebi:auto()", "ebi:refl()")),
           "E_REFL", "ebi:refl()")
    reject(case("false_goal", ALIASES.replace("ebi:add(0,N)", "ebi:add(1,N)")),
           "E_PROOF", "ebi:auto()")

    dump, code = verified(case("nested", NESTED), expected="42")
    require("depends on #1 #2" in dump, dump)
    first = code.index("Definition ebi_goal_1")
    second = code.index("Definition ebi_goal_2")
    theorem = code.index("Definition ef_nested__twice")
    require(first < second < theorem and "(ebi_goal_1 k_N)" in code[second:theorem], code)
    require("(ebi_index_sub (ebi_index_sub (ebi_add k_N 2) 1 (ebi_goal_1 k_N)) 1 (ebi_goal_2 k_N))" in code, code)
    reject(case("bad_alias", NESTED.replace("ebi:add(N,2)", "ebi:add(N,1)")),
           "E_NAT_SUB", "ebi:sub(")
    reject(case("bad_identity", NESTED.replace("pred(pred(ebi:add(N,2))),N", "pred(N),pred(N)")
                .replace("ebi:auto()", "ebi:refl()")), "E_NAT_SUB", "ebi:sub(")

    _, code = verified(case("assumed", PREMISE), expected="42")
    require("(h_1 : (1 <= k_N)) : (1 <= k_N)" in code, code)
    reject(case("bad_premise", PREMISE.replace("pred(2,", "pred(0,")),
           "E_PROOF", "ebi:auto()),")
    reject(case("unused_bad", """
        -export([main/0]).
        -spec f(ebi:nat(ebi:sub(0,1))) -> ok.
        f(_) -> ok.
        -spec main() -> ok.
        main() -> ok.
    """), "E_NAT_SUB", "ebi:sub(")
    for name, domain in [
        ("dropped", "ebi:nat(ebi:sub(0,1)) | integer()"),
        ("ignored", "unused(ebi:sub(0,1))"),
        ("discarded", "collapsed(0)"),
    ]:
        # A normalized signature may not contain the offending subterm.
        extra = "-type collapsed(X) :: ebi:nat(ebi:sub(X,1)) | integer()." if name == "discarded" else ""
        reject(case(name, f"""
            -export([main/0]).
            -type unused(X) :: integer().
            {extra}
            -spec f({domain}) -> ok.
            f(_) -> ok.
            -spec main() -> ok.
            main() -> ok.
        """), "E_NAT_SUB", "ebi:sub(")

    signed = """
        -export([main/0]).
        -total([main/0, difference/2, quotient/3, remainder/3]).
        -spec difference(ebi:nat(), ebi:nat()) -> integer().
        difference(A,B) -> A - B.
        -spec quotient(ebi:nat(),ebi:nat(Y),ebi:le(1,Y)) -> ebi:nat().
        quotient(X,Y,_) -> X div Y.
        -spec remainder(ebi:nat(),ebi:nat(Y),ebi:le(1,Y)) -> ebi:nat().
        remainder(X,Y,_) -> X rem Y.
        -spec main() -> {integer(),integer(),integer(),integer(),integer()}.
        main() -> {0 - 1, difference(0,1), difference(3,1),
                   quotient(7,3,ebi:auto()), remainder(7,3,ebi:auto())}.
    """
    dump, code = verified(case("signed_tuple", signed), expected="{-1,-1,2,2,1}")
    require(dump.count("proposition 1 <= 3 in definition signed_tuple:main/0") == 2, dump)
    proofs = re.findall(r"let (\w+) : \(1 <= 3\) := ltac:\(ebi_auto\)", code)
    require(len(proofs) == 2 and proofs[0] != proofs[1], code)
    for name, proof in zip(("quotient", "remainder"), proofs):
        require(f"(Z.of_nat (ef_signed_5ftuple__{name}__3 7 3 {proof}))" in code, code)
    reject(case("signed_tuple_zero", signed.replace("quotient(7,3,", "quotient(7,0,")),
           "E_PROOF", "ebi:auto()")
    # Encode the five signed results as decimal positions in the scalar model.
    signed = signed.split("-spec main()")[0] + """
        -spec main() -> integer().
        main() -> 10000 * (0 - 1) + 1000 * difference(0,1) + 100 * difference(3,1)
                  + 10 * quotient(7,3,ebi:auto()) + remainder(7,3,ebi:auto()).
    """
    dump, code = verified(case("signed", signed), expected="-10779")
    require("(Z.sub (Z.of_nat p_1) (Z.of_nat p_2))" in code, code)
    for name in ["quotient", "remainder"]:
        require(f"[ebi:le(1, Y)] 0 < Y in definition signed:{name}/3" in dump, dump)
    for op in ("div", "rem"):
        reject(case(f"{op}_zero", f"""
            -check({{bad/1,[total]}}).
            -spec bad(ebi:nat()) -> ebi:nat().
            bad(N) -> 7 {op} N.
        """), "E_DIV_ZERO", f"{op} N")
    reject(case("runtime_sub", """
        -total([bad/1]).
        -spec bad(ebi:nat()) -> ebi:nat().
        bad(N) -> 0 - N.
    """), "E_NAT_SUB", "- N.")

    reject(case("signed_index", """
        -type ignored(X) :: integer().
        -spec bad(ebi:val(I, integer()),ignored(ebi:sub(I,I))) -> ok.
        bad(_,_) -> ok.
    """), "E_INDEX_KIND", "I,I")
    reject(case("wrong_sort", """
        -total([zero/0]).
        -spec bad(ebi:vec(ebi:app(zero),integer())) -> ok.
        bad(_) -> ok.
        -spec zero() -> ebi:type().
        zero() -> ebi:nat().
    """), "E_INDEX_KIND", "ebi:app(zero)")

    reject(case("unused_mixed", """
        -type mixed(N) :: {ebi:nat(N),ebi:nat(ebi:sub(0,1))}.
        -spec main() -> ok.
        main() -> ok.
    """), "E_NAT_SUB", "ebi:sub(")
    reject(case("bad_record", """
        -record(block, {field :: ebi:nat(ebi:sub(0,1)) | integer()}).
        -spec main() -> ok.
        main() -> ok.
    """), "E_NAT_SUB", "ebi:sub(")

    # A later total declaration returns an indexed subtype. Its value
    # must be projected both in the theorem and in the index expression.
    _, code = verified(case("app_sub", """
        -export([main/0]).
        -total([plus1/1,main/0]).
        -proof([check/1]).
        -spec check(ebi:nat(N)) -> ebi:eq(ebi:sub(ebi:app(plus1,N),1),N).
        check(_) -> ebi:auto().
        -spec plus1(ebi:nat(N)) -> ebi:nat(ebi:add(N,1)).
        plus1(N) -> N+1.
        -spec main() -> ebi:nat().
        main() -> check(3),42.
    """), expected="42")
    require(code.index("Definition ef_app_5fsub__plus1") < code.index("Definition ebi_goal_1"), code)
    require("(proj1_sig (ef_app_5fsub__plus1__1 k_N))" in code, code)


def test_fin_union():
    header = """
        -type either(N,M) :: ebi:fin(N) | ebi:fin(M).
        -proof([bound/3]).
        -spec bound(ebi:nat(N),ebi:nat(M),ebi:val(I,either(N,M))) -> ebi:lt(I,ebi:add(N,M)).
        bound(_,_,_) -> ebi:auto().
    """
    valid = """
        -export([main/0]).
        -total([pick/3, verified/0]).
        -proof([cancel/3]).
        -spec cancel(ebi:nat(N),ebi:nat(M),ebi:val(I,either(N,M))) ->
            ebi:eq(ebi:sub(ebi:add(N,M),I),ebi:sub(ebi:add(N,M),I)).
        cancel(_,_,_) -> ebi:refl().
        -spec pick(ebi:nat(N),ebi:nat(M),ebi:val(I,either(M,N))) -> ebi:nat().
        pick(_,_,I) -> I.
        -spec verified() -> ebi:nat().
        verified() -> bound(0,1,0),pick(1,0,0).
    """
    entries("fin_union", header + valid, "ebi:nat()",
            ("bound(1,0,0),cancel(0,1,0),verified()", 0), ("pick(0,1,0)", 0))
    for n, bounds in enumerate(["ebi:fin(N) | ebi:fin(M)", "ebi:fin(M) | ebi:fin(N)"]):
        source = header.replace("ebi:fin(N) | ebi:fin(M)", bounds)
        reject(case(f"strict_bound{n}", source.replace("ebi:add(N,M)", "N")),
               "E_PROOF", "ebi:auto()")
        unsafe = source.replace("ebi:lt(I,ebi:add(N,M))", "ebi:eq(ebi:sub(N,I),ebi:sub(N,I))")
        reject(case(f"bad_sub{n}", unsafe.replace("auto", "refl")), "E_NAT_SUB", "ebi:sub(")
    for kind, attr in [("ordinary", ""), ("total", "-total([bad/0]).")]:
        reject(case("outside_" + kind, header + f"""
            {attr}
            -spec bad() -> ebi:nat().
            bad() -> bound(1,1,1),42.
        """), "E_INDEX_EVIDENCE", "1),42")
    reject(case("mixed_bound", header.replace("ebi:fin(M)", "integer()")),
           "E_INDEX_KIND", "ebi:fin(N)")
    reject(case("bad_result", """
        -type either(A,B) :: A | B.
        -total([probe/2]).
        -spec probe(ebi:nat(N),ebi:nat(M)) -> either(ebi:fin(N),ebi:fin(M)).
        probe(_,_) -> 0.
    """), "E_INDEX_EVIDENCE", "0.")
    # The projected result of keep has the *reverse* disjunction. Use
    # its attached evidence for nested calls and for let-bound values.
    forwarding = """
        -export([main/0]).
        -type either(N,M) :: ebi:fin(N) | ebi:fin(M).
        -total([keep/3,total_direct/3,total_let/3]).
        -proof([member/3]).
        -spec keep(ebi:nat(N),ebi:nat(M),ebi:val(I,either(N,M))) -> either(M,N).
        keep(_,_,I) -> I.
        -spec member(ebi:nat(N),ebi:nat(M),ebi:val(I,either(N,M))) -> ebi:eq(I,I).
        member(_,_,_) -> ebi:refl().
    """
    for name in ["total_direct", "total_let", "regular_direct", "regular_let"]:
        body = "member(N,M,keep(N,M,I))" if name.endswith("direct") else "X=keep(N,M,I),member(N,M,X)"
        forwarding += f"""
        -spec {name}(ebi:nat(N),ebi:nat(M),ebi:val(I,either(N,M))) -> ebi:nat().
        {name}(N,M,I) -> {body},42.
        """
    entries("forward", forwarding, "ebi:nat()", ("total_direct(0,1,0)", 42),
            ("total_let(1,0,0)", 42), ("regular_direct(1,0,0)", 42), ("regular_let(0,1,0)", 42))


def test_proof_evidence():
    source = """
        -proof([zero/1, rewritten/1]).
        -spec zero(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),N).
        zero(_) -> ebi:auto().
        -spec rewritten(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),N).
        rewritten(N) -> ebi:rewrite(zero(N),ebi:refl()).
    """
    proof_inputs.append(case("good_rewrite", source))
    # A rewrite that closes by reflexivity must still check its second proof.
    reject(case("bad_rewrite", source.replace("ebi:refl()", "0")), "E_PROOF", "ebi:rewrite(")
    reject(case("bad_exact", source.replace("ebi:rewrite(zero(N),ebi:refl())", "ebi:exact(0)")),
           "E_PROOF", "ebi:exact(")

    source = """
        -export([main/0]).
        -total([diff/1,one/0,main/0]).
        -spec diff(fun(() -> ebi:nat())) -> ebi:nat(0).
        diff(F) -> F()-F().
        -spec one() -> ebi:nat().
        one() -> 1.
        -spec main() -> ebi:nat().
        main() -> diff(fun one/0).
    """
    proof_inputs.extend([case("callback_total", source),
                         case("callback_check", source.replace("-total([diff/1,one/0,main/0])",
                                                              "-check({[diff/1,one/0,main/0],[total]})"))])
    # A real source index in an ordinary callback has a premise at the
    # argument. Preserve that premise even when it reduces to reflexivity.
    proof_inputs.append(case("indexed_callback", """
        -export([run/1]).
        -check({[inspect/1, run/1], [pure]}).
        -spec inspect(ebi:nat(N)) -> u32().
        inspect(_) -> 3.
        -spec run(ebi:nat(N)) -> u32().
        run(A) ->
            F = fun inspect/1,
            F(A).
    """))
    # Preserve the diagnostic comparison for an unsupported callback arity.
    diagnostics = []
    for attr in ("-total([diff/1]).", "-check({diff/1,[total]})."):
        path = case("callback", f"""
            {attr}
            -spec diff(fun((ebi:nat(), ebi:nat()) -> ebi:nat())) -> ebi:nat(0).
            diff(F) -> F(0, 1) - F(0, 1).
        """)
        dump = unsupported(path, "value type fun((non_neg_integer(), non_neg_integer())")
        require("in definition callback:diff/1" in dump and "0 = ebi:sub(value#" in dump, dump)
        diagnostics.append(dump)
    require(diagnostics[0] == diagnostics[1], diagnostics)
    # Both spellings must also produce closed proofs in the first-order subset.
    totals = """
        -total([one/0]).
        -spec one() -> ebi:nat(1).
        one() -> 1.
    """
    proof_inputs.extend([case("simple_total", totals),
                         case("simple_check", totals.replace("-total([one/0])",
                                                             "-check({one/0,[total]})"))])


def test_runtime_premises():
    def safe(name, source):
        entries(name, source.split("-spec main()")[0], "ebi:nat()", ("safe(0)", 0), ("safe(2)", 2))

    safe("runtime_proof", RUNTIME_PREMISE)
    missing = RUNTIME_PREMISE.replace(" when I > 0", "").replace(";\n    safe(_) -> 0.", ".")
    reject(case("missing_guard", missing), "E_PROOF", "ebi:auto()")
    left = missing.replace("ebi:le(1,N)", "ebi:eq(ebi:add(0,N),N)").replace("auto()", "refl()")
    reject(case("explicit_left", left), "E_REFL", "ebi:refl()")
    right = left.replace("ebi:add(0,N)", "ebi:add(N,0)")
    safe("explicit_right", right)
    # Preserve arithmetic at a regular call and through a preceding binding.
    actual = """
        -total([choose/3]).
        -spec choose(ebi:nat(N),ebi:nat(M),ebi:eq(N,M)) -> ebi:nat().
        choose(X,_,_) -> X.
        -spec f(ebi:nat(X)) -> ebi:nat().
        f(X) -> choose(0+X,X,ebi:refl()).
    """
    err = reject(case("actual_left", actual), "E_REFL", "ebi:refl()")
    require("ebi:add(0, X) = X" in err, err)
    reject(case("bound_left", actual.replace("choose(0+X", "Y = 0+X, choose(Y")),
           "E_REFL", "ebi:refl()")
    return_type = """
        -spec ident(ebi:nat(N)) -> ebi:nat(ebi:add(0,N)).
        ident(N) -> N.
    """
    reject(case("returned_left", actual.replace("0+X", "ident(X)") + return_type),
           "E_REFL", "ebi:refl()")
    declared = actual.replace("f(ebi:nat(X))", "f(ebi:nat(X),ebi:nat(ebi:add(0,X)))")
    declared = declared.replace("f(X) -> choose(0+X", "f(X,Y) -> choose(Y")
    reject(case("declared_left", declared), "E_REFL", "ebi:refl()")
    proof_inputs.append(case("actual_right", actual.replace("0+X", "X+0")))
    reject(case("signed_proof", """
        -total([choose/2]).
        -spec choose(ebi:val(I,integer()), ebi:le(0,I)) -> integer().
        choose(X,_) -> X.
        -spec bad(integer()) -> integer().
        bad(X) -> choose(X,ebi:auto()).
    """), "E_PROOF", "ebi:auto()")
    entries("signed_guard", """
        -export([main/0]).
        -total([choose/2]).
        -spec choose(ebi:val(I,integer()), ebi:le(0,I)) -> integer().
        choose(X,_) -> X.
        -spec safe(integer()) -> integer().
        safe(I) when I >= 0 -> choose(I,ebi:auto());
        safe(_) -> -1.
    """, "integer()", ("safe(2)", 2), ("safe(-2)", -1))


def test_source_calls():
    header = """
        -total([left/1,right/1,same/3]).
        -spec same(ebi:nat(X),ebi:nat(Y),ebi:eq(X,Y)) -> ebi:nat().
        same(X,_,_) -> X.
        -spec left(ebi:nat(N)) -> ebi:nat(N).
        left(X) -> 0 + X.
        -spec right(ebi:nat(N)) -> ebi:nat(ebi:add(0,N)).
        right(X) -> X + 0.
    """
    # Project the checked function result. Its declared equality can help
    # auto, but cannot replace the term tested by explicit reflexivity.
    valid = header + """
        -export([main/0]).
        -spec f(ebi:nat(N)) -> ebi:nat().
        f(X) -> Y = left(X), same(Y,X,ebi:auto()).
        -spec g(ebi:nat(N)) -> ebi:nat().
        g(X) -> same(right(X),X,ebi:refl()).
    """
    entries("chain", valid, "ebi:nat()", ("f(3)", 3), ("g(4)", 4))
    for name, body in [
        ("call", "same(left(X),X,ebi:refl())"),
        ("bound", "Y=left(X),same(Y,X,ebi:refl())"),
        ("nested", "same(right(left(X)),X,ebi:refl())"),
        ("tuple", "T={ok,0+X},{ok,Y}=T,same(Y,X,ebi:refl())"),
        ("element", "T={ok,0+X},same(element(2,T),X,ebi:refl())"),
    ]:
        reject(case("source_" + name, header + f"""
            -spec f(ebi:nat(N)) -> ebi:nat().
            f(X) -> {body}.
        """), "E_REFL", "ebi:refl()")
    with_evidence = header + """
        -total([guarded/2]).
        -spec guarded(ebi:nat(N),ebi:eq(N,N)) -> ebi:nat(N).
        guarded(X,_) -> 0 + X.
        -spec g(ebi:nat(N)) -> ebi:nat().
        g(X) -> same(guarded(X,ebi:auto()),X,ebi:refl()).
    """
    path = case("source_evidence", with_evidence)
    diagnostic = reject(path, "E_REFL", "ebi:refl()")
    require("ebi:app(source_evidence:guarded, N, ebi:auto(" in diagnostic and
            "__guarded__2 k_N (ltac:(ebi_auto)" in path.with_suffix(".v").read_text(), diagnostic)
    proof_inputs.append(case("source_evidence_right", with_evidence.replace(
        "guarded(X,_) -> 0 + X", "guarded(X,_) -> X + 0").replace("ebi:auto()", "ebi:refl()")))
    # No declared singleton can replace an unavailable argument to ebi:app.
    source = with_evidence.replace("ebi:eq(N,N)", "[integer()]").replace("ebi:auto()", "[5]")
    for name, param, reason in (("list", "[integer()]", "value type [integer()]"),
                                ("vec", "ebi:vec(1,integer())", "index value#")):
        path = case("incomplete_" + name, source.replace("[integer()]", param))
        dump = unsupported(path, reason)
        require(re.search(rf"ebi:app\({path.stem}:guarded, N, value#\d+\) = N", dump), dump)
    reject(case("source_guard", header + """
        -spec g(ebi:nat(N)) -> ebi:nat().
        g(X) when X =:= 0 -> same(0+X,X,ebi:refl());
        g(X) -> X.
    """), "E_REFL", "ebi:refl()")
    reject(case("source_merge", header + """
        -spec g(ebi:nat(N),boolean()) -> ebi:nat().
        g(X,B) ->
            case B of true -> Y=0+X; false -> Y=0+X end,
            same(Y,X,ebi:refl()).
    """), "E_REFL", "ebi:refl()")
    reject(case("source_length", header + """
        -spec g(ebi:nat(N),ebi:vec(ebi:add(0,N),integer())) -> ebi:nat().
        g(X,Xs) -> Ys=Xs,same(length(Ys),X,ebi:refl()).
    """), "E_REFL", "ebi:refl()")
    for mode, attr in [("ordinary", ""), ("total", "-total([g/2]).")]:
        source = header + f"""
            {attr}
            -spec g(ebi:nat(N),ebi:vec(N,A)) -> ebi:nat().
            g(X,Xs) -> same(length(Xs),X,ebi:refl()).
        """
        for proof in ("refl", "auto"):
            generic = source.replace("ebi:refl()", f"ebi:{proof}()")
            name = f"extent_{mode}_{proof}"
            unsupported(case(name + "_generic", generic), "value type A")
            concrete = case(name, generic.replace("ebi:vec(N,A)", "ebi:vec(N,integer())"))
            if mode == "total":
                diagnostic = unsupported(concrete, "expression in a verified definition")
            elif proof == "refl":
                diagnostic = reject(concrete, "E_REFL", "ebi:refl()")
                require("List.length (proj1_sig " in concrete.with_suffix(".v").read_text(), diagnostic)
            else:
                proof_inputs.append(concrete)
                continue
            require("ebi:length(" in diagnostic, diagnostic)

    alias = header + """
        -spec g(ebi:vec(N,A)) -> ebi:nat().
        g(Xs) -> T={ok,Xs},same(length(element(2,T)),length(Xs),ebi:refl()).
    """
    unsupported(case("extent_alias_generic", alias), "value type A")
    proof_inputs.append(case("extent_alias", alias.replace("ebi:vec(N,A)", "ebi:vec(N,integer())")))
    vector = header + """
        -total([keep/1]).
        -spec keep(ebi:vec(N,A)) -> ebi:vec(N,A).
        keep(Xs) -> Xs.
        -spec g(ebi:nat(N),ebi:vec(N,A)) -> ebi:nat().
        g(X,Xs) -> Ys=keep(Xs),same(length(Ys),X,ebi:refl()).
    """
    unsupported(case("extent_app_generic", vector), "value type A")
    # Concrete arguments determine both implicit parameters of keep/1.
    nested = vector.replace("g(ebi:nat(N),ebi:vec(N,A))", "g(ebi:nat(N),ebi:vec(N,integer()))")
    nested = nested.replace("Ys=keep(Xs)", "Ys=keep(keep(Xs))")
    # A total caller with an explicit size also crosses this boundary.
    # Keep the vector before the finite index in the callee's argument list.
    nested += """
        -total([preserve/2, relay/3, rebuild/1]).
        -spec preserve(ebi:vec(N,A),ebi:fin(N)) -> ebi:vec(N,A).
        preserve(Xs,_) -> Xs.
        -spec relay(ebi:nat(K),ebi:vec(K,integer()),ebi:fin(K)) -> ebi:vec(K,integer()).
        relay(_,Xs,I) -> keep(preserve(Xs,I)).
        -spec rebuild(ebi:vec(K,integer())) -> ebi:vec(K,integer()).
        rebuild([]) -> [];
        rebuild([X|Xs]) -> preserve([X|Xs],0+0).
    """
    nested = nested.replace("ebi:refl()", "ebi:auto()")
    proof_inputs.append(case("extent_app_generic_auto", nested))
    # The numerical expression is closed, but its bound depends on the branch.
    reject(case("branch_bound", nested.replace("0+0", "1+0")), "E_INDEX_EVIDENCE", "+0).")
    vector = vector.replace("ebi:vec(N,A)", "ebi:vec(N,integer())")
    # Conversion alone cannot identify the projected list length with N.
    path = case("extent_app_implicit", vector)
    diagnostic = reject(path, "E_REFL", "ebi:refl()")
    require("ebi:length(ebi:app(" in diagnostic and
            re.search(r"__keep__1 (?:_|k_N) k_v\d+", path.with_suffix(".v").read_text()), diagnostic)
    proof_inputs.append(case("extent_app_implicit_auto", vector.replace("ebi:refl()", "ebi:auto()")))
    # Repeat with an explicit carrier index.
    vector = vector.replace("keep/1", "keep/2").replace("keep(ebi:vec", "keep(ebi:nat(N),ebi:vec")
    vector = vector.replace("keep(Xs) ->", "keep(_,Xs) ->").replace("Ys=keep(Xs)", "Ys=keep(X,Xs)")
    path = case("extent_app", vector)
    diagnostic = reject(path, "E_REFL", "ebi:refl()")
    require("ebi:length(ebi:app(" in diagnostic and
            "__keep__2 k_N k_" in path.with_suffix(".v").read_text(), diagnostic)
    proof_inputs.append(case("extent_app_auto", vector.replace("ebi:refl()", "ebi:auto()")))

    # The carrier A comes after the index Z in the dependent telescope.
    vector = """
        -total([g/2]).
        -spec g(ebi:nat(Z),ebi:val(A,ebi:vec(Z,T))) -> ebi:nat(ebi:sub(ebi:length(A),Z)).
        g(_,_) -> 0.
    """
    unsupported(case("extent_sub_generic", vector), "value type T")
    proof_inputs.append(case("extent_sub", vector.replace("ebi:vec(Z,T)", "ebi:vec(Z,integer())")))
    proof_inputs.append(case("cell_extent", """
        -export([round/1]).
        -spec round(array(ebi:sub(5,2),u16())) -> u16().
        round(Values) ->
            {ok,C} = ebi_heap:alloc(Values),
            Snapshot = ebi_heap:take(C),
            ebi_array:get(Snapshot,2).
    """))
    path = case("extent_opaque", header + """
        -spec g(ebi:nat(N),ebi:vec(N,map())) -> ebi:nat().
        g(X,Xs) -> same(length(Xs),X,ebi:auto()).
    """)
    unsupported(path, "value type map()")


def test_observed_results():
    header = """
        -proof([same/3]).
        -spec same(ebi:nat(X),ebi:nat(Y),ebi:eq(X,Y)) -> ebi:eq(X,Y).
        same(_,_,H) -> ebi:exact(H).
        -spec keep(ebi:nat(N)) -> ebi:nat(N).
        keep(X) -> self() ! X, 0 + X.
        -spec f(ebi:nat(N)) -> ebi:nat().
    """
    for name, expr in [
        ("single", "same(keep(N),N,ebi:refl())"),
        ("bound", "Y=keep(N),same(Y,N,ebi:refl())"),
        ("separate", "same(keep(N),keep(N),ebi:refl())"),
        ("project", "T={ok,keep(N)},same(element(2,T),N,ebi:refl())"),
    ]:
        path = case("observed_" + name, header + f"f(N) -> {expr}, 42.")
        error = reject(path, "E_REFL", "ebi:refl()")
        require(re.search(r"\[result(\d+) = N\].*fact\[0\]@.*value=\1", error), error)
        if name == "separate":
            ids = re.findall(r"\[result(\d+) = N\]", error)
            require(len(set(ids)) == 2, error)
    path = case("observed_good", "-export([main/0]).\n" + header + """
        f(N) ->
            same(Y=keep(N),Y,ebi:refl()),
            same(Y,N,ebi:auto()),
            same(keep(N),keep(N),ebi:auto()),
            42.
        -spec read() -> integer().
        read() -> receive I when is_integer(I) -> I after 1 -> 99 end.
        -spec main() -> {integer(),integer(),integer(),integer(),integer()}.
        main() -> {f(7),read(),read(),read(),read()}.
    """)
    proof_inputs.append(path)
    branch = header.replace("f(ebi:nat(N))", "f(ebi:nat(N),boolean())")
    joined = "Y=case B of true -> keep(N); false -> keep(N) end"
    checked = branch + f"""
        f(N,B) -> {joined}, same(Y,Y,ebi:refl()), same(Y,N,ebi:auto()), 42.
    """
    path = case("observed_join", checked)
    proof_inputs.append(path)
    reject(case("observed_join_left", branch +
                f"f(N,B) -> {joined}, same(Y,N,ebi:refl()), 42."), "E_REFL", "ebi:refl()")
    for i, expr in enumerate([
        "Y=case B of true -> keep(N); false -> keep(N+1) end",
        "case B of true -> Y=keep(N); false -> Y=keep(N+1) end",
    ]):
        error = reject(case(f"observed_wrong{i}", branch +
                           f"f(N,B) -> {expr}, same(Y,N,ebi:auto()), 42."), "E_PROOF", "ebi:auto()")
        goal = next(line for line in error.splitlines() if f"observed_wrong{i}:f/2" in line)
        require("fact[0]@" not in goal, goal)
    shared = case("observed_shared", branch + """
        f(N,B) ->
            Z=case B of true -> Y=keep(N); false -> Y=keep(N) end,
            same(Y,Z,ebi:refl()),
            A=case B of true -> N+0; false -> N+0 end,
            same(A,N,ebi:refl()), 42.
    """)
    proof_inputs.append(shared)


def test_checked_indices_and_origins():
    for kind in ("index", "nat", "fin"):
        body = "g(N) -> N." if kind == "fin" else "g(_) -> 0."
        path = case("bad_" + kind + "_result", f"""
            -total([g/1]).
            -spec g(ebi:nat(N)) -> ebi:{kind}(N).
            {body}
        """)
        reject(path, "E_INDEX_EVIDENCE", body.split(" -> ")[1])
        result = "{r : nat | (r < k_N)}" if kind == "fin" else "{r : nat | (r = k_N)}"
        require(result in path.with_suffix(".v").read_text(), path)
    path = case("checked_index", """
        -total([idx/1]).
        -proof([witness/1]).
        -spec idx(ebi:nat(N)) -> ebi:index(N).
        idx(N) -> N.
        -spec witness(ebi:nat(N)) -> ebi:eq(ebi:app(idx,N),N).
        witness(_) -> ebi:refl().
    """)
    proof_inputs.append(path)

    (work / "unknown.hrl").write_text("-spec unknown:pos() -> 0.\n"
                                       "-spec unknown:pair() -> {integer(),integer()}.\n")
    header = """
        -include("unknown.hrl").
        -total([same/3]).
        -spec same(ebi:nat(X),ebi:nat(Y),ebi:eq(X,Y)) -> ebi:nat().
        same(X,_,_) -> X.
        -spec f() -> ebi:nat().
    """
    for name, expr in [
        ("direct", "X=unknown:pos(), if is_integer(X), X>=0, X=:=0 -> "
                   "same(0+X,X,ebi:refl()); true -> 42 end"),
        ("alias", "X=unknown:pos(), Y=X, if Y=:=0 -> same(0+X,X,ebi:refl()); true -> 42 end"),
        ("field", "T=unknown:pair(), case T of {X,_} when X=:=0 -> "
                  "same(0+element(1,T),X,ebi:refl()); _ -> 42 end"),
    ]:
        source = header + f"f() -> {expr}."
        path = case("origin_guard_" + name, source)
        diagnostic = reject(path, "E_REFL", "ebi:refl()")
        require(re.search(r"\[(external[\d/:]+) = 0\] ebi:add\(0, \1\) = \1", diagnostic),
                diagnostic)
        require(re.search(r"\(ebi_add 0 (k_external\w+)\) = \1", path.with_suffix(".v").read_text()),
                diagnostic)
        path = case("origin_auto_" + name, source.replace("ebi:refl()", "ebi:auto()"))
        proof_inputs.append(path)


def test_nested_arguments():
    header = """
        -total([keep/1,repeated/2,bound/2]).
        -proof([same/3]).
        -spec keep(ebi:nat(N)) -> ebi:nat(N).
        keep(X) -> 0 + X.
        -spec repeated(ebi:nat(N),ebi:nat(N)) -> ebi:nat(N).
        repeated(_,X) -> X.
        -spec bound(ebi:nat(N),ebi:val(I,ebi:nat(N))) -> ebi:nat(N).
        bound(_,X) -> X.
        -spec same(ebi:nat(X),ebi:nat(Y),ebi:eq(X,Y)) -> ebi:eq(X,Y).
        same(_,_,H) -> ebi:exact(H).
        -spec probe(ebi:nat(N)) -> ebi:nat().
    """
    path = case("nested_properties", header + """
        probe(N) ->
            same(repeated(N,keep(N)),N,ebi:auto()),
            same(bound(N,keep(keep(N))),N,ebi:auto()),
            same(repeated(N,0+keep(N)),N,ebi:auto()),
            same(bound(N,keep(N)*1),N,ebi:auto()),
            same(bound(N,keep(N)-0),N,ebi:auto()), 42.
    """)
    proof_inputs.append(path)
    for fn in ("repeated", "bound"):
        reject(case("nested_refl_" + fn, header + f"""
            probe(N) -> same({fn}(N,keep(keep(N))),N,ebi:refl()), 42.
        """), "E_REFL", "ebi:refl()")


def test_value_singletons():
    source = """
        -export([main/0]).
        -total([direct/2,rev/2,er/2,errev/2,keep/1,fixed/2,ghost/2,packed/0]).
        -proof([witness/2,reverse/2,same/3]).
        -spec direct(ebi:nat(N),ebi:val(I,ebi:nat(N))) -> ebi:nat(N).
        direct(_,I) -> I.
        -spec rev(ebi:val(I,ebi:nat(N)),ebi:nat(N)) -> ebi:nat(N).
        rev(I,_) -> I.
        -spec er(ebi:nat(N),ebi:val(I,ebi:index(N))) -> ebi:nat(I).
        er(N,_) -> N.
        -spec errev(ebi:val(I,ebi:index(N)),ebi:nat(N)) -> ebi:nat(I).
        errev(_,N) -> N.
        -spec fixed(ebi:nat(N),ebi:val(N,ebi:nat(0))) -> integer().
        fixed(_,_) -> 42.
        -spec ghost(ebi:nat(N),ebi:val(N,ebi:index(0))) -> integer().
        ghost(_,_) -> 42.
        -spec witness(ebi:nat(N),ebi:val(I,ebi:nat(N))) -> ebi:eq(ebi:sub(N,I),0).
        witness(_,_) -> ebi:auto().
        -spec reverse(ebi:val(I,ebi:index(N)),ebi:nat(N)) -> ebi:eq(ebi:sub(N,I),0).
        reverse(_,_) -> ebi:auto().
        -spec keep(ebi:nat(N)) -> ebi:nat(N).
        keep(N) -> 0 + N.
        -spec same(ebi:nat(X),ebi:nat(Y),ebi:eq(X,Y)) -> ebi:eq(X,Y).
        same(_,_,H) -> ebi:exact(H).
        -spec ordinary(ebi:nat(N),ebi:val(I,ebi:nat(N))) -> ebi:nat(N).
        ordinary(N,I) -> same(direct(N,keep(N)),N,ebi:auto()), I.
        -spec packed() -> {ebi:nat(),ebi:nat(),ebi:nat(),ebi:nat()}.
        packed() -> {direct(1,1),rev(1,1),er(1,1),errev(1,1)}.
        -spec main() -> {ebi:nat(),ebi:nat(),{ebi:nat(),ebi:nat(),ebi:nat(),ebi:nat()}}.
        main() -> {ordinary(1,1),rev(1,1),packed()}.
    """
    proof_inputs.append(case("singleton_tuple", source))
    source = source.split("-spec packed()")[0] + """
        -spec packed() -> ebi:nat().
        packed() -> 1000*direct(1,1) + 100*rev(1,1) + 10*er(1,1) + errev(1,1).
    """
    entries("value_singletons", source, "ebi:nat()", ("ordinary(1,1)", 1), ("rev(1,1)", 1),
            ("packed()", 1111))
    for kind in ("nat", "index"):
        for rev in (False, True):
            args = ["ebi:nat(N)", f"ebi:val(I,ebi:{kind}(N))"]
            actual = ["0", "1"]
            if rev:
                args.reverse()
                actual.reverse()
            for mode in ("ordinary", "total"):
                attrs = "-total([probe/0])." if mode == "total" else ""
                path = case(f"bad_val_{kind}_{mode}_{int(rev)}", f"""
                    -total([take/2]).
                    {attrs}
                    -spec take({','.join(args)}) -> ebi:nat().
                    take(_,_) -> 42.
                    -spec probe() -> ebi:nat().
                    probe() -> take({','.join(actual)}).
                """)
                if mode == "ordinary" and kind == "index":
                    for values in (",".join(actual), "1,1"):
                        path.write_text(path.read_text().replace(",".join(actual), values))
                        error = run("verify", path.name, status=1)
                        require("ordinary code cannot supply an erased argument" in error, error)
                else:
                    reject(path, "E_INDEX_EVIDENCE", actual[1] + ").")
        for arg in ("0", "1"):
            # 1,0 satisfies only the inner singleton. 1,1 satisfies only
            # the repeated outer binder. Both are required at each call.
            reject(case(f"bad_fixed_{kind}_{arg}_case", f"""
                -total([take/2,probe/0]).
                -spec take(ebi:nat(N),ebi:val(N,ebi:{kind}(0))) -> integer().
                take(_,_) -> 42.
                -spec probe() -> integer().
                probe() -> take(1,{arg}).
            """), "E_INDEX_EVIDENCE", arg + ").")


def test_external_premises():
    provider = case("gate", """
        -export([pred/2,positive/1,impossible/1]).
        -total([pred/2,positive/1,impossible/1]).
        -spec pred(ebi:nat(N),ebi:le(1,N)) -> ebi:nat(ebi:sub(N,1)).
        pred(X,_) -> X - 1.
        -spec positive(ebi:eq(1,1)) -> ebi:nat().
        positive(_) -> 42.
        -spec impossible(ebi:eq(0,1)) -> ebi:nat().
        impossible(_) -> 0.
    """)
    native_inputs.append((provider, None, []))
    reject(case("hidden_bound", """
        -export([checked/2]).
        -total([checked/2,zero/0]).
        -spec zero() -> ebi:nat().
        zero() -> 0.
        -spec checked(ebi:nat(N),ebi:eq(N,ebi:app(zero))) -> ebi:nat().
        checked(N,_) -> N.
    """), "E_EXPORT", "ebi:app(zero)")


def test_erasure():
    proof_inputs.extend([case("ordered", ERASE), case("raises", EXCEPTION)])
    reject(case("runtime_branch", """
        -proof([witness/1]).
        -spec witness(ebi:nat(N)) -> ebi:eq(N,N).
        witness(_) -> ebi:refl().
        -spec main() -> integer().
        main() -> case witness(0) of true -> 0; false -> 1 end.
    """), "E_PROOF_RUNTIME", "witness(0)")
    reject(case("runtime_result", """
        -check({bad/1,[total]}).
        -spec bad(ebi:eq(0,0)) -> boolean().
        bad(P) -> P.
    """), "E_PROOF_RUNTIME", "P.")
    reject(case("bad_erasure", ERASE.replace("ebi:add(N,M),ebi:add(N,M)", "0,1")),
           "E_REFL", "ebi:refl()")
    closures = case("captures", """
        -export([main/0]).
        -proof([witness/1]).
        -spec witness(ebi:nat(N)) -> ebi:eq(N,N).
        witness(_) -> ebi:refl().
        -spec drop(ebi:nat()) -> fun(() -> ebi:nat()).
        drop(X) -> fun() -> witness(X), 42 end.
        -spec keep(boolean()) -> fun(() -> ebi:nat()).
        keep(B) ->
            case B of true -> X=7; false -> X=9 end,
            fun() -> witness(X), X end.
        -spec main() -> {integer(),integer()}.
        main() -> A=drop(5), B=keep(true), {A(),B()}.
    """)
    proof_inputs.append(closures)


def test_coverage():
    reason = "coverage outside a definition"
    dump = unsupported(case("paired", VECTORS), reason)
    require(dump.count("/2 coverage ") == 4 and "[N > 0] [N = 0]" in dump and
            "[N = 0] [N > 0]" in dump, dump)
    for fn, literal, short in (("zip", "[a,b]", "[a]"), ("dot", "[3,4]", "[3]")):
        dump = unsupported(case("bad_" + fn, VECTORS.replace(literal, short)), reason)
        require(f"bad_{fn}:main/0 2 = 1" in dump, dump)
        # Isolate call-site lengths from unsupported recursive coverage.
        source = f"""
            -spec {fn}(ebi:vec(N,A),ebi:vec(N,B)) -> integer().
            {fn}(_,_) -> 0.
            -spec main() -> integer().
            main() -> {fn}([1,2],{short}).
        """
        reject(case("wrong_length_" + fn, source), "E_INDEX_EVIDENCE", short[1:] + ")")
    dump = unsupported(case("unrelated", VECTORS.replace("vec(N,B)", "vec(M,B)")), reason)
    require("unrelated:zip/2 coverage" in dump and "[N > 0] [M = 0]" in dump and
            "[N = 0] [M > 0]" in dump, dump)


def failure(path, *options):
    # Temporary Rocq file names differ, source obligations and locations must agree.
    return run("check", path.name, "--dump-core", *options, status=1).split('File "./EbiModel_')[0]


def test_cache():
    proof_inputs.append(case("scopes", SCOPES))
    entries("scope_calls", SCOPES.split("-spec main()")[0], "integer()",
            ("ident(3)", 3), ("within(5,2)", 2), ("within(4,4)", -1))
    # Same spellings under a new binder without the preceding guard.
    bad = case("unguarded", SCOPES.replace("within(_,_) -> -1", "within(N,I) -> choose(N, I)"))
    normal = failure(bad)
    bypassed = failure(bad, "--no-normalization-cache")
    require(normal == bypassed and "unguarded.ebi:9:26: error: E_INDEX_EVIDENCE:" in normal, normal)
    # Visiting the guarded clause first must not discharge an unguarded
    # use. Reversing the rows changes the goal ID and preserves the failure.
    branches = ["within(N,I,left) when I < N -> choose(N,I);",
                "within(N,I,right) -> choose(N,I);"]
    for order in range(2):
        source = """
            -spec choose(ebi:nat(N),ebi:fin(ebi:add(N,0))) -> integer().
            choose(_,I) -> I.
            -spec within(ebi:nat(N),ebi:nat(I),left|right) -> integer().
        """
        path = case("ordering", textwrap.dedent(source) + "\n".join(branches)
                    + "\nwithin(_,_,_) -> -1.")
        normal = failure(path)
        bypassed = failure(path, "--no-normalization-cache")
        require(normal == bypassed and "I < ebi:add(N, 0)" in normal and
                f"ordering.ebi:{6 - order}:31: error: E_INDEX_EVIDENCE:" in normal, normal)
        branches.reverse()
    scoped = case("shadow", """
        -export([main/0]).
        -spec pack(ebi:nat(N)) -> ebi:sigma(ebi:nat(N),ebi:vec(N,integer())).
        pack(_) -> {2,[7,8]}.
        -spec main() -> ebi:sigma(ebi:nat(K),ebi:vec(K,integer())).
        main() -> pack(0).
    """)
    proof_inputs.append(scoped)
    # The innermost vector uses the outer witness, across a second pair.
    # Renaming the result binders opens a private projected-field witness.
    nested_scope = """
        -total([identity/1]).
        -spec identity(ebi:sigma(ebi:nat(N), ebi:vec(N,
                       ebi:sigma(ebi:nat(M), ebi:vec(M, ebi:vec(N, ebi:nat())))))) ->
                       ebi:sigma(ebi:nat(A), ebi:vec(A,
                       ebi:sigma(ebi:nat(B), ebi:vec(B, ebi:vec(A, ebi:nat()))))).
        identity(Pair) -> Pair.
    """
    proof_inputs.append(case("nested_scope", nested_scope))
    # Isolate the field obligation without a total function's return type.
    crossed = nested_scope.replace("-total([identity/1]).", "").replace(
        "ebi:vec(A, ebi:nat())", "ebi:vec(B, ebi:nat())")
    error = reject(case("nested_crossed", crossed), "E_INDEX_EVIDENCE", "Pair.")
    require(any(a != b for a, b in re.findall(r"\) (v\d+) = (v\d+) value=", error)), error)
    reject(case("capture", """
        -type packed(K) :: ebi:sigma(ebi:nat(N),ebi:vec(ebi:add(N,K),integer())).
        -spec bad(ebi:nat(N)) -> packed(N).
        bad(_) -> {0,[]}.
    """), "E_INDEX_EVIDENCE", "[]")
    shadow = case("local_binder", """
        -type shadow(N) :: ebi:sigma(ebi:val(N,1..10),ebi:vec(ebi:sub(N,1),integer())).
        -spec f(shadow(0)) -> ok.
        f(_) -> ok.
    """)
    proof_inputs.append(shadow)
    reject(case("local_erased", """
        -type shadow(N) :: ebi:sigma(ebi:nat(N),ebi:nat(ebi:sub(N,1)) | integer()).
        -spec f(shadow(5)) -> ok.
        f(_) -> ok.
    """), "E_NAT_SUB", "ebi:sub(")


def test_audit():
    # The dedicated verification audit suite checks invalid kernel responses.
    name = "z" * 220
    long_name = case("longaudit", f"""
        -proof([{name}/1]).
        -spec {name}(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),N).
        {name}(_) -> ebi:auto().
    """)
    proof_inputs.append(long_name)


def check_proofs():
    before, code = verified(*proof_inputs)
    after, fresh = verified(*proof_inputs, cache=False)
    require(re.search(r"normalization-cache on hits=[1-9]", before), before)
    require("normalization-cache off hits=0" in after, after)
    require(re.sub(r"(?m)^normalization-cache .*", "", before) ==
            re.sub(r"(?m)^normalization-cache .*", "", after), "cache changed checked core")
    require(code == fresh, "cache changed Rocq source")
    core, runtime = before.split("runtime-core entry=", 1)

    def goals(module):
        return "\n".join(line for line in core.splitlines()
                         if line.startswith("  goal #") and f" {module}:" in line)

    for name in ("simple_total", "simple_check"):
        require(f"rocq verified total {name}:one/0" in core, core)
    for name in ("callback_total", "callback_check"):
        require(f"rocq verified total {name}:diff/1" in core, core)
        require("0 = ebi:sub(value#" in goals(name) and "unknown" not in goals(name), goals(name))
        symbol = name.replace("_", "_5f")
        require(f"(ef_{symbol}__diff__1 (fun (_ : unit) => ef_{symbol}__one__0))" in code, code)
    premise = goals("indexed_callback")
    site = re.search(r"goal #(\d+) .* indexed_callback:run/1 .* N = N value=\d+ binding=\d+", premise)
    require(site and f"Definition ebi_goal_{site[1]} (k_N : nat) : (k_N = k_N)" in code, premise)
    require(core.count("indexed_callback:inspect/1 evidence pure invoked at") == 1, core)
    require("ebi:add(X, 0) = X" in goals("actual_right"), goals("actual_right"))
    # The native argument has a constant extent. Its source subtraction
    # still has a distinct goal and a corresponding kernel-checked witness.
    extent = goals("cell_extent")
    witness = re.search(r"goal #(\d+) .* cell_extent:round/1 indexSub premise 2 <= 5$", extent)
    require(witness and f"Definition ebi_goal_{witness[1]} : (2 <= 5)" in code, extent)
    require("function cell_extent:round/1 (ebi:array(3, ebi:u16())) -> ebi:u16()" in runtime, runtime)
    require("__guarded__2 k_N (eq_refl : (k_N = k_N))" in code, code)
    require("ebi:length(" in goals("extent_ordinary_auto") and
            "List.length (proj1_sig " in code, goals("extent_ordinary_auto"))
    require(goals("extent_alias").count("ebi:length(") >= 2, goals("extent_alias"))
    nested = goals("extent_app_generic_auto")
    require(nested.count("ebi:app(extent_app_generic_auto:keep,") == 2, nested)
    require(any(line.count("ef_extent_5fapp_5fgeneric_5fauto__keep__1 ") == 2
                for line in code.splitlines() if line.startswith("Definition ebi_goal_")), nested)
    require("rocq verified total extent_app_generic_auto:relay/3" in core, nested)
    require("[K > 0] ebi:add(0, 0) < ebi:add(ebi:sub(K, 1), 1)" in nested, nested)
    packed = goals("singleton_tuple")
    require(packed.count("1 = 1 in definition singleton_tuple:packed/0") == 4, packed)
    for name in ("direct", "rev", "er", "errev"):
        require(f"(proj1_sig (ef_singleton_5ftuple__{name}__2 1 1 " in code, packed)
    require("ebi:length(ebi:app(extent_app_implicit_auto:keep," in goals("extent_app_implicit_auto"),
            goals("extent_app_implicit_auto"))
    require("(k_Z : nat) (k_A : {xs : list (Z) | List.length xs = k_Z})" in code and
            re.search(r"\(ebi_goal_\d+ k_Z k_A\)", code) and
            "(A : ebi:vec(Z, integer()))" in goals("extent_sub"), goals("extent_sub"))
    require(re.search(r"\b(result\d+) = \1\b", goals("observed_good")), goals("observed_good"))
    require("ef_observed_5fgood__keep" not in code, code)
    require(re.search(r"\[result(\d+) = N\] result\1 = result\1 .*fact\[0\]@.*fact\[0\]@",
                      goals("observed_join")), goals("observed_join"))
    require("{r : nat | (r = k_N)}" in code and
            "(proj1_sig (ef_checked_5findex__idx__1 k_N))" in code, code)
    require("ebi_index_sub (proj1_sig (ef_nested_5fproperties__keep__1 k_N)) 0" in code, code)
    for fn in ("repeated", "bound"):
        require(f"ebi:app(nested_properties:{fn}, N, ebi:app(" in goals("nested_properties"),
                goals("nested_properties"))
        goal = next(line for line in code.splitlines()
                    if line.startswith("Definition ebi_goal_") and
                    f"ef_nested_5fproperties__{fn}__2 " in line)
        require("proj1_sig (ef_nested_5fproperties__keep__1 k_N)" in goal and
                "ltac:(ebi_auto)" in goal, goal)

    require("ordered:witness/2" in core and "witness" not in runtime, runtime)
    require(len(re.findall(r"ordered\.ebi:.*\[evaluate before erasure\]", core)) == 3, core)
    calls = [line for line in runtime.splitlines() if "call log -> ordered:log/1" in line]
    require([int(line.rsplit(":", 2)[1]) for line in calls] == [12, 13, 13, 15], calls)
    require("guard[0][0]" in runtime and "throw=1 suspend=1 full=1 captures=[]" in runtime, runtime)
    require(runtime.index("call quot -> raises:quot/2") < runtime.index("call log -> raises:log/1"),
            runtime)
    captures = re.findall(r"body\[\d+\] lambda .* captures=\[([0-9,]*)\] captures\.ebi:", runtime)
    require(len(captures) == 2 and not captures[0] and int(captures[1]) > 0, captures)
    require("ebi:add(N, 0) = N" in goals("scopes") and
            "[I < N] I < ebi:add(N, 0)" in goals("scopes"), goals("scopes"))
    require(re.search(r"binding=(\d+) fact\[0\]@scopes\.ebi:8:\d+ value=\d+ binding=\1",
                      goals("scopes")), goals("scopes"))
    require("shadow:pack/1 2 = 2" in goals("shadow"), goals("shadow"))
    private = goals("nested_scope")
    require(re.search(r"\((v\d+) : non_neg_integer\(\)\) \1 = \1 value=\d+ binding=\d+", private),
            private)
    scope = next(line for line in code.splitlines()
                 if line.startswith("Definition ef_nested_5fscope__identity__1 "))
    binders = re.findall(r"\{(\w+) : nat &", scope)
    lengths = re.findall(r"List.length \w+ = (\w+)", scope)
    require(len(binders) == 4 and len(lengths) == 6, scope)
    for i in range(2):
        outer, inner = binders[2 * i:2 * i + 2]
        require(outer != inner and lengths[3 * i:3 * i + 3] == [outer, inner, outer], scope)
    require("[1 <= N] [N <= 10] 1 <= N" in goals("local_binder") and
            "1 <= 0" not in goals("local_binder"), goals("local_binder"))
    require("ef_longaudit__" + "z" * 220 + "__1" in code, code)
    print("PASS checked source obligations and proof erasure with and without normalization cache")


def check_native_entries():
    dump, code = verified(*(path for path, _, _ in native_inputs), native=True)
    core, runtime = dump.split("runtime-core entry=", 1)
    require("[I < N ∨ I < M] I < ebi:add(N, M)" in core, core)
    for relation in (r"(k_I < k_N \/ k_I < k_M)", r"(k_I < k_M \/ k_I < k_N)",
                     r"(0 < 1 \/ 0 < 0)", r"(0 < 0 \/ 0 < 1)"):
        require(relation in code, relation)
    require(re.search(r"ebi_index_sub .*\(ebi_goal_\d+ k_I k_M k_N ", code), code)
    require(r"{r : nat | (r < k_M \/ r < k_N)}" in code and
            "(proj1_sig (ef_forward__keep__3 k_N k_M k_I " in code, code)
    require("[I > 0] 1 <= I" in core, core)
    require("call choose -> runtime_proof:choose/1" in runtime and "ebi:auto" not in runtime, runtime)
    for fn in ("left", "right"):
        require(f"(proj1_sig (ef_chain__{fn}__1 k_N)) = k_N" in code, code)
    for kind in ("nat", "index"):
        require(f"(I : ebi:{kind}(N)) (N : non_neg_integer()) [I = N] I <= N" in core, core)
    require("(k_I : nat) (k_N : nat) (h_1 : (k_I = k_N))" in code, code)
    for name in ("direct", "rev", "er", "errev", "fixed", "ghost"):
        header = next(line for line in code.splitlines()
                      if line.startswith(f"Definition ef_value_5fsingletons__{name}__2 "))
        if name in ("fixed", "ghost"):
            require("(p_2 = k_N)" in header and "(p_2 = 0)" in header, header)
        else:
            require("(k_I = k_N)" in header, header)
    declarations = []
    checks = []
    for path, kind, results in native_inputs:
        for i, expected in enumerate(results):
            slot = "Int" if kind == "integer()" else "Nat"
            symbol = f"ebi_{len(path.stem)}_{path.stem}_value{i}_0"
            declarations.append(f"uint32_t {symbol}({slot}*);")
            checks.append(f"check({symbol}, {slot}({expected}));")
    # This host has no Ebi module declarations. It calls the actual erased
    # signatures directly and checks that failed calls preserve the slot.
    host = """
#include <cassert>
#include <cstdint>
using Int = __int128;
using Nat = unsigned __int128;
extern "C" {
uint32_t ebi_4_gate_pred_1(Nat*, Nat);
uint32_t ebi_4_gate_positive_0(Nat*);
uint32_t ebi_4_gate_impossible_0(Nat*);
""" + "\n".join(declarations) + """
}
template<class T>
void check(uint32_t (*fn)(T*), T expected) {
    T slot = 123;
    assert(fn(&slot) == 0 && slot == expected);
}
int main() {
    Nat slot = 123;
    assert(ebi_4_gate_pred_1(&slot, 0) == 2 && slot == 123);
    assert(ebi_4_gate_impossible_0(&slot) == 2 && slot == 123);
    assert(ebi_4_gate_pred_1(&slot, 3) == 0 && slot == 2);
    check(ebi_4_gate_positive_0, Nat(42));
""" + "\n".join(checks) + """
}
"""
    objects = [work / "native" / (path.stem + ".o") for path, _, _ in native_inputs]
    run_scalar(work, objects, host)
    print("PASS native results, argument order and erased entry preconditions")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="ebi-goals-") as temp:
        work = Path(temp)
        native_inputs = []
        proof_inputs = []
        test_goals()
        test_fin_union()
        test_proof_evidence()
        test_runtime_premises()
        test_source_calls()
        test_observed_results()
        test_checked_indices_and_origins()
        test_nested_arguments()
        test_value_singletons()
        test_external_premises()
        test_erasure()
        test_coverage()
        test_cache()
        test_audit()
        check_proofs()
        check_native_entries()
