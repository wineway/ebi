"""TH5, SU5 and RI6. Check storage templates, kernel proofs and publication failures."""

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
group = parser.add_mutually_exclusive_group()
group.add_argument("--replace", action="store_true", help="check cell replacement contracts")
group.add_argument("--write-at", action="store_true", help="check dynamic write offsets")
group.add_argument("--read-at", action="store_true", help="check borrowed snapshots")
group.add_argument("--write-mut", action="store_true", help="check exclusively borrowed writes")
group.add_argument("--cell-after", action="store_true", help="check explicit cell cleanup")
parser.add_argument("--proof-only", action="store_true", help="verify without native resources")
options = parser.parse_args()
EBI = options.compiler.resolve()
ROCQ = os.environ["EBI_ROCQ"]

SWAP = ("cell-swap-v1", "typed_counter", "swap/2", "6:10")
MOVE = ("cell-swap-v1", "typed_move", "swap/2", "12:20")
RECORD = ("cell-swap-v1", "typed_sample", "change/2", "8:10")
WRITE = ("write-v1", "move_set", "set/2", "6:10")
WIDE = ("write-v1", "aliased_updates", "wide/2", "11:10")
WRITE_AT = ("write-at-v1", "write_at", "set/3", "6:10")
READ_AT = ("read-at-v1", "read_at", "fetch/3", "6:5")
WRITE_MUT = ("write-mut-v1", "write_mut", "put/3", "6:5")
CELL_AFTER = ("cell-after-v1", "cell_after", "guarded/2", "7:14")
NATIVE_AFTER = ("cell-after-v1", "typed_native", "guarded/2", "55:14")
BORROWED = (READ_AT[0], WRITE_MUT[0])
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
                  "cell-after-v1": ("ebi_heap:alloc", "ebi_rt_v1_cell_alloc"),
                  "cell-swap-v1": ("ebi_heap:alloc", "ebi_rt_v1_cell_alloc"),
                  "cell-replace-v1": ("ebi_heap:store", "ebi_rt_v1_cell_store"),
                  "write-at-v1": ("ebi_mem:write", "ebi_rt_v1_write"),
                  "read-at-v1": ("ebi_mem:read", "ebi_rt_v1_read"),
                  "write-mut-v1": ("ebi_mem:write", "ebi_rt_v1_write"),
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
    if kind in ("write-v1", "write-at-v1", "cell-replace-v1"):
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
    if kind == "write-at-v1":
        update, = (u for u in abi["updates"] if u["function"] == f"{module}:{entry}")
        assert update["write"]["offset_input"] == 2 and "offset" not in update["write"], update
        assert update["write"]["binary_input"] == 3 and update["pending"], update
        assert all(v == "not requested" for v in update["requirements"].values()), update
        if rt:
            assert not report.get("updates"), report
        operation, = update["operations"]
        assert operation["value_id"] == value and operation["source"] == source
        events = [e for e in abi["ownership"] if e["function"] == f"{module}:{entry}"]
        assert [e["action"] for e in events] == ["acquire", "write", "drop", "return"]
        assert [e["value_id"] for e in events] == [
            failure, operation["arguments"][0], failure, success]
        assert len({e["resource_id"] for e in events}) == 1
    if kind in BORROWED:
        mut = kind == "write-mut-v1"
        assert success == failure == value and " drop=0" in line
        result = "ok | {error, bounds}" if mut else "{ok, binary()} | {error, bounds}"
        assert row["tail"] and row["type"] == result
        assert not any(u["function"] == f"{module}:{entry}" for u in abi["updates"])
        events = [e for e in abi["ownership"] if e["function"] == f"{module}:{entry}"]
        assert [e["action"] for e in events] == ["acquire", "write" if mut else "read"]
        assert [e["origin"] for e in events] == ["argument 1", op]
        assert len({e["resource_id"] for e in events}) == 1
        assert f" resource={events[0]['resource_id']} " in line
        load_store = f"0 {value}" if mut else f"{value} 0"
        assert f"EbiStorage.Sites {events[0]['resource_id']} {events[0]['value_id']} {load_store} 0 0" in out
        assert re.search(rf"EbiStorage\.Operand {events[0]['value_id']} (\d+) "
                         rf"{events[1]['value_id']} \1\)", out)
    stage = "linked batch" if rt else "native object"
    print("PASS matched kernel-checked source and", stage, source, value, symbol, flush=True)


