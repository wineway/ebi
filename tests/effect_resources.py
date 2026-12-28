"""FX10–11. Effect witnesses, ownership handoff and retained proof arguments."""

from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from effects import expressions, invoke, summary
from frontend_cases import proof_enabled, runtime_function


OWNERS = """-module(owners).
-export([main/0]).
-spec cleanup(unique(buffer())) -> ok.
cleanup(_) -> ok.
-spec invoke(unique(buffer())) -> ok.
invoke(B) -> cleanup(B).
-spec explicit(unique(buffer())) -> ok.
explicit(B) -> ebi_mem:free(B).
-spec pass(unique(buffer())) -> buffer().
pass(B) -> B.
-spec relay(unique(buffer())) -> buffer().
relay(B) -> pass(B).
-spec first(unique(buffer()), unique(buffer())) -> buffer().
first(A,_) -> A.
-spec fresh(non_neg_integer()) -> buffer().
fresh(N) -> {ok,B} = ebi_mem:alloc(N), B.
-spec pair(unique(buffer()), unique(buffer()), integer()) -> ok.
pair(A,B,_) -> explicit(A), explicit(B).
-spec arguments(integer()) -> ok.
arguments(X) -> pair(fresh(5),fresh(6),1 div X).
-spec direct_release() -> fun((unique(buffer())) -> ok).
direct_release() -> fun(B) -> ebi_mem:free(B) end.
-spec wrap_release() -> fun((unique(buffer())) -> ok).
wrap_release() -> fun(B) -> explicit(B) end.
-spec wrap_pass() -> fun((unique(buffer())) -> buffer()).
wrap_pass() -> fun(B) -> pass(B) end.
-spec pending_transfer() -> fun((unique(buffer()), integer()) -> buffer()).
pending_transfer() -> fun(B,X) -> try pass(B) after 1 div X end end.
-spec main() -> ok.
main() ->
    invoke(fresh(1)),
    explicit(relay(fresh(2))),
    explicit(first(fresh(3),fresh(4))),
    F = direct_release(), F(fresh(7)),
    G = wrap_release(), G(fresh(8)),
    H = wrap_pass(), explicit(H(fresh(9))),
    I = pending_transfer(), explicit(I(fresh(10),1)),
    try explicit(I(fresh(11),0)) of ok -> error(no_exception) catch error:badarith -> ok end,
    arguments(1),
    try arguments(0) of ok -> error(no_exception) catch error:badarith -> ok end.
"""

