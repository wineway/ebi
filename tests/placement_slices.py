#!/usr/bin/env python3
"""PH10 checks borrowed byte slices with the real LLVM objects and runtime."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check

SOURCE = Path(__file__).resolve().parent / "placement"


def reject_escapes(host, work):
    boundary = "a buffer-backed slice cannot cross a function boundary"
    suspend = "cannot retain a buffer-backed slice across erlang:yield/0"
    cases = {
        "view_pass": (boundary, """
-export([run/0]).
-spec first(slice(1,u8())) -> u8().
first(S) -> ebi_slice:get(S,0).
-spec run() -> u8().
run() -> {ok,B}=heap:zalloc(2), {ok,S}=ebi_slice:checked_sub(B,0,1), first(S).
"""),
        "view_return": (boundary, """
-export_ebi([run/1]).
-spec run(buffer()) -> {ok,slice(1,u8())} | {error,bounds}.
run(B) -> ebi_slice:checked_sub(B,0,1).
"""),
        "view_yield": (suspend, """
-export([run/1]).
-spec run(usize()) -> u8().
run(I) -> {ok,B}=heap:zalloc(2), {ok,S}=ebi_slice:checked_sub(B,I,1),
          erlang:yield(), ebi_slice:get(S,0).
"""),
        "view_held": (suspend, """
-export([run/1]).
-spec run(usize()) -> u8().
run(I) -> {ok,B}=heap:zalloc(2), R=ebi_slice:checked_sub(B,I,1),
          erlang:yield(), {ok,S}=R, ebi_slice:get(S,0).
"""),
        "view_wait": ("cannot retain a buffer-backed slice across a waiting call", """
-export([run/1]).
-spec pause() -> u8().
pause() -> erlang:yield(), 1.
-spec run(usize()) -> u8().
run(I) -> {ok,B}=heap:zalloc(2), {ok,S}=ebi_slice:checked_sub(B,I,1),
          1=pause(), ebi_slice:get(S,0).
"""),
    }
    for name, (reason, body) in cases.items():
        source, out = work / f"{name}.ebi", work / name
        source.write_text(f"-module({name}).\n" + body)
        host.run(host.ebi, "check", source)
        error = host.run(host.ebi, "build", source, "-o", out, error=reason)
        check("E_LLVM_UNSUPPORTED" in error and not out.exists(), error)


def execute(host, work):
    driver = work / "driver.o"
    host.compile(SOURCE / "view_host.cpp", driver)
    for level in range(4):
        out = work / f"O{level}"
        host.run(host.ebi, "build", SOURCE / "view_bytes.ebi", f"-O{level}", "--emit-llvm",
                 "-o", out)
        abi = json.loads((out / "view_bytes.abi.json").read_text())
        imports = set(abi["runtime_imports"])
        required = {"ebi_rt_v1_check_range", "ebi_rt_v1_load_u8"}
        snapshots = {"ebi_rt_v1_read", "ebi_rt_v1_freeze", "ebi_rt_v1_release_binary"}
        check(required <= imports and not snapshots & imports, imports)
        for ir in ("view_bytes.before.ll", "view_bytes.ll"):
            text = (out / ir).read_text()
            check("inttoptr" not in text and all(f"@{name}(" in text for name in required)
                  and not any(f"@{name}(" in text for name in snapshots), (level, ir))
        runner = out / "runner"
        host.link(runner, driver, out / "view_bytes.o")
        host.run(runner, str(abi["atoms"]["bounds"]))


if __name__ == "__main__":
    ebi, cxx, runtime, sanitize, *link = sys.argv[1:]
    with TemporaryDirectory(prefix="placement-slices-") as tmp:
        host = Host([ebi, cxx, runtime, sanitize, tmp, *link], strict=True)
        reject_escapes(host, Path(tmp))
        execute(host, Path(tmp))
