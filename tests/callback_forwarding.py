"""PM28. Infer bounds through abstract operations and replay exact forwarding paths."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable
from monad_fixtures import MONAD


EBI = executable(sys.argv[1])
VISIT = """-module(visitable).
-kind M :: type() -> type().
-callback visit(M(A), fun((A) -> ok)) -> ok.
"""
BOX = """-module(boxes).
-behaviour(visitable, [box/1]).
-export_type([box/1]).
-export_ebi([visit/2]).
-type box(A) :: {box, A}.
-spec visit(box(A), fun((A) -> ok)) -> ok.
visit({box, X}, K) -> BODY.
"""
VIA = """-module(via).
-export_ebi([go/3]).
-spec go(M(A), fun((A) -> ok), fun((A) -> ok)) -> ok when M :: visitable().
go(Box, F, G) -> M:visit(Box, F).
"""
CLIENT = """-module(client).
-spec use(boxes:box(i32()), once(fun((i32()) -> ok)), fun((i32()) -> ok)) -> ok.
use(X, F, G) -> via:go(X, F, G).
"""
CHAIN = """-module(chain).
-export_ebi([chain/2]).
-spec chain(M(A), fun((A) -> M(B))) -> M(B) when M :: monad().
chain(X, F) -> M:bind(X, F).
"""
USE = """-module(use).
-spec use(IMPL:result(i32()), once(fun((i32()) -> IMPL:result(i32())))) ->
    IMPL:result(i32()).
use(X, K) -> chain:chain(X, K).
"""


def check(module, text, *args, error=None):
    src = root / f"{module}.ebi"
    src.write_text(text)
    proc = subprocess.run([EBI, "check", src, "--dump-core", *args], text=True,
                          capture_output=True, timeout=20)
    if error is not None:
        assert proc.returncode == 1 and error in proc.stderr, (text, args, proc.stderr)
        return proc.stderr
    assert proc.returncode == 0, (text, args, proc.stderr)
    return proc.stdout


def once(text):
    return text.replace("fun((A) -> ok)", "once(fun((A) -> ok))")


def declared():
    (root / "visitable.ebi").write_text(once(VISIT))
    for text in (BOX, once(BOX)):
        for body in ("ok", "K(X)", "case X =:= X of true -> K(X); false -> K(X) end"):
            check("boxes", text.replace("BODY", body))
        for body in ("K(X), K(X)", "F = K, K(X), F(X)",
                     "try K(X) catch _:_ -> K(X) end", "try K(X) after K(X) end"):
            check("boxes", text.replace("BODY", body), error="E_ONCE")
    changed = BOX.replace("fun((A)", "fun((unique(A))").replace("BODY", "ok")
    check("boxes", changed, error="E_BEHAVIOUR_TYPE")
    for text in (VIA, once(VIA)):
        dump = check("via", text)
        assert "parameter 2 maximum calls 1" in dump, dump
        assert "forward arg2 -> M:visit/2 arg2 bound=one" in dump, dump
    for body in ("M:visit(Box, F), M:visit(Box, F)",
                 "M:visit(Box, fun(X) -> F(X), F(X) end)"):
        check("via", once(VIA).replace("M:visit(Box, F)", body), error="E_ONCE")
    (root / "visitable.ebi").write_text(VISIT)
    check("via", once(VIA), error="E_ONCE")


def higher_order():
    caller = """-module(caller).
-spec call(fun((once(fun(() -> ok))) -> ok), once(fun(() -> ok))) -> ok.
call(F, G) -> BODY.
"""
    for body in ("F(G)", "F(fun() -> G() end)"):
        check("caller", caller.replace("BODY", body))
        check("caller", caller.replace("BODY", body + ", G()"), error="E_ONCE")
    check("caller", caller.replace("BODY", "F(fun() -> G(), G() end)"), error="E_ONCE")
    # Distinct formal arguments can refer to a single source at the call.
    text = """-module(caller).
-spec invoke(fun(() -> ok), fun(() -> ok)) -> ok.
invoke(F, G) -> F(), G().
-spec test(once(fun(() -> ok))) -> ok.
test(F) -> invoke(F, F).
"""
    check("caller", text, error="E_ONCE")
    keep = """-module(caller).
