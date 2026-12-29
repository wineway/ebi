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


def aggregate_permissions():
    header = """-module(positions).
-type cell() :: ebi_heap:cell(u32()).
-spec read(cell()) -> u32().
read(C) -> ebi_heap:load(C).
-spec take(unique(cell())) -> u32().
take(C) -> ebi_heap:take(C).
"""
    def verify(source, error=None):
        check("positions", header + source, error=error)

    # Neither the location of a wrapper nor the order of disjoint arms
    # affects which positions are transferred through a callback.
    signatures = ("{r,cell()} | unique({w,cell()})", "unique({w,cell()}) | {r,cell()}",
                  "{r,cell()} | {w,unique(cell())}", "{w,unique(cell())} | {r,cell()}")
    incompatible = ("unique({r,cell()}) | {w,cell()}", "{w,cell()} | unique({r,cell()})",
                    "{w,cell()} | {r,cell()}")
    for declared in signatures:
        for actual in signatures + incompatible:
            read = "take" if "unique({r" in actual else "read"
            write = "take" if actual in signatures else "read"
            verify(f"""-spec op({actual}) -> u32().
op({{r,C}}) -> {read}(C);
op({{w,C}}) -> {write}(C).
-spec via(fun(({declared}) -> u32()), cell()) -> u32().
via(F,C) -> F({{r,C}}).
-spec run(cell()) -> u32().
run(C) -> via(fun op/1, C), read(C).
""", "E_CALLBACK_PERMISSION" if actual in incompatible else None)

        op = f"""-spec op({declared}) -> u32().
op({{r,C}}) -> read(C);
op({{w,C}}) -> take(C).
-spec run(r | w, HOLDER) -> u32().
run(K,C) -> BODY.
"""
        choice = "V = case K of r -> {r,C}; w -> {w,C} end, "
        for holder in ("cell()", "unique(cell())"):
            for again in ("", ", read(C)"):
                def call(body, error=None):
                    verify(op.replace("HOLDER", holder).replace("BODY", body + again), error)

                error = ("E_PERMISSION" if holder == "cell()" else
                         "E_USE_AFTER_MOVE" if again else None)
                call("op({K,C})", error)
                call(choice + "op(V)", error)
                call("case K of r -> op({K,C}); w -> 0 end")
                call(choice + "case V of {r,_} -> op(V); _ -> 0 end")

        # A concurrent second argument overlaps even if one possible arm
        # of the first would only read the cell. Check both operand orders.
        for reverse in (True, False):
            types = f"cell(), {declared}" if reverse else f"{declared}, cell()"
            args = "C,V" if reverse else "V,C"
            verify(f"""-spec pair({types}) -> u32().
pair(_,_) -> 0.
-spec run(r | w, unique(cell())) -> u32().
run(K,C) -> {choice}pair({args}).
""", "E_BORROW_CONFLICT")

    # A finite subset of the possible tags can exclude the only
    # transferring arm even when the tag is not a single literal.
    for read_arm in ("{r,cell()} | {s,cell()}", "{s | r,cell()}"):
        formal = f"{read_arm} | unique({{w,cell()}})"
        ops = f"""-spec op({formal}) -> u32().
op({{r,C}}) -> read(C);
op({{s,C}}) -> read(C);
op({{w,C}}) -> take(C).
-spec relay({formal}) -> u32().
relay(X) -> op(X).
"""
        for fun in ("op", "relay"):
            for prefix, actual in (("", "{K,C}"), ("X = {K,C}, ", "X")):
                body = f"run(K,C) -> {prefix}{fun}({actual}), read(C)."
                verify(ops + "-spec run(r | s, cell()) -> u32().\n" + body)
                verify(ops + "-spec run(r | w, cell()) -> u32().\n" + body, "E_PERMISSION")
                verify(ops + "-spec run(r | w, unique(cell())) -> u32().\n" + body,
                       "E_USE_AFTER_MOVE")
            narrowed = f"""-spec run(r | s | w, unique(cell())) -> u32().
run(K,C) ->
    X = {{K,C}},
    case X of {{w,_}} -> 0; _ -> {fun}(X) end,
    read(C).
"""
            verify(ops + narrowed)
            verify(ops + narrowed.replace("{w,_}", "{r,_}"), "E_USE_AFTER_MOVE")
            verify(ops + narrowed.replace("read(C).", f"{fun}(X), read(C)."), "E_USE_AFTER_MOVE")

    for field in ("{r,A} | {w,A}", "{r,A} | unique({w,A})", "{r,A} | {w,unique(A)}",
                  "{r,borrow(A)} | {w,A}", "borrow({r,A}) | {w,A}"):
        for holder in ("cell()", "unique(cell())"):
            for tag in ("r", "w"):
                for again in ("", ", read(C)"):
                    error = None
                    if tag == "w":
                        error = ("E_PERMISSION" if holder == "cell()" else
                                 "E_USE_AFTER_MOVE" if again else None)
                    verify(f"""-spec via({field}, fun((A) -> u32()), fun((A) -> u32())) -> u32().
via({{r,X}}, F, _) -> Y = X, F(Y);
via({{w,X}}, _, G) -> {{Z}} = {{X}}, G(Z).
-spec run({holder}) -> u32().
run(C) -> via({{{tag},C}}, fun read/1, fun take/1){again}.
""", error)

    # Same tag but different arities, nested under another tuple.
    verify("""-spec op({x, {item,cell()} | unique({item,cell(),u32()})}) -> u32().
op({x,{item,C}}) -> read(C);
op({x,{item,C,_}}) -> take(C).
-spec run(cell()) -> u32().
run(C) -> V = {x,{item,C}}, op(V), read(C).
""")
    # A concrete sibling does not become inferable when A is substituted.
    verify("""-spec op({A,cell()}) -> u32().
op({_,C}) -> take(C).
-spec run(unique(cell())) -> u32().
run(C) -> op({ok,C}).
""", "E_PERMISSION")

    for outer in ("borrow", "borrow_mut", "unique"):
        for inner in ("borrow", "borrow_mut", "unique"):
            if outer == inner:
                continue
            for position in ("FIELD", "fun((FIELD) -> ok)", "fun(() -> FIELD)"):
                field = position.replace("FIELD", f"{outer}({{x,{inner}(cell())}})")
                verify(f"-spec refuse({field}) -> ok.\nrefuse(_) -> ok.\n", "E_PERMISSION")