def protected_sites(case, out, model):
    # Reconstruct the theorem from separately printed ownership events,
    # bindings and erased expressions. The two fixtures have different IDs.
    _, module, entry, _ = case
    name = f"{module}:{entry}"
    core = out.split(f"runtime {name} ", 1)[1].split("\nruntime ", 1)[0]
    ir = out.split(f"  function {name} ", 1)[1].split("\n  function ", 1)[0]
    x, n, cell, seed, read, divisor, free = re.findall(r" (\w+)#(\d+) value=(\d+) :: ", core)

    def operation(label):
        site, = re.findall(rf" {label} :: .*? value=(\d+) binding=0 ", ir)
        return site

    match = operation("match =")
    attempt = operation("try")
    division = operation("binary_op div")
    alloc, load, release = (operation("call ebi_heap:" + op) for op in ("alloc", "load", "free"))
    owner = re.search(rf"Acquire resource=(\d+) value={alloc} ebi_heap:alloc", core)[1]
    loan = re.search(rf"Borrow resource={owner} value={read[2]} loan=(\d+) ebi_heap:load", core)[1]
    assert int(loan) > 0
    assert f"Move resource={owner} value={free[2]} ebi_heap:free" in core
    assert f"Drop resource={owner} value={match} exception" in core
    assert f"cleanup scope v{match} resource={owner} exit=exception immediate=0 path=root[2/2 tag=ok]" in ir
    assert f"value={alloc} resource={owner} success={attempt} failure={match} drop={owner}" in out
    operands = []
    for formal, actual in ((x, seed), (n, divisor), (cell, read), (cell, free)):
        assert formal[:2] == actual[:2]
        operands.append(f"(EbiStorage.Operand {formal[2]} {formal[1]} {actual[2]} {actual[1]})")
    sites = f"(EbiStorage.Sites {owner} {alloc} {load} 0 {release} {owner})"
    expected = (f"(EbiStorage.AfterSites {sites} {loan} {match} {attempt} {division} "
                f"{' '.join(operands)}) (EbiStorage.Layout (cons 117 (cons 51 (cons 50 (@nil nat)))) "
                "(cons 4 (@nil nat)) (cons 0 (@nil nat)) 4 4)")
    assert f"EbiStorage.cell_after_contract {expected}." in model
    if options.proof_only:
        return

    abi = json.loads((work / "out" / f"{module}.abi.json").read_bytes())
    scalar = {"type": "ebi:u32()", "bytes": 4, "alignment": 4}
    cell_scalar = {**scalar, "bits": 32, "signed": False}
    parameter = {**scalar, "passing": "scalar"}
    fn, = (row for row in abi["entries"] if row["function"] == name)
    assert fn["visibility"] == ("internal" if case == CELL_AFTER else "external")
    assert fn["parameters"] == [parameter, parameter] and not fn["tagged"]
    assert fn["payload"] == {**scalar, "passing": "caller-owned result slot"}
    assert not any(u["function"] == name for u in abi["updates"])
    operations = [row for row in abi["operations"] if row["function"] == fn["symbol"]]
    cells = [row for row in abi["cells"] if row["function"] == fn["symbol"]]
    # There can be multiple native release sites for the same source free.
    sites = {("alloc", alloc), ("load", load), ("free", release)}
    assert {(row["operation"], str(row["value_id"])) for row in cells} == sites
    assert {(row["operation"], str(row["value_id"])) for row in operations} == (
        {("ebi_heap:" + op, site) for op, site in sites} | {("div", division), ("try/after", attempt)})
    for row in cells:
        assert row["identity"] == "u32" and row["logical_bytes"] == 4 and row["shape"] == "4"
        assert row["payload"] == cell_scalar, row
        assert "ebi_rt_v1_cell_" + row["operation"] in abi["runtime_imports"]
    events = [row for row in abi["ownership"] if row["function"] == name]
    assert {str(e["resource_id"]) for e in events} == {owner}
    assert [(e["action"], str(e["value_id"]), e["origin"]) for e in events] == [
        ("acquire", alloc, "ebi_heap:alloc"), ("read", read[2], "ebi_heap:load"),
        ("move", free[2], "ebi_heap:free"), ("drop", match, "exception")]


