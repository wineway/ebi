"""D04. Track direct transfers through LLVM reports and the native resource ABI."""

import json
from pathlib import Path
import re
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable, run_scalar

EBI, RUNTIME, SANITIZE, *FLAGS = sys.argv[1:]
EBI = executable(EBI)
RUNTIME = Path(RUNTIME).resolve()
LINK = shlex.split(" ".join(FLAGS))
if SANITIZE == "ON":
    LINK.append("-fsanitize=address,undefined")
INCLUDE = Path(__file__).resolve().parents[1] / "src/runtime"


source = """-module(transfers).
-export([main/0]).
-spec second(buffer(), unique(buffer())) -> buffer().
second(_,B) -> B.
-spec main() -> binary().
main() ->
    {ok,A} = ebi_mem:alloc(1),
    {ok,B} = ebi_mem:alloc(1),
    ok = ebi_mem:write(A,0,<<70>>),
    ok = ebi_mem:write(B,0,<<90>>),
    C = second(A,B),
    ok = ebi_mem:free(A),
    ebi_mem:freeze(C).
"""

aliases = """-module(aliases).
-export([main/0]).
-check({pass/1,[zero_alloc]}).
-spec pass(unique(buffer())) -> buffer().
pass(B) -> C=B, D=C, D.
-spec first(unique(buffer()),unique(buffer())) -> buffer().
first(A,_) -> C=A, C.
-spec tagged(unique({ok,buffer()} | {error,atom()})) -> {ok,buffer()} | {error,atom()}.
tagged(Result) -> Same=Result, Same.
-spec main() -> binary().
main() ->
    {ok,A}=tagged(ebi_mem:alloc(1)),
    {ok,B}=ebi_mem:alloc(1),
    ok=ebi_mem:write(A,0,<<65>>),
    Packet=first(A,B),
    Temp=pass(Packet),
    ebi_mem:freeze(Temp).
"""


def run(*args, error=None):
    p = subprocess.run([EBI, *args], cwd=tmp, capture_output=True, text=True, timeout=60)
    output = p.stdout + p.stderr
    if (p.returncode != int(error is not None) or (error and error not in p.stderr)
            or re.search("internal error|Sanitizer|runtime error:", output)):
        raise AssertionError(f"{args} exited {p.returncode}\n{output}")
    return output


def published():
    return {p.name: p.read_bytes() for p in output.iterdir()}


def build(text, module="transfers", error=None):
    path = tmp / (module + ".ebi")
    path.write_text(text)
    return run("build", path.name, "--dump-core", "--allocation-report", "-o", output, error=error)


def evidence(function, position, drops, requirement=None, module="transfers"):
    abi = json.loads((output / (module + ".abi.json")).read_text())
    costs = json.loads((output / (module + ".allocation.json")).read_text())
    assert costs["transfers"] == abi["transfers"]
    entry, = [item for item in costs["transfers"] if item["function"] == function]
    assert entry["input"] == position and entry["destructor_inputs"] == drops, entry
    assert entry["requirement"] == requirement, entry
    assert entry["evidence"] == "LLVM IR before/after and x86-64 ELF", entry
    assert entry["transfer"]["native_allocations"] == entry["transfer"]["payload_bytes_copied"] == 0
    assert all(value == 0 for value in entry["transfer"].values())
    if drops:
        assert all(value is None for value in entry["whole_function"].values()), entry
    else:
        assert entry["whole_function"] == entry["transfer"], entry


