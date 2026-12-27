"""RI7. Exercise the checked package boundary with both proof tools offline."""

import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_host import check

EBI = Path(sys.argv[1]).resolve()
CASES = Path(__file__).resolve().parent / "rocq"
V3 = b"EBI-INTERFACE 3\n"
V4 = b"EBI-INTERFACE 4\n"
V5 = b"EBI-INTERFACE 5\n"
HEADER = b"PROOF-SEMANTICS 1\nMEMORY-CONTRACT 1\n"
SEPARATOR = b"DEFINITIONS\n"
WRITE = (CASES / "write_at.memory").read_bytes().strip()
READ = (CASES / "read_at.memory").read_bytes().strip()
MUTATE = (CASES / "write_mut.memory").read_bytes().strip()
SLICE = (CASES / "slice_put.memory").read_bytes().strip()
AFTER = (CASES / "cell_after.memory").read_bytes().strip()
SCOPE = b" word-bits=64 single-owner source-semantics quota=logical"
WRITER = (b"operation=6 theorem=ebi_memory_write_at" + SCOPE +
          b" offset=input-2:u64 binary-input=3 success=return failure=drop input=1"
          b" separation=if-disjoint-at-entry trace=logical success-commits=1"
          b" failure-cleanups=1 old-snapshot-bytes=0 committed-bytes=length(data)"
          b" failed-bytes=0 runtime=unbound")
READER = (b"operation=4 theorem=ebi_memory_read_at" + SCOPE +
          b" input=1:borrow offset=input-2:u64 length=input-3:u64 loan=1"
          b" permissions=split-and-rejoin owner=preserved release=none"
          b" snapshot=independent failures=bounds,uninitialized,snapshot runtime=unbound")
MUTATOR = (b"operation=4 theorem=ebi_memory_write_mut" + SCOPE +
           b" input=1:borrow_mut offset=input-2:u64 binary-input=3 loan=1"
           b" permissions=exclusive-write owner=preserved release=none"
           b" trace=logical success-commits=1 failure-commits=0 failures=bounds,store runtime=unbound")
PUT = (b"operation=7 theorem=ebi_memory_slice_put" + SCOPE +
       b" input=1:borrow_mut offset=input-2:u64 length=input-3:u64 index=input-4:u64 byte-input=5 loan=1"
       b" permissions=exclusive-write owner=preserved release=none"
       b" trace=logical success-commits=1 failure-commits=0 failures=bounds,uninitialized,store"
       b" runtime=unbound")
PROTECTED = (b"operation=7 theorem=ebi_memory_cell_after" + SCOPE +
             b" type=u32 bytes=4 initial=input-1 divisor=input-2 protection=try-after"
             b" release=explicit-free failures=allocation,load,badarith runtime=unbound")


def field(data):
    return str(len(data)).encode() + b"\n" + data + b"\n"


def wrap(base, selection=WRITE, binding=WRITER, version=b"3"):
    # Assemble the expected bytes independently of the encoder. A completely
    # valid request still has to reach the real prover, which is absent here.
    preamble, marker, definitions = base.partition(SEPARATOR)
    check(marker and preamble.startswith(V3), preamble)
    return (V4 + preamble[len(V3):] + HEADER + field(version) + field(selection)
            + field(binding) + marker + definitions)


def wrap_batch(base, pairs, count=None):
    preamble, marker, definitions = base.partition(SEPARATOR)
    check(marker and preamble.startswith(V3), preamble)
    if count is None:
        count = str(len(pairs)).encode()
    rows = b"".join(field(selection) + field(binding) for selection, binding in pairs)
    return V5 + preamble[len(V3):] + HEADER + field(b"3") + field(count) + rows + marker + definitions


def run(root, *args, error=None):
    offline = {"EBI_ROCQ": str(root / "no-rocq"), "EBI_ROCQCHK": str(root / "no-rocqchk")}
    result = subprocess.run([EBI, *args], cwd=root, env={**os.environ, **offline},
                            capture_output=True, text=True, timeout=60)
    check(result.returncode == int(error is not None) and
          (not error or error in result.stderr) and
          not any(e in result.stderr for e in ("Sanitizer", "runtime error:", "internal error"))
          and "verified with " not in result.stdout,
          (args, error, result.returncode, result.stdout[-400:], result.stderr[-600:]))


