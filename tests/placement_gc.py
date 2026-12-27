#!/usr/bin/env python3
"""Exercise local managed literals through the controlled LLVM ABI."""

import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_frames import validate_frames
from llvm_host import Host, check

SOURCE = Path(__file__).with_suffix("") / "rooted.ebi"
EBI, *arguments = sys.argv[1:]
GC = bool(arguments) and arguments[4] == "1"
IMPORTS = {"ebi_rt_v1_view_" + name for name in ("create", "drop", "info", "write_to_buffer")}


def compile_ebi(*args, error=None):
    p = subprocess.run([EBI, *args], capture_output=True, text=True, timeout=60)
    check(p.returncode == int(error is not None)
          and (not p.stderr if error is None else error in p.stderr)
          and "Sanitizer" not in p.stderr and "runtime error:" not in p.stderr,
          (args, p.returncode, p.stderr[-3000:]))
    return p.stdout if error is None else p.stderr


def frontend(work):
    core = compile_ebi("check", SOURCE, "--dump-core")
    check("effect source now resource -> gc:hint/1" in core
          and "effect source now drop -> remove byte heap root" in core, "lost root effects")
    tree = compile_ebi("check", SOURCE, "--dump-runtime")
    sites = re.findall(r"binary gc=(\S+) .*?value=(\d+).*? (\S+)$", tree, re.M)
    check(len(sites) == SOURCE.read_text().count("gc:hint(") and "call gc:hint" not in tree, tree)
    bad = work / "bad.ebi"

    def deny(body, diagnostic):
        bad.write_text("-module(bad).\n" + body + "\n")
        compile_ebi("check", bad, error=diagnostic)

    for body in ("f() -> gc:hint().", "f() -> gc:hint(<<>>,<<>>).", "f() -> fun gc:hint/1.",
                 "-import(gc,[hint/1]).\nf() -> hint(<<>>).", "-spec gc:hint(byte()) -> byte()."):
        deny(body, "E_PLACEMENT")
    deny("f() -> M = gc, B = M:hint(<<7>>), byte_size(B).", "E_CHECKED_ENTRY")
    for value in ("{1,2}", "X", "gc:hint(<<1>>)", "<<X>>", "<<-1>>", "<<256>>",
                  "<<1:8>>", "<<1/integer>>"):
        deny(f"f(X) -> B = gc:hint({value}), byte_size(B).", "E_TARGET_CAPABILITY")
    for body in ("gc:hint(<<1>>)", "_ = gc:hint(<<1>>), ok",
                 "B = <<1>>, B = gc:hint(<<1>>), byte_size(B)",
                 "gc:hint(<<1>>) = <<1>>, ok"):
        deny(f"f() -> {body}.", "E_GC_SITE")
    for use in ("B", "{1,B}", "B = B, byte_size(B)", "X = B, byte_size(X)",
                "fun() -> byte_size(B) end",
                "byte_size(B).\nbyte_size(X) -> X",
                "case 1 of X when byte_size(B) > 0 -> X; _ -> 0 end"):
        deny(f"f() -> B = gc:hint(<<1>>), {use}.", "E_GC_ESCAPE")
    deny("f() when byte_size(gc:hint(<<7>>)) > 0 -> ok.", "E_GC_SITE")
    deny("f() -> B = gc:hint(<<7,9>>), try C = gc:hint(<<99>>), byte_size(C) "
         "catch error:system_limit -> byte_size(B) end.", "E_GC_SITE")
    deny("-record(r, {b = gc:hint(<<1>>)}).\nf() -> ok.", "E_GC_SITE")
    for prop, error in (("pure", "E_PURE"), ("total", "E_GC_SITE")):
        deny(f"-spec f() -> non_neg_integer().\n-check({{f/0,[{prop}]}}).\n"
             "f() -> B = gc:hint(<<42>>), byte_size(B).", error)
    return {(s, int(i), c) for s, i, c in sites}


