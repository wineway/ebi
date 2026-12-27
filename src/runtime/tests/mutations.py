#!/usr/bin/env python3
"""Ensure the ABI audit detects wrong owners and a hidden allocation."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from audit import ir, machine, require, run


def rejected(probe, *args):
    try:
        probe(*args)
    except ValueError as error:
        require("unexpected handoff instructions" in str(error) or "unexpected code" in str(error),
                f"unexpected rejection: {error}")
        return
    raise ValueError(f"undetected mutation: {args}")


def main():
    source, opt, llc, objdump, report = map(Path, sys.argv[1:])
    text = source.read_text()
    store = "store i64 %owner, ptr %out"
    changes = [
        ("wrong_register", "ret i64 %first", "ret i64 %other"),
        ("wrong_slot", store, "store i64 %other, ptr %out"),
        ("extra_allocation", store, "%tmp = alloca i64, align 8\n"
         "  %status = call i32 @ebi_rt_v1_alloc(ptr %tmp, ptr %context, i64 1)\n  " + store),
    ]
    results = {}
    with TemporaryDirectory(prefix="abi-mutations-") as directory:
        prefix = Path(directory)
        before, after, obj = prefix / "before.ll", prefix / "after.ll", prefix / "probe.o"
        for name, old, new in changes:
            require(text.count(old) == 1, f"missing source fragment for {name}")
            before.write_text(text.replace(old, new))
            run(opt, "-S", "-passes=default<O3>", before, "-o", after)
            run(llc, "-O=3", "-filetype=obj", after, "-o", obj)
            rejected(ir, before)
            rejected(ir, after)
            rejected(machine, objdump, obj)
            results[name] = ["rejected in IR", "rejected in optimized IR", "rejected in ELF"]
    report.write_text(json.dumps(results, indent=2) + "\n")
    print("PASS three mutations rejected at each stage")


if __name__ == "__main__":
    main()
