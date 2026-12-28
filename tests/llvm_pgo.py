"""C10/C11. Train and replay LLVM IR profiles across independent and LTO objects."""

import json
from pathlib import Path
import re
import shutil
import sys
from tempfile import TemporaryDirectory

from llvm_host import check
from llvm_lto import digest, group_hash, run, snapshot


DATA = Path(__file__).resolve().with_suffix("")
EXPORTS = {"orders": {"ebi_6_orders_quote_2"},
           "tariff": {"ebi_6_tariff_charge_2", "ebi_6_tariff_rebate_2"}}
REBATE = "ebi_6_tariff_rebate_2"
GENERATE = "--profile-generate"
USE = "--profile-use"
BAD = "E_LLVM_PROFILE"
OPTION = "E_LLVM_OPTION"
ARTIFACT = "E_LINK_ARTIFACT"


def build(dest, *options, inputs=None, verify=False, error=None):
    readonly = verify or error is not None
    if readonly:
        before = snapshot(dest)
    profile = Path(options[options.index(USE) + 1]) if USE in options else None
    if profile:
        original = snapshot(profile)
    flags = (*options, "--verify-only") if verify else options
    result = run(EBI, "build", *(inputs or SOURCES), "-o", dest, *flags, error=error)
    if profile:
        check(original == snapshot(profile), ("changed external profile", profile))
    if readonly:
        check(before == snapshot(dest), ("changed publication", options, error))
    if verify and not error:
        kind = "LTO" if "--lto" in options else "profile"
        check(result.startswith(f"verified {kind} batch orders (read-only"), result)


def objects(paths, instrumented, *, exports=EXPORTS):
    """Check the public ELF definitions and the actual training counter storage."""
    public, versions, counters = [], [], 0
    for path in paths:
        table = run(OBJDUMP, "-h", "-t", path)
        for line in table.splitlines():
            if not re.match(r"^[0-9a-f]+ +[gw]\s", line):
                continue
            if line.endswith(".hidden __llvm_profile_raw_version"):
                versions.append(path)
            else:
                public.append(line.split()[-1])
        sections = re.findall(r"^ *\d+ +__llvm_prf_cnts\s+([0-9a-f]+)\s", table, re.M)
        if instrumented:
            check(sections and "__llvm_prf_data" in table and "__llvm_prf_names" in table, path)
            counters += sum(int(size, 16) for size in sections)
        else:
            check("__llvm_prf_" not in table and "__llvm_profile_" not in table, path)
    check(versions == ([paths[0]] if instrumented else []), (paths, versions))
    check(sorted(public) == sorted(set.union(*exports.values())), (paths, public))
    return counters


def inspect(dest, mode, stage=None, profile=None):
    ordinary = [dest / f"{mod}.o" for mod in EXPORTS]
    paths = ordinary
    if mode != "ordinary":
        paths = [dest / f"{mod}.lto.obj" for mod in (EXPORTS if mode == "thin" else ["orders"])]
        objects(ordinary, False)
    check(set(dest.glob("*.lto.obj")) == (set() if mode == "ordinary" else set(paths)), dest)
    size = objects(paths, stage == "generate")
    report = group = None
    for mod in EXPORTS:
        abi, opt = (json.loads((dest / f"{mod}.{kind}.json").read_text())
                    for kind in ("abi", "opt"))
        check({e["symbol"] for e in abi["entries"] if e["visibility"] == "external"}
              == EXPORTS[mod], abi["entries"])
        if mode == "ordinary":
            check("lto" not in abi and "lto" not in opt, mod)
        else:
            lto = abi["lto"]
            check(lto["mode"] == mode and set(lto["objects"]) == {p.name for p in paths}
                  and lto["imports"] == [{"module": "orders", "from": "tariff",
                                           "symbol": "ebi_6_tariff_charge_2"}], lto)
        if stage:
            report = report or abi["profile"]
            check(report == abi["profile"] == opt["profile"], (mod, report))
            group = group or abi["linked_batch"]
            evidence = {"lto": abi.get("lto", {}), "profile": report}
            check(group == abi["linked_batch"] and group["entry"] == "orders"
                  and sorted(group["modules"]) == sorted(EXPORTS)
                  and group["link_sha256"] == group_hash(evidence), group)
        else:
            check("profile" not in abi and "profile" not in opt, mod)
            if mode == "ordinary":
                check("linked_batch" not in abi, mod)
    if stage:
        check(report["pipeline"] == mode and report["mode"] == stage
              and re.fullmatch("[0-9a-f]{64}", report["identity"])
              and report["sha256"] == (digest(profile) if profile else None), report)
        rows = report["functions"]
        symbols = {(r["module"], r["symbol"]) for r in rows}
        expected = {(m, s) for m in EXPORTS for s in EXPORTS[m]}
        if mode == "ordinary":
            # A private copy of the imported function has the same symbol
            # as the public entry. It needs a distinct training record.
            expected.add(("orders", "ebi_6_tariff_charge_2"))
        names = {r["record"] for r in rows}
        check(expected == symbols and len(expected) == len(rows) == len(names), rows)
        for row in rows:
            check(row["module"] in EXPORTS and row["record"]
                  and re.fullmatch(r"[0-9]+", row["hash"]) and row["counters"] > 0
                  and ("observed" in row) == (stage == "use"), row)
        if stage == "generate":
            check(size == 8 * sum(r["counters"] for r in rows), (size, rows))
        elif mode == "ordinary":
            ir = (dest / "tariff.ll").read_text()
            check("function_entry_count" in ir and "branch_weights" in ir, ir[-1200:])
    return paths, report


