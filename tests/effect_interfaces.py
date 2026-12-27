"""FX14–16. Detect interface drift before replacing a checked dependency."""

from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

from effects import EBI, invoke, summary
from frontend_cases import runtime_function


VERSION = "2"


def source(root, path, body):
    file = root / path
    file.parent.mkdir(parents=True, exist_ok=True)
    file.write_text(body)
    return file


def package(root, entry, out, *args):
    invoke(root, "check", entry, *args, "--emit-interface", "-o", out)
    path = root / out / entry.with_suffix(".ebii").name
    data = path.read_bytes()
    assert data.startswith(f"EBI-INTERFACE {VERSION}\n".encode()), path
    assert f" contract {VERSION}\n".encode() in data, path
    return path


def inventory(directory):
    return {p.name: p.readlink() if p.is_symlink() else p.read_bytes() for p in directory.iterdir()}


def rejected_build(root, out, reason, *args, action="check"):
    snapshot = inventory(root / out)
    if action == "check":
        args = (*args, "--emit-interface")
    cmd = [EBI, action, *args, "-o", out]
    p = subprocess.run(cmd, cwd=root, capture_output=True,
                       text=True, timeout=60)
    assert p.returncode == 1 and reason in p.stderr, (cmd, p.stderr)
    assert inventory(root / out) == snapshot
    return p.stderr


def check_client(root, client, library, effect, *expected):
    dump = invoke(root, "check", client, library, "--dump-core", "--dump-runtime")
    core, runtime = dump.split("runtime-core entry=")
    name = client.stem + ":main/0"
    summary(core, name, effect)
    main = runtime_function(runtime, name)
    for operation in expected:
        assert operation in main, main


def provider(root, fx, name, definition, expression, field):
    module = f"provider{fx}"
    text = f"-module({module}).\n-export_ebi([{name}/0]).\n" + definition
    old_src = source(root, f"old/{module}.ebi", text)
    new_src = source(root, f"new/{module}.ebi", text.replace("42", f'io:format("fx{fx}~n"), 42'))
    old = package(root, old_src, "old/out")
    new = package(root, new_src, "new/out")
    first, second = (lib.read_bytes().split(b"DEFINITIONS\n", 1) for lib in (old, new))
    assert first[1] != second[1]
    check = ("check", new_src, "--require-interface", old)
    label = f'  inferred "{module}:{name}/0" '
    quiet = label + ("now=∅ " if field == "result.call" else "") + field + "=∅ child=∅"
    loud = quiet.replace(field + "=∅", field + "={io}")
    assert quiet in first[0].decode().splitlines() and loud in second[0].decode().splitlines()
    diff = invoke(root, *check, error="E_INTERFACE_CONTRACT")
    assert "expected " in diff and "actual " in diff and quiet in diff and loud in diff, diff
    # A valid old summary attached to the new definitions must fail on import.
    stale = root / f"stale{fx}.ebii"
    stale.write_bytes(first[0] + b"DEFINITIONS\n" + second[1])
    entry = source(root, "empty.ebi", "-module(empty).\nf() -> ok.\n")
    diff = invoke(root, "check", entry, stale, error="E_INTERFACE_CONTRACT")
    assert quiet in diff and loud in diff, diff

    moved = source(root, f"moved/{module}.ebi", "%% relocated\n" + text)
    invoke(root, "check", moved, "--require-interface", old)
    use = f"""-module(client{fx}).
-export([main/0]).
-spec main() -> integer().
main() -> {expression}.
"""
    normal = source(root, f"client{fx}.ebi", use)
    call = f"-> {module}:{name}/0"
    check_client(root, normal, old, "∅", call)
    check_client(root, normal, new, "{io}", call)
    pure = source(root, f"pure/client{fx}.ebi", use.replace("-spec", "-check({main/0,[pure]}).\n-spec"))
    invoke(root, "check", pure, old)
    code = "E_PURE_CALLBACK" if field == "result.call" else "E_PURE"
    error = invoke(root, "check", pure, new, error=code)
    assert f"{module}.ebii/{module}.ebi:" in error and "io:format" in error, error
    if field == "result.call":
        pure.write_text(pure.read_text().replace("F()", "42"))
        check_client(root, pure, new, "∅", call, "int 42")
    return old, new


