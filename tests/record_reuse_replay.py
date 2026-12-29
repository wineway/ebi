"""Replay requested artifacts and exercise optional machine-evidence failure."""

import json
import os
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_entry_contracts import run, snapshot
from llvm_host import check


EBI, PROBE = sys.argv[1:]
WORD = Path(__file__).with_name("record_reuse") / "word.ebi"


def probe(source, output, *args, inline=False, error=None):
    flags = () if inline else ("--no-inline",)
    run(PROBE, source, output, "-O3", *args, *flags, error=error)


def reject(source, output, name, mode="--verify-batch", inline=False, code="E_LLVM_ARTIFACT"):
    original = snapshot(output)
    probe(source, output, mode, inline=inline,
          error=f"{code}: missing or inconsistent checked artifact {name}")
    check(snapshot(output) == original, (mode, name, "modified submission"))


def replay(root):
    source = root / WORD.name
    text = WORD.read_text()
    source.write_text(text)
    dest = root / "selected"
    probe(source, dest)
    probe(source, dest, "--verify-batch")
    probe(source, dest, "--verify-only")

    evidence = json.loads((dest / "word.opt.json").read_text())["record_reuse"]
    by_name = {row["symbol"]: row for row in evidence}
    check("ebi_4_word_both_2" not in by_name, evidence)
    latest = by_name["ebi_4_word_latest_2"]
    check(0 < latest["frame_bytes"] < latest["native_bound_bytes"]
          and latest["instruction_bound"] > 0, latest)
    check("record_reuse" not in json.loads((dest / "word.abi.json").read_text()), evidence)

    # Submit valid IR and machine code for a different field with identical
    # types, exports and signatures. Neither form of replay executes input.
    other = root / "other"
    source.write_text(text.replace("T#block{f=B}", "T#block{e=B}"))
    probe(source, other)
    source.write_text(text)
    original = snapshot(dest)
    for name in ("word.before.ll", "word.ll", "word.s", "word.o"):
        replacement = (other / name).read_bytes()
        check(replacement != original[name], name)
        (dest / name).write_bytes(replacement)
        reject(source, dest, name)
        if name == "word.o":
            reject(source, dest, name, "--verify-only")
        elif name == "word.ll":
            probe(source, dest, "--verify-only")
        (dest / name).write_bytes(original[name])

    summary = dest / "word.opt.json"
    report = json.loads(summary.read_text())
    report["record_reuse"][0]["instruction_bound"] = 0
    summary.write_text(json.dumps(report))
    reject(source, dest, summary.name)
    summary.write_bytes(original[summary.name])
    probe(source, dest, "--verify-batch")

    stale(root, source, text, dest)


def stale(root, source, text, direct):
    # Even replacing all record helpers with scalar code leaves the same
    # public signatures. Submission checks cannot depend on the new source
    # still containing a recognizable update.
    scalar = """-module(word).
-export([latest/2, both/2, swapped/2]).
-spec latest(u8(),u8()) -> u16().
latest(A,_) -> A.
-spec both(u8(),u8()) -> u16().
both(A,B) -> A*256+B.
-spec swapped(u8(),u8()) -> u16().
swapped(A,B) -> A*256+B.
"""
    removed = text[:text.index("-spec set_last")] + text[text.index("-check({latest"):]
    removed = removed.replace("set_last(X,B)", "X#block{f=A}")
    removed = removed.replace("exchange(Y)", "Y#block{a=Y#block.f,f=Y#block.a}")
    variants = {"c-layout": text.replace("-layout(block, native).", "-layout(block, c)."),
                "removed": removed, "scalar": scalar}
    if os.environ.get("EBI_TEST_RUNTIME", "1") == "1":
        variants["yield"] = scalar.replace("-> A.", "-> erlang:yield(), A.")
        variants["resource"] = scalar.replace(
            "-> A.", "-> {ok,Buf} = ebi_mem:alloc(1), ok = ebi_mem:free(Buf), A.")
    for inline in (False, True):
        source.write_text(text)
        old = direct
        if inline:
            old = root / "inlined"
            probe(source, old, inline=True)
            check(".local(" in (old / "word.before.ll").read_text(), old)
            check(b".local" not in (old / "word.o").read_bytes(), old)
        for kind, replacement in variants.items():
            source.write_text(replacement)
            ordinary = root / f"{kind}-{old.name}"
            probe(source, ordinary, inline=inline)
            check(".local(" not in (ordinary / "word.before.ll").read_text(), ordinary)
            code = "E_TRANSFER_COST" if kind == "resource" else "E_LLVM_ARTIFACT"
            for mode in ("--verify-only", "--verify-batch"):
                probe(source, ordinary, mode, inline=inline)
                reject(source, old, "word.o", mode, inline, code)
        source.write_text(text)
        for mode in ("--verify-only", "--verify-batch"):
            probe(source, old, mode, inline=inline)


def fallback(root):
    # Both operations are closed in LLVM IR. Only division introduces a
    # compiler-rt call during machine lowering on the baseline x86-64 target.
    source = root / "wide.ebi"
    text = WORD.with_name(source.name).read_text()
    source.write_text(text.replace("N div D", "N bxor D"))
    control = root / "xor"
    probe(source, control)
    check("set_last_2.local(" in (control / "wide.before.ll").read_text(), control)
    check(b".stack_sizes" in (control / "wide.o").read_bytes(), control)

    source.write_text(text)
    dest = root / "divide"
    run(EBI, "build", source, "-O3", "--no-inline", "--emit-llvm", "--emit-asm",
        "--opt-report", "--layout-report", "--allocation-report", "-o", dest)
    for name in ("wide.before.ll", "wide.ll"):
        check(".local(" not in (dest / name).read_text(), name)
    check("record_reuse" not in json.loads((dest / "wide.opt.json").read_text()), dest)
    elf = (dest / "wide.o").read_bytes()
    check(b"__udivti3" in elf and b".stack_sizes" not in elf, dest)
    probe(source, dest, "--verify-only")
    checked = root / "replayed"
    probe(source, checked)
    probe(source, checked, "--verify-batch")
    for name in ("wide.before.ll", "wide.ll", "wide.s", "wide.o"):
        check((dest / name).read_bytes() == (checked / name).read_bytes(), name)


with TemporaryDirectory() as tmp:
    replay(Path(tmp))
    fallback(Path(tmp))