PATHS = """-module(paths).
-ebi([arena]).
-spec take(unique(buffer()), integer()) -> buffer().
take(B,_) -> B.
-spec later(unique(buffer()), integer()) -> buffer().
later(B,X) -> take(B,1 div X).
-spec guarded(unique(buffer()), integer()) -> buffer().
guarded(B,X) when X > 0 -> B;
guarded(B,_) -> B.
-spec guarded_pass(unique(buffer()), integer()) -> buffer().
guarded_pass(B,X) when 10 div X > 0 -> B;
guarded_pass(B,_) -> B.
-spec guarded_release(unique(buffer()), integer()) -> ok.
guarded_release(B,X) when 10 rem X > 0 -> ebi_mem:free(B);
guarded_release(B,_) -> ebi_mem:free(B).
-spec guard_entry(unique(buffer()), integer()) -> buffer().
guard_entry(B,X) -> guarded(B,X).
-spec fresh() -> buffer().
fresh() -> {ok,B} = ebi_mem:alloc(1), B.
-spec bound() -> ok.
bound() -> ebi_mem:read(_B = fresh(),0,1), ok.
-spec pending(integer()) -> {ok,buffer()} | {error,atom()}.
pending(X) -> try ebi_mem:alloc(3) after 1 div X end.
-spec arena_use() -> ok | {error,atom()}.
arena_use() -> arena 8 of A -> {ok,_} = ebi_mem:alloc(A,4), ok end.
-spec point() -> local({integer(),integer()}).
point() -> stack:hint({1,2}).
-spec bytes() -> local(buffer()).
bytes() -> stack:hint(ebi_mem:buffer(8)).
-spec view(buffer()) -> {ok,slice(2,u8())} | {error,bounds}.
view(B) -> ebi_slice:checked_sub(B,1,2).
-spec immutable(array(4,u8())) -> {ok,slice(2,u8())} | {error,bounds}.
immutable(A) -> ebi_slice:checked_sub(A,1,2).
-spec saved() -> fun((unique(buffer())) -> ok).
saved() -> fun(_) -> ok end.
-spec discard_owned(unique(_A)) -> ok.
discard_owned(_) -> ok.
-spec generic_buffer(unique(buffer())) -> ok.
generic_buffer(B) -> discard_owned(B).
-spec generic_atom() -> ok.
generic_atom() -> discard_owned(ok).
-spec freeze(unique(buffer())) -> binary().
freeze(B) -> ebi_mem:freeze(B).
-spec ignore() -> ok.
ignore() -> ebi_mem:alloc(1), ok.
-spec copy_bytes(buffer(), borrow_mut(buffer())) -> ok | {error,bounds}.
copy_bytes(A,B) -> ebi_mem:copy(A,0,B,0,1).
-spec mutate(borrow_mut(buffer())) -> ok | {error,bounds}.
mutate(A) -> ebi_mem:write(A,0,<<1>>).
-spec release_later(unique(buffer()), integer()) -> ok.
release_later(B,X) -> 1 div X, ebi_mem:free(B).
-spec sink(unique(buffer())) -> ok.
sink(_) -> ok.
-spec from_scope() -> ok.
from_scope() -> {ok,B} = ebi_mem:alloc(1), sink(B).
-spec from_operand() -> ok.
from_operand() -> sink(fresh()).
-spec later_transfer() -> fun((unique(buffer()), integer()) -> buffer()).
later_transfer() -> fun(B,X) -> take(B,1 div X) end.
-spec later_free() -> fun((unique(buffer()), integer()) -> ok).
later_free() -> fun(B,X) -> 1 div X, ebi_mem:free(B) end.
"""

PROOF = """-module(retained).
-export([main/0]).
-proof([witness/1]).
-spec witness(integer()) -> ebi:eq(0,0).
witness(_) -> ebi:refl().
-spec pop() -> integer().
pop() -> receive zero -> 0; one -> 1 after 0 -> 99 end.
-spec only() -> ok.
only() -> witness(pop()), ok.
-spec pair() -> integer().
pair() -> witness(pop()), pop().
-spec main() -> integer().
main() -> self() ! zero, self() ! one, pair().
"""


def baseline(root):
    for name, text in (("owners", OWNERS), ("paths", PATHS), ("retained", PROOF)):
        (root / (name + ".ebi")).write_text(text)
    owners = invoke(root, "check", "owners.ebi", "--dump-core", "--dump-runtime")
    invoke(root, "build", "owners.ebi", "-o", "out", error="E_LLVM_UNSUPPORTED")
    paths = invoke(root, "check", "paths.ebi", "--dump-core", "--dump-runtime")
    if not proof_enabled():
        return owners, paths, None
    proof = invoke(root, "check", "retained.ebi", "--dump-core", "--dump-runtime")
    before, runtime = proof.split("runtime-core entry=")
    assert "witness" not in runtime and before.count("[evaluate before erasure]") == 2, proof
    for name, count in (("pair", 2), ("only", 1)):
        code = runtime_function(runtime, f"retained:{name}/0")
        assert code.count(" call pop -> retained:pop/0") == count, code
    print("PASS 1 Rocq proof with effectful erased arguments")
    return owners, paths, before


