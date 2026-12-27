#!/usr/bin/env python3
"""Check the fixed V1 ABI probes before and after LLVM optimization and linking."""

import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys


IR = {
    "rt_forward": ["ret i64 %first"],
    "rt_result": ["store i64 %owner, ptr %out, align 8", "ret i32 0"],
}
CODE = {
    "rt_forward": ["movq %rdi, %rax", "retq"],
    "rt_result": ["movq %rdx, (%rdi)", "xorl %eax, %eax", "retq"],
}
IMPORTS = {"ebi_rt_v1_" + name for name in ("alloc", "write", "drop", "freeze")}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def run(*args):
    p = subprocess.run(args, text=True, capture_output=True, timeout=25)
    require(not p.returncode and not p.stderr, f"{args}: {p.returncode}\n{p.stderr[:1200]}")
    return p.stdout


def ir(path):
    text = path.read_text()
    for function, expected in IR.items():
        sections = re.findall(rf"^define [^\n]*@{function}\(.*?\{{\n(.*?)^\}}", text, re.M | re.S)
        require(len(sections) == 1, f"{path}: missing or duplicate {function}")
        observed = [x.strip() for x in sections[0].splitlines() if x.strip()]
        require(observed == expected, f"{path}: unexpected handoff instructions {observed}")
    require(set(re.findall(r"call i32 @(ebi_rt_v1_\w+)\(", text)) == IMPORTS, f"{path}: calls changed")


def machine(objdump, path):
    result = {}
    for function, expected in CODE.items():
        text = run(objdump, "-d", "--no-show-raw-insn", "--disassemble-symbols=" + function, path)
        rows = re.findall(r"^\s*[0-9a-f]+:\s+(.+)$", text, re.M)
        observed = [" ".join(line.split()) for line in rows]
        # The linker may choose different amounts of inter-function padding.
        while observed and observed[-1].startswith("nop"):
            observed.pop()
        require(observed == expected, f"{path}: {function}: unexpected code {observed}")
        result[function] = observed
    return result


def main():
    nm, objdump, source, optimized, obj, binary, production, report = map(Path, sys.argv[1:])
    ir(source)
    ir(optimized)
    imports = set(re.findall(r"\bU (\w+)", run(nm, "--undefined-only", obj)))
    require(imports == IMPORTS, f"{obj}: unexpected imports {imports}")
    symbols = run(nm, "--defined-only", "--extern-only", production)
    require("ebi_rt_test_" not in symbols, "fault injection present in production library")
    for name in IMPORTS:
        require(f" T {name}\n" in symbols, f"{name} missing in production library")
    evidence = {
        "schema": "ebi.native-abi-probe.v1",
        "scope": "fixed LLVM ABI probes on Linux x86-64",
        "sha256": {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                   for p in [source, optimized, obj, binary, production]},
        "object": machine(objdump, obj),
        "linked": machine(objdump, binary),
        "imports": sorted(imports),
        "driver": run(binary).strip(),
    }
    require(evidence["driver"] == "PASS V1 C ABI", f"{binary}: driver did not complete")
    report.write_text(json.dumps(evidence, indent=2) + "\n")
    print(f"PASS {obj.name}: C ABI and LLVM object, direct and result-slot handoffs")


if __name__ == "__main__":
    main()