def execute(work, paths, raw=None):
    image = work / "host"
    runtime = ["-Wl,-u,__llvm_profile_runtime", RUNTIME] if raw else []
    run(CXX, "-fno-lto", work / "host.o", *paths, *runtime, "-o", image)
    output = raw or work / "unexpected.profraw"
    check(not output.exists(), output)
    elapsed = run("env", f"LLVM_PROFILE_FILE={output}", image, "train" if raw else "evaluate")
    check(output.is_file() == bool(raw), output)
    return {"sha256": {p.name: digest(p) for p in paths}, "elapsed_ns": int(elapsed)}


def merge(dest, *inputs):
    run(PROFDATA, "merge", "--num-threads=1", *inputs, "-o", dest)
    return dest


def counter_text(profile):
    output = run(PROFDATA, "show", "--all-functions", "--counts", "--text", profile)
    check(output.startswith(":ir\n"), output)
    return output


def records(profile):
    # llvm-profdata decodes the indexed file independently of the compiler.
    output = counter_text(profile)
    rows = {}
    for name, cfg, n, counts in re.findall(
            r"^(.+)\n# Func Hash:\n(\d+)\n# Num Counters:\n(\d+)\n# Counter Values:\n"
            r"((?:\d+\n)+)", output, re.M):
        values = [int(v) for v in counts.split()]
        check(len(values) == int(n) and name not in rows, (name, counts))
        rows[name] = (cfg, values)
    check(len(rows) == output.count("# Func Hash:"), output)
    return rows


def coverage(generated, used, counts):
    check(used["identity"] == generated["identity"], (generated, used))
    trained = {r["record"]: r for r in generated["functions"]}
    check(trained.keys() == counts.keys() == {r["record"] for r in used["functions"]}, counts)
    for row in used["functions"]:
        record = row["record"]
        cfg, values = counts[record]
        check({k: v for k, v in row.items() if k != "observed"} == trained[record]
              and row["hash"] == cfg and row["counters"] == len(values)
              and row["observed"] is any(values), (row, cfg, values))
        check(row["observed"] == (row["symbol"] != REBATE), row)
        if row["module"] == "tariff" and row["symbol"] == "ebi_6_tariff_charge_2":
            # The caller can be inlined or imported. The public callee still
            # sees 255 hot calls for every cold call from this host.
            positive = [v for v in values if v]
            check(min(positive) * 100 < max(positive), (row, values))


def invalid_options(work, dest):
    missing = work / "missing.profdata"
    build(work / "absent", GENERATE, verify=True, error=ARTIFACT)
    build(dest, GENERATE, inputs=SOURCES[1:], error="E_OUTPUT_COLLISION")
    for flags in (("-O0",), ("-O1",), ("--cpu", "native"), ("--cpu", "dispatch"),
                  ("--host-integer", "ext:cost/1"), ("--no-gc-budget", "8"), (USE, missing)):
        build(dest, GENERATE, *flags, error=OPTION)
    build(dest, GENERATE, GENERATE, error="duplicate option --profile-generate")
    build(dest, USE, missing, USE, missing, error="duplicate option --profile-use")
    build(dest, USE, missing, "-O1", error=OPTION)
    build(dest, USE, missing, error=BAD)
    corrupt = work / "corrupt.profdata"
    corrupt.write_bytes(b"invalid profile")
    build(dest, USE, corrupt, error=BAD)


