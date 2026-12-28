"""C10/C11. Train portable CPU dispatch and replay ordinary, ThinLTO and full LTO builds."""

import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

import llvm_pgo as pgo
from llvm_cpu_dispatch import Object, TIERS, linked, selector, snapshot as contents
from llvm_host import check
from llvm_lto import digest, group_hash, run, snapshot
from llvm_lto_dispatch import COST, DATA, FLAGS, KERNEL, MODULES, PUBLIC, SOURCES


def build(dest, *options, verify=False, error=None):
    if verify or error:
        before = snapshot(dest)
    profile = options[options.index(pgo.USE) + 1] if pgo.USE in options else None
    if profile:
        original = snapshot(profile)
    extra = ("--verify-only",) if verify else ()
    out = run(EBI, "build", *SOURCES, "-O3", *FLAGS, *options, *extra, "-o", dest, error=error)
    if profile:
        check(snapshot(profile) == original, profile)
    if verify or error:
        check(snapshot(dest) == before, ("changed publication", options, error))
    if verify and not error:
        kind = "LTO" if "--lto" in options else "profile"
        check(out.startswith(f"verified {kind} batch wide (read-only"), out)


def profile_ir(dest, mode, module, rows, kernel, limit, selected):
    # Under LTO the .ll describes the independent, uninstrumented object.
    ir = ((dest / f"{module}.ll").read_text() if mode == "ordinary" else
          run(LLVM_DIS, dest / f"{module}.lto.bc", "-o", "-"))
    if selected is None:
        expected = {r["record"].replace(";", "_"): r["counters"] for r in rows
                    if r["module"] == module}
        sizes = {s: int(n) for s, n in re.findall(
            r"^@__profc_([\w.]+) = .*?\[(\d+) x i64\]", ir, re.M)}
        adds = set(re.findall(r"atomicrmw add ptr .*?@__profc_([\w.]+)", ir))
        check(expected == sizes and adds == expected.keys(), (module, sizes, adds))
        return
    check("@__profc_" not in ir, module)
    if kernel:
        # Resolve !prof on each actual definition, including unexecuted versions.
        refs = dict(re.findall(r"^define [^@\n]*@([\w.]+)\(.*!prof !(\d+)", ir, re.M))
        counts = dict(re.findall(r'^!(\d+) = !\{!"function_entry_count", i64 (\d+)\}', ir, re.M))
        long_calls = 196 if module == "bounded" else 68
        expected = {selector(module): int(module != "proxy")}
        if limit:
            expected[kernel + ".dispatch"] = long_calls
            check(f'!"branch_weights", i32 64, i32 {long_calls}' in ir, module)
        for i, tier in enumerate(TIERS[:limit + 1]):
            expected[f"{kernel}.{tier}"] = 64 * (i == 0) + long_calls * (i == selected)
        for symbol, n in expected.items():
            check(counts.get(refs.get(symbol)) == str(n), (symbol, n, refs, counts))


