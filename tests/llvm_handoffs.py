"""Verify actual handoff sites, entry preparation failures and artifact replay."""

import hashlib
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check


PROVIDER = """-module(handoff).
-export_ebi([enter/2]).
-spec enter(unique(buffer()), u32()) -> buffer().
enter(B, _) -> ok = ebi_mem:write(B,0,<<42>>), B.
"""

CLIENT = """-module(entry).
-export([run/0]).
-record(r, {t :: buffer(), other :: u32()}).
-spec mark(borrow_mut(buffer())) -> u32().
mark(B) -> ok = ebi_mem:write(B, 0, <<77>>), 4.
-spec run() -> u8().
run() ->
    {ok, Other} = ebi_mem:alloc(1),
    {ok, B} = ebi_mem:alloc(1),
    R = #r{t = B, other = 7},
    R := R#r{t = handoff:enter(R#r.t, mark(Other))},
    7 = R#r.other,
    {ok, V} = ebi_slice:checked_sub(R#r.t, 0, 1),
    ebi_slice:get(V, 0).
"""

ZERO = dict.fromkeys(("native_allocations", "payload_bytes_copied", "resource_table_updates",
                      "gc_heap_words"), 0)


def entry(host, root):
    provider = root / "handoff.ebi"
    provider.write_text(PROVIDER)
    lib = root / "lib"
    host.run(host.ebi, "check", provider, "--emit-interface", "-o", lib)
    provider.unlink()
    # The checked source and its update contract stay intact. Older packages
    # without the per-input marker require a check before entering the callee.
    package = lib / "handoff.ebii"
    magic, size, name, length, tail = package.read_bytes().split(b"\n", 4)
    n = int(length)
    summary = tail[:n].replace(b'    buffer-input-v1 "handoff:enter/2" argument=1\n', b"")
    check(len(summary) < n, summary)
    package.write_bytes(b"\n".join((magic, size, name, str(len(summary)).encode(), summary + tail[n:])))

    client = root / "entry.ebi"
    client.write_text(CLIENT)
    host.compile(Path(__file__).with_suffix(".cpp"), root / "test.o")
    for level in range(4):
        out = root / "out"
        host.run(host.ebi, "build", client, "-I", lib, "--emit-llvm", "--allocation-report",
                 "-o", out, f"-O{level}")
        abi = json.loads((out / "entry.abi.json").read_bytes())
        costs = json.loads((out / "entry.allocation.json").read_bytes())
        rows = abi["handoffs"]
        check(rows == costs["handoffs"] and all(r["transfer"] == ZERO for r in rows), rows)
        arg, = [r for r in rows if r["kind"] == "argument"]
        check(arg["target"] == "ebi_7_handoff_enter_2" and arg["operand"] == 2, arg)
        saved, = [r for r in rows if r["kind"] == "binding" and r["target"] == "R"]
        check(saved["path"] == ".2" and saved["holder"] == arg["holder"], saved)
        result, = [r for r in rows if r["kind"] == "result"]
        check(result["symbol"] == arg["target"], result)
        for suffix, stage in (("before.ll", "before"), ("ll", "after")):
            ir = (out / f"entry.{suffix}").read_bytes()
            check(hashlib.sha256(ir).hexdigest() == abi["handoff_validation"][stage + "_sha256"],
                  stage)
        wraps = ["-Wl,--wrap=ebi_rt_v1_" + name for name in ("require_initialized", "write", "drop")]
        host.link(root / "runner", root / "test.o", out / "entry.o", out / "handoff.o", flags=wraps)
        host.run(root / "runner", str(abi["status"]["resource_trap"]))


def replay(host, probe, root):
    # Use real checked sources with the same ABI. These transfers include
    # ordinary effects and fall outside the straight-line forwarder audit.
    source = root / "carry.ebi"
    out = root / "base"
    base = """-module(carry).
-export([run/0]).
-record(r, {t :: buffer(), other :: u32()}).
-spec update(unique(buffer()), unique(buffer())) -> buffer().
update(C, D) -> ok = ebi_mem:write(C,0,<<42>>), C.
-spec run() -> u8().
run() ->
    {ok, C} = ebi_mem:alloc(1), {ok, D} = ebi_mem:alloc(1),
    R = #r{t = C, other = 7},
    R := R#r{t = update(R#r.t, D)},
    {ok, S} = ebi_slice:checked_sub(R#r.t, 0, 1),
    ebi_slice:get(S, 0).
"""
    source.write_text(base)
    for level in ("-O0", "-O3"):
        host.run(probe, source, out, level)
        host.run(probe, source, out, level, "--verify-batch")
        for change in ("D", "ok = ebi_mem:copy(C,0,D,0,1), C",
                       "{ok, X} = ebi_mem:alloc(1), ok = ebi_mem:free(X), C"):
            altered = root / "changed"
            source.write_text(base.replace("<<42>>), C.", f"<<42>>), {change}."))
            host.run(probe, source, altered, level)
            source.write_text(base)
            # Replace one artifact at a time. A plausible-looking report is
            # never evidence for a different program or another owner's bits.
            for suffix in ("before.ll", "ll", "o"):
                path = out / ("carry." + suffix)
                good, bad = path.read_bytes(), (altered / path.name).read_bytes()
                check(good != bad, (level, change, suffix))
                path.write_bytes(bad)
                reason = host.run(probe, source, out, level, "--verify-batch",
                                  error="ownership transfer replay")
                check("carry.ebi:" in reason, reason)
                path.write_bytes(good)
        host.run(probe, source, out, level, "--verify-batch")


with TemporaryDirectory(prefix="ebi-handoff-") as folder:
    path = Path(folder)
    host = Host(sys.argv[1:5] + [path] + sys.argv[6:])
    entry(host, path)
    replay(host, sys.argv[5], path)