def publish(case, reject=None, change=None):
    kind, module, entry, site = case
    name = module + ".ebi"
    local = ("encoding", "write_at", "read_at", "write_mut", "cell_after")
    folder = CASES.parent / "rocq" if module in local else CASES
    source = (folder / name).read_text()
    if change:
        old, new = change
        assert source.count(old) == 1, old
        source = source.replace(old, new)
    (work / name).write_text(source)
    (work / "proof.memory").write_text(f"{kind} {module}:{entry} {site}\n")
    env = {"EBI_ROCQ": "/no/tool/needed"} if reject else {}
    # The linked update path has no owner-return evidence for borrowed
    # operations or local encoding. Check their ABI at object emission.
    rt = None
    if not (options.proof_only or options.write_mut or options.cell_after or
            kind == "encode-v1" or kind in BORROWED):
        rt = os.environ.get("EBI_TEST_LINK_RUNTIME")
    link = ["--link-runtime", rt] if rt else []
    action = "verify" if options.proof_only else "build"
    if options.proof_only:
        (work / "out").mkdir(exist_ok=True)
    output = [] if options.proof_only else ["-o", "out"]
    package = case in (READ_AT, WRITE_AT, CELL_AFTER) and not reject
    if package:
        if options.proof_only:
            action = "check"
        output = ["--emit-interface", "-o", "out"]
    out = execute(EBI, action, name, *output, "--verify-memory", "proof.memory",
                  "--emit-rocq", "out/Model.v", "--dump-core", "--dump-runtime", *link,
                  reject=reject, **env)
    if reject:
        return out
    if package:
        from memory_replay import AFTER, PROTECTED, READ, READER, WRITE as WRITE_REQUEST, WRITER, wrap
        execute(EBI, "check", name, "--emit-interface", "-o", "base")
        request = {READ_AT: (READ, READER), WRITE_AT: (WRITE_REQUEST, WRITER),
                   CELL_AFTER: (AFTER, PROTECTED)}[case]
        path = module + ".ebii"
        assert (work / "out" / path).read_bytes() == wrap((work / "base" / path).read_bytes(), *request)
        execute(EBI, "check", name, "--require-interface", "out/" + path, reject="E_ROCQ_TOOL",
                EBI_ROCQ="/no/tool")
    rule = kind.removesuffix("-v1").replace("-", "_")
    thm = "ebi_memory_" + rule
    source = f"{work / name if rt else name}:{site}"
    assert f"rocq verified memory {kind} {module}:{entry} by {thm} " in out, out[-900:]
    assert f"rocq kernel {thm} " in out and f"source={source} axioms=[]" in out
    assert "memory scope single-owner source-semantics quota=logical" in out, out[-900:]
    assert "runtime=unbound" in out and f"{source} value=" in out
    if kind in ("cell-replace-v1", "write-v1", "write-at-v1"):
        assert f"write={source} value=" in out
        assert "separation=if-disjoint-at-entry" in out
        amount = "sum(field-widths)" if kind == "cell-replace-v1" else "length(data)"
        assert "trace=logical success-commits=1 failure-cleanups=1" in out
        assert f"old-snapshot-bytes=0 committed-bytes={amount} failed-bytes=0" in out
    if kind == "read-at-v1":
        assert f"read={source} value=" in out
        assert "permissions=split-and-rejoin owner=preserved release=none" in out
        assert "snapshot=independent failures=bounds,uninitialized,snapshot" in out
    if kind == "write-mut-v1":
        assert f"write={source} value=" in out
        assert "permissions=exclusive-write owner=preserved release=none" in out
        assert "trace=logical success-commits=1 failure-commits=0 failures=bounds,store" in out
        assert "failure=drop" not in out and "success=return" not in out
    if kind == "cell-after-v1":
        assert f"allocation={source} value=" in out
        assert "type=u32 bytes=4 initial=input-1 divisor=input-2 protection=try-after" in out
        assert "release=explicit-free failures=allocation,load,badarith runtime=unbound" in out
    elif kind == "cell-replace-v1":
        assert {REPLACE8: "type=u8 bytes=1", REPLACE32: "type=u32 bytes=4",
                REPLACE_RECORD: "bytes=8"}[case] in out
        index = 2 if case == REPLACE8 else 1
        assert f"success=return failure=drop input={index}" in out
    else:
        assert {"typed_counter": "type=u32 bytes=4", "typed_move": "handoff=typed_move:replace/2",
                "typed_sample": "bytes=8 field=2", "move_set": "offset=0 success=return failure=drop",
                "aliased_updates": "offset=18446744073709551615 success=return failure=drop input=2",
                "write_at": "offset=input-2:u64 binary-input=3 success=return failure=drop input=1",
                "read_at": "input=1:borrow offset=input-2:u64 length=input-3:u64",
                "write_mut": "input=1:borrow_mut offset=input-2:u64 binary-input=3",
                "encoding": "capacity=1 release=freeze-or-drop"}[module] in out
    if not options.proof_only:
        verify_output(case, rt, out, source)
    model = (work / "out/Model.v").read_text()
    assert f"Theorem {thm} : EbiStorage." in model
    assert "EbiReserve." not in model and "Admitted" not in model
    if kind == "cell-after-v1":
        protected_sites(case, out, model)
    if kind in BORROWED:
        # Recover the actual parameter bindings and uses from checked Core,
        # separately from the statement and the native ownership history.
        mut = kind == "write-mut-v1"
        primitive, action, constructor = (("write", "BorrowMut", "MutSites") if mut
                                          else ("read", "Borrow", "ReadSites"))
        core = out.split(f"runtime {module}:{entry} ", 1)[1].split("\nruntime ", 1)[0]
        occurrences = re.findall(r" (\w+)#(\d+) value=(\d+) :: ", core)
        assert len(occurrences) == 6, occurrences
        call = re.search(rf" ebi_mem:{primitive} value=(\d+) :: ", core)[1]
        owner, argument = re.search(r"Acquire resource=(\d+) value=(\d+) argument 1", core).groups()
        borrowed, loan = re.search(
            rf"{action} resource={owner} value=(\d+) loan=(\d+) ebi_mem:{primitive}", core).groups()
        assert occurrences[0][2] == argument and occurrences[3][2] == borrowed
        assert f"loan={loan} permissions=" in out
        load_store = f"0 {call}" if mut else f"{call} 0"
        sites = f"(EbiStorage.Sites {owner} {argument} {load_store} 0 0)"
        operands = []
        for (param, binder, formal), (arg, binding, use) in zip(occurrences[:3], occurrences[3:]):
            assert (param, binder) == (arg, binding)
            operands.append(f"(EbiStorage.Operand {formal} {binder} {use} {binding})")
        expected = f"(EbiStorage.{constructor} {sites} {loan} {' '.join(operands)})"
        assert f"EbiStorage.{rule}_contract {expected}." in model
        observed = f"{primitive}={source} value={call} resource={owner}"
        assert f"{observed} success={call} failure={call} drop=0" in out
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
    # Weaken only the update accounting. Altering the shared charge function
    # would already break the cell-after proof, which really performs a load.
    # Direct stores have no loads, so the selected theorem must still compile
    # and only the independent audit can reject this change.
    start = model.index("Definition update_effect ")
    end = model.index("Definition update_exit ", start)
    update = model[start:end]
    assert update.count("measure (log t)") == 2
    weakened = """Definition ignore_loads :=
  fold_right (fun ev m => match ev with Loaded _ _ => m | _ => charge ev m end)
    (Charges 0 0 0 0 0).
"""
    update = update.replace("measure (log t)", "ignore_loads (log t)")
    audit = CASES.parents[1] / "src/rocq/StorageAudit.v"
    text = model[:start] + weakened + update + model[end:] + "\n" + audit.read_text()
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


