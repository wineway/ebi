"""C10. Verify CPU dispatch and LTO together on a slice-to-scalar call chain."""

import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_cpu_dispatch import BENCH, Object, TIERS, linked, routing, selector
from llvm_host import check
from llvm_lto import BAD, COLLISION, OPTION, digest, group_hash, run, snapshot


DATA = Path(__file__).resolve().with_suffix("")
# Source order and selector spelling both differ from module name order.
MODULES = ("wide", "peer", "bounded", "proxy")
SOURCES = tuple(DATA / f"{m}.ebi" for m in MODULES)
FLAGS = ("--opt-report", "--emit-llvm")
COST = "ebi_4_peer_cost_1"
CHARGE = {"wide": "ebi_4_wide_charge_1", "bounded": "ebi_7_bounded_charge_1"}
KERNEL = {"wide": "ebi_4_wide_fold_3", "bounded": "ebi_7_bounded_count_3"}
PROOFS = {"wide": {KERNEL["wide"]: 4294967297}, "bounded": {KERNEL["bounded"]: 257},
          "proxy": {KERNEL["wide"]: 4294967297}, "peer": {}}
PUBLIC = {"wide": {CHARGE["wide"]}, "bounded": {CHARGE["bounded"]},
          "proxy": {"ebi_5_proxy_sum_1"}, "peer": {COST, "ebi_4_peer_round_step_3"}}


def build(dest, flags, *, sources=SOURCES, verify=False, error=None):
    if verify or error:
        before = snapshot(dest)
    extra = ("--verify-only",) if verify else ()
    output = run(EBI, "build", *sources, *FLAGS, *flags, "-o", dest, *extra, error=error)
    if verify or error:
        check(snapshot(dest) == before, ("changed publication", sources, flags, error))
    if verify and not error:
        check(output.startswith("verified LTO batch wide (read-only"), output)
    else:
        check("verified LTO batch" not in output, output)


def bitcode(path, module, mode, variants):
    ir = run(LLVM_DIS, path, "-o", "-")
    check(f'!"ThinLTO", i32 {int(mode == "thin")}' in ir, path)
    bodies = dict(re.findall(r"^define [^\n@]+@([\w.]+)\([^\n]*\{\n(.*?)^\}", ir, re.M | re.S))
    queries = {name for name in bodies if name.startswith("ebi_cpu_")}
    check(queries == ({selector(module)} if variants else set()), (path, queries))
    actual = {name for name in bodies if name.rsplit(".", 1)[-1] in TIERS}
    check(actual == variants, (path, actual, variants))
    imports = set(re.findall(r"^declare [^\n@]+@(ebi_\w+)\(", ir, re.M))
    check(imports == ({COST} if module in CHARGE else set()), (path, imports))
    check((COST in bodies) == (module == "peer"), path)
    if module not in CHARGE:
        return

    # The scalar peer must be an actual call in this input, before LTO can
    # inline it. The dispatch wrapper itself may already have been inlined.
    root = CHARGE[module]
    check(re.search(rf"^declare [^\n]*i32 @{COST}\(ptr, i64\)", ir, re.M), path)
    check(re.search(rf"call i32 @{COST}\(ptr [^,]+, i64 [^%\n]*%[\w.-]+\)", bodies[root]), path)
    pending, reached = [root], set()
    while pending:
        name = pending.pop()
        if name not in reached:
            reached.add(name)
            pending.extend(re.findall(r"\bcall\b[^\n@]*@([\w.]+)\(", bodies.get(name, "")))
    check(variants <= reached, (path, variants - reached))