def execute(expected, cleanup, module="transfers"):
    # Observe both the successful handoff and the two allocation failures.
    # The output snapshot must survive destruction of its producing context.
    symbol = f"ebi_{len(module)}_{module}_main_0"
    code = f"""
#include "ebi_runtime.h"
#include <cassert>
extern "C" int32_t {symbol}(ebi_rt_binary*, ebi_rt_context*);
int main() {{
    for (unsigned quota = 0; quota <= 2; ++quota) {{
        ebi_rt_context* ctx = nullptr;
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 2));
        ebi_rt_binary out{{}};
        int32_t rc = {symbol}(&out, ctx);
        assert(rc == (quota == 2 ? 0 : 3));
        ebi_rt_stats stats{{}};
        assert(!ebi_rt_v1_stats(&stats, ctx));
        assert(!stats.live_handles && !stats.charged_bytes && !stats.active_blocks && !stats.active_bytes);
        assert(stats.allocations == quota && stats.releases == quota);
        assert(stats.freezes == (quota == 2) && stats.snapshots == stats.freezes);
        assert(stats.implicit_drops == (quota == 2 ? {int(cleanup)} : quota));
        assert(stats.explicit_frees == (quota == 2 && {int(not cleanup)}));
        assert(stats.copied_bytes == (quota == 2 ? {2 if module == 'aliases' else 3} : 0));
        ebi_rt_v1_context_destroy(ctx);
        if (quota == 2) {{
            assert(out.size == 1 && out.data[0] == {expected});
            ebi_rt_v1_release_binary(&out);
        }}
        assert(!out.data && !out.size);
    }}
}}
"""
    run_scalar(tmp, ["-I", INCLUDE, output / (module + ".o"), RUNTIME, "-pthread", *LINK], code)


def direct():
    dump = build(source)
    assert "forward argument 2 unchanged" in dump and re.search(
        r"Move resource=(\d+) value=\d+ transfers:second/2 .*?Acquire resource=\1 value=\d+ "
        r"same owner via transfers:second/2 .*?Move resource=\1 value=\d+ ebi_mem:freeze", dump, re.S
    ), dump
    evidence("second", 2, [])
    execute(90, False)

    pair = (source.replace("second(buffer(),", "second(unique(buffer()),")
            .replace("    ok = ebi_mem:free(A),\n", ""))
    for which, body, expected in [(1, "second(A,_) -> A.", 70), (2, "second(_,B) -> B.", 90)]:
        dump = build(pair.replace("second(_,B) -> B.", body))
        assert f"forward argument {which} unchanged" in dump
        assert f"required destructor for argument {3 - which}" in dump
        evidence("second", which, [3 - which])
        execute(expected, True)

    for claim in ("zero_alloc", "no_alloc"):
        checked = source.replace("-spec second", f"-check({{second/2,[{claim}]}}).\n-spec second")
        build(checked)
        evidence("second", 2, [], claim)
    previous = published()
    build(pair.replace("-spec second", "-zero_alloc([second/2]).\n-spec second"), error="E_TARGET_CAPABILITY")
    assert published() == previous

    # Even an unused function gets a checked, private ABI entry.
    unused = source[:source.index("-spec main")] + "-spec main() -> u32().\nmain() -> 42.\n"
    build(unused.replace("-spec second", "-no_alloc([second/2]).\n-spec second"))
    evidence("second", 2, [], "no_alloc")
    build(unused)
    evidence("second", 2, [])

    previous = published()
    claimed = source.replace("-spec second", "-no_alloc([second/2]).\n-spec second")
    for body, error in (("second(A,B) -> A=B, B.", "E_RESOURCE_MATCH"),
                        ("second(_,B) -> ok=ebi_mem:write(B,0,<<1>>), B.", "E_TARGET_CAPABILITY")):
        build(claimed.replace("second(_,B) -> B.", body), error=error)
        assert published() == previous


def alias_paths():
    # Preserve the tagged result test at the source layer. The current
    # native calling convention cannot transport a general unique union.
    (tmp / "aliases.ebi").write_text(aliases)
    dump = run("check", "aliases.ebi", "--dump-core")
    origins = re.findall(r"Acquire resource=(\d+) value=\d+ same owner via aliases:(\w+)", dump)
    assert len({resource for resource, _ in origins}) == 1
    assert [name for _, name in origins] == ["tagged", "first", "pass"]
    previous = published()
    build(aliases, "aliases", error="E_LLVM_UNSUPPORTED")
    assert published() == previous

    native = aliases[:aliases.index("-spec tagged")] + aliases[aliases.index("-spec main"):]
    native = native.replace("tagged(ebi_mem:alloc(1))", "ebi_mem:alloc(1)")
    build(native, "aliases")
    evidence("first", 1, [2], module="aliases")
    evidence("pass", 1, [], "zero_alloc", "aliases")
    execute(65, True, "aliases")


with TemporaryDirectory(prefix="ebi-transfer-") as directory:
    tmp = Path(directory)
    output = tmp / "out"
    direct()
    alias_paths()
    print("D04 native transfer origins, destruction, costs, quota failures and rollback passed")