def supplied_callbacks(root):
    text = """-module(provider).
-export_ebi([call/1, get/0, relay/1, packed/1, capture/2]).
-type work() :: fun(() -> integer()).
-type visitor() :: fun((work()) -> integer()).
-spec work() -> integer().
work() -> 42.
-spec call(visitor()) -> integer().
call(G) -> G(fun work/0).
-spec get() -> fun((visitor()) -> integer()).
get() -> fun(G) -> G(fun work/0) end.
-spec relay(visitor()) -> integer().
relay(G) -> call(G).
-spec packed(fun(({ok,work()}) -> integer())) -> integer().
packed(G) -> G({ok,fun work/0}).
-spec capture(visitor(),work()) -> integer().
capture(G,F) -> G(fun() -> F() end).
"""
    old_src = source(root, "old/provider.ebi", text)
    new_src = source(root, "new/provider.ebi", text.replace("42", 'io:format("call~n"),42'))
    old = package(root, old_src, "before")
    new = package(root, new_src, "after")
    check = ("check", new_src, "--require-interface", old)
    diff = invoke(root, *check, error="E_INTERFACE_CONTRACT")
    field = "arg1.call.arg1.call"
    assert "provider:call/1" in diff and f"{field}=∅" in diff and f"{field}={{io}}" in diff, diff
    for lib, effect in ((old, "∅"), (new, "{io}")):
        header = lib.read_text().split("DEFINITIONS\n", 1)[0].splitlines()
        for function, expected in (
            ("call/1", f"now=arg1.call {field}={effect}"),
            ("get/0", f"now=∅ result.{field}={effect} result.call=result.arg1.call"),
            ("relay/1", f"now=arg1.call {field}={effect}"),
            ("packed/1", f"now=arg1.call arg1.call.arg1.field(2).call={effect}"),
            ("capture/2", f"now=arg1.call {field}=arg2.call"),
        ):
            line = f'  inferred "provider:{function}" {expected} child=∅'
            assert line in header, (line, header)
    # An unused returned value contributes no invocation or argument
    # effect to the caller. A client can supply a visitor ignoring work.
    only_get = text.replace("call/1, get/0, relay/1, packed/1, capture/2", "get/0")
    old_src.write_text(only_get)
    new_src.write_text(only_get.replace("42", 'io:format("call~n"),42'))
    isolated = package(root, old_src, "only_get")
    diff = invoke(root, "check", new_src, "--require-interface", isolated,
                  error="E_INTERFACE_CONTRACT")
    assert "provider:get/0" in diff and f"result.{field}={{io}}" in diff, diff

    client = source(root, "client.ebi", """-module(client).
-export([main/0]).
-spec invoke(fun(() -> integer())) -> integer().
invoke(F) -> F().
-spec main() -> integer().
main() -> H = provider:get(), provider:relay(fun invoke/1) + H(fun invoke/1).
""")
    calls = ("-> provider:get/0", "-> provider:relay/1", "apply :: integer()")
    check_client(root, client, old, "∅", *calls)
    check_client(root, client, new, "{io}", *calls)
    pure = client.read_text() + "-check({main/0,[pure]}).\n"
    client.write_text(pure)
    invoke(root, "check", client, old)
    diff = invoke(root, "check", client, new, error="E_PURE_CALLBACK")
    assert "io:format" in diff, diff
    client.write_text(pure.replace("invoke(F) -> F()", "invoke(_) -> 1"))
    core = invoke(root, "check", client, new, "--dump-core")
    body = summary(core, "client:main/0", "∅")
    assert "call.arg" not in body, body
    check_client(root, client, new, "∅", *calls)


def paths(root):
    source(root, "outside.hrl", "-spec outside:answer() -> integer().\n")
    src = source(root, "paths.ebi", """-module(paths).
-include("outside.hrl").
-export_ebi([invoke/1,pick/1,start/1,unknown/2,unchecked/0,start/0]).
-spec invoke(fun(() -> ok)) -> ok.
invoke(F) -> F().
-spec pick({ok,fun(() -> ok)}) -> fun(() -> ok).
pick({ok,F}) -> F.
-spec start(fun(() -> ok)) -> pid().
start(F) -> spawn(F).
-spec unknown(atom(),atom()) -> pid().
unknown(M,F) -> spawn(M,F,[]).
-spec unchecked() -> integer().
unchecked() -> outside:answer().
-spec start() -> pid().
start() -> spawn(fun() -> io:format("hello") end).
""")
    lib = package(root, src, "paths")
    expected = {
        "invoke/1": "now=arg1.call child=∅",
        "pick/1": "now=∅ result.call=arg1.field(2).call child=∅",
        "start/1": "now={spawn} child=arg1.call",
        "start/0": "now={spawn} child={io}",
        "unchecked/0": "now=⊤ child=∅",
        "unknown/2": "now={spawn} child=⊤",
    }
    lines = [s for s in lib.read_text().splitlines() if s.startswith("  inferred ")]
    assert sorted(lines) == sorted(f'  inferred "paths:{f}" {v}' for f, v in expected.items()), lines
    src.write_text(src.read_text().replace('io:format("hello")', "ok"))
    diff = invoke(root, "check", src, "--require-interface", lib, error="E_INTERFACE_CONTRACT")
    assert "paths:start/0" in diff and "child={io}" in diff and "child=∅" in diff, diff


