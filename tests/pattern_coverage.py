"""C15. Keep ordered, correlated coverage separate from the type of a clause body."""

from itertools import product
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def check(source, *, warning=None, error=None):
    path = root / "matrix.ebi"
    path.write_text(f"-module(matrix).\n{source}\n")
    run = subprocess.run([ebi, "check", path], cwd=root, text=True, capture_output=True)
    diagnostic = run.stderr
    assert run.returncode == int(error is not None), (source, run.returncode, diagnostic)
    assert "Sanitizer" not in diagnostic and "runtime error:" not in diagnostic, diagnostic
    if error:
        assert "error: " in diagnostic and error in diagnostic, (source, diagnostic)
    elif warning:
        assert diagnostic.count("warning: W_NON_EXHAUSTIVE:") == 1, (source, diagnostic)
        assert warning in diagnostic and "matrix.ebi:" in diagnostic, (source, diagnostic)
    else:
        assert not diagnostic, (source, diagnostic)
    return diagnostic


def matching(sig, clauses, **expected):
    check(f"-spec f({sig}) -> u8().\n{clauses}.", **expected)


def basic():
    boolean = "boolean()"
    pair = "boolean(),boolean()"
    unreachable = "unreachable clause"
    hole = "uncovered input {false}"
    matching(boolean, "f(true)->1", warning=hole)
    matching(boolean, "f(B)-> F=fun(X) when X -> 7 end, F(B)", warning=hole)
    matching(boolean, "f(B)-> F=fun(X) when X orelse not X -> 7 end, F(B)")
    matching(boolean, "f(B)-> F=fun(X) when X andalso true -> 7 end, F(B)", warning=hole)
    matching(boolean, "f(B) when B orelse 42 -> 7", error="expected true | false")
    matching(boolean, "f(_) when 42 andalso true -> 7", error="expected true | false")
    matching(boolean, "f(X)->case X of true->1 end", warning=hole)
    matching(boolean, "f(X)->if X->1 end", warning=hole)
    matching(boolean, "f(X)->try X of true->1 after ok end", warning=hole)
    matching(boolean, "f(true)->1; f(false)->2")
    matching(boolean, "f(_)->1; f(true)->2", error=unreachable)
    matching(boolean, "f(X) when X->1; f(true)->2; f(false)->3", error=unreachable)
    matching(boolean, "f(X)->if X->1; not X->2 end")
    matching(boolean, "f(X)->if X->1; not X->2; true->3 end", error=unreachable)
    for body in ("f(true)->1", "f(X)->case X of true->1 end", "f(X)->if X->1 end"):
        msg = check(f"-total([f/1]).\n-spec f({boolean}) -> u8().\n{body}.",
                    error="E_NON_EXHAUSTIVE")
        assert hole in msg and "W_NON_EXHAUSTIVE" not in msg, msg
    matching(pair, "f(X,X)->1; f(false,true)->2; f(true,false)->3")
    matching(pair, "f(X,X)->1; f(false,true)->2", warning="uncovered input {true, false}")
    matching(pair, "f(X,X)->1; f(true,true)->2; f(_,_)->3", error=unreachable)
    matching(pair, "f(true,true)->1; f(false,false)->2; f(X,X)->3; f(_,_)->4",
             error="unreachable clause")
    matching(pair, "f(A,B)->case B of A->1; _->2 end")
    matching(boolean, "f(X)->case X of X->1 end")
    matching(boolean, "f(X)->case X of X->1; _->2 end", error=unreachable)
    matching(boolean, "f(X)->case X of _ when X->1; _ when not X->2 end")
    matching(boolean, "f(X)->case X of _ when X->1; true->2; _->3 end", error=unreachable)
    matching(pair, "f(A,B)->case B of _ when A->1; true->2; false->3 end")
    matching(pair, "f(A,B)->case B of _ when A->1; true->2 end",
             warning="coverage not proved for {false}")
    matching(pair, "f(A,B)->case B of _ when A->1; _ when not A->2 end")
    matching(pair, "f(A,B)->case B of true when A->1; true when not A->2; true->3; _->4 end",
             error=unreachable)
    matching(pair, "f(A,B)->case B of A->1; _ when A xor B->2 end")
    matching(pair, "f(A,B)->case B of A->1; _ when A xor B->2; _->3 end", error=unreachable)
    matching(pair, "f(A,B)->case B of A->1; _ when A->2 end",
             warning="coverage not proved for {true}")
    matching(pair, "f(A,B)->F=fun(true) when A->1; (true) when not A->2; (false)->3 end,F(B)")
    matching("i32(),boolean()", "f(X,B)->case B of _ when X<5->1; _ when X>=5->2 end")
    matching("{boolean(),boolean()}", "f({X,X})->1; f({true,false})->2; f({false,true})->3")
    matching("0..2,0..2", "f(X,X)->1; f(2,2)->2; f(_,_)->3", error=unreachable)
    matching("i32(),i32()", "f(X,X)->1; f(7,7)->2; f(_,_)->3", error=unreachable)
    matching("i32(),i32()", "f(X,X)->1; f(Y,Y)->2; f(_,_)->3", error=unreachable)
    matching("i32(),i32()", "f(X,X)->1; f(7,8)->2; f(_,_)->3")
    matching("i32(),i32()", "f(X,X)->1", warning="coverage not proved")
    matching("i32()", "f(X) when X < 0 orelse X > 2 -> 1; f(X) when X >= 0, X =< 2 -> 2")
    matching("i32()", "f(X) when X < 0 orelse X > 2 -> 1; f(3)->2; f(_)->3", error=unreachable)
    matching("i32()", "f(X) when X < 0; X > 2 -> 1; f(1)->2", warning="uncovered input {0}")
    matching("i32()", "f(X) when not (X < 0 orelse X > 2) -> 1; f(0)->2; f(_)->3",
             error=unreachable)
    matching("i32()", "f(X) when 1 div X > 0 -> 1", warning="coverage not proved")
    matching("i32()", "f(X) when X == 0 orelse 1 div X > 0 -> 1; f(0)->2; f(_)->3",
             error=unreachable)
    matching("i32()", "f(X) when X == 0 orelse 1 div X > 0 -> 1; f(3)->2; f(_)->3")
    matching("i32()", "f(X) when 1 div X > 0 -> 1; f(0) -> 2; f(_)->3")
    matching("i32()", "f(X) when true orelse (1 div X > 0) -> 1; f(_)->2", error=unreachable)
    matching("i32()", "f(X) when true or (1 div X > 0) -> 1", warning="coverage not proved")
    matching("boolean()", "f(B)->try B catch error:badarith -> 1 end, 2")
    check("""-type response(A) :: {ok, A} | {error, atom()}.
-spec f(response(integer())) -> negative | nonnegative | failed.
f({ok, I}) when I < 0 -> negative;
f({ok, _}) -> nonnegative;
f({error, _}) -> failed.""")
    check("""-spec f({ok,i32()} | {error,bad}) -> u8().
f({ok,X}) when X < 0 -> 1;
f({ok,_}) -> 2.""", warning="uncovered input {{error, bad}}")
    check("""-spec f({ok,i32()} | {error,bad}) -> 0..2147483647.
f({ok,I}) when I < 0 -> 0; f({ok,I}) -> I; f({error,_})->0.""")
    # Test the complete residual payload, including permissions lost in
    # the structural difference, for each source of a match exception.
    for kind, code in (("unique(buffer())", "E_RESOURCE_MATCH"),
                       ("once(fun(() -> ok))", "E_RESOURCE_MATCH"),
                       ("borrow_mut({u8()})", "E_RESOURCE_MATCH"),
                       ("borrow(u8())", "E_RESOURCE_MATCH"),
                       ("slice(u8())", "E_SLICE_ESCAPE"),
                       ("local(u8())", "E_LOCAL_ESCAPE")):
        header = f"-spec f({kind},boolean()) -> ok.\n"
        for body in ("f(_,true)->ok.",
                     "f(V,B)->case {B,V} of {true,_}->ok end.",
                     "f(V,B)->try {B,V} of {true,_}->ok after ok end.",
                     "f(V,B)->{true,_}={B,V},ok."):
            check(header + body, error=code)
        # The only failure is {error,bad}, which carries no restricted field.
        check(f"-spec f({{ok,{kind}}} | {{error,bad}}) -> ok.\nf({{ok,_}})->ok.",
              warning="uncovered input {{error, bad}}")
    check("-spec f(borrow(boolean())) -> ok.\nf(true)->ok.", error="E_RESOURCE_MATCH")
    check("-spec f(local(boolean())) -> ok.\nf(true)->ok.", error="E_LOCAL_ESCAPE")
    check("""-ebi([arena]).
-spec f(boolean()) -> ok | {error,atom()}.
f(B)->arena 8 of A -> case {B,A} of {true,_}->ok end end.""", error="E_RESOURCE_MATCH")
    # A parameter of a callback is not part of the closure's value.
    check("-spec f(fun((borrow(u8())) -> ok),boolean()) -> ok.\nf(_,true)->ok.",
          warning="uncovered input")
    # An incomplete branch never relaxes normal return type checking.
    matching("boolean()", "f(true) -> bad", error="expected")


