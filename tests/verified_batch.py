"""RI7. Bind two checked replacements to one audited model and one linked image."""

import ctypes as c
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from linked_updates import (CASES, CTX, CellStats, U32, bind, digest, functions_in,
                            process, runtime_calls)
from llvm_host import check


MODULE = "cell_updates"
SYMBOL = "ebi_12_cell_updates_"
MODEL = "cell-replace-v1"
THEOREM = "ebi_memory_cell_replace"
# Canonical selection order, owner parameter and function-local store position.
# The source and the first command instead place the aliased u8 operation first.
CELLS = {32: (1, 5), 8: (2, 11)}

WRAPPERS = """
-spec change8(u8(), u8()) -> u8().
change8(Old, New) ->
    {ok, C} = heap:new(Old),
    Next = swap8(New, C),
    ebi_heap:take(Next).

-spec change32(u32(), u32()) -> u32().
change32(Old, New) ->
    {ok, C} = heap:new(Old),
    Next = swap32(C, New),
    ebi_heap:take(Next).
"""


def prepare(root):
    src = root / f"{MODULE}.ebi"
    header = ("-export([change8/2, change32/2]).\n"
              "-check({swap8/2, [in_place, no_copy]}).\n"
              "-check({swap32/2, [in_place, no_copy]}).\n")
    source = (CASES / src.name).read_text().replace("-export_ebi(", header + "-export_ebi(")
    src.write_text(source + WRAPPERS)
    selections = {}
    lines = source.splitlines()
    for bits in CELLS:
        function = f"swap{bits}"
        start = next(i for i, s in enumerate(lines) if s.startswith(function + "("))
        op = next(i for i in range(start, len(lines)) if "ebi_heap:store" in lines[i])
        position = f"{op + 1}:{lines[op].index('ebi_heap:store') + 1}"
        selections[bits] = f"{MODEL} {MODULE}:{function}/2 {position}"
        (root / f"{bits:02d}.memory").write_text(selections[bits] + "\n")
    check(list(selections.values()) == sorted(selections.values()), selections)
    return src, selections


def instrument(root):
    # Forward every request to the actual configured tools. Counting their
    # invocations distinguishes fresh replay from reading a published report.
    tools = {}
    for tool in ("rocq", "rocqchk"):
        key = "EBI_" + tool.upper()
        real = shutil.which(os.environ.get(key, tool))
        check(real, f"missing {tool}")
        wrapper = root / tool
        wrapper.write_text(f"""#!{sys.executable}
import json, os, sys
with open({str(root / 'calls')!r}, 'a') as log:
    print(json.dumps([{tool!r}, *sys.argv[1:]]), file=log)
os.execv({real!r}, [{real!r}, *sys.argv[1:]])
""")
        wrapper.chmod(0o700)
        tools[key] = str(wrapper)
    return tools


def snapshot(folder):
    # Include metadata to catch even a byte-identical republication.
    files = {}
    for path in (folder, *folder.rglob("*")):
        info = path.lstat()
        data = digest(path) if path.is_file() else None
        files[path.relative_to(folder)] = (data, info.st_ino, info.st_mode, info.st_mtime_ns)
    return files


def exercise(image):
    lib = c.CDLL(str(image), mode=os.RTLD_NOW | os.RTLD_LOCAL)
    read = bind(lib, "ebi_rt_v1_cell_stats", c.POINTER(CellStats), CTX)
    for bits, ty in ((8, c.c_uint8), (32, U32)):
        check(not hasattr(lib, f"{SYMBOL}swap{bits}_2"), bits)
        change = bind(lib, f"{SYMBOL}change{bits}_2", c.POINTER(ty), CTX, ty, ty)
        size = c.sizeof(ty)
        limit = (1 << bits) - 1
        for quota, cap in ((size, size), (size - 1, size), (size, size - 1)):
            success = min(quota, cap) >= size
            with process(lib, quota, cap) as ctx:
                pairs = [(limit, 0), (0, limit), (1, 42), (42, 42)]
                for old, new in pairs:
                    out = ty(13)
                    status = change(c.byref(out), ctx, old, new)
                    check((status, out.value) == ((0, new) if success else (3, 13)),
                          (bits, quota, cap, old, new, status, out.value))
                stats = CellStats()
                check(read(c.byref(stats), ctx) == 0, bits)
                count = len(pairs) if success else 0
                check((stats.allocations, stats.stores, stats.takes) == (count,) * 3, bits)
                check(not (stats.loads or stats.frees or stats.drops or stats.exit_reclaims), bits)


