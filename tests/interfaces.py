"""Recheck imported interfaces and publish their artifacts atomically (A06, A07)."""
from argparse import ArgumentParser
import json
import os
from pathlib import Path
import re
import shutil
from subprocess import run
from tempfile import TemporaryDirectory

from frontend_cases import run_scalar

parser = ArgumentParser(description=__doc__)
parser.add_argument("ebi", type=Path)
parser.add_argument("--proofs-only", action="store_true")
options = parser.parse_args()
EBI = options.ebi.resolve()
COMMAND_TIMEOUT = 300 if options.proofs_only else 70
RUNTIME = os.getenv("EBI_TEST_RUNTIME", "1") == "1"
PACKAGE = "build" if RUNTIME else "check"
TESTS = Path(__file__).resolve().parent


def command(*args, fail=None, env=None):
    p = run(args, cwd=root, capture_output=True, text=True, timeout=COMMAND_TIMEOUT, env=env)
    text = p.stdout + p.stderr
    if (p.returncode != int(fail is not None) or
            re.search("internal error|Sanitizer|runtime error:|terminate called", text) or
            (fail and fail not in text)):
        raise AssertionError(f"{args} expected {fail} got {p.returncode}\n{text}")
    return text.strip()


def compile_library(name, body):
    path = root / "source" / f"{name}.ebi"
    path.write_text(f"-module({name}).\n" + body)
    command(EBI, "check", path, "--emit-interface", "-o", "dist")
    archive = root / "dist" / f"{name}.ebii"
    assert archive.is_file() and not (root / "dist" / f"{name}.o").exists()
    return archive


def check_summary(name, old, variants):
    for body, mismatch in variants:
        path = root / f"{name}_updated.ebi"
        path.write_text(f"-module({name}).\n" + body)
        output = command(EBI, "check", path, "--require-interface", old,
                         fail="E_INTERFACE_CONTRACT" if mismatch else None)
        if mismatch and ("expected " not in output or "actual " not in output or mismatch not in output):
            raise AssertionError(output)


def inventory(name):
    return {f.name: f.read_bytes() for f in (root / name).iterdir()}


