"""M07. Retain exactly the effectful proof arguments through LLVM emission."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host


# A native host enqueues two messages to distinguish the two reads. Only
# the first read is an argument to the erased proof.
SOURCE = """-module(retained).
-export([pair/0]).
-proof([witness/1]).
-spec witness(integer()) -> ebi:eq(0,0).
witness(_) -> ebi:refl().
-spec pop() -> byte().
pop() -> receive zero -> 0; one -> 1 after 0 -> 99 end.
-spec only() -> ok.
only() -> witness(pop()), ok.
-spec pair() -> byte().
pair() -> witness(pop()), pop().
"""


def test(work):
    ebi = Path(sys.argv[1]).resolve()
    native = len(sys.argv) > 2
    (work / "retained.ebi").write_text(SOURCE)
    if native:
        command = [ebi, "build", "retained.ebi", "-o", "release", "--emit-rocq", "release/Model.v"]
    else:
        command = [ebi, "verify", "retained.ebi", "--emit-rocq", "Model.v"]
    p = subprocess.run([*command, "--dump-core", "--dump-runtime"], cwd=work,
                       text=True, capture_output=True, timeout=600)
    if p.returncode or "Sanitizer" in p.stderr or "runtime error:" in p.stderr:
        raise AssertionError((command, p.returncode, p.stdout[-800:], p.stderr[-1200:]))
    before, runtime = p.stdout.split("runtime-core entry=")
    assert "witness" not in runtime and before.count("[evaluate before erasure]") == 2
    assert before.count("rocq verified goal #1 by ef_retained__witness__1") == 1
    pair = runtime.split("  function retained:pair/0 ", 1)[1].split("\n  function ", 1)[0]
    assert pair.count(" call pop -> retained:pop/0") == 2, pair
    assert "body[0] call pop " in pair and "body[1] call pop " in pair
    print("PASS effectful proof argument retained once before the second call")
    if not native:
        return
    host = Host([ebi, *sys.argv[2:5], work, *sys.argv[5:]])
    host.compile(Path(__file__).resolve().parent / "rocq/retained.cpp", work / "host.o")
    host.link(work / "probe", work / "host.o", work / "release/retained.o")
    actual = host.run(work / "probe").splitlines()
    assert actual == ["1", "0", "99"] * 2, actual
    print("PASS LLVM receive counts and order under both scheduler modes")

    def snapshot():
        return {p.relative_to(work): p.read_bytes()
                for p in (work / "release").rglob("*") if p.is_file()}

    # self/0 remains outside the native target. Lowering must not replace
    # the previous model, native object or ABI on this error path.
    previous = snapshot()
    assert set(previous) == {Path("release") / n for n in ("Model.v", "retained.o", "retained.abi.json")}
    sender = SOURCE.replace("[pair/0]", "[main/0]") + """-spec main() -> byte().
main() -> self() ! zero, self() ! one, pair().
"""
    (work / "retained.ebi").write_text(sender)
    p = subprocess.run(command, cwd=work, capture_output=True, text=True, timeout=600)
    assert p.returncode == 1 and "E_LLVM_UNSUPPORTED" in p.stderr and "self/0" in p.stderr, p.stderr
    assert snapshot() == previous, "partial publication after LLVM rejection"
    print("PASS model, object and ABI rollback after LLVM rejection")


with TemporaryDirectory(prefix="ebi-erasure-") as directory:
    test(Path(directory))