-export_ebi([keep/1, defer/1]).
-spec keep(fun(() -> ok)) -> {saved, fun(() -> ok)}.
keep(F) -> {saved, F}.
-spec defer(fun(() -> ok)) -> fun(() -> ok).
defer(F) -> fun() -> F() end.
"""
    dump = check("caller", keep)
    assert "forward arg1 -> return result.field(2)" in dump, dump
    assert "forward arg1 -> return result.capture" in dump, dump
    for body in ("{saved, G} = keep(F), G(), F()", "G = defer(F), F(), G()"):
        check("caller", keep + f"-spec test(once(fun(() -> ok))) -> ok.\ntest(F) -> {body}.\n",
              error="E_ONCE")


def shared_positions():
    # The two fields coexist and name one callback. The selected branch
    # determines whether one or both of them are invoked.
    base = """-module(counts).
-type cb() :: fun(() -> ok).
-type pair() :: {left,cb(),cb()} | {right,cb(),cb()} | {both,cb(),cb()}.
-spec visit(pair()) -> ok.
visit({left,F,_}) -> F();
visit({right,_,G}) -> G();
visit({both,F,G}) -> F(), G().
-spec relay(pair()) -> ok.
relay(X) -> visit(X).
"""
    for binding in ("H", "fun() -> H() end"):
        for call in ("visit", "relay"):
            source = base + f"""-spec use(left | right, once(cb())) -> ok.
use(K,H) -> F = {binding}, {call}({{K,F,F}})"""
            check("counts", source + ".")
            check("counts", source + ", H().", error="E_ONCE")
            check("counts", source.replace("left | right", "left | both") + ".", error="E_ONCE")


def interface():
    out = root / "interface"
    check("via", VIA, "--emit-interface", "-o", out)
    archive = out / "via.ebii"
    body = archive.read_bytes()
    assert b'forwards "arg2" to "M:visit/2" "arg2" bound=dependent transfers=one' in body
    # Local names have no authority. Positions, destinations and multiplicity do.
    check("via", VIA.replace("F", "Callback"), "--require-interface", archive)
    for changed in ("M:visit(Box, G)", "M:visit(Box, F), M:visit(Box, F)"):
        msg = check("via", VIA.replace("M:visit(Box, F)", changed), "--require-interface",
                    archive, error="E_INTERFACE_CONTRACT")
        assert "forwards" in msg, msg
    pair = VIA.replace("go/3", "go/2").replace("M(A), fun((A) -> ok), fun((A) -> ok)",
                                             "M(A), {fun((A) -> ok), fun((A) -> ok)}")
    pair = pair.replace("Box, F, G", "Box, {F, G}")
    dump = check("via", pair)
    assert "forward arg2.field(1) -> M:visit/2 arg2" in dump, dump
    for name in ("via", "visitable"):
        (root / f"{name}.ebi").unlink()
    for implementation, error in (("K(X)", None), ("K(X), K(X)", "E_ONCE")):
        (root / "boxes.ebi").write_text(BOX.replace("BODY", implementation))
        check("client", CLIENT, archive, error=error)
    archive.write_bytes(body.replace(b'forwards "arg2"', b'forwards "arg3"'))
    (root / "boxes.ebi").write_text(BOX.replace("BODY", "K(X)"))
    check("client", CLIENT, archive, error="E_INTERFACE_CONTRACT")
    archive.write_bytes(body)


def selection():
    (root / "monad.ebi").write_text(MONAD)
    for module in ("bind_result", "bind_redirect", "bind_custom"):
        path = Path(__file__).with_name("variants") / f"{module}.ebi"
        (root / path.name).write_bytes(path.read_bytes())
    (root / "chain.ebi").write_text(CHAIN)
    for module in ("bind_result", "bind_redirect", "bind_custom"):
        text = USE.replace("IMPL", module)
        check("use", text, error="E_ONCE" if module == "bind_custom" else None)
        check("use", text.replace("once(fun", "fun").replace(")))) ->", "))) ->"))
    check("chain", CHAIN.replace("fun((A) -> M(B))", "once(fun((A) -> M(B)))"), error="E_ONCE")


with TemporaryDirectory(prefix="ebi-forwarding-") as folder:
    root = Path(folder)
    declared()
    higher_order()
    shared_positions()
    interface()
    selection()
