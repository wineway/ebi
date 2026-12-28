"""PM28. Independent parameter, receiver and payload conventions."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable
from monad_fixtures import MONAD

EBI = executable(sys.argv[1])
TESTS = Path(__file__).parent
RESULT = (TESTS / "variants/bind_result.ebi").read_text()
CLIENT = (TESTS / "permissions/permissions.ebi").read_text()
FORWARD = """-module(forward).
-export_ebi([via/2, choose/3]).
-spec via(A, fun((A) -> B)) -> B.
via(X,K) -> Y = X, {V} = {Y}, K(V).
-spec choose(A, A, fun((A) -> B)) -> B.
choose(X, Y, K) -> K(X).
"""
CALL = """-module(use).
-type cell() :: ebi_heap:cell(u32()).
-spec consume(unique(cell())) -> u32().
consume(C) -> ebi_heap:take(C).
-spec use(unique(cell())) -> u32().
use(C) -> BODY.
"""


def check(module, text, *opts, error=None):
    path = root / f"{module}.ebi"
    path.write_text(text)
    cmd = [EBI, "check", path, "--dump-core", *opts]
    result = subprocess.run(cmd, cwd=root, capture_output=True, text=True, timeout=20)
    assert result.returncode == (error is not None), (cmd, text, result.stderr)
    if error:
        assert error in result.stderr, (cmd, text, result.stderr)
    return result.stdout


def modes():
    (root / "monad.ebi").write_text(MONAD)
    impl = root / "bind_result.ebi"
    impl.write_text(RESULT)
    for flags in ((), ("--no-partial-specialization",)):
        dump = check("permissions", CLIENT, *flags)
        assert dump.count("instance bind_result:bind/2") == 3, dump
        assert "permission arg1.2/2[ok] -> arg2.call.arg1 dependent" in dump, dump
        assert "permission arg1 -> result.2/2[ok] unique" in dump, dump
        assert "parameter 1 inferred borrow_mut" in dump, dump
        assert "parameter 1 inferred unique" in dump, dump
        check("permissions", CLIENT.replace("unique(input())", "input()"), *flags,
              error="E_PERMISSION")
        check("permissions", CLIENT.replace("unique(input())", "borrow_mut(input())"), *flags,
              error="E_PERMISSION")
        check("permissions", CLIENT.replace("fun get/1", "fun take/1"), *flags,
              error="E_USE_AFTER_MOVE")
        check("permissions", CLIENT.replace("fun set/1", "fun take/1"), *flags,
              error="E_USE_AFTER_MOVE")
    # Calling a reusable function twice still needs two valid owners.
    impl.write_text(RESULT.replace("-> F(X).", "-> F(X), F(X)."))
    check("permissions", CLIENT, error="E_USE_AFTER_MOVE")
    impl.write_text(RESULT)
    check("bind_result", RESULT, "--emit-interface", "-o", "result_pkg")
    impl.unlink()
    check("permissions", CLIENT, "result_pkg/bind_result.ebii")


def fields():
    retry = (TESTS / "permissions/retry_field.ebi").read_text()
    impl = root / "bind_result.ebi"
    impl.write_text(RESULT)
    step = "R := R#r{t <- attempt(R#r.t,true)},"
    assert step in retry
    for new, error in (
        (step + " _ = ebi_heap:load(C),", "E_USE_AFTER_MOVE"),
        (step + " _ = ebi_heap:take(D),", "E_USE_AFTER_MOVE"),
        (step + " R := R#r{other = R#r.t},", "E_RESOURCE_VERSION"),
        (step.replace("R#r.t", "C"), "E_RESOURCE_VERSION"),
        (step.replace("R#r.t", "R#r.other"), "E_RESOURCE_VERSION"),
        (step.replace("R#r.t", "D"), "E_RESOURCE_VERSION"),
        (step.replace("attempt(R#r.t,true)", "bind_result:pure(R#r.t)"), None),
    ):
        check("retry_field", retry.replace(step, new, 1), error=error)
    check("retry_field", retry, "--require-interface", "result_pkg/bind_result.ebii")
    impl.unlink()
    (root / "monad.ebi").unlink()
    check("retry_field", retry, "result_pkg/bind_result.ebii")
    (root / "monad.ebi").write_text(MONAD)

    # Calling a continuation twice requires both a reusable environment and
    # a valid argument on each call. Exercise each constraint independently.
    impl.write_text(RESULT.replace("-> F(X).", "-> F(X), F(X)."))
    check("retry_field", retry, error="E_USE_AFTER_MOVE")
    captured = """-module(reader).