def write_at_cases():
    write = "ok = ebi_mem:write(B, Offset, Data),"
    for mutation in (
        ("unique(buffer()), u64()", "unique(buffer()), non_neg_integer()"),
        (write, write.replace("Offset", "0")),
        (write, write.replace("Offset", "byte_size(Data)")),
        (write, write.replace("Data", "<<0>>")),
        (write, write.removeprefix("ok = ")),
        (write, write + " " + write),
    ):
        publish(WRITE_AT, "E_MEMORY_UNSUPPORTED", mutation)
    publish((*WRITE_AT[:-1], "6:27"), "E_MEMORY_MANIFEST")
    publish(("write-v1", *WRITE_AT[1:]), "E_MEMORY_MANIFEST")
    publish((*WRITE_AT[:2], "set/2", WRITE_AT[3]), "E_MEMORY_MANIFEST")
    print("PASS dynamic input, owner, match, operation count, arity and location", flush=True)

    model = publish(WRITE_AT)
    selected = model.rsplit("\nTheorem ", 1)[1]
    match = re.match(r"ebi_memory_write_at : EbiStorage.write_at_contract "
                     r"\(EbiStorage.Sites (\d+) (\d+) 0 (\d+) 0 (\d+)\)\.", selected)
    assert match and match[1] == match[4] and "apply EbiStorage.certify_write_at" in selected
    bad_derivation(model, f" 0 {match[4]}).", " 0 0).")

    # Shrinking the input domain keeps the theorem provable while hiding
    # the upper half of u64. The independent statement must reject it.
    bound = "offset < 2 ^ 64"
    assert model.count(bound) == 1
    audit = CASES.parents[1] / "src/rocq/StorageAudit.v"
    text = model.replace(bound, "offset < 2 ^ 63") + "\n" + audit.read_text()
    line = text[:text.index("Definition same_write_at")].count("\n") + 1
    (work / "BadOffset.v").write_text(text)
    err = execute(ROCQ, "compile", "-q", "-color", "no", "BadOffset.v", reject="Error:")
    assert f'BadOffset.v", line {line},' in err and "write_at_contract" in err, err
    print("PASS independent audit rejected an incomplete unsigned domain", flush=True)

    rt = os.environ.get("EBI_TEST_LINK_RUNTIME")
    if rt and not options.proof_only:
        saved = inventory()
        src = work / "write_at.ebi"
        src.write_text(src.read_text() + "-check({set/3, [in_place, no_copy]}).\n")
        # A source proof alone cannot certify either property. The separate
        # production test checks the same operation with the reviewed runtime.
        err = execute(EBI, "build", src, "-o", "unlinked", "--verify-memory", "proof.memory",
                      reject="E_TARGET_CAPABILITY")
        assert "requires --link-runtime" in err and inventory() == saved
        print("PASS source-only proof cannot authorize linked guarantees", flush=True)