def interfaces():
    # Only the interface is available to the client. The backend privately
    # resolves the checked call and independently protects ordinary exports.
    packet = TESTS / "drop_cases" / "packet.ebi"
    command(EBI, PACKAGE, packet, "--emit-interface", "-o", "dist")
    packaged = root / "library" / "packet.ebii"
    shutil.copyfile(root / "dist" / "packet.ebii", packaged)
    data = packaged.read_bytes()
    for field in [b'checked "packet:encode/1"', b'from "ebi_mem:alloc"',
                  b'ordinary "packet:encode_binary/1"', b"ebi:unique(ebi_mem:buffer())"]:
        if field not in data:
            raise AssertionError(field)
    (root / "client.ebi").write_text("""-module(client).
-export([main/0]).
-spec main() -> binary().
main() ->
    {ok,B}=packet:encode(<<69,66,73>>),
    ebi_mem:freeze(B).
""")
    dump = command(EBI, "check", "client.ebi", "-I", "library", "--dump-core")
    if "interface packet rechecked" not in dump or "packet.ebii/packet.ebi:" not in dump:
        raise AssertionError(dump)
    command(EBI, PACKAGE, "client.ebi", packaged, "--emit-interface", "-o", "out")
    example = TESTS.parent / "examples" / "consumer" / "packet_client.ebi"
    command(EBI, PACKAGE, example, "-I", "library", "--emit-interface", "-o", "example",
            env={**os.environ, "EBI_ROCQ": "/missing/rocq", "EBI_ROCQCHK": "/missing/rocqchk"})
    if RUNTIME:
        for directory, module in [("dist", "packet"), ("out", "client"), ("example", "packet_client")]:
            report = json.loads((root / directory / (module + ".abi.json")).read_text())
            visible = {e["function"] for e in report["entries"] if e["visibility"] == "external"}
            if module == "packet":
                assert visible == {"packet:preview/1", "packet:encode_binary/1"}
            else:
                assert visible == {module + ":main/0"}
            assert any(e["function"] == "packet:encode/1" and e["visibility"] == "internal"
                       for e in report["entries"])
    else:
        assert set(inventory("out")) == {"client.ebii"}
        command(EBI, "build", "client.ebi", packaged, "-o", "blocked", fail="E_LLVM_UNSUPPORTED")
        assert not (root / "blocked").exists()

    # A downstream package includes the full dependency closure.
    (root / "consumer.ebi").write_text("""-module(consumer).
-export([main/0]).
-spec main() -> binary().
main() -> client:main().
""")
    (root / "client.ebi").rename(root / "source" / "client.ebi")
    result = command(EBI, "check", "consumer.ebi", "-I", "out", "--dump-core")
    assert "interface client rechecked" in result and "client.ebii/packet.ebi:" in result, result
    (root / "source" / "client.ebi").rename(root / "client.ebi")

    # Neither the recorded permissions nor an old ABI may silently prevail.
    build = [EBI, "build", "client.ebi", "-I", "library", "-o", "out"]
    previous = inventory("out")
    for bad, reason in [
        (data.replace(b"EBI-INTERFACE 2", b"EBI-INTERFACE 1"), "rebuild"),
        (data.replace(b"EBI-INTERFACE 2", b"EBI-INTERFACE 9"), "E_INTERFACE"),
        (data.replace(b"word=64", b"word=32"), "E_INTERFACE_CONTRACT"),
        (data.replace(b"layout=linux-x86_64", b"layout=linux-s390xx"), "E_INTERFACE_CONTRACT"),
        (data.replace(b"from \"ebi_mem:alloc\"", b"from \"ebi_mem:false\""), "E_INTERFACE_CONTRACT"),
        (data.replace(b"module(packet)", b"module(broken)"), "E_INTERFACE"),
        (data[:-2], "E_INTERFACE"),
        (data + b"999999999999999999999999999999999\n", "E_INTERFACE"),
        (b"-spec packet:encode(binary()) -> {ok,buffer()}.\n", "E_INTERFACE"),
    ]:
        if bad == data:
            raise AssertionError("mutation did not apply")
        packaged.write_bytes(bad)
        command(*build, fail=reason)
        if inventory("out") != previous:
            raise AssertionError("bad dependency changed the previous batch")
    packaged.write_bytes(data)
    # The checked package is available independently of code generation.
    # An unsupported target signature must not publish even a valid interface.
    unsupported = root / "unsupported.ebi"
    unsupported.write_text("-module(unsupported). -export([f/0]). -spec f() -> tuple(). f() -> {1,2}.\n")
    command(EBI, "check", unsupported, "--emit-interface", "-o", "checked")
    assert set(inventory("checked")) == {"unsupported.ebii"}
    command(EBI, "build", unsupported, "--emit-interface", "-o", "out", fail="E_LLVM_UNSUPPORTED")
    assert inventory("out") == previous
    command(EBI, "verify", "client.ebi", "--emit-interface", fail="requires check or build")

    # A compatible spelling of the same contract is accepted. Moving the
    # return to a different argument changes the contract despite equal types.
    signature = """-export_ebi([pick/2]).
-spec pick(unique(buffer()), unique(buffer())) -> buffer().
"""
    left = signature + "pick(A,_) -> A.\n"
    choose = compile_library("choose", left)
    check_summary("choose", choose, [
        (left.replace("unique(buffer())", "ebi:unique(ebi_mem:buffer())")
             .replace("-> buffer().", "-> ebi:unique(ebi_mem:buffer())."), None),
        (signature + "pick(_,B) -> B.\n", "argument 2"),
        (left.replace(", unique(buffer())", ", borrow(buffer())"), "ebi:borrow"),
    ])
    changed = choose.read_bytes().replace(b"pick(A,_) -> A.", b"pick(_,B) -> B.")
    choose.write_bytes(changed)
    (root / "entry.ebi").write_text("-module(entry).\ncall() -> ok.\n")
    command(EBI, "check", "entry.ebi", choose, fail="E_INTERFACE_CONTRACT")

    # The public contract and encoded lengths stay the same. Replay must
    # still check the type of the marked field in the imported definition.
    picker = compile_library("picker", """-export_ebi([read/1]).
-record(box, {flag :: boolean(), item :: u32()}).
-spec read(u32()) -> u32().
read(N) -> R = #box{flag=true, item=N}, ebi:unpredictable(R#box.flag), N.
""")
    (root / "reader.ebi").write_text("""-module(reader).
-export([main/0]).
-spec main() -> u32().
main() -> picker:read(42).
""")
    read = [EBI, PACKAGE, "reader.ebi", picker, "--emit-interface", "-o", "reader"]
    command(*read)
    published = inventory("reader")
    picker.write_bytes(picker.read_bytes().replace(b"R#box.flag", b"R#box.item"))
    error = command(*read, fail="type mismatch")
    assert "picker.ebii/picker.ebi:" in error and inventory("reader") == published, error

    # Callback invocation and capture are part of the public surface.
    cb = """-export_ebi([wrap/1]).
-spec wrap(fun((integer()) -> integer())) -> fun((integer()) -> integer()).
"""
    fn = compile_library("holder", cb + "wrap(F) -> F.\n")
    if b"calls 1 maximum=zero" not in fn.read_bytes():
        raise AssertionError("returning a callback was counted as invoking it")
    check_summary("holder", fn, [(cb + "wrap(F) -> fun(X) -> F(X) end.\n", "parameter")])

    # Exported aliases depend on the expanded domain of private helpers.
    # Equivalent public spellings do not require a new client contract.
    typedef = """-export_type([size/0]).
-type private_size() :: non_neg_integer().
-type size() :: private_size().
value() -> 1.
"""
    sizes = compile_library("sizes", typedef)
    check_summary("sizes", sizes, [
        (typedef.replace("size() :: private_size().", "size() :: ebi:nat()."), None),
        (typedef.replace("non_neg_integer()", "binary()"), "binary()"),
    ])

    # Distinct libraries may replay one dependency. A shared module can be
    # deduplicated only if the full definition is identical in both packages.
    common = root / "source" / "common.ebi"
    common.write_text("""-module(common).
-export_ebi([value/0]).
-spec value() -> u8().
value() -> 21.
""")
    wrapper = """-export_ebi([get/0]).
-spec get() -> u8().
get() -> common:value().
"""
    first = compile_library("first", wrapper)
    second = compile_library("second", wrapper)
    (root / "diamond.ebi").write_text("""-module(diamond).
-export([main/0]).
-spec main() -> u32().
main() -> first:get() + second:get().
""")
    result = command(EBI, "build", "diamond.ebi", first, second, "--dump-core", "-o", "diamond")
    assert result.count("runtime common:value/0 ") == 1, result
    run_scalar(root, sorted((root / "diamond").glob("*.o")), """
#include <cstdint>
extern "C" int32_t ebi_7_diamond_main_0(uint32_t*);
int main() {
    uint32_t value = 0;
    return ebi_7_diamond_main_0(&value) != 0 || value != 42;
}
""")
    common.write_text(common.read_text().replace("-> 21.", "-> 22."))
    second = compile_library("second", wrapper)
    conflict = command(EBI, "check", "diamond.ebi", second, first, fail="E_INTERFACE_BINDING")
    if "common.ebi" not in conflict or "first.ebii" not in conflict or "second.ebii" not in conflict:
        raise AssertionError(conflict)

    # Private generic definitions and ordinary .hrl declarations replay from
    # the archive even when the source directory is no longer present.
    (root / "source" / "hints.hrl").write_text("-spec hints:get() -> integer().\n")
    generic = compile_library("utility", """-include("hints.hrl").
-export_ebi([id/1, discard_owned/1]).
-spec id(A) -> A.
id(X) -> X.
-spec discard_owned(unique(_T)) -> ok.
discard_owned(_) -> ok.
""")
    (root / "source").rename(root / "removed")
    (root / "uses.ebi").write_text("""-module(uses).
-export([main/0]).
-spec main() -> integer().
main() ->
    {ok,B}=ebi_mem:alloc(1),
    ok=utility:discard_owned(B),
    utility:id(42).
""")
    replay = command(EBI, "check", "uses.ebi", generic, "--dump-core", "--dump-runtime")
    assert "interface utility rechecked" in replay and "utility.ebii/utility.ebi:" in replay
    assert "utility:discard_owned" in replay and "utility:id" in replay
    (root / "bad.ebi").write_text("""-module(bad).
-spec use(unique(buffer())) -> ok.
use(X) -> utility:discard_owned(X), ebi_mem:free(X).
""")
    command(EBI, "check", "bad.ebi", generic, fail="E_USE_AFTER_MOVE")

    print("A06/A07 checked interfaces, contract changes, native diamond imports and rollback passed")