def batch_cases(root, inputs, read, write):
    run(root, "check", *inputs, "--emit-interface", "-o", "v3batch")
    base = (root / "v3batch/write_at.ebii").read_bytes()
    rows = [(READ, READER), (WRITE, WRITER)]
    valid = wrap_batch(base, rows)
    package = root / "batch.ebii"
    package.write_bytes(valid)
    model = root / "request.v"
    observed = []
    for args in (
        ("--require-interface", package),
        ("--require-interface", read, "--require-interface", write),
        ("--require-interface", write, "--require-interface", read),
        ("--verify-memory", CASES / "write_at.memory", "--verify-memory", CASES / "read_at.memory"),
        ("--require-interface", package, "--require-interface", write,
         "--verify-memory", CASES / "read_at.memory", "--verify-memory", CASES / "read_at.memory"),
    ):
        # The model is available for diagnostics even when the checker is
        # missing. It must be identical for every spelling of the batch.
        model.unlink(missing_ok=True)
        run(root, "verify", *inputs, *args, "--emit-rocq", model, error="E_ROCQ_TOOL")
        observed.append(model.read_bytes())
    check(len(set(observed)) == 1 and observed[0].count(b"Module EbiStorage.") == 1
          and observed[0].count(b"Theorem ebi_memory_") == 2
          and b"Theorem ebi_memory_read_at_1 :" in observed[0]
          and b"Theorem ebi_memory_write_at_2 :" in observed[0], observed[0][-1300:])

    malformed = [
        wrap_batch(base, rows[::-1]), wrap_batch(base, [rows[0], rows[0]]),
        wrap_batch(base, rows[:1]), wrap_batch(base, []),
        valid.replace(V5, V4, 1), valid.replace(V5, b"EBI-INTERFACE 6\n", 1),
        valid.replace(field(WRITER), b""), valid.replace(SEPARATOR, field(b"x") + SEPARATOR),
    ]
    for count in (b"", b"-2", b"02", b"2 ", b"+2", b"3", b"42", b"99999999999999999999999"):
        malformed.append(wrap_batch(base, rows, count))
    for changed in malformed:
        package.write_bytes(changed)
        run(root, "verify", *inputs, "--require-interface", package, error="E_INTERFACE:")
    for index in (0, 1):
        altered = rows.copy()
        selection, binding = rows[index]
        altered[index] = selection, binding.replace(b"bits=64", b"bits=32")
        package.write_bytes(wrap_batch(base, altered))
        run(root, "check", *inputs, "--require-interface", package,
            error="E_INTERFACE_MEMORY: memory binding differs")
        run(root, "check", *inputs, "--require-interface", read if not index else write,
            "--require-interface", package, error="E_INTERFACE_MEMORY: memory binding differs")
    saved = root / "retained"
    saved.mkdir()
    retained = saved / write.name
    retained.write_bytes(valid)
    run(root, "check", *inputs, "--emit-interface", "-o", saved, error="E_INTERFACE_MEMORY")
    check(list(saved.iterdir()) == [retained] and retained.read_bytes() == valid, "lost v5 package")
    # A broken header cannot opt an existing package out of the replay
    # guard. Also cover a dependency left in the directory while the other
    # module is rebuilt. There is no prover available to authorize an update.
    damaged = [valid.replace(V5, f"EBI-INTERFACE {i}\n".encode(), 1) for i in (1, 2, 3, 6)]
    damaged += [
        valid.replace(field(WRITE), field(WRITE.replace(b"write_at:", b"missing:"))),
        valid.replace(field(WRITE), field(WRITE.replace(b"6:10", b"06:10"))),
        valid.replace(field(WRITE), field(WRITE + b"\r\n")),
        valid.replace(field(WRITE), field(WRITE.replace(b"/3", b"/2"))),
        valid.replace(field(WRITER), field(b"")),
        wrap_batch(base, [rows[0], (READ.replace(b"6:5", b"7:5"), READER)]),
    ]
    for broken in damaged:
        retained.write_bytes(broken)
        run(root, "check", *inputs, "--emit-interface", "-o", saved, error="E_INTERFACE:")
        check(list(saved.iterdir()) == [retained] and retained.read_bytes() == broken,
              "replaced damaged protection")
        if broken.startswith(V5):
            run(root, "check", inputs[1], "--emit-interface", "-o", saved, error="E_INTERFACE:")
            check(list(saved.iterdir()) == [retained] and retained.read_bytes() == broken,
                  "published next to a conflicting dependency")
    # A structurally sound legacy package can still be refreshed from source.
    for version in (1, 2, 3):
        retained.write_bytes(base.replace(V3, f"EBI-INTERFACE {version}\n".encode(), 1))
        run(root, "check", *inputs, "--emit-interface", "-o", saved)
        check(retained.read_bytes() == base, "failed to upgrade a legacy interface")
    names = ("write_at.memory", "read_at.memory")
    for name in names:
        (root / name).write_bytes((CASES / name).read_bytes())
    for name in names:
        run(root, "verify", *inputs, "--verify-memory", "write_at.memory",
            "--verify-memory", "read_at.memory", "--emit-rocq", name, error="E_OUTPUT_COLLISION")
        check((root / name).read_bytes() == (CASES / name).read_bytes(), "overwrote a manifest")
    print("PASS v5 framing, independent bindings, canonical union and retained requests")