def borrowed_mutations(model, rule, position, replacement, image):
    # Keep all the source and use IDs but substitute a different binding at
    # one operand. That must invalidate the generated proof directly.
    selected = model.rsplit("\nTheorem ", 1)[1]
    operands = re.findall(r"\(EbiStorage.Operand (\d+) (\d+) (\d+) (\d+)\)", selected)
    assert len(operands) == 3 and f"apply EbiStorage.certify_{rule}" in selected
    param, binder, value, actual = operands[position]
    bad_derivation(model, f"Operand {param} {binder} {value} {actual})",
                   f"Operand {param} {binder} {value} {operands[replacement][1]})")

    # Omitting the generation from the permission leaves a provable WP
    # for a weaker predicate. Require rejection by the separate audit.
    assert model.count(image) == 1
    audit = CASES.parents[1] / "src/rocq/StorageAudit.v"
    text = model.replace(image, image.replace("generation h", "0")) + "\n" + audit.read_text()
    line = text[:text.index(f"Definition same_{rule}")].count("\n") + 1
    (work / "BadGeneration.v").write_text(text)
    err = execute(ROCQ, "compile", "-q", "-color", "no", "BadGeneration.v", reject="Error:")
    assert f'BadGeneration.v", line {line},' in err and f"{rule}_contract" in err, err
    print("PASS independent audit rejected a permission detached from its generation", flush=True)