def instances(root):
    src = source(root, "old/generic.ebi", """-module(generic).
-export_ebi([invoke/2]).
-specialize(invoke/2,[{A,integer()},{A,binary()}]).
-spec invoke(fun((A) -> ok),A) -> ok.
invoke(F,X) -> F(X).
""")
    lib = package(root, src, "old/out")
    src.write_text(src.read_text().replace("{A,integer()},{A,binary()}", "{A,binary()},{A,integer()}"))
    invoke(root, "check", src, "--require-interface", lib)
    # A third, client-selected specialization must not change the provider.
    caller = source(root, "caller.ebi", """-module(caller).
-spec use() -> ok.
use() -> generic:invoke(fun(_) -> io:format("hello") end,hi).
""")
    dump = invoke(root, "check", caller, lib, "--dump-core")
    assert "specialization full A=hi" in dump, dump
    summary(dump, "caller:use/0", "{io}")
    prefix = '  inferred "generic:invoke/2" instance='
    rows = [s for s in lib.read_text().splitlines() if s.startswith(prefix)]
    assert len(set(rows)) == len(rows) == 2, rows
    assert all(s.endswith(" now=arg1.call child=∅") for s in rows), rows
    src.write_text(src.read_text().replace("{A,binary()},", ""))
    error = rejected_build(root, "old/out", "E_INTERFACE_CONTRACT:", src, "--require-interface", lib)
    assert "generic.ebii" in error and "instance=" in error, error


def old_format(data):
    # Recreate the v1 package, including byte lengths, without a second compiler.
    _, size, name, length, body = data.split(b"\n", 4)
    header, definitions = body[:int(length)], body[int(length):]
    header = b"".join(s for s in header.splitlines(True) if not s.startswith(b"  inferred "))
    header = header.replace(b"contract 2", b"contract 1").replace(b"contract v2", b"contract v1")
    return b"\n".join([b"EBI-INTERFACE 1", size, name, str(len(header)).encode(), header + definitions])


def rollback(root, previous, current):
    src = source(root, "both.ebi", """-module(both).
-export([main/0]).
-spec main() -> integer().
main() -> A = provider14:answer(), F = provider15:get(), A+F().
""")

    lib = package(root, src, "release", *previous)
    snapshot = inventory(root / "release")
    for opts in ([], ["--no-normalization-cache"]):
        package(root, src, "release", *reversed(previous), *opts)
        assert inventory(root / "release") == snapshot
        invoke(root, "check", src, *previous, "--require-interface", lib, *opts)

    def failed(inputs, reason):
        return rejected_build(root, "release", reason, src, *inputs)

    rejected_build(root, "release", "E_LLVM_UNSUPPORTED", src, *current, "--emit-interface", action="build")
    data = previous[1].read_bytes()
    bad = root / "bad.ebii"
    bad.write_bytes(old_format(data))
    error = failed([previous[0], bad], "E_INTERFACE:")
    assert "rebuild" in error.lower(), error
    diff = failed([*current, "--require-interface", lib], "E_INTERFACE_CONTRACT:")
    assert '"both:main/0"' in diff and "now={io}" in diff, diff
    bad.write_bytes(data.replace(b"result.call=", b"result.fall="))
    failed([previous[0], bad], "E_INTERFACE_CONTRACT:")

    client = source(root, "normal/dispatch.ebi", """-module(dispatch).
-export([main/0]).
-spec main() -> integer().
main() -> both:main().
""")
    package(root, src, "release", *current)
    check_client(root, client, lib, "{io}", "-> both:main/0")
    package(root, src, "release", *previous)
    assert inventory(root / "release") == snapshot
    check_client(root, client, lib, "∅", "-> both:main/0")


