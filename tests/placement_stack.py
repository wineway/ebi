"""PH01–PH06. Follow stack:hint from checked source to executable slots."""

from collections import Counter
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory
from textwrap import dedent

from llvm_host import Host, check


SOURCE = Path(__file__).resolve().parent / "placement" / "stack_values.ebi"
SYMBOL = "ebi_12_stack_values_"


def location(path, source, pos):
    line = source.count("\n", 0, pos) + 1
    column = pos - source.rfind("\n", 0, pos)
    return f"{path}:{line}:{column}"


def source_sites(dump, abi):
    source = SOURCE.read_text()
    lines = dump.splitlines()
    sites = {site["source"]: site["value_id"] for site in abi["stack_sites"]
             if site["kind"] != "caller-reservation"}
    markers = list(re.finditer(r"stack:hint\(\s*", source))
    check(len(markers) == len(sites) == dump.count(" stack@") == dump.count(" stack="), sites)
    check("stack:hint" not in dump and "stack:hint" not in str(abi["operations"]), dump)
    for marker in markers:
        declaration = location(SOURCE, source, marker.start())
        expression = location(SOURCE, source, marker.end())
        value = sites[declaration]
        core = next(line for line in lines if f" stack@{declaration} " in line)
        runtime = next(line for line in lines if f" stack={declaration} " in line)
        check(expression in core and f"value={value} stack@" in core, core)
        check(runtime.endswith(expression) and f" value={value} " in runtime, runtime)
        check(re.search(rf"effect v{value} now=\{{[^}}]*\bregion\b", dump), declaration)
        if " tuple " in runtime:
            check("suspend=0" in runtime, runtime)
        else:
            operations = [op for op in abi["operations"] if op["value_id"] == value]
            check(len(operations) == 1 and operations[0]["source"] == expression, operations)


def evidence(dest, dump):
    def report(kind):
        return json.loads((dest / f"stack_values.{kind}.json").read_text())

    abi = report("abi")
    source_sites(dump, abi)
    sites = abi["stack_sites"]
    for kind in ("allocation", "opt"):
        check(report(kind)["stack_sites"] == sites, kind)
    shapes = Counter((s["symbol"].removeprefix(SYMBOL), s["kind"], s["bytes"], s["alignment"])
                     for s in sites)
    check(shapes == {
        ("ok_value_1", "temporary", 8, 4): 1,
        ("error_value_1", "caller-reservation", 8, 4): 1,
        ("make_error_1", "caller-construction", 8, 4): 1,
        ("flags_2", "temporary", 8, 4): 1,
        ("records_1", "temporary", 1, 1): 2,
        ("ordered_2", "temporary", 8, 4): 1,
        ("empty_1", "temporary", 0, 1): 2,
        ("unused_1", "temporary", 4, 1): 1,
        ("pause_1", "temporary", 8, 4): 1,
    }, shapes)
    entries = {e["function"]: e for e in abi["entries"]}
    check([name for name, e in entries.items() if e["tagged"]] == ["stack_values:ordinary/2"],
          entries)
    slot = entries["stack_values:make_error/1"]["payload"]
    check(slot["region"] == "caller stack" and slot["offsets"] == [0, 4], slot)
    check(entries["stack_values:read_ok/1"]["parameters"][0]["offsets"] == [0, 4], entries)
    for kind in ("receives", "yields"):
        stops = abi[kind]
        check(len(stops) == 1 and stops[0]["callback"].startswith(SYMBOL + "pause_1.")
              and stops[0]["cleanup_count"] == 1, stops)
    check({row["function"] for row in abi["stack_contracts"] if row["requirement"] == "zero_alloc"
           and row["gc_heap_words"] == 0} ==
          {"ok_value", "error_value", "make_error", "records", "flags", "unused"},
          abi["stack_contracts"])

    before = (dest / "stack_values.before.ll").read_text()
    after = (dest / "stack_values.ll").read_text()
    for ir in (before, after):
        check("_hint_" not in ir and "@ebi_rt_v1_stack_push" in ir, dest)
    # The callee writes the caller's output directly. The local reader borrows
    # the original temporary, with no intervening aggregate copy.
    body = re.search(rf"^define [^\n]*@{SYMBOL}make_error_1\(.*?^}}", before, re.M | re.S)
    check(body and "getelementptr" in body.group() and "ptr %out, i32 0" in body.group(), dest)
    check(all(op not in body.group() for op in ("alloca", "stack_push", "memcpy", "memmove")),
          body.group())
    check(f"@{SYMBOL}make_error_1(ptr %stack.slot," in before, dest)
    check(re.search(rf"@{SYMBOL}read_ok_1\([^\n]*ptr %stack\.slot\)", before), dest)
    return str(abi["atoms"]["missing"])