def check_rejections(work):
    previous = work / "previous"
    original = work / "rooted.ebi"
    original.write_text("-module(rooted).\n-export([probe/0]).\n"
                        "-spec probe() -> byte().\nprobe() -> 42.\n")
    compile_ebi("build", original, "-o", previous)
    snapshot = {p.name: p.read_bytes() for p in previous.iterdir()}
    check({"rooted.o", "rooted.abi.json"} <= snapshot.keys(), snapshot.keys())
    if not GC:
        error = compile_ebi("build", SOURCE, "-o", previous, error="E_TARGET_CAPABILITY")
        check("gc:hint/1 requires EBI_ENABLE_RUNTIME=ON and EBI_ENABLE_GC=ON" in error
              and re.search(r"rooted\.ebi:\d+:\d+: error:", error), error)
    else:
        stack = work / "wrong_region.ebi"
        stack.write_text("-module(wrong_region).\n-spec f() -> byte().\n"
                         "f() -> B = gc:hint(<<42>>), H = stack:hint(ebi_mem:buffer(1)),\n"
                         "    ok = ebi_mem:write(H,0,B), 42.\n")
        compile_ebi("build", stack, "-o", previous, error="E_TARGET_CAPABILITY")
        linear = work / "linear.ebi"
        linear.write_text("-module(linear).\n-export([f/1]).\n-spec f(u8()) -> non_neg_integer().\n"
                          "f(D) -> B = gc:hint(<<7,9>>), {ok,H} = heap:zalloc(2),\n"
                          "    try _ = 1 div D, ok = ebi_mem:write(H,0,B), byte_size(B)\n"
                          "    catch error:badarith -> byte_size(B) + 1 end.\n")
        compile_ebi("build", linear, "-o", previous,
                    error="catch cannot restore a transferred outer resource")
        for prop in ("zero_alloc", "no_alloc", "no_gc"):
            source = work / "cost.ebi"
            source.write_text(f"-module(cost).\n-check({{run/0,[{prop}]}}).\n"
                              "-spec run() -> non_neg_integer().\n"
                              "run() -> B = gc:hint(<<1>>), byte_size(B).\n")
            compile_ebi("build", source, "-o", previous, error="E_TARGET_CAPABILITY")
    check({p.name: p.read_bytes() for p in previous.iterdir()} == snapshot,
          "changed previous output after a target rejection")


def checked_package(work):
    # The imported literal is the program's only reason to require a context.
    # Its declaration location and effects must survive interface replay.
    source = work / "library" / "root_source.ebi"
    source.parent.mkdir()
    source.write_text("-module(root_source).\n-export_ebi([result/0]).\n"
                      "-spec result() -> non_neg_integer().\n"
                      "result() -> B = gc:hint(<<7,9>>), byte_size(B).\n")
    deps = work / "deps"
    compile_ebi("check", source, "--emit-interface", "-o", deps)
    source.unlink()
    client = work / "root_client.ebi"
    client.write_text("-module(root_client).\n-export([count/0]).\n"
                      "-spec count() -> non_neg_integer().\ncount() -> root_source:result().\n")
    core = compile_ebi("check", client, "-I", deps, "--dump-core")
    check("effect now={drop,resource}" in core, core)
    out = work / "client"
    command = ("build", client, "-I", deps, "-o", out)
    if not GC:
        diagnostic = compile_ebi(*command, error="E_TARGET_CAPABILITY")
        check("root_source.ebi:4:17:" in diagnostic, diagnostic)
    else:
        compile_ebi(*command)
        abi = json.loads((out / "root_client.abi.json").read_text())
        check(abi["resource_context"] and "+movable-bytes-v1" in abi["abi"]
              and set(abi["runtime_imports"]) == IMPORTS - {"ebi_rt_v1_view_write_to_buffer"}, abi)