def inspect(dest, mode, limit, paths, kernels, profile=None, selected=None):
    members, expected, exports = {}, set(), PUBLIC.copy()
    report = None
    for m in MODULES:
        abi, opt = (json.loads((dest / f"{m}.{kind}.json").read_text()) for kind in ("abi", "opt"))
        members[m] = Object(dest, abi, limit if m in kernels else -1)
        report = report or abi["profile"]
        check(abi["profile"] == opt["profile"] == report, m)
        lto = abi.get("lto", {})
        check(lto == opt.get("lto", {}) and lto.get("mode", "ordinary") == mode, m)
        if lto:
            check(lto["selectors"] == [selector(n) for n in sorted(kernels)]
                  and lto["objects"] == [p.name for p in paths], lto)
        evidence = {"lto": lto, "profile": report}
        check(abi["linked_batch"]["link_sha256"] == group_hash(evidence), m)
        # LTO imports the scalar peer. Ordinary objects retain private copies.
        symbols = {e["symbol"] for e in abi["entries"]}
        if lto and m != "peer":
            symbols.discard(COST)
        if m in kernels:
            name = kernels[m]
            versions = {tier: f"{name}.{tier}" for tier in TIERS[:limit + 1]}
            dispatch = {"selector": selector(m), "limit": TIERS[limit], "minimum_length": 64,
                        "kernels": [{"symbol": name, **versions}]}
            check(abi["cpu_dispatch"] == opt["cpu_dispatch"] == dispatch, m)
            exports[m] = PUBLIC[m] | {selector(m)}
            symbols.update((selector(m), "ebi.cpu.select", name + ".dispatch", *versions.values()))
            if limit:
                symbols.add("ebi.cpu.detect")
        else:
            check("cpu_dispatch" not in abi and "cpu_dispatch" not in opt, m)
        expected.update((m, symbol) for symbol in symbols)

    training = profile is None
    check(report["pipeline"] == mode and report["mode"] == ("generate" if training else "use")
          and re.fullmatch("[0-9a-f]{64}", report["identity"])
          and report["sha256"] == (None if training else digest(profile)), mode)
    rows = report["functions"]
    check({(r["module"], r["symbol"]) for r in rows} == expected
          and len(expected) == len(rows) == len({r["record"] for r in rows}), expected)
    for row in rows:
        check(row["counters"] > 0 and row["hash"].isdecimal()
              and ("observed" in row) != training, row)
    size = pgo.objects(paths, training, exports=exports)
    if training:
        check(size == 8 * sum(r["counters"] for r in rows), size)
    for m in MODULES:
        profile_ir(dest, mode, m, rows, kernels.get(m), limit, selected)

    # Inspect just the Ebi image. The host and compiler-rt may have unrelated CPU code.
    image = dest.parent / "kernels.so"
    run(CXX, "-fno-lto", "-shared", "-nostdlib", "-Wl,--no-undefined", *paths, "-o", image)
    linked(OBJDUMP, image, members, native=False, training=training)
    return report


def execute(work, paths, limit, overflow, raw=None):
    image = work / "host"
    runtime = ("-Wl,-u,__llvm_profile_runtime", RUNTIME) if raw else ()
    run(CXX, "-fno-lto", work / "host.o", *paths, *runtime, "-o", image)
    output = raw or work / "unexpected.profraw"
    check(not output.exists(), output)
    result = run("env", f"LLVM_PROFILE_FILE={output}", image, str(limit), str(overflow))
    check(output.exists() == bool(raw), output)
    match = re.fullmatch(r"host=(\d) wide=(-?\d) bounded=(-?\d)\n", result)
    check(match and int(match[2]) == int(match[3]) == min(int(match[1]), limit), result)
    return int(match[2])


def coverage(generated, used, data, kernels, limit, selected):
    check(used["identity"] == generated["identity"], used["identity"])
    trained = {r["record"]: r for r in generated["functions"]}
    check(data.keys() == trained.keys(), data.keys() ^ trained.keys())
    counters = {}
    for row in used["functions"]:
        record = row["record"]
        cfg, values = data[record]
        check(row == {**trained[record], "observed": any(values)}
              and (row["hash"], row["counters"]) == (cfg, len(values)), (row, values))
        counters[row["module"], row["symbol"]] = values
    # The host sends lengths 0..131 or 0..257 plus two out-of-range calls.
    # Only the long path selects a CPU. The host also queries both owners once.
    for m, name in kernels.items():
        long_calls, query = (196 if m == "bounded" else 68), int(m != "proxy")
        check(counters[m, name] == [64, long_calls] and counters[m, selector(m)] == [query], m)
        check(counters[m, "ebi.cpu.select"][0] == long_calls + query, m)
        check(sorted(counters[m, name + ".dispatch"]) == [0] * limit + [long_calls], m)
        for i, tier in enumerate(TIERS[:limit + 1]):
            values = counters[m, f"{name}.{tier}"]
            check(any(values) == (i in (0, selected)), (m, tier, selected, values))
    check(max(counters["peer", COST]) == (1 if "proxy" in kernels else 392), COST)