def effects(owners, paths, proof):
    cleanup = summary(owners, "owners:cleanup/1", "{drop}")
    assert "implicit drop (scope) at owners.ebi:4:9" in cleanup, cleanup
    caller = summary(owners, "owners:invoke/1", "{drop}")
    assert re.search(r"source now drop -> owners:cleanup/1 .* -> implicit drop \(scope\) "
                     r"at owners.ebi:4:9", caller), caller
    summary(owners, "owners:explicit/1", "{resource}")
    forwarded = summary(owners, "owners:pass/1", "∅")
    assert "forward argument 1 unchanged" in forwarded and "Drop resource=" not in forwarded, forwarded
    summary(owners, "owners:relay/1", "∅")
    first = summary(owners, "owners:first/2", "{drop}")
    assert "forward argument 1 unchanged" in first and "required destructor for argument 2" in first, first
    assert re.findall(r"Drop resource=(\d+) value=\d+ scope-exit", first) == ["2"], first
    for name in ("direct_release", "wrap_release"):
        summary(owners, f"owners:{name}/0", "∅", **{"result.call": "{resource}"})
    summary(owners, "owners:wrap_pass/0", "∅", **{"result.call": "∅"})
    pending = summary(owners, "owners:pending_transfer/0", "∅", **{"result.call": "{drop}"})
    # The scope fallback alone would also give {drop}. Verify the pending
    # result itself remains protected until the after block succeeds.
    [key] = re.findall(r"Drop resource=\d+ value=(\d+) after exception", pending)
    assert re.search(r"effect context=\d+ v" + key + r" now=\{drop\}", pending), pending
    arguments = summary(owners, "owners:arguments/1", "{drop,resource}")
    assert "implicit drop (operand exception)" in arguments, arguments
    assert re.findall(r"Drop resource=(\d+) value=\d+ before-entry exception",
                      arguments) == ["1", "2"], arguments
    summary(paths, "paths:guarded/2", "∅")
    for name, now, kind in (("later/2", "{drop}", "scope exception"),
                            ("guarded_pass/2", "{drop}", "scope exception"),
                            ("guarded_release/2", "{drop,resource}", "scope exception"),
                            ("guard_entry/2", "{drop}", "scope exception"),
                            ("release_later/2", "{drop,resource}", "scope exception"),
                            ("bound/0", "{drop,resource}", "binding"),
                            ("ignore/0", "{drop,resource}", "full-expression"),
                            ("pending/1", "{drop,resource}", "pending result exception")):
        body = summary(paths, f"paths:{name}", now)
        assert f"implicit drop ({kind})" in body, body
    # The caller can clean up if preparation fails. Its fallback should not
    # hide the actual sink's destructor in the successful handoff trace.
    for name in ("from_scope", "from_operand"):
        body = summary(paths, f"paths:{name}/0", "{drop,resource}")
        assert re.search(r"source now drop -> paths:sink/1 .* -> implicit drop \(scope\)", body), body
    arena = summary(paths, "paths:arena_use/0", "{region,resource}")
    expressions(arena, "ebi_mem:__close_arena", ["{region}"])
    summary(paths, "paths:point/0", "{region}")
    summary(paths, "paths:bytes/0", "{region,resource}")
    for operation in ("view/1", "freeze/1", "copy_bytes/2", "mutate/1"):
        summary(paths, "paths:" + operation, "{resource}")
    summary(paths, "paths:immutable/1", "∅")
    for name in ("saved", "later_transfer"):
        summary(paths, f"paths:{name}/0", "∅", **{"result.call": "{drop}"})
    summary(paths, "paths:later_free/0", "∅", **{"result.call": "{drop,resource}"})
    summary(paths, "paths:generic_buffer/1", "{drop}")
    summary(paths, "paths:generic_atom/0", "∅")
    if proof is not None:
        for name, count in (("only", 1), ("pair", 2)):
            body = summary(proof, f"retained:{name}/0", "{receive}")
            expressions(body, "pop", ["{receive}"] * count)
    print("PASS FX10–11 cleanup origins, transfer and regions")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-fx-resources-") as tmp:
        dumps = baseline(Path(tmp))
        if sys.argv[2:] != ["--baseline"]:
            effects(*dumps)