def guarded_pairs():
    # The clause body sees a joined type. Subtraction must still account
    # for each exact pair or it can erase a reachable fallback.
    cases = [
        ("A andalso B", lambda a, b: a and b), ("A and B", lambda a, b: a and b),
        ("A orelse B", lambda a, b: a or b), ("A or B", lambda a, b: a or b),
        ("A xor B", lambda a, b: a != b), ("not (A xor B)", lambda a, b: a == b),
        ("A, not B; not A, B", lambda a, b: a != b),
        ("(A andalso not B) orelse (not A andalso B)", lambda a, b: a != b),
        ("not A orelse (B andalso A)", lambda a, b: not a or b),
    ]
    for guard, predicate in cases:
        first = f"f(A,B) when {guard} -> 1"
        fallback = []
        for a, b in product((False, True), repeat=2):
            values = f"{str(a).lower()},{str(b).lower()}"
            literal = f"f({values}) -> 2"
            if predicate(a, b):
                matching("boolean(),boolean()", f"{first}; {literal}; f(_,_)->3",
                         error="unreachable clause")
            else:
                fallback.append(literal)
        matching("boolean(),boolean()", "; ".join([first, *fallback]))
        matching("boolean(),boolean()", "; ".join([first, *fallback[:-1]]),
                 warning="uncovered input")


