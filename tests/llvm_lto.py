"""C10. Check independent bitcode inputs, LTO objects and complete batch replacement."""

import ctypes as c
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_cpu_dispatch import disassemble
from llvm_host import check


DATA = Path(__file__).resolve().with_suffix("")
MODULES = ("shop", "rates", "audit")
REPORTS = ("--emit-llvm", "--emit-asm", "--opt-report")
BAD = "E_LINK_ARTIFACT"
OPTION = "E_LLVM_OPTION"
COLLISION = "E_OUTPUT_COLLISION"
TOTAL = "ebi_4_shop_total_1"
SQUARE = "ebi_4_shop_square_1"
BASE = "ebi_5_rates_base_1"
PRODUCT = "ebi_5_rates_square_1"
ESTIMATE = "ebi_5_audit_estimate_1"
EXPORTS = {"shop": {TOTAL, SQUARE}, "rates": {BASE, PRODUCT}, "audit": {ESTIMATE}}
EDGES = {TOTAL: BASE, SQUARE: PRODUCT, ESTIMATE: TOTAL}
OWNER = {symbol: mod for mod, names in EXPORTS.items() for symbol in names}


def run(*args, error=None):
    proc = subprocess.run(args, capture_output=True, text=True, timeout=120,
                          env={**os.environ, "DEBUGINFOD_URLS": ""})
    check(proc.returncode == int(error is not None) and (not error or error in proc.stderr)
          and not re.search(r"Sanitizer|runtime error:|internal error|LLVM ERROR", proc.stderr),
          (args, proc.returncode, proc.stdout[-500:], proc.stderr[-1200:]))
    return proc.stdout


