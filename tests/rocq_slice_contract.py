"""C03, PH10 and RI6–7. Match checked slice writes to bytes, bindings and proofs."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import runtime_function
from llvm_host import check
from memory_replay import HEADER, PUT, READ, READER, SEPARATOR, SLICE, field, wrap
from rocq_memory_interfaces import FIXTURES, inventory, run


PROOF_ONLY = sys.argv[2:] == ["--proof-only"]
BODY = (FIXTURES / "slice_put.ebi").read_text()
CLIENT = (FIXTURES / "aa_editor.ebi").read_text()
SELECT = ("--verify-memory", "slice_put.memory")
MODEL = ("--emit-interface", "-o", "out", "--emit-rocq", "out/Model.v")


def sources(root):
    # Replacements with the same type can still change the selected operation.
    offline = dict(EBI_ROCQ="/missing", EBI_ROCQCHK="/missing", dump=False)
    (root / "slice_put.memory").write_bytes(SLICE + b"\n")
    for old, new in (
        ("B, O, N)", "B, N, O)"),
        ("B, O, N)", "B, I, N)"),
        ("B, O, N)", "B, O, 2)"),
        ("S, I, V)", "S, O, V)"),
        ("S, I, V)", "S, N, V)"),
        ("S, I, V)", "S, 0, V)"),
        ("S, I, V)", "S, I, 9)"),
        (" -> {error,bounds}", " -> ok"),
        ("{ok,S} ->", "{ok,S} -> _ = ebi_slice:put(S, I, V),"),
        ("case ebi_slice:", "_ = ebi_mem:read(B, 0, 0), case ebi_slice:"),
    ):
        check(BODY.count(old) == 1, old)
        (root / "slice_put.ebi").write_text(BODY.replace(old, new))
        # A literal length selects the fixed-length slice type.
        error = "E_MEMORY_PROOF" if new == "B, O, 2)" else "E_MEMORY_UNSUPPORTED"
        run(root, "check", "slice_put.ebi", *SELECT, *MODEL, error=error, **offline)
    (root / "slice_put.ebi").write_text(BODY)
    for old, new in ((b"6:10", b"7:19"), (b"put/5", b"put/4")):
        (root / "slice_put.memory").write_bytes(SLICE.replace(old, new) + b"\n")
        run(root, "check", "slice_put.ebi", *SELECT, *MODEL, error="E_MEMORY_MANIFEST", **offline)
    (root / "slice_put.memory").write_bytes(SLICE + b"\n")
    check(not inventory(root / "out"), "a rejected selection was published")
    print("PASS scope, argument order, access order, error result, site and arity", flush=True)


def statement(core, model, suffix=""):
    # Prepending an importing module changes the IDs of the erased nodes.
    ir = runtime_function(core, "slice_put:put/5")
    rows = {}
    variables = {}
    for line in ir.splitlines():
        match = re.search(r" value=(\d+) binding=(\d+) tail=(\d+) .* (\S*slice_put\.ebi:(\d+:\d+))$", line)
        if not match:
            continue
        value, binding, tail, path, coord = match.groups()
        rows[coord] = (value, path)
        if binding != "0":
            variables[coord] = value, binding
        if coord in ("6:10", "7:19"):
            check(("checked_sub_mut" if tail == "0" else "ebi_slice:put") in line, line)
    first = rows["5:5"][0]
    choice = rows["6:5"][0]
    selected, site = rows["6:10"]
    store, destination = rows["7:19"]
    failure = rows["8:27"][0]
    acquire = re.search(rf"Acquire resource=(\d+) value={first} argument 1 ", core)
    check(acquire, core[:500])
    owner = acquire[1]
    borrowed = re.search(rf"BorrowMut resource={owner} value={rows['6:36'][0]} loan=(\d+) "
                         r"ebi_slice:checked_sub_mut ", core)
    check(borrowed, ir)
    operands = []
    for arg, occurrence in (("5:5", "6:36"), ("5:8", "6:39"), ("5:11", "6:42"),
                            ("5:14", "7:36"), ("5:17", "7:39"), ("7:13", "7:33")):
        formal, binder = variables[arg]
        value, actual = variables[occurrence]
        check(binder == actual, variables)
        operands.append(f"(EbiStorage.Operand {formal} {binder} {value} {actual})")
    sites = f"(EbiStorage.Sites {owner} {first} {selected} {store} 0 0)"
    claim = (f"EbiStorage.slice_put_contract (EbiStorage.SliceSites {sites} {borrowed[1]} "
             f"{choice} {failure} {' '.join(operands)})")
    theorem = "ebi_memory_slice_put" + suffix
    report = (f"rocq verified memory slice-put-v1 slice_put:put/5 by {theorem} write={site} "
              f"value={selected} resource={owner} success={store} failure={failure} drop=0")
    check(report in core and "memory obligation slice_put:put/5 " + claim in core, report)
    line = re.search(rf"rocq kernel {theorem} line=(\d+) source={re.escape(site)} axioms=\[\]", core)
    check(line and model.splitlines()[int(line[1])-1] == f"Theorem {theorem} : {claim}.", claim)
    check("failures=bounds,uninitialized,store runtime=unbound" in core, report)
    return [(site, int(selected)), (destination, int(store))]


def native(abi, positions):
    obj = json.loads(abi)
    ops = [op for op in obj["operations"] if op["function"] == "ebi_9_slice_put_put_5"]
    check([(op["source"], op["value_id"]) for op in ops] == positions and
          [op["operation"] for op in ops] == ["ebi_slice:checked_sub_mut", "ebi_slice:put"], ops)
    check([op["tail"] for op in ops] == [False, True] and
          {"ebi_rt_v1_check_range", "ebi_rt_v1_write"} <= set(obj["runtime_imports"]), ops)
    events = [e for e in obj["ownership"] if e["function"] == "slice_put:put/5"]
    check([e["action"] for e in events] == ["acquire", "write"] and
          len({e["resource_id"] for e in events}) == 1 and not obj["updates"], events)


def negative_kernel(root, model):
    audit = (FIXTURES.parents[1] / "src/rocq/StorageAudit.v").read_text()
    for name, text, old, new, marker in (
        ("Offset", model, "mutate_bytes p s b (off + index) [byte]",
         "mutate_bytes p s b index [byte]", "Lemma certify_slice r"),
        ("Binder", model, "EbiStorage.Operand 4 4 16 4", "EbiStorage.Operand 4 4 16 2",
         "Theorem ebi_memory_slice_put"),
        # Drop the outside-byte equality from the public proposition. The
        # weaker proposition is still provable. Its independent audit fails.
        ("Mask", model + "\n" + audit,
         "(∀ j, j ≠ pos → nth_error new j = nth_error old j) ∧\n          match injection e",
         "True ∧\n          match injection e", "Definition same_slice_put"),
    ):
        check(text.count(old) == 1, old)
        path = root / f"Bad{name}.v"
        text = text.replace(old, new)
        path.write_text(text)
        result = subprocess.run([os.environ["EBI_ROCQ"], "compile", "-q", "-color", "no", path.name],
                                cwd=root, text=True, capture_output=True, timeout=300)
        line = re.search(rf'File "(?:\./)?{re.escape(path.name)}", line (\d+)', result.stderr)
        check(result.returncode == 1 and line and "Error:" in result.stderr and
              int(line[1]) >= text[:text.index(marker)].count("\n") + 1, result.stderr[-900:])
        print("PASS kernel refused", name, flush=True)


def execute(root):
    sources(root)
    action = "check" if PROOF_ONLY else "build"
    run(root, "check", "slice_put.ebi", "--emit-interface", "-o", "base")
    result = run(root, action, "slice_put.ebi", *SELECT, *MODEL)
    release = inventory(root / "out")
    model = release["Model.v"].decode()
    positions = statement(result.stdout, model)
    check(release["slice_put.ebii"] == wrap((root / "base/slice_put.ebii").read_bytes(), SLICE, PUT),
          "wrong v4 selection")
    if not PROOF_ONLY:
        native(release["slice_put.abi.json"], positions)
    print("PASS v4 source, view, store, bindings, loan and evidence", flush=True)
    (root / "slice_put.ebi").unlink()
    (root / "slice_put.memory").unlink()
    (root / "aa_editor.ebi").write_text(CLIENT)
    (root / "read_at.ebi").write_bytes((FIXTURES / "read_at.ebi").read_bytes())
    output = ("--emit-interface", "-o", "combined", "--emit-rocq", "combined/Model.v")
    inputs = ("aa_editor.ebi", "read_at.ebi", "-I", "out", "--verify-memory", FIXTURES / "read_at.memory")
    result = run(root, action, *inputs, *output)
    batch = inventory(root / "combined")
    replayed = statement(result.stdout, batch["Model.v"].decode(), "_2")
    check(replayed[0][1] != positions[0][1] and "rocq kernel ebi_memory_read_at_1 " in result.stdout,
          replayed)
    if not PROOF_ONLY:
        native(batch["slice_put.abi.json"], replayed)
    expected = HEADER + field(b"3") + field(b"2") + field(READ) + field(READER) + field(SLICE) + field(PUT)
    packet = batch["aa_editor.ebii"]
    check(packet.startswith(b"EBI-INTERFACE 5\n") and packet.split(SEPARATOR)[0].endswith(expected),
          "wrong v5 replay")
    run(root, action, *inputs, *output, error="E_ROCQ_TOOL", EBI_ROCQ="/missing")
    check(batch == inventory(root / "combined") and release == inventory(root / "out"),
          "proof failure changed a published generation")
    print("PASS mandatory v4 replay with fresh IDs, combined v5 requests and rollback", flush=True)
    negative_kernel(root, model)


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-slice-contract-") as directory:
        execute(Path(directory))
