"""RI7. Keep pure goals and distinct Iris claims together across package replay."""

from pathlib import Path
import re
from tempfile import TemporaryDirectory

from frontend_cases import runtime_function
from llvm_host import check
from memory_replay import HEADER, SEPARATOR, WRITE, WRITER, field
from repair.check import evidence
from rocq_memory_interfaces import (CALLER, CLIENT, FIXTURES, LIBRARY, MANIFEST, SOURCE,
                                    USER, inventory, run)


# The two allocations have different terms for the same required capacity.
# Both the allocation proof and the result index must preserve that order.
SECOND = SOURCE.replace(b"local_size", b"z_size").replace(b"N + 1", b"1 + N") + b"""
-total([shift/1]).
-spec shift(ebi:nat(N)) -> ebi:nat(ebi:add(N,3)).
shift(N) -> N + 3.

-proof([right/1]).
-spec right(ebi:nat(N)) -> ebi:eq(ebi:add(N,0),N).
right(_) -> ebi:refl().
"""
SOURCES = {"local_size.ebi": SOURCE, "z_size.ebi": SECOND,
           "write_at.ebi": (FIXTURES / "write_at.ebi").read_bytes()}
RESERVE = (b"operation=8 theorem=ebi_memory_reserve word-bits=64 single-local-allocation "
           b"quota=logical failures=enomem,system_limit release=scope-exit")
REQUESTS = ((MANIFEST.strip(), RESERVE),
            (MANIFEST.strip().replace(b"local_size", b"z_size"), RESERVE),
            (WRITE, WRITER))
MANIFESTS = ("local_size.memory", "z_size.memory", "write_at.memory")


def select(files):
    return tuple(arg for name in files for arg in ("--verify-memory", name))


def publish(target):
    return "--emit-interface", "-o", target, "--emit-rocq", target + "/Model.v"


def package(data, entry):
    header, marker, definitions = data.partition(SEPARATOR)
    check(marker and header.startswith(b"EBI-INTERFACE 5\n" + field(entry.encode())), header[:100])
    # Bindings use function-local operation positions and original template
    # names. The one-based batch suffixes belong only in this run's proof.
    expected = HEADER + field(b"3") + field(b"3")
    for line, binding in REQUESTS:
        expected += field(line) + field(binding)
    check(header.endswith(expected) and b"Theorem " not in data, header[-1400:])
    for source in SOURCES.values():
        check(definitions.count(source) == 1, source[:40])
    check(definitions.count(CALLER.encode()) == int(entry == "aa_client"), entry)


def pure(core, model, prefix):
    # The shared evidence checker handles definitions. Theorems get their
    # own statement and source checks below, with original line numbers.
    names = evidence(re.sub(r"^  rocq kernel ebi_memory_.*\n", "", core, flags=re.M), model)
    check(names == {"1": "ef_z_5fsize__right__1", "2": "ebi_goal_2",
                    "3": "ebi_goal_3", "4": "ef_z_5fsize__shift__1"}, names)
    for number, site, formula in (
        (1, "z_size.ebi:16:28", "ebi:add(N, 0) = N"),
        (2, "local_size.ebi:7:24", "ebi:add(N, 1) = ebi:add(N, 1)"),
        (3, "z_size.ebi:7:24", "ebi:add(N, 1) = ebi:add(1, N)"),
        (4, "z_size.ebi:13:15", "ebi:add(N, 3) = ebi:add(N, 3)"),
    ):
        goal = core.split(f"  goal #{number} ", 1)[1].splitlines()[0]
        check(goal.startswith(prefix + site + " ") and formula in goal, goal)
    check("((ebi_add k_N 0) = k_N) :=\n  eq_refl." in model and
          "((ebi_add k_N 1) = (ebi_add 1 k_N))" in model, names)
    for number, line in (("1", 17), ("4", 13)):
        member = f"{prefix}z_size.ebi:{line}:1"
        check(re.search(rf"rocq kernel {names[number]} line=\d+ source={re.escape(member)} axioms=\[\]",
                        core), member)
    check("function z_size:right/1" not in core.split("runtime-core entry=")[1], names)
    runtime_function(core, "z_size:shift/1")