def digest(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def group_hash(metadata):
    encoded = json.dumps(metadata, sort_keys=True, separators=(",", ":")).encode()
    return hashlib.sha256(encoded).hexdigest()


def snapshot(folder):
    if not folder.exists():
        return {}
    state = {}
    for p in (folder, *folder.rglob("*")):
        info = p.lstat()
        data = os.readlink(p) if p.is_symlink() else digest(p) if p.is_file() else None
        state[p.relative_to(folder)] = info.st_ino, info.st_mtime_ns, info.st_mode, data
    return state


def build(dest, sources, flags, *, verify=False, error=None, action="build"):
    if verify or error:
        before = snapshot(dest)
    check_only = ["--verify-only"] if verify else []
    output = run(EBI, action, *sources, "-o", dest, *flags, *check_only, error=error)
    if verify or error:
        check(snapshot(dest) == before, ("changed publication", sources, flags, error))
    if verify and not error:
        check(output.startswith(f"verified LTO batch {sources[0].stem} (read-only"), output)
    else:
        check("verified LTO batch" not in output, output)


def calls(ir, module):
    # Disassemble each real input. The ordinary IR can legally contain
    # private definitions from other modules, unlike the LTO input.
    bodies = dict(re.findall(r"^define [^\n@]+@(ebi_\w+)\([^\n]*\{\n(.*?)^\}", ir, re.M | re.S))
    check(bodies.keys() == EXPORTS[module], (module, bodies.keys()))
    imported = {EDGES[name] for name in bodies if name in EDGES}
    declarations = set(re.findall(r"^declare [^\n@]+@(ebi_\w+)\(", ir, re.M))
    check(declarations == imported, (module, declarations))
    for symbol in bodies.keys() | imported:
        arg = "float" if symbol in (SQUARE, PRODUCT) else "i16"
        signature = re.search(rf"^(?:define|declare) (.*\b)?i32 @{symbol}\(ptr\b[^\n,]*, {arg}\b",
                              ir, re.M)
        check(signature and not re.search(r"\b(internal|private|fastcc|coldcc)\b", signature[0]),
              (module, symbol))
    for caller, body in bodies.items():
        targets = re.findall(r"\bcall\b[^\n@]*@(ebi_\w+)\(", body)
        check(targets == ([EDGES[caller]] if caller in EDGES else []), (module, caller, targets))


def reports(dest, sources, mode, flags):
    modules = [path.stem for path in sources]
    entry = modules[0]
    inputs = {mod + ".lto.bc" for mod in modules}
    outputs = {mod + ".lto.obj" for mod in (modules if mode == "thin" else [entry])}
    files = inputs | outputs
    check({p.name for p in dest.glob("*.lto.*")} == files, dest)
    hashes = {name: digest(dest / name) for name in files}
    imports = sorted((mod, OWNER[EDGES[fn]], EDGES[fn]) for mod in modules
                     for fn in EXPORTS[mod] if fn in EDGES)
    metadata = batch = None
    for mod in modules:
        abi = json.loads((dest / f"{mod}.abi.json").read_text())
        symbols = {e["symbol"] for e in abi["entries"] if e["visibility"] == "external"}
        check(symbols == EXPORTS[mod] and abi["cpu"] == "x86-64", abi["entries"])
        check(abi["optimization"] == (3 if "-O3" in flags else 2), abi["optimization"])
        check(abi["variant_options"]["inline"] == ("--no-inline" not in flags), mod)
        if metadata is None:
            metadata, batch = abi["lto"], abi["linked_batch"]
            check(batch["entry"] == entry and sorted(batch["modules"]) == sorted(modules)
                  and group_hash(metadata) == batch["link_sha256"], batch)
            check(re.fullmatch("[0-9a-f]{64}", metadata["link_inputs_sha256"]), metadata)
            check(metadata["mode"] == mode and metadata["entry"] == entry, metadata)
            check(sorted(metadata["inputs"]) == sorted(inputs)
                  and sorted(metadata["objects"]) == sorted(outputs), metadata)
            check(metadata["sha256"] == hashes, metadata)
            check(sorted((r["module"], r["from"], r["symbol"])
                         for r in metadata["imports"]) == imports, metadata)
        check(abi["lto"] == metadata and abi["linked_batch"] == batch, mod)
        for suffix in (".lto.bc", ".lto.obj"):
            check(abi["companion_sha256"].get(suffix) == hashes.get(mod + suffix), (mod, suffix))
        opt = dest / f"{mod}.opt.json"
        if "--opt-report" in flags:
            check(json.loads(opt.read_text())["lto"] == metadata, mod)
        else:
            check(not opt.exists(), mod)
        bc = dest / f"{mod}.lto.bc"
        check(bc.read_bytes().startswith(b"BC\xc0\xde"), bc)
        ir = run(LLVM_DIS, bc, "-o", "-")
        check('target triple = "x86_64-unknown-linux-gnu"' in ir, bc)
        check(f'!"ThinLTO", i32 {int(mode == "thin")}' in ir, bc)
        calls(ir, mod)
    return metadata


def objects(paths, expected, optimized, inline):
    for path in paths:
        data = path.read_bytes()
        # ELF class, byte order, ET_REL and EM_X86_64.
        check(data[:6] == b"\x7fELF\x02\x01" and data[16:20] == b"\x01\x00\x3e\x00", path)
        table = run(OBJDUMP, "-rt", path)
        public = expected if len(paths) == 1 else EXPORTS[path.name.split(".")[0]]
        symbols = re.findall(r"^[\da-f]+ +([gl]) +F\s+\S+\s+[\da-f]+ (\S+)$", table, re.M)
        check(sorted(s for binding, s in symbols if binding == "g") == sorted(public), path)
        private = {s for binding, s in symbols if binding == "l"}
        peers = {EDGES[s] for s in public & EDGES.keys()}
        if optimized:
            check(private.isdisjoint(expected), (path, private))
        elif not inline:
            check(peers <= private, (path, private))
        # Non-inlined ThinLTO inputs must still refer to the peer definition.
        # A local clone with the same spelling would fool a call-name check.
        imports = set(re.findall(r"\*UND\*\s+[\da-f]+ (\S+)$", table, re.M))
        if optimized and not inline and len(paths) > 1:
            targets = set(re.findall(r"R_X86_64_\w+\s+(ebi_\w+)", table))
            check(imports == peers == targets, (path, imports, targets))
        else:
            check(not imports, (path, imports))


def exercise(lib, modules, factor):
    def entry(name, result, arg):
        fn = getattr(lib, name)
        fn.argtypes = (c.POINTER(result), arg)
        fn.restype = c.c_uint32
        check(fn(None, 1) == 2, (name, "null result"))
        return fn

    for name, width in ((BASE, c.c_uint32), (TOTAL, c.c_uint64), (ESTIMATE, c.c_uint64)):
        if name == ESTIMATE and "audit" not in modules:
            continue
        call = entry(name, width, c.c_uint16)
        for count in (0, 1, 31, 257, 4095, 65535):
            result = width(0)
            base = factor * count + 7
            expected = {BASE: base, TOTAL: base + 5, ESTIMATE: (base + 5) // 2}
            check(call(c.byref(result), count) == 0 and result.value == expected[name],
                  (name, count, result.value))
    for name in (SQUARE, PRODUCT):
        call = entry(name, c.c_float, c.c_float)
        for number in (1.25, -3.125, -0.0, 2**-64):
            out = c.c_float(-7)
            rounded = c.c_float(number * number)
            check(call(c.byref(out), number) == 0 and bytes(out) == bytes(rounded),
                  (name, number, out.value))
        for number, status in ((float("inf"), 6), (float("nan"), 6), (2**100, 1)):
            out = c.c_float(-7)
            check(call(c.byref(out), number) == status and out.value == -7, (name, number))


def link(image, paths, modules, factor, *, optimized=False, inline=True):
    public = set().union(*(EXPORTS[mod] for mod in modules))
    objects(paths, public, optimized, inline)
    # The host linker consumes the generated ELF objects with its own LTO
    # disabled. It must not supply any missing Ebi definitions or helpers.
    run(CXX, "-shared", "-nostdlib", "-fno-lto", "-Wl,--no-undefined", "-Wl,-z,now",
        *paths, "-o", image)
    code, exports = disassemble(OBJDUMP, image)
    check(exports == public, (image, exports))
    if optimized:
        for caller in public & EDGES.keys():
            transfers = [args for _, op, args in code[caller] if op.startswith("call")
                         or op == "jmp" and re.search(r"<ebi_\w+(?:@plt)?>", args)]
            cross = any("<" + EDGES[caller] in args for args in transfers)
            check(not transfers if inline else cross, (image, caller, transfers))
    lib = c.CDLL(str(image))
    exercise(lib, modules, factor)
    return lib


def matrix(work, sources):
    for level in ("-O2", "-O3"):
        for inline in (True, False):
            case = level[1:] + ("-inline" if inline else "-calls")
            flags = (level, *REPORTS) + (() if inline else ("--no-inline",))
            plain = work / (case + "-ordinary")
            build(plain, sources, flags)
            ordinary = [plain / f"{m}.o" for m in MODULES]
            link(plain.with_suffix(".so"), ordinary, MODULES, 3, inline=inline)
            for mode in ("thin", "full"):
                dest = work / (case + "-" + mode)
                options = (*flags, "--lto", mode)
                build(dest, sources, options)
                report = reports(dest, sources, mode, options)
                build(dest, sources, options, verify=True)
                for obj in ordinary:
                    check(obj.read_bytes() == (dest / obj.name).read_bytes(), (dest, obj))
                link(dest.with_suffix(".so"), [dest / f for f in report["objects"]], MODULES, 3,
                     optimized=True, inline=inline)
            print(case, "ordinary, ThinLTO and full LTO passed", flush=True)


def options(work, dest, sources):
    thin = ("--lto", "thin")
    _, rates, _ = sources
    build(dest, sources, ("--lto",), error="missing value for --lto")
    build(dest, sources, (*thin, *thin), error="duplicate option --lto")
    build(dest, sources, thin, error="--lto requires build", action="check")
    build(dest, sources, ("--lto", "partial"), error=OPTION)
    build(dest, (rates,), thin, error=OPTION)
    for extra in (("-O0",), ("-O1",), ("--cpu", "native"), ("--cpu", "dispatch"),
                  ("--link-runtime", dest / "rates.o"), ("--host-integer", "ext:pos/0")):
        build(dest, sources, (*thin, *extra), error=OPTION)
    for name in MODULES:
        member = work / "single" / f"{name}.ebi"
        member.parent.mkdir(exist_ok=True)
        member.write_text(f"-module({name}).\n-export([id/1]).\n-spec id(u8()) -> u8().\n"
                          "id(X) -> X.\n")
        build(dest, (member,), (), error=COLLISION)
    if os.environ.get("EBI_TEST_RUNTIME") == "1":
        build(dest, (*sources, DATA.parent / "llvm_inputs" / "owned.ebi"), thin, error=OPTION)
    original = rates.read_text()
    rates.write_text(original.replace("-spec base", "-native([base/1]).\n-spec base"))
    build(dest, sources, thin, error=OPTION)
    rates.write_text(original)

    caller = work / "buyer.ebi"
    peer = work / "peer.ebi"
    for body, export, result, value in (
            ("N", "-export", "u16()", "N"),
            ("case N - N > 1 of true -> peer:cost(N); false -> N end", "-export", "u16()", "N"),
            ("peer:cost(N)", "-export_ebi", "u16()", "N"),
            ("{A, _} = peer:cost(N), A", "-export", "{u16(), u16()}", "{N, N}")):
        caller.write_text(f"""-module(buyer).
-export([buy/1]).
-spec buy(u16()) -> u16().
buy(N) -> {body}.
""")
        peer.write_text(f"""-module(peer).
{export}([cost/1]).
-export([other/0]).
-spec cost(u16()) -> {result}.
cost(N) -> {value}.
-spec other() -> u16().
other() -> 3.
""")
        # Each pair builds normally. A missing or folded-away call, a
        # checked-only target and an aggregate result cannot support LTO.
        pair = caller, peer
        build(work / "controls", pair, ())
        build(dest, pair, thin, error=OPTION)


def replay(work, dest, sources, flags):
    # Exercise the same content under every option mismatch while the
    # published objects still form a working group.
    build(work / "absent", sources, flags, verify=True, error=BAD)
    for changed in ((*flags, "--no-inline"), (*flags, "-O3"), ("--lto", "full", *REPORTS),
                    *(tuple(f for f in flags if f != drop) for drop in REPORTS)):
        build(dest, sources, changed, verify=True, error=BAD)
    build(dest, sources[:2], flags, verify=True, error=BAD)
    current = {file: file.read_bytes() for file in dest.iterdir()}
    for name in ("rates.lto.bc", "audit.lto.obj", "shop.o", "audit.abi.json",
                 "rates.opt.json", "shop.s", "audit.ll", "shop.before.ll"):
        file = dest / name
        file.unlink()
        build(dest, sources, flags, verify=True, error=BAD)
        file.write_bytes(current[file] + b"changed\n")
        build(dest, sources, flags, verify=True, error=BAD)
        if ".lto." in name:
            build(dest, sources, REPORTS, error=COLLISION)
        file.write_bytes(current[file])

    external = work / "copy.bc"
    original = dest / "shop.lto.bc"
    original.rename(external)
    original.symlink_to(external)
    build(dest, sources, flags, verify=True, error=BAD)
    original.unlink()
    external.rename(original)

    # Even a self-consistent set of reports cannot authorize substituting an
    # separately built, ABI-compatible caller. Refresh every affected digest.
    # Plain O2 and inlined ThinLTO can produce identical leaf bodies, so use
    # a real O0 caller with private callee copies as the replacement.
    control = work / "foreign"
    build(control, sources, ("-O0", "--no-inline"))
    changed = dest / "shop.lto.obj"
    replacement = (control / "shop.o").read_bytes()
    check(current[changed] != replacement, "expected distinct object encodings")
    changed.write_bytes(replacement)
    for mod in MODULES:
        abi, opt = (dest / f"{mod}.{ext}.json" for ext in ("abi", "opt"))
        info, summary = json.loads(current[abi]), json.loads(current[opt])
        info["lto"]["sha256"][changed.name] = digest(changed)
        info["linked_batch"]["link_sha256"] = group_hash(info["lto"])
        summary["lto"] = info["lto"]
        opt.write_text(json.dumps(summary, indent=2) + "\n")
        info["companion_sha256"][".opt.json"] = digest(opt)
        if mod == "shop":
            info["companion_sha256"][".lto.obj"] = digest(changed)
        abi.write_text(json.dumps(info, indent=2) + "\n")
    build(dest, sources, flags, verify=True, error=BAD)
    for file, data in current.items():
        file.write_bytes(data)
    build(dest, sources, flags, verify=True)


def replacements(work, sources):
    dest = work / "published"
    thin = ("--lto", "thin", *REPORTS)
    full = ("--lto", "full", *REPORTS)
    build(dest, sources, thin)
    initial = reports(dest, sources, "thin", thin)
    old = link(work / "old.so", [dest / name for name in initial["objects"]], MODULES, 3,
               optimized=True)
    options(work, dest, sources)
    replay(work, dest, sources, thin)
    # A source-only difference must invalidate verification even when the
    # optimized program and the exported interface are unchanged.
    rates = sources[1]
    previous = rates.read_text()
    rates.write_text(previous + "\n%% Same arithmetic, different source.\n")
    build(dest, sources, thin, verify=True, error=BAD)
    rates.write_text(previous.replace("Units * 3", "Units * 11"))
    build(dest, sources, thin, verify=True, error=BAD)
    build(dest, (rates,), (), error=COLLISION)
    build(dest, sources[:2], full, error=COLLISION)
    build(dest, sources, thin)
    fresh = reports(dest, sources, "thin", thin)
    check(fresh["link_inputs_sha256"] != initial["link_inputs_sha256"], fresh)
    for name in fresh["objects"]:
        check(fresh["sha256"][name] != initial["sha256"][name], name)
    link(work / "new.so", [dest / name for name in fresh["objects"]], MODULES, 11,
         optimized=True)
    # An already linked caller retains its original arithmetic.
    exercise(old, MODULES, 3)
    build(dest, sources, full)
    merged = reports(dest, sources, "full", full)
    link(work / "merged.so", [dest / name for name in merged["objects"]], MODULES, 11,
         optimized=True)
    build(dest, sources, full, verify=True)
    build(dest, (rates,), (), error=COLLISION)
    merged_object = dest / merged["objects"][0]
    saved = merged_object.read_bytes()
    merged_object.unlink()
    build(dest, sources, full, verify=True, error=BAD)
    merged_object.write_bytes(saved)
    build(dest, sources, REPORTS)
    check(not list(dest.glob("*.lto.*")), dest)
    for mod in MODULES:
        for ext in ("abi", "opt"):
            info = json.loads((dest / f"{mod}.{ext}.json").read_text())
            check("lto" not in info and "linked_batch" not in info, (mod, ext))
    link(work / "restored.so", [dest / f"{m}.o" for m in MODULES], MODULES, 11)
    exercise(old, MODULES, 3)
    # A different entry owns the sole full object in a minimal two-member
    # group, even when that entry happens to be the callee.
    pair = sources[1], sources[0]
    build(dest, pair, ("--lto", "full"))
    report = reports(dest, pair, "full", ())
    link(work / "pair.so", [dest / name for name in report["objects"]], ("rates", "shop"), 11,
         optimized=True)
    build(dest, pair, ("--lto", "full"), verify=True)
    print("LTO verification, rejection, replacement, mode changes and rollback passed")


if __name__ == "__main__":
    EBI, CXX, OBJDUMP, LLVM_DIS = sys.argv[1:]
    with TemporaryDirectory(prefix="ebi-lto-") as directory:
        root = Path(directory)
        inputs = tuple(root / f"{name}.ebi" for name in MODULES)
        for source in inputs:
            shutil.copyfile(DATA / source.name, source)
        matrix(root, inputs)
        replacements(root, inputs)