def check_interface(path, src, selections, scopes):
    # Parse byte lengths so matching text in the embedded source cannot
    # substitute for either of the two required v5 selection/binding pairs.
    with path.open("rb") as stream:
        def field():
            size = stream.readline()
            data = stream.read(int(size))
            check(size == f"{len(data)}\n".encode() and stream.read(1) == b"\n", size)
            return data.decode()

        check(stream.readline() == b"EBI-INTERFACE 5\n" and field() == MODULE, path)
        summary = field()
        check(stream.readline() == b"PROOF-SEMANTICS 1\n" and
              stream.readline() == b"MEMORY-CONTRACT 1\n", path)
        check((field(), field()) == ("3", "2"), path)
        for bits, (owner, ordinal) in CELLS.items():
            name = f"{MODULE}:swap{bits}/2"
            rows = [line for line in summary.splitlines() if f'update "{name}"' in line]
            check(len(rows) == 1 and f"input={owner} " in rows[0] and
                  f"cell-bits={bits} value-from={3 - owner} requires=in_place requires=no_copy"
                  in rows[0], rows)
            binding = f"operation={ordinal} theorem={THEOREM} word-bits=64 {scopes[bits]}"
            check((field(), field()) == (selections[bits], binding), (bits, binding))
        check(stream.readline() == b"DEFINITIONS\n", path)
        check((field(), field()) == (src.name, src.read_text()) and not stream.read(), path)


def theorem_type(bits, value):
    size = bits // 8
    label = f"u{bits}".encode()
    identity = "".join(f"(cons {b} " for b in label) + "(@nil nat)" + ")" * len(label)
    return (f"EbiStorage.replace_contract (EbiStorage.Sites 1 0 0 {value} 0 1) "
            f"(EbiStorage.Layout {identity} (cons {size} (@nil nat)) "
            f"(cons 0 (@nil nat)) {size} {size}) {size}")


def check_proofs(core, model, src, selections, linked):
    text = model.read_text()
    check(text.count("Module EbiStorage.") == 1, model)
    check(core.count("rocq verified memory ") == len(CELLS), core[-1700:])
    scopes = {}
    for index, (bits, (owner, _)) in enumerate(CELLS.items(), 1):
        fn = f"{MODULE}:swap{bits}/2"
        site = f"{src}:{selections[bits].split()[-1]}"
        theorem = f"{THEOREM}_{index}"
        write = linked[fn]["write"]
        value = write["value_id"]
        check(linked[fn]["proof"] == {"model": MODEL, "model_sha256": digest(model),
                                       "value_id": value, "theorem": theorem}, linked[fn])
        check(write["source"] == site, write)
        trace = (f"rocq verified memory {MODEL} {fn} by {theorem} write={site} value={value} "
                 f"resource=1 success={write['success_result']} failure={write['failure_drop']} "
                 "drop=1")
        statement = theorem_type(bits, value)
        claim = f"Theorem {theorem} : {statement}."
        kernel = re.search(rf"rocq kernel {theorem} line=(\d+) source={re.escape(site)} "
                           r"axioms=\[\]", core)
        check(kernel and text.count(claim) == 1
              and text.splitlines()[int(kernel[1]) - 1] == claim, (fn, site, claim))
        prefix = trace + f"\n  memory obligation {fn} {statement}\n  memory scope "
        scope = re.search(re.escape(prefix) + r"(.+) target=\S+ word-bits=64", core)
        check(scope and f"type=u{bits} bytes={bits // 8} success=return failure=drop input={owner}"
              in scope[1] and "runtime=unbound" in scope[1], (prefix, core[-1500:]))
        scopes[bits] = scope[1]
    return scopes