def reports(dest, level, inline, *, mode=None, limit=-1, ordinary=None):
    members = {}
    metadata = batch = None
    inputs = {m + ".lto.bc" for m in MODULES} if mode else set()
    objects = {m + ".lto.obj" for m in (MODULES if mode == "thin" else MODULES[:1])} if mode else set()
    check({p.name for p in dest.glob("*.lto.*")} == inputs | objects, dest)
    hashes = {name: digest(dest / name) for name in inputs | objects}
    for m in MODULES:
        abi = json.loads((dest / f"{m}.abi.json").read_text())
        opt = json.loads((dest / f"{m}.opt.json").read_text())
        check(abi["cpu"] == opt["cpu"] == "x86-64" and not abi["features"], m)
        check(abi["optimization"] == opt["optimization"] == level, m)
        check(abi["variant_options"]["inline"] == inline, m)
        check({e["symbol"] for e in abi["entries"] if e["visibility"] == "external"} == PUBLIC[m], m)
        check(abi["loop_versions"] == opt["loop_versions"], m)
        proofs = {r["symbol"]: r["length_limit"] for r in abi["loop_versions"]
                  if r["applied"] and r["fallback"] == "original checked operations"}
        check(proofs == PROOFS[m], (m, proofs))
        if ordinary:
            for key in ("entries", "loop_versions", "atoms", "status", "calling_convention"):
                check(abi[key] == ordinary[m].abi[key], (m, key))
        # proxy contains a true, verified copy of wide's reduction. Only its
        # owner may acquire variants and a public selector in the LTO group.
        active = m in KERNEL and limit >= 0
        members[m] = Object(dest, abi, limit if active else -1)
        variants = set()
        if active:
            dispatch = abi["cpu_dispatch"]
            check(dispatch == opt["cpu_dispatch"] and dispatch["limit"] == TIERS[limit], m)
            check(dispatch["selector"] == selector(m) and dispatch["minimum_length"] == 64, m)
            tiers = {tier: KERNEL[m] + "." + tier for tier in TIERS[:limit + 1]}
            check(dispatch["kernels"] == [{"symbol": KERNEL[m], **tiers}], dispatch)
            variants = set(tiers.values())
            routing(dest, ordinary[m].directory, m, dispatch)
        else:
            check("cpu_dispatch" not in abi and "cpu_dispatch" not in opt, m)
        if not mode:
            check("lto" not in abi and "lto" not in opt and "linked_batch" not in abi, m)
            continue
        if metadata is None:
            metadata, batch = abi["lto"], abi["linked_batch"]
            check(batch["entry"] == "wide" and sorted(batch["modules"]) == sorted(MODULES)
                  and batch["link_sha256"] == group_hash(metadata), batch)
            check(metadata["entry"] == "wide" and metadata["mode"] == mode, metadata)
            check(sorted(metadata["inputs"]) == sorted(inputs)
                  and sorted(metadata["objects"]) == sorted(objects), metadata)
            check(metadata["sha256"] == hashes, metadata)
            check(metadata["selectors"] == [selector(name) for name in sorted(KERNEL)], metadata)
            check(sorted((r["module"], r["from"], r["symbol"]) for r in metadata["imports"])
                  == [(name, "peer", COST) for name in sorted(CHARGE)], metadata)
        check(metadata == abi["lto"] == opt["lto"] and batch == abi["linked_batch"], m)
        for suffix in (".lto.bc", ".lto.obj"):
            check(abi["companion_sha256"].get(suffix) == hashes.get(m + suffix), (m, suffix))
        bitcode(dest / f"{m}.lto.bc", m, mode, variants)
    return members


def imports(paths, inline):
    for path in paths:
        module = path.name.split(".")[0]
        table = run(OBJDUMP, "-rt", path)
        symbols = re.findall(r"^[\da-f]+ +([gl]) +F\s+\S+\s+[\da-f]+ (\S+)$", table, re.M)
        owners = (module,) if len(paths) > 1 else MODULES
        exports = {name for m in owners for name in PUBLIC[m]}
        exports.update(selector(m) for m in owners if m in KERNEL)
        check({s for binding, s in symbols if binding == "g"} == exports, (path, symbols))
        # A private clone with the same name would fool a simple call check.
        check(("l", COST) not in symbols, path)
        expected = {COST} if not inline and len(paths) > 1 and module in CHARGE else set()
        undefined = set(re.findall(r"\*UND\*\s+[\da-f]+ (\S+)$", table, re.M))
        targets = set(re.findall(r"R_X86_64_\w+\s+(ebi_\w+)", table))
        check(undefined == targets == expected, (path, undefined, targets, expected))


def execute(work, members, *, optimized=False):
    first = members["wide"]
    inline = first.abi["variant_options"]["inline"]
    if optimized:
        paths = [first.directory / f for f in first.abi["lto"]["objects"]]
        imports(paths, inline)
    else:
        paths = [first.directory / f"{m}.o" for m in MODULES]
    image = work / "kernels.so"
    run(CXX, "-shared", "-nostdlib", "-fno-lto", "-Wl,--no-undefined", "-Wl,-z,now",
        *paths, "-o", image)
    # Decode all function ranges and enforce baseline / AVX2 / AVX-512
    # instruction isolation in the final image, including the strict peer.
    linked(OBJDUMP, image, members, native=False)
    if optimized:
        asm = image.with_suffix(".asm").read_text()
        for symbol in CHARGE.values():
            body = asm.split(f"<{symbol}>:\n", 1)[1].split("\n\n", 1)[0]
            call = re.search(rf"\b(?:call|jmp)\s+[^\n]*<{COST}(?:@plt)?>", body)
            check(bool(call) != inline, (symbol, inline, body))
    host = work / "host"
    if not host.exists():
        # Bind the weak queries while they exist. Every subsequent case runs
        # this exact executable in a new process against the replacement DSO,
        # including the rollback that removes both queries.
        run(CXX, "-std=c++20", "-O2", "-march=x86-64", "-fno-lto", "-fno-fast-math",
            "-ffp-contract=off", DATA / "driver.cpp", image, "-o", host)
    overflow = members["bounded"].abi["atoms"]["overflow"]
    check(overflow != 0, overflow)
    return run(host, str(first.limit), str(overflow))