def main(root):
    for module in ("write_at", "read_at", "write_mut", "cell_after", "slice_put"):
        source = module + ".ebi"
        (root / source).write_bytes((CASES / source).read_bytes())
        run(root, "check", source, "--emit-interface", "-o", "v3")
    # A borrowed writer cannot be reinterpreted as a reader or an owner.
    # The original contract must still require an actual kernel check.
    mutator = (root / "v3/write_mut.ebii").read_bytes()
    package = root / "write_mut.ebii"
    package.write_bytes(wrap(mutator, MUTATE, MUTATOR))
    run(root, "check", "write_mut.ebi", "--require-interface", package, error="E_ROCQ_TOOL")
    for old, new in ((b"borrow_mut", b"unique"), (b"exclusive-write", b"split-and-rejoin"),
                     (b"loan=1", b"loan=2"), (b"release=none", b"release=once"),
                     (b"failure-commits=0", b"failure-commits=1")):
        package.write_bytes(wrap(mutator, MUTATE, MUTATOR.replace(old, new)))
        run(root, "check", "write_mut.ebi", "--require-interface", package, error="E_INTERFACE_MEMORY")
    # The request refers to the checked view, not to its nested store. A
    # replacement cannot swap the three same-typed inputs or hide a gap.
    view = (root / "v3/slice_put.ebii").read_bytes()
    package = root / "slice_put.ebii"
    package.write_bytes(wrap(view, SLICE, PUT))
    run(root, "verify", "slice_put.ebi", "--require-interface", package, error="E_ROCQ_TOOL")
    for old, new in ((b"operation=7", b"operation=14"), (b"offset=input-2", b"offset=input-4"),
                     (b"length=input-3", b"length=input-2"), (b"index=input-4", b"index=input-3"),
                     (b"byte-input=5", b"byte-input=4"), (b"uninitialized,", b""),
                     (b"loan=1", b"loan=0"), (b"owner=preserved", b"owner=consumed")):
        check(PUT.count(old) == 1, old)
        package.write_bytes(wrap(view, SLICE, PUT.replace(old, new)))
        run(root, "verify", "slice_put.ebi", "--require-interface", package,
            error="E_INTERFACE_MEMORY: memory binding differs")
    guarded = (root / "v3/cell_after.ebii").read_bytes()
    package = root / "cell_after.ebii"
    package.write_bytes(wrap(guarded, AFTER, PROTECTED))
    run(root, "verify", "cell_after.ebi", "--require-interface", package, error="E_ROCQ_TOOL")
    for old, new in ((b"try-after", b"try-catch"), (b"explicit-free", b"scope-exit"),
                     (b"divisor=input-2", b"divisor=input-1")):
        package.write_bytes(wrap(guarded, AFTER, PROTECTED.replace(old, new)))
        run(root, "verify", "cell_after.ebi", "--require-interface", package,
            error="E_INTERFACE_MEMORY")
    writer = (root / "v3/write_at.ebii").read_bytes()
    reader = (root / "v3/read_at.ebii").read_bytes()
    w4 = wrap(writer)
    r4 = wrap(reader, READ, READER)
    write = root / "write_at.ebii"
    read = root / "read_at.ebii"
    write.write_bytes(w4)
    read.write_bytes(r4)
    imports = ("--require-interface", write)
    inputs = ("write_at.ebi", "read_at.ebi")
    run(root, "check", *inputs, *imports, error="E_ROCQ_TOOL")
    run(root, "verify", *inputs, "--require-interface", read, error="E_ROCQ_TOOL")
    run(root, "build", *inputs, *imports, "--verify-memory", CASES / "write_at.memory",
        error="E_ROCQ_TOOL")
    run(root, "build", *inputs, *imports, "--verify-memory", CASES / "read_at.memory",
        error="E_ROCQ_TOOL")
    for first, second in ((read, write), (write, read)):
        run(root, "build", *inputs, "--require-interface", first, "--require-interface",
            second, error="E_ROCQ_TOOL")
    check(not (root / "out").exists(), "failed proof published a batch")
    batch_cases(root, inputs, read, write)

    # Both functions are in the combined program. Only the producer's own
    # export may be selected, even if the other function also has a valid plan.
    write.write_bytes(wrap(writer, READ, READER))
    run(root, "check", *inputs, *imports, error="E_INTERFACE_MEMORY: expected an exported")
    missing = root / "private.ebi"
    missing.write_bytes((root / inputs[0]).read_bytes()
                        .replace(b"-module(write_at).", b"-module(private).")
                        .replace(b"-export_ebi([set/3]).", b""))
    manifest = root / "private.memory"
    manifest.write_bytes(WRITE.replace(b"write_at:", b"private:"))
    run(root, "check", missing, "--verify-memory", manifest, error="E_ROCQ_TOOL")
    run(root, "check", missing, "--verify-memory", manifest, "--emit-interface",
        error="E_INTERFACE_MEMORY: selected function must be exported")

    bad = [
        (w4.replace(V4, V3, 1), "E_INTERFACE:"),
        (w4.replace(V4, b"EBI-INTERFACE 5\n", 1), "E_INTERFACE:"),
        (w4.replace(b"SEMANTICS 1", b"SEMANTICS 0", 1), "E_INTERFACE:"),
        (w4.replace(b"CONTRACT 1", b"CONTRACT 2", 1), "E_INTERFACE:"),
        (wrap(writer, version=b"4"), "E_INTERFACE: unsupported base"),
        (wrap(writer, version=b"2"), "E_INTERFACE: resource summary version"),
        (w4.replace(field(WRITE), b"9999999999999999999999\n"), "E_INTERFACE:"),
        (w4.replace(field(WRITER), b""), "E_INTERFACE:"),
        (w4.replace(SEPARATOR, HEADER + SEPARATOR), "E_INTERFACE:"),
        (wrap(writer, WRITE + b"\nAxiom injected: False."), "E_MEMORY_MANIFEST"),
        (wrap(writer, WRITE.replace(b"6:10", b"6:11")), "E_MEMORY_MANIFEST"),
        (wrap(writer, WRITE + b"\n"), "E_INTERFACE_MEMORY"),
        (wrap(writer, binding=WRITER.replace(b"operation=6", b"operation=7")), "E_INTERFACE_MEMORY"),
        (wrap(writer, binding=WRITER.replace(b"bits=64", b"bits=32")), "E_INTERFACE_MEMORY"),
        (wrap(writer, binding=WRITER.replace(b"theorem=ebi", b"theorem=fake")), "E_INTERFACE_MEMORY"),
        (wrap(writer, binding=WRITER.replace(b"runtime=unbound", b"runtime=verified")),
         "E_INTERFACE_MEMORY"),
        (wrap(writer, binding=b""), "E_INTERFACE_MEMORY"),
    ]
    for altered, error in bad:
        write.write_bytes(altered)
        run(root, "verify", *inputs, *imports, error=error)

    # A package left over in the publication directory also guards an
    # ordinary rebuild, even when it is not an input of that command.
    saved = root / "saved"
    saved.mkdir()
    package = saved / write.name
    package.write_bytes(w4)
    run(root, "check", *inputs, "--emit-interface", "-o", saved, error="E_INTERFACE_MEMORY")
    # Without the runtime, target validation rejects the allocation before
    # the publisher can inspect the retained interface under its lock.
    publication = ("E_TARGET_CAPABILITY" if os.getenv("EBI_TEST_RUNTIME") == "0"
                   else "E_INTERFACE_MEMORY")
    run(root, "build", inputs[0], "-o", saved, error=publication)
    check(list(saved.iterdir()) == [package] and package.read_bytes() == w4,
          "silent downgrade or partial publication")
    print("PASS v4 replay, conflicts, request integrity, membership and retained package rollback")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-replay-") as temp:
        main(Path(temp))