def audit(core, model, prefix=""):
    pure(core, model, prefix)
    for library in ("EbiReserve", "EbiStorage"):
        check(model.count(f"Module {library}.") == model.count(f"End {library}.") == 1, library)
    rows = re.findall(r"^  rocq verified memory (\S+) (\S+) by (\w+) (\S+) "
                      r"value=(\d+) resource=1 success=(\d+) failure=(\d+) drop=1$", core, re.M)
    check(len(rows) == core.count("  rocq verified memory ") == len(REQUESTS), rows)
    check(core.count("  memory obligation ") == model.count("Theorem ebi_memory_") ==
          core.count("  rocq kernel ebi_memory_") == len(REQUESTS), rows)
    scopes = re.findall(r"^  memory scope (.+) target=\S+ word-bits=64$", core, re.M)
    check(scopes == [binding.decode().split(" word-bits=64 ")[1] for _, binding in REQUESTS], scopes)
    values = []
    for index, (row, (manifest, _)) in enumerate(zip(rows, REQUESTS), 1):
        kind, owner, symbol, operation, raw, success, failure = row
        value = int(raw)
        values.append(value)
        module = owner.split(":")[0]
        write = manifest == WRITE
        template = "write_at" if write else "reserve"
        check(f"{kind} {owner} 6:10".encode() == manifest and
              symbol == f"ebi_memory_{template}_{index}", row)
        member = prefix + module + ".ebi:"
        site = member + "6:10"
        check(operation == ("write=" if write else "allocation=") + site, row)
        body = runtime_function(core, owner)
        primitive = "write" if write else "alloc"
        check(re.search(rf"call ebi_mem:{primitive} .* value={value} .* {re.escape(site)}$",
                        body, re.M), body)
        if write:
            check(f"Acquire resource=1 value={failure} argument 1 at {member}5:5" in core and
                  f"Drop resource=1 value={failure} exception at {member}5:5" in core and
                  f"Return resource=1 value={success} argument 1 at {member}7:5" in core and
                  body.count(f"cleanup scope v{failure} resource=1 exit=exception ") == 1, row)
            statement = f"EbiStorage.write_at_contract (EbiStorage.Sites 1 {failure} 0 {value} 0 1)"
        else:
            for branch, result, line in (("ok", success, "7:9"), ("error", failure, "8:9")):
                check(re.search(rf"pattern\[0\] tuple :: \{{{branch}, .* value={result} .* "
                                + re.escape(member + line), body), row)
            check(f"Acquire resource=1 value={value} ebi_mem:alloc at {site}" in core and
                  f"Drop resource=1 value={success} scope-exit at {member}7:9" in core and
                  body.count(f"cleanup scope v{success} resource=1 exit=normal+exception ") == 1, row)
            local = re.search(r"arg\[0\] var C .* binding=(\d+) .* " + re.escape(member + "6:24"), body)
            check(local, body)
            size = "v" + local[1]
            term = "ebi_add n 1" if index == 1 else "ebi_add 1 n"
            statement = (f"forall n : nat, let {size} := ({term}) in "
                         f"EbiReserve.valid n {size} {size} 1 {value} true 1")
        check(f"memory obligation {owner} {statement}\n" in core, statement)
        kernel = re.search(rf"rocq kernel {symbol} line=(\d+) source={re.escape(site)} axioms=\[\]", core)
        claim = f"Theorem {symbol} : {statement}."
        check(kernel and model.splitlines()[int(kernel[1]) - 1] == claim, claim)
    check(len(set(values)) == len(REQUESTS), values)
    return values


def produce(root):
    for filename, source in SOURCES.items():
        (root / filename).write_bytes(source)
    for filename, (selection, _) in zip(MANIFESTS, REQUESTS):
        (root / filename).write_bytes(selection + b"\n")
    # Deliberately choose reverse order. The archive and the theorem suffixes
    # must depend on the selections themselves.
    return run(root, "check", *SOURCES, *select(reversed(MANIFESTS)), *publish("library")).stdout


def protect(root, batch):
    absent = str(root / "missing")

    def reject(*args, **opts):
        result = run(root, "check", *args, **opts)
        check(inventory(root / "library") == batch, f"changed producer after {opts['error']}")
        return result

    # A duplicate selection still produces one unnumbered declaration.
    # A diagnostic export from a missing tool cannot authorize publication.
    reject(*SOURCES, *select([MANIFESTS[0]] * 2), "--emit-rocq", "Single.v",
           error="E_ROCQ_TOOL", EBI_ROCQ=absent)
    one = (root / "Single.v").read_text()
    check(re.findall(r"^Theorem (ebi_memory_\w+) :", one, re.M) == ["ebi_memory_reserve"]
          and "Module EbiStorage." not in one, one[-500:])

    # With the original sources and no manifests the required interface alone
    # selects the same statements. They still need the missing checker.
    reject(*SOURCES, "--require-interface", LIBRARY, "--emit-rocq", "Required.v",
           error="E_ROCQ_TOOL", EBI_ROCQCHK=absent)
    check((root / "Required.v").read_bytes() == batch["Model.v"], "required contracts changed")

    # Rebuilding just the writer still intersects the final requirement.
    reject("write_at.ebi", "--emit-interface", "-o", "library", dump=False, EBI_ROCQ=absent,
           error="E_INTERFACE_MEMORY: retained package requires replay of " + WRITE.decode())

    # The first two valid claims cannot authorize dropping the third one.
    reject(*SOURCES, *select(MANIFESTS[:2]), *publish("library"), dump=False,
           error="E_INTERFACE_MEMORY: cannot remove or change the memory contract write-at-v1 write_at:set/3")