-type cell() :: ebi_heap:cell(u32()).
-record(r, {t :: u32(), other :: cell()}).
-spec test(unique(#r{})) -> bind_result:result(u32()).
test(R) ->
    maybe
        _ <- bind_result:pure(R#r.t),
        bind_result:pure(ebi_heap:take(R#r.other))
    end.
"""
    check("reader", captured, error="E_ONCE")
    check("reader", captured.replace("ebi_heap:take", "ebi_heap:load"))
    impl.write_text(RESULT)


def paths():
    # A parameter may feed the same callback argument through the same
    # field index on different alternatives. The contract records which.
    send = """-module(reader).
-export_ebi([send_to/2]).
-type choice(A) :: {left,A} | {right,A}.
-spec send_to(choice(A), fun((A) -> ok)) -> ok.
send_to({left,X}, F) -> F(X);
send_to({right,_}, _) -> ok.
"""
    archive = root / "choices/reader.ebii"
    for other in ("right,A", "left,A,boolean()"):
        extra = ",_" if "boolean" in other else ""
        right = other.split(",")[0]
        source = send.replace("right,A", other).replace("{right,_}", f"{{{right},_{extra}}}")
        check("reader", source, "--emit-interface", "-o", archive.parent)
        assert b'permission "arg1.2/2[left] -> arg2.call.arg1 dependent"' in archive.read_bytes()
        check("reader", source.replace("X", "Value"), "--require-interface", archive)
        changed = source.split("send_to({left,X}")[0] + f"""send_to({{left,_}}, _) -> ok;
send_to({{{right},X{extra}}}, F) -> F(X).
"""
        check("reader", changed, "--require-interface", archive, error="E_INTERFACE_CONTRACT")

    # The value of after is discarded even when it aliases an argument.
    # A consuming operation in after still requires ownership.
    cleanup = """-module(reader).
-type cell() :: ebi_heap:cell(u32()).
-spec read(A, fun((A) -> u32())) -> u32().
read(C,F) -> try F(C) after C end.
-spec use(cell()) -> u32().
use(C) -> read(C, fun(X) -> ebi_heap:load(X) end).
"""
    check("reader", cleanup)
    consume = cleanup.replace("try F(C) after C", "try 0 after F(C)")
    check("reader", consume.replace("ebi_heap:load(X)", "ebi_heap:take(X)"),
          error="E_PERMISSION")


def recursive_modes():
    # The callback receives X, but either input can occupy that position.
    # Rechecking the selected reader must not infer the writer's or the
    # consumer's convention, including for privately forwarded arguments.
    direct = """-module(looping).
-export_ebi([swap/4]).
-spec swap(A,A,fun((A) -> B),boolean()) -> B.
swap(X,Y,F,true) -> swap(Y,X,F,false);
swap(X,_,F,false) -> F(X).
"""
    mutual = direct.replace("swap(Y,X,F,false)", "again(Y,X,F)") + """
-spec again(A,A,fun((A) -> B)) -> B.
again(X,Y,F) -> swap(X,Y,F,false).
"""
    client = """-module(reader).
-type cell() :: ebi_heap:cell(u32()).
-spec take(unique(cell())) -> u32().
take(C) -> ebi_heap:take(C).
-spec get(cell()) -> u32().
get(C) -> ebi_heap:load(C).
-spec modify(borrow_mut(cell())) -> u32().
modify(C) -> ok = ebi_heap:store(C,7), 7.
-spec run(unique(cell()),unique(cell()),boolean()) -> u32().
run(X,Y,B) -> looping:swap(X,Y,fun take/1,B).
"""
    for group, impl in enumerate((direct, mutual)):
        package = f"rec{group}"
        check("looping", impl, "--emit-interface", "-o", package)
        (root / "looping.ebi").unlink()
        archive = root / package / "looping.ebii"
        for callback, mode in (("fun take/1", "unique"), ("fun modify/1", "borrow_mut"),
                               ("fun(C) -> ebi_heap:take(C) end", "unique")):
            called = client.replace("fun take/1", callback)
            dump = check("reader", called, archive)
            for pos in (1, 2):
                assert dump.count(f"parameter {pos} inferred {mode}") == group + 1, dump
            check("reader", called.replace(",unique(cell()),boolean", ",cell(),boolean"),
                  archive, error="E_PERMISSION")
        read = client.replace("fun take/1", "fun get/1").replace(
            "unique(cell()),unique(cell())", "cell(),cell()")
        check("reader", read, archive)
        check("reader", client.replace("fun take/1,B).", "fun take/1,B), get(Y)."), archive,
              error="E_USE_AFTER_MOVE")
        once = impl.replace("fun((A) -> B)", "once(fun((A) -> B))")
        check("looping", once)
        check("looping", once.replace("true) -> ", "true) -> F(X), "), error="E_ONCE")

    # Y is written locally and passed to a consuming parameter on the
    # recursive edge. Only its inferred permission can be strengthened.
    source = """-module(reader).
-type cell() :: ebi_heap:cell(u32()).
-spec take(unique(cell())) -> u32().
take(C) -> ebi_heap:take(C).
-spec modify(borrow_mut(cell())) -> ok.
modify(C) -> ebi_heap:store(C,7).
-spec swap(A,A,fun((A) -> B),fun((A) -> ok),boolean()) -> B.
swap(X,Y,F,G,true) -> G(Y), swap(Y,X,F,G,false);
swap(X,_,F,_,false) -> F(X).
-spec run(unique(cell()),unique(cell()),boolean()) -> u32().
run(X,Y,B) -> swap(X,Y,fun take/1,fun modify/1,B).
"""
    dump = check("reader", source)
    assert "parameter 2 inferred unique" in dump, dump
    check("reader", source.replace("swap(A,A", "swap(A,borrow_mut(A)"), error="E_PERMISSION")


def forwarding():
    check("forward", FORWARD, "--emit-interface", "-o", "lib")
    archive = root / "lib/forward.ebii"
    assert b'permission "arg1 -> arg2.call.arg1 dependent"' in archive.read_bytes()
    changed = FORWARD.replace("-> K(X).", "-> K(Y).")
    check("forward", changed, "--require-interface", archive, error="E_INTERFACE_CONTRACT")
    (root / "forward.ebi").unlink()
    for body, error in (
        ("forward:via(C, fun consume/1)", None),
        ("forward:via(C, fun consume/1), consume(C)", "E_USE_AFTER_MOVE"),
        ("forward:via(C, fun(X) -> ebi_heap:load(X) end), consume(C)", None),
        ("forward:via(C, fun(X) -> ebi_heap:store(X,8) end), consume(C)", None),
        ("forward:via(C, fun(X) -> ebi_heap:take(X) end), consume(C)", "E_USE_AFTER_MOVE"),
    ):
        check("use", CALL.replace("BODY", body), archive, error=error)
    fixed = FORWARD.replace("via(A,", "via(borrow(A),")
    check("forward", fixed)
    check("use", CALL.replace("BODY", "forward:via(C, fun consume/1)"), error="E_PERMISSION")
    fixed = FORWARD.replace("via(A, fun((A)", "via(A, fun((borrow(A))")
    check("forward", fixed)
    check("use", CALL.replace("BODY", "forward:via(C, fun consume/1)"),
          error="E_CALLBACK_PERMISSION")


with TemporaryDirectory(prefix="ebi-payload-") as folder:
    root = Path(folder)
    modes()
    fields()
    paths()
    recursive_modes()
    forwarding()