def tagged_callbacks():
    router = (TESTS / "permissions/router.ebi").read_text()
    routes = (TESTS / "permissions/routes.ebi").read_text()
    archive = root / "callbacks/router.ebii"
    check("router", router, "--emit-interface", "-o", archive.parent)
    data = archive.read_bytes()
    assert b"receives arg1.2/2[peek|watch] invoke=one" in data
    # The permission path denotes a set. The full declared type retains
    # constructor order, which matters to physical representation.
    reversed_tags = router.replace("watch | peek", "peek | watch")
    assert "receives arg1.2/2[peek|watch] invoke=one" in check("router", reversed_tags)
    check("router", reversed_tags, "--require-interface", archive, error="E_INTERFACE_CONTRACT")
    assert b"receives arg1.2/2[one] invoke=one" in data
    assert b"receives arg1.2/2[two] invoke=many" in data
    check("router", router.replace("G(), G()", "G()"), "--require-interface", archive,
          error="E_INTERFACE_CONTRACT")
    check("router", router.replace("F();", "F(), F();"), error="E_ONCE")
    (root / "router.ebi").unlink()
    check("routes", routes, archive)
    check("routes", routes.replace("true -> watch; false -> peek",
                                   "true -> watch; false -> give"),
          archive, error="E_USE_AFTER_MOVE")
    check("routes", routes.replace("true -> peek; false -> watch",
                                   "true -> peek; false -> give"),
          archive, error="E_USE_AFTER_MOVE")
    check("routes", routes.replace("two, fun() -> ebi_heap:load(C)",
                                  "two, fun() -> ebi_heap:take(C)"), archive, error="E_ONCE")
    check("routes", routes.replace("router:apply_one(C, Choice).",
                                  "router:apply_one(C, Choice), read(C)."),
          archive, error="E_USE_AFTER_MOVE")
    # The same source field cannot select two transfer conventions.
    check("routes", routes.replace("{right, fun take/1}", "{left, fun take/1}"),
          archive, error="E_CALLBACK_PERMISSION")

    # Neither the declaration order nor the order of construction provides
    # the correspondence between slots in the actual and formal types.
    reverse = router.replace("{left, fun((A) -> u32())} | {right, fun((A) -> u32())}",
                             "{right, fun((A) -> u32())} | {left, fun((A) -> u32())}")
    reverse = reverse.replace("none | {some, fun((A) -> u32())}",
                              "{some, fun((A) -> u32())} | none")
    check("router", reverse)
    check("routes", routes)
    check("routes", routes.replace("true -> {some, fun take/1}; false -> none",
                                   "true -> none; false -> {some, fun take/1}"))
    check("router", router.replace("apply_one(A,", "apply_one(borrow(A),"))
    check("routes", routes, error="E_PERMISSION")
    check("router", router.replace("left, fun((A)", "left, fun((borrow(A))"))
    check("routes", routes, error="E_CALLBACK_PERMISSION")


def forwarded_record_field():
    # A checked receiver may see only a function type, even after
    # substituting the record's actual field through several wrappers.
    library = """-module(shelve).
-export_ebi([run/2, forward/2]).
-type cell() :: ebi_heap:cell(u32()).
-type callback() :: fun(() -> u32()).
-record(box, {data :: cell(), action :: callback()}).
-spec run(unique(cell()), callback()) -> u32().
run(C, F) -> receive_box(#box{data = C, action = F}).
-spec forward(unique(cell()), callback()) -> u32().
forward(C,F) -> run(C,F).
-spec receive_box(unique(#box{})) -> u32().
receive_box(B) ->
    ebi_heap:take(B#box.data),
    G = B#box.action,
    G().
"""
    client = """-module(host).
-export([entry/1]).
-spec entry(u32()) -> u32().
entry(N) ->
    {ok, C} = heap:new(N), {ok, D} = heap:new(N),
    F=fun() -> EXPR end,
    shelve:forward(C, F).
"""
    live = library.replace("    ebi_heap:take(B#box.data),\n    G = B#box.action,",
                           "    G = B#box.action,\n    ebi_heap:take(B#box.data),")
    for source, stale in ((library, True), (live, False)):
        archive = root / "boxes/shelve.ebii"
        check("shelve", source, "--emit-interface", "-o", archive.parent)
        assert (b'permission "arg2 no_resource_capture"' in archive.read_bytes()) == stale
        if stale:
            check("shelve", live, "--require-interface", archive, error="E_INTERFACE_CONTRACT")
        (root / "shelve.ebi").unlink()
        check("host", client.replace("EXPR", "N"), archive)
        code = "E_RESOURCE_CAPTURE" if stale else None
        for body in ("ebi_heap:take(D)", "ebi_heap:load(D)"):
            check("host", client.replace("EXPR", body), archive, error=code)
        nested = client.replace("F=fun() -> EXPR end",
                                "G = fun() -> ebi_heap:take(D) end, F = fun() -> G() end")
        check("host", nested, archive, error=code)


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
    aggregate_permissions()
    tagged_callbacks()
    forwarded_record_field()
    recursive_modes()
    forwarding()
