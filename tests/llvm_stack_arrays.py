"""Compile and execute Ebi caller-owned arrays and fixed-capacity buffers."""

import json
from pathlib import Path
import re
import shlex
import subprocess
import sys


EBI, CXX, RUNTIME = (Path(arg).absolute() for arg in sys.argv[1:4])
SANITIZE = sys.argv[4].upper() in {"ON", "1", "YES", "TRUE"}
OUTPUT = Path(sys.argv[5]).absolute()
LINK_FLAGS = shlex.split(sys.argv[6]) if len(sys.argv) > 6 else []
FIXTURES = Path(__file__).resolve().with_suffix("")
OUTPUT.mkdir(exist_ok=True, parents=True)
FLAGS = ["-std=c++20", "-O2", "-fno-lto", "-pthread"]
if SANITIZE:
    FLAGS.extend(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"])


def run(*args, error=None):
    cmd = list(map(str, args))
    proc = subprocess.run(cmd, cwd=OUTPUT, timeout=60, capture_output=True, text=True)
    if proc.returncode != int(error is not None) or (error and error not in proc.stderr):
        raise AssertionError((cmd, proc.returncode, proc.stdout[-600:], proc.stderr[:1800]))
    return proc.stdout.strip()


def build(name, level, options):
    dest = OUTPUT / level / name
    run(EBI, "build", FIXTURES / f"{name}.ebi", "--backend", "llvm", f"-{level}",
        "--emit-llvm", "--layout-report", "--allocation-report", "--opt-report", "-o", dest)
    before = (dest / f"{name}.before.ll").read_text()
    report = json.loads((dest / f"{name}.abi.json").read_text())
    assert report["resource_context"] and report["status"]["resource_system_limit"] == 12
    assert {"ebi_rt_v1_stack_push", "ebi_rt_v1_stack_pop"} <= set(report["runtime_imports"])
    assert "ebi_rt_v1_alloc" not in report["runtime_imports"]
    if name == "bufslots":
        # Ignoring the value of a successful command match must not add
        # "ok" to the status table or renumber the exported bounds tag.
        assert report["atoms"] == {"bounds": 16}, report["atoms"]
        assert {"ebi_rt_v1_stack_read", "ebi_rt_v1_stack_copy", "ebi_rt_v1_stack_write"} <= set(
            report["runtime_imports"])
    entries = {e["function"]: e for e in report["entries"]}
    for source, (count, stride) in options.items():
        entry = entries[f"{name}:{source}"]
        payload = entry["payload"]
        assert entry["visibility"] == "internal"
        assert payload["region"] == "caller stack" and payload["capacity"] == count
        assert payload["stride"] == stride and payload["bytes"] == count * stride
        symbol = entry["symbol"]
        assert any(site["symbol"] == symbol and site["kind"] == "caller-construction"
                   and site["bytes"] == count * stride for site in report["stack_sites"])
        # Before inlining, the producer writes into the caller's slot directly.
        body = re.search(rf"^define [^\n]*@{re.escape(symbol)}\(.*?^}}", before, re.M | re.S)
        assert body and re.search(r"(?:getelementptr |store |@llvm\.memset)[^\n]*%out\b",
                                  body.group()), symbol
        for instruction in ("alloca [", "@ebi_rt_v1_stack_push", "@llvm.memcpy",
                            "@llvm.memmove", "@ebi_rt_v1_alloc"):
            assert instruction not in body.group(), body.group()
    return dest / f"{name}.o", report["atoms"]["bounds"]


def execute(level):
    vectors, vector_error = build("vecslots", level, {
        "four/0": (4, 4), "four_bytes/1": (4, 1),
        "many/1": (9, 2), "byte_array/1": (257, 1), "narrow/1": (2, 1),
    })
    buffers, buffer_error = build("bufslots", level, {
        "make_buffer/0": (256, 1), "writable/0": (4, 1),
    })
    runner = OUTPUT / level / "runner"
    run(CXX, *FLAGS, OUTPUT / "driver.o", vectors, buffers, RUNTIME, *LINK_FLAGS, "-o", runner)
    result = run(runner, vector_error, buffer_error)
    assert result == "stack arrays and buffers passed", result


def reject(name, body, expected):
    source = OUTPUT / f"{name}.ebi"
    source.write_text(f"-module({name}).\n-export([test/0]).\n{body}\n")
    run(EBI, "build", source, "--backend", "llvm", "-o", OUTPUT / name, error=expected)


run(CXX, *FLAGS, "-I", FIXTURES.parents[1] / "src/runtime", "-c", FIXTURES / "driver.cpp",
    "-o", OUTPUT / "driver.o")
for level in ("O0", "O3"):
    execute(level)

# Large runs of identical elements can be folded into an out-of-line memset
# by LLVM. Keep the controlled object independent of that external helper.
repeated = OUTPUT / "repeated.ebi"
repeated.write_text("""-module(repeated).
-export([read/0]).
-spec make() -> local(array(1024,u8())).
make() -> stack:hint(ebi_array:from_tuple({%s})).
-spec read() -> u8().
read() -> A = make(), ebi_array:get(A, 1023).
""" % ",".join(["1"] * 900 + ["2"] * 124))
run(EBI, "build", repeated, "--backend", "llvm", "-O3", "-o", OUTPUT / "repeated")

reject("mixed", """-spec test() -> ok.
test() ->
    A = stack:hint(ebi_mem:buffer(3)),
    {ok, B} = ebi_mem:alloc(3),
    ok = ebi_mem:copy(A, 0, B, 0, 3),
    ok.""", "copy between two stack buffers")
reject("enormous", """-spec test() -> 0..1.
test() -> _ = stack:hint(ebi_mem:buffer(18446744073709551615)), 1.""", "LLVM layout limit")
