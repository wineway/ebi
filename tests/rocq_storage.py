"""TH5/SU5. Exercise templates, genuine kernel checks and publication failures."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory

CASES = Path(__file__).resolve().parent / "heap_updates"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path)
parser.add_argument("--replace", action="store_true", help="check cell replacement contracts")
parser.add_argument("--proof-only", action="store_true", help="verify without native resources")
options = parser.parse_args()
EBI = options.compiler.resolve()
ROCQ = os.environ["EBI_ROCQ"]

SWAP = ("cell-swap-v1", "typed_counter", "swap/2", "6:10")
MOVE = ("cell-swap-v1", "typed_move", "swap/2", "12:20")
RECORD = ("cell-swap-v1", "typed_sample", "change/2", "8:10")
WRITE = ("write-v1", "move_set", "set/2", "6:10")
WIDE = ("write-v1", "aliased_updates", "wide/2", "11:10")
ENCODE = ("encode-v1", "encoding", "encode/1", "7:20")
CASE = ("encode-v1", "encoding", "encode_case/1", "14:10")
REPLACE8 = ("cell-replace-v1", "cell_updates", "swap8/2", "8:10")
REPLACE32 = ("cell-replace-v1", "cell_updates", "swap32/2", "14:10")
REPLACE_RECORD = ("cell-replace-v1", "record_replace", "change/2", "8:10")


def execute(*args, reject=None, **env):
    p = subprocess.run(args, cwd=work, capture_output=True, text=True,
                       env={**os.environ, **env}, timeout=330)
    if (p.returncode != int(reject is not None) or (reject and reject not in p.stderr)
            or any(s in p.stderr for s in ("Sanitizer", "internal error", "runtime error:"))):
        raise AssertionError((args, p.returncode, reject, p.stdout[-900:], p.stderr[-1500:]))
    if reject:
        assert not re.search("verified (goal|memory)", p.stdout), p.stdout[-900:]
        return p.stderr
    return p.stdout


def verify_output(case, rt, out, source):
    # Check the source model against the same publication. This still leaves
    # the resource implementation outside the source-level theorem.
    kind, module, entry, _ = case
    base = work / "out" / module
    abi = json.loads(base.with_suffix(".abi.json").read_bytes())
    op, symbol = {"encode-v1": ("ebi_mem:alloc", "ebi_rt_v1_alloc"),
                  "cell-swap-v1": ("ebi_heap:alloc", "ebi_rt_v1_cell_alloc"),
                  "cell-replace-v1": ("ebi_heap:store", "ebi_rt_v1_cell_store"),
                  "write-v1": ("ebi_mem:write", "ebi_rt_v1_write")}[kind]
    assert base.with_suffix(".o").stat().st_size > 0
    assert symbol in abi["runtime_imports"]
    if rt:
        report = json.loads(base.with_suffix(".link.json").read_bytes())
        for key, path in (("object", base.with_suffix(".o")), ("image", base.with_suffix(".so")),
                          ("runtime", Path(rt))):
            assert report[key + "_sha256"] == hashlib.sha256(path.read_bytes()).hexdigest()
        assert symbol in report["runtime_imports"] and report["runtime_call_sites"] > 0
        assert report["future_loads"] == "unbound"
    fn = f"ebi_{len(module)}_{module}_{entry.replace('/', '_')}"
    line, = (s for s in out.splitlines() if f"rocq verified memory {kind} {module}:{entry} " in s)
    ids = re.search(r" value=(\d+) resource=\d+ success=(\d+) failure=(\d+) drop=", line)
    assert ids and f"={source} value=" in line, line
    value, success, failure = map(int, ids.groups())
    for table, name in (("operations", op), ("cells", op.split(":")[1])):
        if table == "cells" and not kind.startswith("cell-"):
            continue
        row, = (r for r in abi[table] if r["function"] == fn and r["source"] == source)
        assert row["value_id"] == value and row["operation"] == name, row
    if kind in ("write-v1", "cell-replace-v1"):
        write, = (u["write"] for u in abi["updates"] if u["function"] == f"{module}:{entry}")
        assert write["source"] == source and write["operation"] == symbol
        assert (write["value_id"], write["success_result"], write["failure_drop"]) == (
            value, success, failure), write
        if case == WIDE:
            assert write["offset"] == 2**64 - 1 and write["binary_input"] == 1
        if case == REPLACE_RECORD:
            assert write["identity"] == row["identity"] and write["record_input"] == 2
            assert write["layout_bytes"] == row["logical_bytes"] == 8
            assert write["field_bytes"] == 5
            assert [(f["offset"], f["bits"]) for f in write["fields"]] == [(0, 8), (4, 32)]
    if kind == "encode-v1":
        assert [o["operation"] for o in abi["operations"] if o["function"] == fn] == [
            "ebi_mem:alloc", "ebi_mem:write", "ebi_mem:freeze"]
    stage = "linked batch" if rt else "native object"
    print("PASS matched kernel-checked source and", stage, source, value, symbol, flush=True)


def publish(case, reject=None, change=None):
    kind, module, entry, site = case
    name = module + ".ebi"
    folder = CASES.parent / "rocq" if module == "encoding" else CASES
    source = (folder / name).read_text()
    if change:
        old, new = change
        assert source.count(old) == 1, old
        source = source.replace(old, new)
    (work / name).write_text(source)
    (work / "proof.memory").write_text(f"{kind} {module}:{entry} {site}\n")
    env = {"EBI_ROCQ": "/no/tool/needed"} if reject else {}
    # Encoding allocates its own buffer. It does not update an incoming
    # resource, so its ABI is checked at object emission only.
    rt = None
    if not options.proof_only and kind != "encode-v1":
        rt = os.environ.get("EBI_TEST_LINK_RUNTIME")
    link = ["--link-runtime", rt] if rt else []
    action = "verify" if options.proof_only else "build"
    if options.proof_only:
        (work / "out").mkdir(exist_ok=True)
    output = [] if options.proof_only else ["-o", "out"]
    out = execute(EBI, action, name, *output, "--verify-memory", "proof.memory",
                  "--emit-rocq", "out/Model.v", "--dump-core", "--dump-runtime", *link,
                  reject=reject, **env)
    if reject:
        return out
    rule = kind.removesuffix("-v1").replace("-", "_")
    thm = "ebi_memory_" + rule
    source = f"{work / name if rt else name}:{site}"
    assert f"rocq verified memory {kind} {module}:{entry} by {thm} " in out, out[-900:]
    assert f"rocq kernel {thm} " in out and f"source={source} axioms=[]" in out
    assert "memory scope single-owner source-semantics quota=logical" in out, out[-900:]
    assert "runtime=unbound" in out and f"{source} value=" in out
    if kind in ("cell-replace-v1", "write-v1"):
        assert f"write={source} value=" in out
        assert "separation=if-disjoint-at-entry" in out
        amount = "length(data)" if kind == "write-v1" else "sum(field-widths)"
        assert "trace=logical success-commits=1 failure-cleanups=1" in out
        assert f"old-snapshot-bytes=0 committed-bytes={amount} failed-bytes=0" in out
    if kind == "cell-replace-v1":
        assert {REPLACE8: "type=u8 bytes=1", REPLACE32: "type=u32 bytes=4",
                REPLACE_RECORD: "bytes=8"}[case] in out
        index = 2 if case == REPLACE8 else 1
        assert f"success=return failure=drop input={index}" in out
    else:
        assert {"typed_counter": "type=u32 bytes=4", "typed_move": "handoff=typed_move:replace/2",
                "typed_sample": "bytes=8 field=2", "move_set": "offset=0 success=return failure=drop",
                "aliased_updates": "offset=18446744073709551615 success=return failure=drop input=2",
                "encoding": "capacity=1 release=freeze-or-drop"}[module] in out
    if not options.proof_only:
        verify_output(case, rt, out, source)
    model = (work / "out/Model.v").read_text()
    assert f"Theorem {thm} : EbiStorage." in model
    assert "EbiReserve." not in model and "Admitted" not in model
    print("PASS", kind, module, entry, site, flush=True)
    return model


def negative_sources():
    # Confirm each invalid selection is caught before trying to run the prover.
    for case, mutation in (
        (SWAP, ("store(C, Next)", "store(C, Initial)")),
        (SWAP, ("{Before, After}", "{After, Before}")),
        (SWAP, ("{Before, After}", "{Before, Before}")),
        (SWAP, ("ebi_heap:take(C)", "ebi_heap:load(C)")),
        (SWAP, ("{error, Reason};", "{error, enomem};")),
        (RECORD, ("Old#sample{count = Next}", "Old#sample{count = Next, tag = 0}")),
        (MOVE, ("ok = ebi_heap:store(C, Next),\n    C.", "ok = ebi_heap:free(C),\n"
                                                           "    {ok, Fresh} = ebi_heap:alloc(Next), Fresh.")),
        (MOVE, ("ok = ebi_heap:store(C, Next),", "ok = ebi_heap:store(C, 0),")),
        (ENCODE, ("ok ?= ebi_mem:write(B, 0", "ok ?= ebi_mem:write(B, 1")),
        (ENCODE, ("ok ?= ebi_mem:write(B, 0, Data)", "ok = ebi_mem:write(B, 0, Data)")),
        (CASE, ("Error -> Error\n            end", "Error -> {error,replaced}\n            end")),
        (CASE, ("Error -> Error\n            end", "Error -> self() ! observed, Error\n            end")),
        (("write-v1", "readback", "set/2", "7:10"), None),
        (("write-v1", "renewset", "set/2", "7:10"), None),
    ):
        publish(case, "E_MEMORY_UNSUPPORTED", mutation)
    publish((*WRITE[:-1], "1:1"), "E_MEMORY_MANIFEST")
    for offset, reason in (("18446744073709551616", "must be in 0..18446744073709551615"),
                           ("byte_size(Data)", "requires a nonnegative integer literal")):
        err = publish(WIDE, "E_MEMORY_UNSUPPORTED", ("18446744073709551615", offset))
        expected = f"aliased_updates.ebi:11:27: error: E_MEMORY_UNSUPPORTED: write-v1 write offset {reason}"
        assert expected in err, err
    publish(WIDE, "version binding must alias", ("Data := Data", "Data := <<1>>"))
    print("PASS incorrect statements, snapshots, writes, releases and error exits", flush=True)


def bad_derivation(model, old, new):
    # Hold the entire library and tactic fixed. Change only the concrete
    # operands in the selected theorem and require failure inside that proof.
    pre, theorem = model.rsplit("\nTheorem ", 1)
    assert theorem.count(old) == 1
    bad = pre + "\nTheorem " + theorem.replace(old, new)
    (work / "Bad.v").write_text(bad)
    err = execute(ROCQ, "compile", "-q", "-color", "no", "Bad.v", reject="Error:")
    assert f'Bad.v", line {bad[:bad.rindex("Proof.")].count(chr(10)) + 1},' in err, err
    print("PASS kernel refused", old, "->", new, flush=True)


def ignore_capture(model):
    # Direct stores never load their old value. Making every capture free
    # therefore leaves the generated theorem provable. The independent audit
    # must reject the weakened accounting on arbitrary histories.
    charge = "| Loaded _ b => Charges writes drops (S copies) (saved + retained_bytes b) sent"
    assert model.count(charge) == 1
    audit = CASES.parents[1] / "src/rocq/StorageAudit.v"
    text = model.replace(charge, "| Loaded _ _ => m") + "\n" + audit.read_text()
    line = text[:text.index("Definition same_replace")].count("\n") + 1
    (work / "BadCharge.v").write_text(text)
    err = execute(ROCQ, "compile", "-q", "-color", "no", "BadCharge.v", reject="Error:")
    assert f'BadCharge.v", line {line},' in err and "replace_cell" in err, err
    print("PASS independent audit rejected uncharged payload captures", flush=True)


def inventory():
    release = work / "out"
    return {f.relative_to(release): f.read_bytes() for f in release.rglob("*") if f.is_file()}


def replace_cases():
    # A different owner, extra read, repeated store and reconstructed value
    # all have the same signature as the simple entry. Recheck the body.
    store = "ok = ebi_heap:store(C,V),"
    for case, mutation in (
        (REPLACE32, (store, "ok = ebi_heap:store(C,0),")),
        (REPLACE32, (store, store + " " + store)),
        (REPLACE32, (store, "_ = ebi_heap:load(C), " + store)),
        (REPLACE32, (store + "\n    C.", "ok = ebi_heap:free(C), "
                                         "{ok, Fresh} = ebi_heap:alloc(V), Fresh.")),
        (REPLACE8, ("V1 = V", "V1 = 42")),
        (REPLACE_RECORD, (store, "ok = ebi_heap:store(C,V#sample{tag=0}),")),
        (("write-v1", *REPLACE8[1:]), None),
        (("cell-replace-v1", *WRITE[1:]), None),
    ):
        publish(case, "E_MEMORY_UNSUPPORTED", mutation)
    publish((*REPLACE8[:-1], "14:10"), "E_MEMORY_MANIFEST")
    print("PASS invalid owner, repeated or indirect stores, snapshots, source and site", flush=True)
    byte = publish(REPLACE8)
    saved = inventory()
    publish(REPLACE8, "E_MEMORY_UNSUPPORTED", ("V1 = V", "V1 = 42"))
    assert inventory() == saved
    bad_derivation(byte, "1 1) 1.", "1 1) 0.")
    word = publish(REPLACE32)
    bad_derivation(word, "4 4) 4.", "4 4) 3.")
    record = publish(REPLACE_RECORD, change=("change(C,V) ->", "change(C,V) -> V := V,"))
    bad_derivation(record, "(cons 0 (cons 4 (@nil nat)))", "(cons 0 (cons 1 (@nil nat)))")
    ignore_capture(record)


def ignore_gaps(model):
    # Treating every input slot as readable also preserves the (incorrect)
    # prefix and suffix. Only the independently defined mask rules it out.
    old = "Definition code_ready (x : nat) := match x with S _ => true | 0 => false end."
    assert model.count(old) == 1
    audit = CASES.parents[1] / "src/rocq/StorageAudit.v"
    text = model.replace(old, "Definition code_ready (_ : nat) := true.") + "\n" + audit.read_text()
    line = text[:text.index("Definition same_write")].count("\n") + 1
    (work / "BadMask.v").write_text(text)
    err = execute(ROCQ, "compile", "-q", "-color", "no", "BadMask.v", reject="Error:")
    assert f'BadMask.v", line {line},' in err and "write_contract" in err, err
    print("PASS independent audit rejected visibility beyond the committed range", flush=True)


def initial_cases():
    negative_sources()
    scalar = publish(SWAP)
    saved = inventory()
    publish(SWAP, "E_MEMORY_UNSUPPORTED", ("store(C, Next)", "store(C, Initial)"))
    assert inventory() == saved
    bad_derivation(scalar, "4 4) 4 None", "4 4) 3 None")
    rec = publish(RECORD)
    bad_derivation(rec, "(cons 0 (cons 4 (@nil nat)))", "(cons 0 (cons 1 (@nil nat)))")
    bad_derivation(rec, "8 (Some 1)", "8 (Some 2)")
    publish(MOVE)
    direct = publish(WRITE)
    ignore_gaps(direct)
    bad_derivation(direct, " 1) (Z.to_nat 0%Z).", " 2) (Z.to_nat 0%Z).")
    wide = publish(WIDE)
    assert "(Z.to_nat 18446744073709551615%Z)." in wide.rsplit("Theorem ", 1)[1]
    for case in (ENCODE, CASE):
        model = publish(case)
        bad_derivation(model, " 1) 1.", " 0) 1.")


with TemporaryDirectory(prefix="ebi-storage-proof-") as temp:
    work = Path(temp)
    if options.replace:
        replace_cases()
    else:
        initial_cases()