def read_at_cases():
    read = "ebi_mem:read(B, Offset, Size)"
    for mutation in (
        ("fetch(buffer(),", "fetch(unique(buffer()),"),
        ("fetch(buffer(),", "fetch(borrow_mut(buffer()),"),
        ("fetch(buffer(), u64()", "fetch(buffer(), non_neg_integer()"),
        (read, "ebi_mem:read(B, Size, Offset)"),
        (read, "ebi_mem:read(B, Offset, Offset)"),
        (read, "ebi_mem:read(B, 0, Size)"),
        (read, read + ", " + read),
        (read, "X = " + read + ", X"),
        (read, "{ok, <<>>}"),
    ):
        publish(READ_AT, "E_MEMORY_UNSUPPORTED", mutation)
    publish((*READ_AT[:-1], "6:18"), "E_MEMORY_MANIFEST")
    publish((*READ_AT[:2], "fetch/2", READ_AT[3]), "E_MEMORY_MANIFEST")
    publish(("write-at-v1", *READ_AT[1:]), "E_MEMORY_UNSUPPORTED")
    publish(("read-at-v1", *WRITE_AT[1:]), "E_MEMORY_UNSUPPORTED")
    print("PASS read permission, operation, result, operand order, arity and site", flush=True)

    model = publish(READ_AT)
    saved = inventory()
    publish(READ_AT, "E_MEMORY_UNSUPPORTED", (read, "ebi_mem:read(B, Size, Offset)"))
    assert inventory() == saved
    image = "process h :: slot h :: generation h :: owner h :: storage b :: capacity b :: fields b."
    borrowed_mutations(model, "read_at", 1, 2, image)


def write_mut_cases():
    write = "ebi_mem:write(B, Offset, Data)"
    for mutation in (
        ("borrow_mut(buffer())", "local(borrow_mut(buffer()))"),
        ("borrow_mut(buffer()), u64()", "borrow_mut(buffer()), non_neg_integer()"),
        (write, "ebi_mem:write(B, 0, Data)"),
        (write, "ebi_mem:write(B, byte_size(Data), Data)"),
        (write, "ebi_mem:write(B, Offset, <<0>>)"),
        (write, write + ", " + write),
        (write, "Status = " + write + ", Status"),
        (write, "ok = " + write + ", ok"),
        (write, "_ = ebi_mem:read(B, Offset, 1), " + write),
        (write, "{error,bounds}"),
    ):
        publish(WRITE_MUT, "E_MEMORY_UNSUPPORTED", mutation)
    for mode in ("buffer()", "borrow(buffer())"):
        publish(WRITE_MUT, "E_PERMISSION", ("borrow_mut(buffer())", mode))
    publish(WRITE_MUT, "E_USE_AFTER_MOVE", ("borrow_mut(buffer())", "unique(buffer())"))
    publish(WRITE_MUT, "E_UPDATE_SIGNATURE",
            ("ebi_mem:freeze(B).", "ebi_mem:freeze(B).\n-check({put/3, [in_place, no_copy]})."))
    publish((*WRITE_MUT[:-1], "6:19"), "E_MEMORY_MANIFEST")
    publish((*WRITE_MUT[:2], "put/2", WRITE_MUT[3]), "E_MEMORY_MANIFEST")
    for other in (READ_AT, WRITE_AT):
        publish((other[0], *WRITE_MUT[1:]), "E_MEMORY_UNSUPPORTED")
        publish((WRITE_MUT[0], *other[1:]), "E_MEMORY_UNSUPPORTED")
    print("PASS exclusive borrow, owner, operand sources, direct return, arity and site", flush=True)

    model = publish(WRITE_MUT)
    saved = inventory()
    publish(WRITE_MUT, "E_MEMORY_UNSUPPORTED", (write, "ebi_mem:write(B, Offset, <<0>>)"))
    assert inventory() == saved
    image = "[process h; slot h; generation h; owner h; storage b; capacity b]"
    borrowed_mutations(model, "write_mut", 2, 0, image)