def execute(host, work, level, sites):
    out = host.out / f"O{level}"
    command = ["build", SOURCE, "-o", out, f"-O{level}", "--emit-llvm", "--allocation-report"]
    compile_ebi(*command)
    abi = json.loads((out / "rooted.abi.json").read_text())
    check(abi["optimization"] == level and "+movable-bytes-v1" in abi["abi"]
          and abi["resource_context"], abi["abi"])
    check(IMPORTS <= set(abi["runtime_imports"]), abi["runtime_imports"])
    entries = [op for op in abi["operations"] if op["operation"] == "gc:hint/1"]
    literals = re.findall(r"gc:hint\(<<([\d,]*)>>\)", SOURCE.read_text())
    lengths = sorted(len(data.split(",")) if data else 0 for data in literals)
    check({(e["source"], e["value_id"], e["constructor"]) for e in entries} == sites
          and sorted(e["payload_bytes"] for e in entries) == lengths
          and all(e["runtime"] == "ebi_rt_v1_view_create" for e in entries), entries)
    catches = sorted((op["function"].removeprefix("ebi_6_rooted_"), op["preserved_slots"],
                      op["preserved_byte_roots"])
                     for op in abi["operations"] if op["operation"] == "try/catch")
    check(catches == [("catch_after_1", 0, 1), ("catch_before_1", 0, 1),
                      ("catch_child_0", 0, 1), ("copy_after_1", 0, 1), ("handler_2", 1, 1),
                      ("waiting_child_0", 0, 1)], catches)
    validate_frames(abi, (out / "rooted.before.ll").read_text())
    # A finalizer has distinct continuations for pending success and failure.
    # Compare root positions in the logical sequence, independent of padding.
    maps = abi["yields"] + abi["receives"] + abi["invokes"]
    logical = sorted((e["callback"].removeprefix("ebi_6_rooted_").split(".")[0],
                      e["live_bytes"], e["cleanup_count"],
                      [e["slot_offsets"].index(p) for p in e.get("byte_root_offsets", [])],
                      e.get("after_depth", 0)) for e in maps)
    check(logical == [
        ("catch_after_1", 9, 1, [1], 1),
        ("cleaning_1", 8, 1, [0], 1), ("cleaning_1", 10, 1, [0], 1),
        ("copy_after_1", 8, 1, [0], 0),
        ("delayed_0", 0, 0, [], 0), ("handler_2", 16, 2, [0], 1),
        ("interval_2", 17, 2, [0], 0),
        ("mixed_1", 9, 1, [1], 0), ("nested_0", 8, 1, [0], 0),
        ("pair_0", 16, 2, [0, 1], 0), ("parked_0", 16, 2, [0, 1], 0),
        ("pause_0", 0, 0, [], 0), ("probe_0", 8, 1, [0], 0),
        ("short_0", 8, 1, [0], 0), ("waiting_child_0", 8, 1, [0], 0)], logical)
    choices = {e["symbol"]: e["strategy"] for e in abi["stack_selection"]}
    check(choices["ebi_6_rooted_interval_2"] == "process"
          and choices["ebi_6_rooted_offset_2"] == "native-if-granted", choices)
    obj = out / "rooted.o"
    exe = work / f"host-O{level}"
    host.link(exe, work / "driver.o", obj)
    nm = shutil.which("llvm-nm-21") or "nm"
    imports = host.run(nm, "--undefined-only", obj)
    defined = host.run(nm, "--defined-only", exe)
    check(IMPORTS <= set(imports.split()) and IMPORTS <= set(defined.split())
          and "ebi_rt_v1_write" not in imports.split(), imports)
    result = host.run(exe).strip()
    check(result == "PASS rooted bytes, owner resumption, failure and exit", result)
    return {"level": level, "imports": sorted(IMPORTS), "placements": entries,
            "frames": maps, "catches": catches, "result": result}


with TemporaryDirectory(prefix="placement-gc-") as folder:
    work = Path(folder)
    sites = frontend(work)
    check_rejections(work)
    checked_package(work)
    if GC:
        host = Host([EBI, *arguments[:4], *arguments[5:]], strict=True)
        host.compile(SOURCE.parent / "driver.cpp", work / "driver.o")
        results = [execute(host, work, level, sites) for level in range(4)]
        (host.out / "roots.json").write_text(json.dumps(results, indent=2) + "\n")
        print("PASS local roots and post-move writes at O0-O3")
    else:
        print("PASS gc:hint target rejection and publication rollback")