def anonymous_clauses():
    source = """-spec dispatch(fun((boolean()) -> u8()), boolean()) -> u8().
dispatch(G,X) -> G(X).
-spec run(boolean(),boolean()) -> u8().
run(X,B) -> dispatch(fun BODY end,B).
"""
    # X can be the parameter in one guard and an independent capture
    # in another. Reordering the roles preserves the two input columns.
    for body in ("(true) when X -> 1; (X) when X -> 2; (false) -> 3",
                 "(X) when X -> 1; (false) when X -> 2; (false) when not X -> 3",
                 "(true) when X -> 1; (true) when not X -> 2; (X) when not X -> 3"):
        check(source.replace("BODY", body))
    check(source.replace("BODY", "(X) when X -> 1; (false) when X -> 2"),
          warning="coverage not proved")
    check(source.replace("BODY", "(true) -> 1; (X) when X -> 2; (_) -> 3"),
          error="guard cannot match")
    check(source.replace("BODY", "(true) when Z -> 1; (Z) -> 2"), error="unbound variable Z")
    pair = source.replace("fun((boolean())", "fun((boolean(),boolean())").replace("G(X)", "G(X,X)")
    check(pair.replace("BODY", "(X,X) -> 1; (true,false) when X -> 2; (_,_) -> 3"))
    check(pair.replace("BODY", "(X,X) -> 1; (X,X) -> 2; (_,_) -> 3"), error="unreachable clause")


ebi = Path(sys.argv[1]).resolve()
with TemporaryDirectory(prefix="ebi-coverage-") as tmp:
    root = Path(tmp)
    basic()
    guarded_pairs()
    anonymous_clauses()
print("Ordered coverage, equality, correlated guards and match failure checks passed.")