def rejections(host, dest):
    source = host.out / "unsupported.ebi"
    # Public fixed fields have their own representation. A stack hint
    # elsewhere in this module cannot make open atoms representable.
    for field in ("ok", "boolean()", "atom()"):
        source.write_text(f"""-module(unsupported).
-export([read/1, placed/1]).
-spec read({{{field}, u8()}}) -> u8().
read({{_, X}}) -> X.
-spec placed(u8()) -> u8().
placed(X) -> {{Y}} = stack:hint({{X}}), Y.
""")
        if field == "atom()":
            message = host.run(host.ebi, "build", source, "-o", dest, error="E_LLVM_UNSUPPORTED")
            check("no fixed native field representation for atom()" in message, message)
            continue
        folder = host.out / "aggregate"
        host.run(host.ebi, "build", source, "-o", folder)
        abi = json.loads((folder / "unsupported.abi.json").read_text())
        reader = next(e for e in abi["entries"] if e["function"] == "unsupported:read/1")
        param = reader["parameters"][0]
        check(param["passing"] == "pointer" and param["offsets"] == [0, int(field != "ok")],
              param)
        check([s["symbol"] for s in abi["stack_sites"]] == ["ebi_11_unsupported_placed_1"], abi)

    def reject(body, reason):
        text = "-module(unsupported).\n" + dedent(body).strip() + "\n"
        source.write_text(text)
        host.run(host.ebi, "check", source)
        message = host.run(host.ebi, "build", source, "-o", dest, error="E_TARGET_CAPABILITY")
        at = location(source, text, text.index("stack:hint"))
        check(f"{at}: error: E_TARGET_CAPABILITY" in message and reason in message, message)

    reject("""
        -export([read/2]).
        -spec read(atom(), u8()) -> u8().
        read(Tag, X) -> {_, Y} = stack:hint({Tag, X}), Y.
    """, "fixed independent result")
    reject("""
        -export([read/1]).
        -record(row, {value :: u8()}).
        -layout(row, packed).
        -spec read(u8()) -> u8().
        read(X) ->
            P = stack:hint(
                #row{value=X}),
            #row{value=Y} = P,
            Y.
    """, "native or C layout")
    reject(f"""
        -export([read/0]).
        -spec read() -> 0..1.
        read() -> _ = stack:hint({{{2**128}}}), 1.
    """, "fixed independent result")
    reject("""
        -export([read/0]).
        -spec make() -> local(buffer()).
        make() ->
            stack:hint(
                ebi_mem:buffer(18446744073709551615)).
        -spec read() -> 0..1.
        read() -> _ = make(), 1.
    """, "LLVM layout limit")


def interfaces(host):
    peer, client = host.out / "stack_peer.ebi", host.out / "client.ebi"
    peer.write_text("""-module(stack_peer).
-export([hint/1]).
-spec hint(u8()) -> u8().
hint(X) -> {Y} = stack:hint({X}), Y.
""")
    client.write_text("""-module(client).
-export([run/1]).
-spec run(u8()) -> u8().
run(X) -> stack_peer:hint(X).
""")
    directory, dest = host.out / "lib", host.out / "published"
    host.run(host.ebi, "check", peer, "--emit-interface", "-o", directory)
    package = directory / "stack_peer.ebii"
    source, valid = peer.read_bytes(), package.read_bytes()
    peer.unlink()  # Require resolution through the embedded definitions.
    args = client, "-I", directory, "--emit-interface", "-o", dest
    host.run(host.ebi, "build", *args)
    abi = json.loads((dest / "client.abi.json").read_text())
    check([site["symbol"] for site in abi["stack_sites"]] == ["ebi_10_stack_peer_hint_1"], abi)

    def snapshot():
        return {p.name: p.read_bytes() for p in dest.iterdir()}

    def field(data):
        return str(len(data)).encode() + b"\n" + data + b"\n"

    published = snapshot()
    rejections(host, dest)
    check(snapshot() == published, dest)
    prefix = source.replace(b"stack:hint({X})", b"stack {X}")
    switched = prefix.replace(b"-export", b"-ebi([stack]).\n-export")
    for old, loc, hint in ((switched, "2:7", "remove -ebi([stack])"),
                           (prefix, "4:18", "replace the stack prefix")):
        package.write_bytes(valid.replace(field(source), field(old)))
        for action in ("check", "build"):
            msg = host.run(host.ebi, action, *args, error="E_EXTENSION")
            check(f"stack_peer.ebii/stack_peer.ebi:{loc}:" in msg and hint in msg and
                  "stack:hint(Expr)" in msg and "rebuild" in msg, msg)
            check(snapshot() == published, dest)
    package.write_bytes(valid)
    host.run(host.ebi, "build", *args)
    check(snapshot() == published, dest)


with TemporaryDirectory(prefix="ebi-placement-stack-") as root:
    host = Host([*sys.argv[1:5], root, *sys.argv[5:]])
    driver = host.out / "driver.o"
    host.compile(SOURCE.with_suffix(".cpp"), driver)
    for level in range(4):
        dest = host.out / f"O{level}"
        dump = host.run(host.ebi, "build", SOURCE, f"-O{level}", "--emit-llvm", "--dump-core",
                        "--dump-runtime", "--allocation-report", "--opt-report", "-o", dest)
        missing = evidence(dest, dump)
        runner = host.out / f"runner-{level}"
        host.link(runner, driver, dest / "stack_values.o")
        host.run(runner, missing)
    interfaces(host)

print("Stack placement, source identity, execution and migration checks passed")