def matrix(work):
    for level in (2, 3):
        for inline in (True, False):
            base = (f"-O{level}",) + (() if inline else ("--no-inline",))
            plain = work / "ordinary"
            build(plain, base)
            ordinary = reports(plain, level, inline)
            dest = work / "combined"
            for mode in ("thin", "full"):
                selected = []
                for limit, tier in enumerate(TIERS):
                    flags = (*base, "--lto", mode, "--cpu", "dispatch", "--cpu-limit", tier)
                    build(dest, flags)
                    members = reports(dest, level, inline, mode=mode, limit=limit, ordinary=ordinary)
                    result = execute(work, members)
                    check(result == execute(work, members, optimized=True), (flags, result))
                    selected.append(result.strip())
                print(*base, mode, *selected, flush=True)
            execute(work, ordinary)


def replay(work):
    dest = work / "published"
    both = ("--lto", "thin", "--cpu", "dispatch")
    build(dest, both)
    build(dest, both, verify=True)
    for mismatch in ((*both, "--cpu-limit", "avx2"), (*both, "--no-inline"),
                     ("--lto", "full", "--cpu", "dispatch"), ("--lto", "thin")):
        build(dest, mismatch, verify=True, error=BAD)

    for flags in (("--lto", "thin", "--cpu", "native"),
                  ("--lto", "thin", "--cpu", "native", "--profile-generate"),
                  (*both, "--no-loop-versioning"), (*both, "-O1")):
        build(dest, flags, error=OPTION)
    build(dest, both, sources=(BENCH / "bench_sum.ebi", DATA / "peer.ebi"), error=OPTION)
    scalar = DATA.parent / "llvm_lto"
    build(dest, both, sources=(scalar / "shop.ebi", scalar / "rates.ebi"), error=OPTION)
    build(dest, both, sources=(*SOURCES, DATA / "escape.ebi"), error="E_SLICE_ESCAPE")
    build(dest, (), sources=(DATA / "peer.ebi",), error=COLLISION)

    # Falsely move a selector to the module that owns only a temporary copy.
    # Refresh all copies of the group metadata and their dependent digests.
    saved = {p: p.read_bytes() for p in dest.glob("*.json")}
    for m in MODULES:
        abi, opt = (dest / f"{m}.{ext}.json" for ext in ("abi", "opt"))
        info, summary = json.loads(saved[abi]), json.loads(saved[opt])
        if m == "wide":
            del info["cpu_dispatch"], summary["cpu_dispatch"]
        if m == "proxy":
            dispatch = json.loads(saved[dest / "wide.abi.json"])["cpu_dispatch"]
            dispatch["selector"] = selector("proxy")
            info["cpu_dispatch"] = summary["cpu_dispatch"] = dispatch
        info["lto"]["selectors"] = [selector("bounded"), selector("proxy")]
        info["linked_batch"]["link_sha256"] = group_hash(info["lto"])
        summary["lto"] = info["lto"]
        opt.write_text(json.dumps(summary, sort_keys=True, indent=2) + "\n")
        info["companion_sha256"][".opt.json"] = digest(opt)
        abi.write_text(json.dumps(info, sort_keys=True, indent=2) + "\n")
    build(dest, both, verify=True, error=BAD)
    for path, content in saved.items():
        path.write_bytes(content)
    for name in ("bounded.lto.bc", "wide.lto.obj"):
        path = dest / name
        original = path.read_bytes()
        path.unlink()
        build(dest, both, verify=True, error=BAD)
        path.write_bytes(original + b"changed")
        build(dest, both, verify=True, error=BAD)
        build(dest, (), error=COLLISION)
        path.write_bytes(original)
    build(dest, both, verify=True)

    # Switch modes and lower the ceiling before reverting the whole group.
    full = ("--lto", "full", "--cpu", "dispatch", "--cpu-limit", "avx2", "-O3", "--no-inline")
    build(dest, full)
    build(dest, full, verify=True)
    build(dest, both, verify=True, error=BAD)
    build(dest, ("-O2",))
    restored = reports(dest, 2, True)
    execute(work, restored)
    print("Dispatch and LTO verification, rejection and rollback passed")


if __name__ == "__main__":
    EBI, CXX, OBJDUMP, LLVM_DIS = sys.argv[1:]
    with TemporaryDirectory(prefix="ebi-lto-dispatch-") as directory:
        root = Path(directory)
        matrix(root)
        replay(root)