def invalid_profiles(work, dest, flags, profile, raw, data):
    # Sparse merging drops the real, unobserved rebate record.
    partial = merge(work / "partial.profdata", "--sparse", raw)
    check(records(partial).keys() < data.keys(), partial)
    for bad in (raw, partial):
        build(dest, *flags, USE, bad, error=BAD)
    build(dest, *flags, USE, profile, "--no-inline", error=BAD)
    build(dest, *flags, USE, profile, "--lto", "thin", error=BAD)
    build(dest, "-O3", USE, profile, error=BAD)
    build(work / "single", *flags, USE, profile, inputs=SOURCES[1:], error=BAD)

    # Retain every expected name. Splice in just the CFG hash or the whole
    # counter vector from another function in this same training run.
    text = counter_text(profile)
    blocks = text[len(":ir\n"):].strip().split("\n\n")
    fields = [block.split("\n", 3) for block in blocks]
    first = fields[0]
    other = next(row for row in fields if row[2] != first[2]
                 and len(row[3].splitlines()) != len(first[3].splitlines()))
    for field in (2, 3):
        wrong = first.copy()
        wrong[field] = other[field]
        altered = work / "altered.txt"
        altered.write_text(text.replace(blocks[0], "\n".join(wrong), 1))
        incompatible = merge(work / "altered.profdata", altered)
        check(records(incompatible).keys() == data.keys(), incompatible)
        build(dest, *flags, USE, incompatible, error=BAD)

    # Train a genuine older build with the same control flow and new source
    # bytes. Both its profile and a merge with the current one must fail.
    source = SOURCES[1]
    original = source.read_bytes()
    source.write_bytes(original + b"\n%% Alternate source revision.\n")
    build(dest, *flags, USE, profile, error=BAD)
    old = work / "old"
    build(old, *flags, GENERATE)
    paths, report = inspect(old, "ordinary", "generate")
    check(not data.keys() & {r["record"] for r in report["functions"]}, report)
    previous = work / "old.profraw"
    execute(work, paths, previous)
    source.write_bytes(original)
    old_profile = merge(work / "old.profdata", previous)
    mixed = merge(work / "mixed.profdata", previous, raw)
    # An indexed reader may successfully decode the first file while
    # ignoring the second. Require the entire input to belong to one build.
    joined = work / "joined.profdata"
    joined.write_bytes(profile.read_bytes() + old_profile.read_bytes())
    for wrong in (old_profile, mixed, joined):
        build(dest, *flags, USE, wrong, error=BAD)


def matrix(work):
    dest = work / "release"
    if RUNTIME:
        run(CXX, "-std=c++20", "-O2", "-fno-lto", "-c", DATA / "host.cpp", "-o", work / "host.o")
        print(run(PROFDATA, "--version").strip(), run(CXX, "--version").splitlines()[0])
        print("Profile runtime SHA-256", digest(Path(RUNTIME)))
        print("Training uses 8192 pairs. Evaluation covers 65536 u16 values and null outputs.")
    identities = set()
    for level in ("-O2", "-O3"):
        for mode in ("ordinary", "thin", "full"):
            key = f"{mode}{level}"
            flags = (level, "--opt-report") + (() if mode == "ordinary" else ("--lto", mode))
            build(dest, *flags)
            control, _ = inspect(dest, mode)
            if mode == "ordinary":
                reference = {p.name: digest(p) for p in control}
            results = {}
            if RUNTIME:
                results["plain"] = execute(work, control)
            build(dest, *flags, GENERATE)
            paths, generated = inspect(dest, mode, "generate")
            check(generated["identity"] not in identities, generated)
            identities.add(generated["identity"])
            build(dest, *flags, GENERATE, verify=True)
            if mode != "ordinary":
                check(all(digest(dest / p) == h for p, h in reference.items()), key)
            if key == "ordinary-O2":
                invalid_options(work, dest)
            if not RUNTIME:
                print("PASS instrumentation and replay", key)
                continue

            raw = work / f"{key}.profraw"
            results["training"] = execute(work, paths, raw)
            profile = merge(work / f"{key}.profdata", raw)
            data = records(profile)
            options = (*flags, "--emit-llvm", "--emit-asm", USE)
            build(dest, *options, profile)
            paths, used = inspect(dest, mode, "use", profile)
            coverage(generated, used, data)
            if mode != "ordinary":
                check(all(digest(dest / p) == h for p, h in reference.items()), key)
            results["pgo"] = execute(work, paths)
            results["identity"] = used["identity"]
            results["profile_sha256"] = digest(profile)
            print(key, json.dumps(results, sort_keys=True), flush=True)
            duplicate = work / f"{key}.copy"
            shutil.copyfile(profile, duplicate)
            build(dest, *options, duplicate, verify=True)
            build(dest, *flags, GENERATE, verify=True, error=ARTIFACT)
            other = merge(work / f"{key}.double", raw, raw)
            check(digest(other) != digest(profile), other)
            build(dest, *options, other, verify=True, error=ARTIFACT)
            published = paths[0].read_bytes()
            paths[0].write_bytes(published[:-1] + bytes([published[-1] ^ 1]))
            build(dest, *options, profile, verify=True, error=ARTIFACT)
            paths[0].write_bytes(published)
            if key == "ordinary-O2":
                invalid_profiles(work, dest, flags, profile, raw, data)
                build(dest, *options, profile, verify=True)

    # Replace the last full LTO batch with a plain build. No profile records,
    # training code or auxiliary link-time inputs may remain.
    build(dest, "-O3", "--opt-report")
    restored, _ = inspect(dest, "ordinary")
    check(not list(dest.glob("*.lto.*")) and {p.name: digest(p) for p in restored} == reference,
          dest)
    if RUNTIME:
        execute(work, restored)
    print("PASS profile option checks, mode changes and rollback")


if __name__ == "__main__":
    EBI, CXX, OBJDUMP, PROFDATA, RUNTIME = sys.argv[1:]
    with TemporaryDirectory(prefix="ebi-pgo-") as directory:
        root = Path(directory)
        SOURCES = [root / f"{m}.ebi" for m in EXPORTS]
        for path in SOURCES:
            shutil.copyfile(DATA / path.name, path)
        matrix(root)