def check_reports(out, archive):
    obj, image, link, abi_file = (out / (MODULE + suffix)
                                  for suffix in (".o", ".so", ".link.json", ".abi.json"))
    abi = json.loads(abi_file.read_bytes())
    report = json.loads(link.read_bytes())
    check(report["module"] == MODULE and report["optimization"] == 2
          and report["runtime_binding"] == "reviewed-v1" and report["future_loads"] == "unbound"
          and "Release" in report["reviewed_profile"], report)
    check(report["entries"] == sorted(f"{SYMBOL}change{bits}_2" for bits in CELLS), report)
    for key, artifact in (("runtime", archive), ("image", image), ("object", obj)):
        check(report[key + "_sha256"] == digest(artifact), artifact)
    check(abi["companion_sha256"][".link.json"] == digest(link)
          and abi["companion_sha256"][".so"] == digest(image)
          and abi["link_inputs_sha256"] == report["link_inputs_sha256"], abi_file)

    pending, linked = ({row["function"]: row for row in document["updates"]}
                       for document in (abi, report))
    names = {f"{MODULE}:swap{bits}/2" for bits in CELLS}
    check(pending.keys() == linked.keys() == names
          and len(abi["updates"]) == len(report["updates"]) == len(names), names)
    check(len({row["write"]["value_id"] for row in linked.values()}) == len(names), linked)
    code = obj.read_bytes()
    symbols, calls = functions_in(code), list(runtime_calls(code))
    check(report["runtime_call_sites"] == len(calls), calls)
    for bits, (owner, _) in CELLS.items():
        fn = f"{MODULE}:swap{bits}/2"
        before, after = pending[fn], linked[fn]
        symbol = f"{SYMBOL}swap{bits}_2"
        check(before["symbol"] == after["symbol"] == symbol and
              before["input"] == after["input"] == owner, fn)
        check(before["pending"] and "proof" not in before and after["pending"] == [], fn)
        for stage, status in ((before, "pending"), (after, "verified")):
            check(stage["requirements"] == {"in_place": status, "no_copy": status,
                                            "no_alloc": "not requested",
                                            "zero_alloc": "not requested"}, stage)
            check(stage["native_allocations"] is None and stage["gc_heap_words"] is None, stage)
        check(all(before[key] is None for key in ("generation", "storage_identity",
                  "old_payload_bytes_copied", "new_data_bytes_written")), before)
        check(after["generation"] and after["storage_identity"]
              and after["old_payload_bytes_copied"] == 0
              and after["new_data_bytes_written"] == bits // 8, after)
        check(after["failure"] == {"committed_bytes": 0, "drops_after_acceptance": 1,
                                   "drops_before_acceptance": 0}, after)
        write = before["write"]
        check(write == after["write"] and write["identity"] == f"u{bits}"
              and write["scalar_input"] == 3 - owner and write["scalar_bits"] == bits
              and write["length"] == bits // 8 and write["operation"] == "ebi_rt_v1_cell_store"
              and write["validation"] == {"before_ir": "checked", "after_ir": "checked",
                                          "elf": "checked"}, write)
        start, _, length = symbols[symbol]
        actual = [name for name, offset in calls if start <= offset < start + length]
        check(sorted(actual) == ["ebi_rt_v1_cell_store", "ebi_rt_v1_drop"], (symbol, actual))
    return linked


def run(root, ebi, archive):
    src, selections = prepare(root)
    env = {**os.environ, **instrument(root)}
    log = root / "calls"
    out = root / "published"
    out.mkdir()
    model = out / "proof" / "Storage.v"

    def build(order, *, replay=False, failure=False):
        args = [ebi, "build", src, "-O2", "--link-runtime", archive, "--emit-llvm",
                "--emit-interface", "--emit-rocq", model, "--dump-core", "-o", out]
        for bits in order:
            args.extend(["--verify-memory", root / f"{bits:02d}.memory"])
        if replay:
            args.append("--verify-only")
        log.write_text("")
        p = subprocess.run(args, cwd=root, env=env, text=True, capture_output=True, timeout=600)
        check(p.returncode == int(failure) and not re.search(
            r"Sanitizer|runtime error:|internal error|terminate called", p.stderr),
            (args, p.returncode, p.stdout[-400:], p.stderr[-1400:]))
        if failure:
            check("E_TARGET_CAPABILITY:" in p.stderr and "verified linked batch" not in p.stdout,
                  (p.stderr, p.stdout[-400:]))
        calls = [json.loads(line) for line in log.read_text().splitlines()]
        # Each batch shares a model compilation, an audit and one full kernel replay.
        actions = [call[:2] for call in calls if call[1] != "--version"]
        if actions or not failure:
            check(actions == [["rocq", "compile"], ["rocq", "compile"], ["rocqchk", "-silent"]],
                  calls)
        return p

    header = archive.parent.parent / "llvm/runtime_identity.hpp"
    unreviewed = header.is_file() and "bool reviewedUpdates = false;" in header.read_text()
    first = build([8, 32], failure=unreviewed)
    if unreviewed:
        check("production runtime" in first.stderr and not list(out.iterdir()), first.stderr)
        print("PASS  Unreviewed runtime refused both claims")
        return
    linked = check_reports(out, archive)
    scopes = check_proofs(first.stdout, model, src, selections, linked)
    check_interface(out / f"{MODULE}.ebii", src, selections, scopes)
    exercise(out / f"{MODULE}.so")
    print("PASS  Two verified replacements and a v5 interface", flush=True)

    before = snapshot(out)
    again = build([32, 8], replay=True)
    check(f"verified linked batch {MODULE} (read-only," in again.stdout, again.stdout[-500:])
    check(check_proofs(again.stdout, model, src, selections, linked) == scopes, scopes)
    check(snapshot(out) == before, "replay modified the published batch")
    print("PASS  Reversed selection order, fresh verification and unchanged files", flush=True)

    # The u8 theorem must never serve as evidence for the u32 entry.
    missing = build([8], failure=True)
    check(f"{MODULE}:swap32/2" in missing.stderr and "this exact write" in missing.stderr,
          missing.stderr)
    check(snapshot(out) == before, "partial proof replaced the complete batch")
    print("PASS  Incomplete proof refused and previous batch retained")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-multi-update-") as temp:
        run(Path(temp), Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