def retained_packages(root):
    # The second name contains an actual newline after Ebi parses the atom.
    original = r"""-module(producer).
-export([answer/0,'two\nlines'/0]).
-export_type([item/0]).
-type item() :: integer().
-spec answer() -> integer().
answer() -> 42.
-spec 'two\nlines'() -> ok.
'two\nlines'() -> ok.
"""
    producer = source(root, "lib/producer.ebi", original)
    consumer = source(root, "clients/consumer.ebi", """-module(consumer).
-export([main/0]).
-check({main/0,[pure]}).
-spec main() -> integer().
main() -> producer:answer() + 1.
""")
    lib = package(root, producer, "shared")
    assert 'inferred "producer:two\nlines/0"' in lib.read_text()
    rejected_build(root, "shared", "E_LLVM_UNSUPPORTED", producer, action="build")
    changed = original.replace("42", 'io:format("changed"), 42')
    producer.write_text(changed)
    error = rejected_build(root, "shared", "E_INTERFACE_CONTRACT:", producer, "--require-interface", lib)
    assert "producer:answer/0" in error and "now={io}" in error, error

    # Replacing the interface itself is allowed. Unrelated files stay untouched.
    unrelated = source(root, "shared/unrelated.ebii", "not a package")
    loop = root / "shared/loop.ebii"
    loop.symlink_to(loop.name)
    legacy = root / "shared/other.ebii"
    legacy.write_bytes(old_format((root / "old/out/provider14.ebii").read_bytes()))
    package(root, producer, "shared")
    producer.write_text(original)
    package(root, producer, "shared")
    client = package(root, consumer, "shared", lib)
    producer.write_text(original.replace("42", "43"))
    package(root, producer, "shared")
    assert unrelated.read_text() == "not a package" and legacy.exists()
    assert loop.readlink() == Path(loop.name)

    # Replacing the producer and its interface together still leaves a
    # consumer compiled against the old effect. Reject the whole batch.
    producer.write_text(changed)
    error = rejected_build(root, "shared", "E_INTERFACE_CONTRACT:", producer)
    assert "consumer.ebii" in error and "producer:answer/0" in error and "now={io}" in error, error
    # Even an unchanged empty effect set cannot make an atom usable in arithmetic.
    producer.write_text(original.replace("answer() -> integer()", "answer() -> atom()")
                        .replace("answer() -> 42", "answer() -> invalidated"))
    error = rejected_build(root, "shared", "E_INTERFACE_CONTRACT:", producer)
    assert "producer:answer/0" in error and "integer()" in error and "atom()" in error, error
    producer.write_text(original.replace("item() :: integer()", "item() :: atom()"))
    error = rejected_build(root, "shared", "E_INTERFACE_CONTRACT:", producer)
    assert 'type "item/0"' in error and "integer()" in error and "atom()" in error, error
    producer.write_text(original)
    saved = client.read_bytes()
    client.write_bytes(saved.replace(b"word=64", b"word=32"))
    error = rejected_build(root, "shared", "E_INTERFACE_CONTRACT:", producer)
    assert "logical ABI" in error and "word=64" in error and "word=32" in error, error
    client.write_bytes(old_format(saved))
    producer.write_text(original)
    error = rejected_build(root, "shared", "E_INTERFACE:", producer)
    assert "consumer.ebii" in error and "producer" in error and "rebuild" in error, error

    # Native artifacts and their own retained interface must stay in sync.
    producer.write_text("""-module(producer).
-export([answer/0]).
-spec answer() -> u32().
answer() -> 42.
""")
    invoke(root, "build", producer, "--emit-interface", "-o", "native")
    assert (root / "native/producer.o").is_file()
    producer.write_text(producer.read_text().replace("42", "43"))
    invoke(root, "build", producer, "-o", "native")
    rejected_build(root, "native", "E_OUTPUT_COLLISION:", producer)
    producer.write_text(producer.read_text().replace("u32()", "u64()"))
    diff = rejected_build(root, "native", "E_INTERFACE_CONTRACT:", producer, action="build")
    assert "producer.ebii" in diff and "producer:answer/0" in diff and "rebuild" in diff, diff
    invoke(root, "build", producer, "--emit-interface", "-o", "native")


with TemporaryDirectory(prefix="ebi-fx-interfaces-") as directory:
    root = Path(directory)
    answer = provider(root, 14, "answer", """-spec answer() -> integer().
answer() -> 42.
""", "provider14:answer()", "now")
    get = provider(root, 15, "get", """-check({get/0,[pure]}).
-spec get() -> fun(() -> integer()).
get() -> fun() -> 42 end.
""", "F = provider15:get(), F()", "result.call")
    paths(root)
    supplied_callbacks(root)
    instances(root)
    rollback(root, *zip(answer, get))
    retained_packages(root)
    print(f"PASS FX14–16 interface v{VERSION} effects, dependencies and rollback")