def proofs():
    # The summary and ABI cannot substitute for the Rocq derivation. Alter
    # only the function body and leave all serialized assertions intact.
    math = compile_library("mathlib", """-export_ebi([id/1]).
-total([id/1]).
-spec id(ebi:nat(N)) -> ebi:nat(N).
id(X) -> X.
""")
    (root / "dependent.ebi").write_text("""-module(dependent).
-export([main/0]).
-total([main/0]).
-spec main() -> ebi:nat(9).
main() -> mathlib:id(9).
""")
    if command(EBI, "verify", "dependent.ebi", math, "--model") != "9":
        raise AssertionError("a verified dependent library did not replay")
    command(EBI, "check", "dependent.ebi", math, env={**os.environ, "EBI_ROCQ": "/missing/rocq"},
            fail="E_ROCQ_TOOL")
    math.write_bytes(math.read_bytes().replace(b"id(X) -> X.", b"id(X) -> 0."))
    proof = command(EBI, "check", "dependent.ebi", math, fail="Rocq verification failed")
    if "mathlib.ebii/mathlib.ebi:5:" not in proof:
        raise AssertionError(proof)

    # Only the package crosses this boundary. The client must prove the
    # original disjunction and the actual application of a total function.
    package = compile_library("r12lib", """-export_ebi([pick/3,keep/1]).
-type either(N,M) :: ebi:fin(N) | ebi:fin(M).
-spec pick(ebi:nat(N),ebi:nat(M),either(N,M)) -> integer().
pick(_,_,I) -> I.
-proof([lemma/1]).
-spec lemma(ebi:nat(N)) -> ebi:eq(ebi:add(0,N),N).
lemma(_) -> ebi:auto().
-total([keep/1]).
-spec keep(ebi:nat(N)) -> ebi:nat(N).
keep(X) -> lemma(X), 0 + X.
""")
    (root / "source/r12lib.ebi").unlink()
    client = root / "importer.ebi"
    use = """-module(importer).
-export([main/0]).
-proof([same/3]).
-spec same(ebi:nat(X),ebi:nat(Y),ebi:eq(X,Y)) -> ebi:eq(X,Y).
same(_,_,H) -> ebi:exact(H).
-spec use(ebi:nat(N)) -> integer().
use(X) -> same(r12lib:keep(X),X,ebi:auto()), 42.
-spec main() -> integer().
main() -> use(5) + r12lib:pick(0,1,0) + r12lib:pick(1,0,0).
"""
    client.write_text(use)
    command(EBI, "check", client, package, "--emit-rocq", "Imported.v")
    model = (root / "Imported.v").read_text()
    for item in ("(proj1_sig (ef_r12lib__keep__1 k_N)) = k_N", r"0 < 0 \/ 0 < 1", r"0 < 1 \/ 0 < 0"):
        if item not in model:
            raise AssertionError(f"missing imported obligation {item}")
    for text, code, goal in (
        (use.replace("ebi:auto()", "ebi:refl()"), "E_REFL", "ebi:app(r12lib:keep, N) = N"),
        (use.replace("pick(0,1,0)", "pick(0,0,0)"), "E_INDEX_EVIDENCE", "0 < 0 ∨ 0 < 0"),
    ):
        client.write_text(text)
        error = command(EBI, "check", client, package, "--dump-core", "--no-normalization-cache", fail=code)
        if goal not in error or "bound@" not in error or "r12lib.ebii/r12lib.ebi:3:" not in error:
            raise AssertionError(error)
    client.write_text(use)
    # This change preserves field lengths and the public summary. Rechecking
    # private definitions is still necessary to catch the old invalid proof.
    stale = root / "stale.ebii"
    stale.write_bytes(package.read_bytes().replace(b"ebi:auto()", b"ebi:refl()"))
    error = command(EBI, "check", client, stale, fail="E_REFL")
    if "stale.ebii/r12lib.ebi:8:13:" not in error:
        raise AssertionError(error)

    print("Rocq proofs, models and source obligations replayed from checked interfaces")


with TemporaryDirectory(prefix="ebi-interfaces-") as dirname:
    root = Path(dirname)
    (root / "source").mkdir()
    (root / "library").mkdir()
    if options.proofs_only:
        proofs()
    else:
        interfaces()