def matrix(work):
    run(CXX, "-O2", "-std=c++20", "-march=x86-64", "-fno-fast-math", "-ffp-contract=off",
        "-fno-lto", "-c", DATA / "driver.cpp", "-o", work / "host.o")
    dest = work / "published"
    build(dest)
    original = contents(dest)
    ordinary = [dest / f"{m}.o" for m in sorted(MODULES)]
    overflow = json.loads(original["bounded.abi.json"])["atoms"]["overflow"]
    identities = set()
    for mode in ("ordinary", "thin", "full"):
        lto = () if mode == "ordinary" else ("--lto", mode)
        # Only an independent proxy gets its own selector for the imported reduction.
        kernels = KERNEL if lto else {**KERNEL, "proxy": KERNEL["wide"]}
        owners = sorted(MODULES) if mode == "thin" else ["wide"]
        paths = [dest / f"{m}.lto.obj" for m in owners] if lto else ordinary
        for limit, tier in enumerate(TIERS):
            key = f"{mode}-{tier}"
            flags = (*lto, "--cpu", "dispatch", "--cpu-limit", tier)
            build(dest, *flags)
            control = [digest(p) for p in ordinary]
            selected = execute(work, ordinary, limit, overflow)
            build(dest, *flags, pgo.GENERATE)
            generated = inspect(dest, mode, limit, paths, kernels)
            check(generated["identity"] not in identities, key)
            identities.add(generated["identity"])
            build(dest, *flags, pgo.GENERATE, verify=True)
            if lto:
                check([digest(p) for p in ordinary] == control, key)
            if limit == 2:
                build(dest, *flags[:-1], "avx2", pgo.GENERATE, verify=True, error=pgo.ARTIFACT)
            if not RUNTIME:
                print("PASS instrumentation and replay", key)
                continue
            raw = work / f"{key}.profraw"
            check(execute(work, paths, limit, overflow, raw) == selected, key)
            profile = pgo.merge(work / f"{key}.profdata", raw)
            data = pgo.records(profile)
            build(dest, *flags, pgo.USE, profile)
            used = inspect(dest, mode, limit, paths, kernels, profile, selected)
            coverage(generated, used, data, kernels, limit, selected)
            if lto:
                check([digest(p) for p in ordinary] == control, key)
            check(execute(work, paths, limit, overflow) == selected, key)
            if limit == 2:
                sparse = pgo.merge(work / "sparse.profdata", "--sparse", raw)
                check(pgo.records(sparse).keys() < data.keys(), sparse)
                mixed = pgo.merge(work / "mixed.profdata", raw, work / f"{mode}-avx2.profraw")
                for bad in (sparse, mixed):
                    build(dest, *flags, pgo.USE, bad, error=pgo.BAD)
                build(dest, *flags[:-1], "avx2", pgo.USE, profile, error=pgo.BAD)
                build(dest, *lto, pgo.USE, profile, error=pgo.BAD)
                other = () if lto else ("--lto", "thin")
                build(dest, *other, *flags[-4:], pgo.USE, profile, error=pgo.BAD)
                build(dest, *flags, pgo.GENERATE, verify=True, error=pgo.ARTIFACT)
            build(dest, *flags, pgo.USE, profile, verify=True)
            print("PASS training, use and replay", key, TIERS[selected], flush=True)
    build(dest)
    check(contents(dest) == original, "rollback changed the ordinary batch")
    execute(work, ordinary, -1, overflow)


if __name__ == "__main__":
    EBI, CXX, OBJDUMP, pgo.PROFDATA, RUNTIME = sys.argv[1:6]
    pgo.OBJDUMP = OBJDUMP
    LLVM_DIS, = sys.argv[6:] or ("llvm-dis-21",)
    with TemporaryDirectory(prefix="ebi-dispatch-profile-") as root:
        matrix(Path(root))