def import_library(root, data):
    root.mkdir()
    (root / LIBRARY).parent.mkdir()
    (root / LIBRARY).write_bytes(data)
    (root / "aa_client.ebi").write_text(CALLER)
    return run(root, "check", "aa_client.ebi", "-I", "library", *publish("release")).stdout


def failures(root, data, batch):
    def reject(incoming, reason, **env):
        (root / "incoming.ebii").write_bytes(incoming)
        result = run(root, "check", "aa_client.ebi", "incoming.ebii", *publish("release"),
                     error=reason, **env)
        check(inventory(root / "release") == batch, f"changed re-export after {reason}")
        check("unverified obligations" in result.stdout and "verified with" not in result.stdout,
              result.stdout[-500:])
        owners = re.findall(r"^  memory obligation (\S+) ", result.stderr, re.M)
        check(owners == [line.decode().split()[1] for line, _ in REQUESTS], result.stderr)
        return result

    for tool in ("EBI_ROCQ", "EBI_ROCQCHK"):
        missing = str(root / "absent" / tool)
        result = reject(data, "E_ROCQ_TOOL", **{tool: missing})
        check(missing in result.stderr, result.stderr)

    # The changes preserve both the summaries and all framing lengths. One
    # breaks the last pure result, the other changes only the second allocation.
    def change(old, new):
        check(len(old) == len(new) and SECOND.count(old) == 1, old)
        return data.replace(SECOND, SECOND.replace(old, new))

    pure_failure = reject(change(b"N + 3.", b"N + 4."),
                          "incoming.ebii/z_size.ebi:13:15: error: E_INDEX_EVIDENCE")
    check("ebi:add(N, 3) = ebi:add(N, 4)" in pure_failure.stdout, pure_failure.stdout)
    memory_failure = reject(change(b"alloc(C)", b"alloc(N)"),
                            "incoming.ebii/z_size.ebi:6:10: error: E_MEMORY_PROOF")
    check(re.search(r"memory obligation z_size:reserve/1 .* EbiReserve.valid n n v\d+ 1 \d+ true 1",
                    memory_failure.stderr), memory_failure.stderr)


def diamond(root, data, client):
    root.mkdir()
    for path, package_bytes in ((LIBRARY, data), (CLIENT, client)):
        (root / path).parent.mkdir()
        (root / path).write_bytes(package_bytes)
    (root / "app.ebi").write_text(USER)
    for name, (line, _) in zip(MANIFESTS, REQUESTS):
        (root / name).write_bytes(line + b"\n")
    out = run(root, "verify", "app.ebi", CLIENT, LIBRARY, "--require-interface", LIBRARY,
              *select(MANIFESTS), "--no-normalization-cache", "--emit-rocq", "Deep.v").stdout
    for marker in ("verified with Rocq 9.2 + Iris", "normalization-cache off",
                   f"interface aa_client rechecked {CLIENT} modules=4",
                   f"interface local_size rechecked {LIBRARY} modules=3"):
        check(marker in out, marker)
    return out


def main(root):
    core = produce(root)
    library = inventory(root / "library")
    check(library.keys() == {"Model.v", "local_size.ebii"}, library.keys())
    data = library["local_size.ebii"]
    package(data, "local_size")
    original = audit(core, library["Model.v"].decode())
    protect(root, library)
    print("PASS direct batch, independent claims and retained package checks", flush=True)

    consumer = root / "consumer"
    out = import_library(consumer, data)
    release = inventory(consumer / "release")
    check(release.keys() == {"Model.v", "aa_client.ebii"}, release.keys())
    client = release["aa_client.ebii"]
    package(client, "aa_client")
    imported = audit(out, release["Model.v"].decode(), LIBRARY + "/")
    failures(consumer, data, release)
    print("PASS v5 package-only replay, later proof failures and rollback", flush=True)

    directory = root / "diamond"
    out = diamond(directory, data, client)
    deep = audit(out, (directory / "Deep.v").read_text(), CLIENT + "/")
    check(all(len(set(ids)) == 3 for ids in zip(original, imported, deep)), (original, imported, deep))
    print("PASS merged diamond, required interface, explicit selections and fresh operation IDs")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-memory-batch-") as directory:
        main(Path(directory))