def cell_after_cases():
    load = "ebi_heap:load(C)"
    release = "ebi_heap:free(C)"
    for mutation in (
        ("guarded(u32(), u32())", "guarded(u32(), u64())"),
        ("alloc(X)", "alloc(N)"),
        ("div N", "div X"),
        ("div N", "rem N"),
        (load, "X"),
        (load, load + ", " + load),
        ("try ", "erlang:yield(), try "),
        (" after ", " catch error:badarith -> 0 after "),
        (release, "ok"),
        (release, "ebi_heap:take(C)"),
        (release, load + ", " + release),
        (release, release + ", 1 div N"),
    ):
        publish(CELL_AFTER, "E_MEMORY_UNSUPPORTED", mutation)
    publish(CELL_AFTER, "E_USE_AFTER_MOVE", (release, release + ", " + release))
    publish((*CELL_AFTER[:-1], "7:12"), "E_MEMORY_MANIFEST")
    publish((*CELL_AFTER[:2], "guarded/1", CELL_AFTER[3]), "E_MEMORY_MANIFEST")
    publish(("cell-swap-v1", *CELL_AFTER[1:]), "E_MEMORY_UNSUPPORTED")
    publish((CELL_AFTER[0], *SWAP[1:]), "E_MEMORY_UNSUPPORTED")
    print("PASS protected scope, operands, explicit cleanup, handlers, arity and site", flush=True)

    model = publish(CELL_AFTER)
    saved = inventory()
    publish(CELL_AFTER, "E_MEMORY_UNSUPPORTED", (release, "ok"))
    assert inventory() == saved
    selected = model.rsplit("\nTheorem ", 1)[1]
    operands = re.findall(r"\(EbiStorage.Operand (\d+) (\d+) (\d+) (\d+)\)", selected)
    assert len(operands) == 4 and "apply EbiStorage.certify_cell_after" in selected
    cell, binding, occurrence, source = operands[3]
    bad_derivation(model, f"Operand {cell} {binding} {occurrence} {source})",
                   f"Operand {cell} {binding} {occurrence} {operands[0][1]})")
    bad_derivation(model, "4 4).", "4 3).")

    # Substituting the owner for the free call changes the recorded history
    # without invalidating the proof inside the modified model.
    old = "Definition pending_release (r : after_sites) := consume (after_source r)."
    assert model.count(old) == 1
    audit = CASES.parents[1] / "src/rocq/StorageAudit.v"
    text = model.replace(old, old.replace("consume", "holder")) + "\n" + audit.read_text()
    line = text[:text.index("Definition same_cell_after")].count("\n") + 1
    (work / "BadRelease.v").write_text(text)
    err = execute(ROCQ, "compile", "-q", "-color", "no", "BadRelease.v", reject="Error:")
    assert f'BadRelease.v", line {line},' in err and "cell_after_contract" in err, err
    print("PASS independent audit rejected a substituted release site", flush=True)
    publish(NATIVE_AFTER)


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
    elif options.write_at:
        write_at_cases()
    elif options.read_at:
        read_at_cases()
    elif options.write_mut:
        write_mut_cases()
    elif options.cell_after:
        cell_after_cases()
    else:
        initial_cases()
