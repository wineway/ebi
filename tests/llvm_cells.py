"""TH4. Verify emitted typed-cell objects and run them against native runtimes."""

from pathlib import Path
import json
import re
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory

EBI, PROBE, CXX, OBJDUMP, RT, FAULTS = (Path(p).absolute() for p in sys.argv[1:7])
SANITIZE = sys.argv[7].lower() in {"1", "true", "on"}
LINK = shlex.split(" ".join(sys.argv[8:]))
CASES = Path(__file__).resolve().parent / "heap_updates"
ROOT = CASES.parents[1]
MODULES = ["typed_counter", "typed_move", "typed_sample", "typed_native"]


def run(*args, reject=None):
    p = subprocess.run(args, cwd=root, text=True, capture_output=True, timeout=90)
    if p.returncode != int(reject is not None) or (reject and reject not in p.stderr):
        raise AssertionError((args, p.returncode, p.stdout[-400:], p.stderr[:1500]))
    return p.stdout.strip()


def artifacts(path):
    return {k.relative_to(path): k.read_bytes() for k in path.rglob("*") if k.is_file()}


def reject_joins():
    source = root / "mixed.ebi"
    header = """-module(mixed).
-export([test/2]).
-record(left,{a::u32()}).
-layout(left,native).
-record(right,{a::u32()}).
-layout(right,native).
-spec test(boolean(), u32()) -> boolean().
test(B,A) -> """
    source.write_text(header + "X=case B of true -> A; false -> false end, is_integer(X).\n")
    run(EBI, "build", source, "--backend", "llvm", "-o", root / "unsupported",
        reject="E_LLVM_UNSUPPORTED: llvm/linux-x86_64 incompatible scalar selection")
    # The corresponding positive joins now run under llvm_record_paths.
    for body in (
            "{ok,C}=ebi_heap:alloc(A), X=case B of true -> ebi_heap:take(C); "
            "false -> ebi_heap:load(C) end, ebi_heap:load(C) =:= X",
            "{ok,C}=ebi_heap:alloc(A), {ok,D}=ebi_heap:alloc(A), "
            "X=case B of true -> C; false -> D end, ebi_heap:take(X), ebi_heap:load(C) =:= A"):
        source.write_text(header + body + ".\n")
        run(EBI, "build", source, "-o", root / "invalid", reject="E_USE_AFTER_MOVE")

    # Distinct tags can be projected after a join. They cannot be
    # substituted for one another in a cell of a single record type.
    source.write_text(header + """{ok,C}=ebi_heap:alloc(#left{a=A}),
    X=case B of true -> #left{a=A}; false -> #right{a=A} end,
    ok=ebi_heap:store(C,X), ok=ebi_heap:free(C), true.
""")
    run(EBI, "build", source, "-o", root / "unsupported",
        reject="E_HEAP_STORAGE: record does not have the declared cell layout")


def selections(level):
    dest = root / f"selection-{level}"
    run(EBI, "build", CASES / "cell_select.ebi", "--backend", "llvm", "--emit-llvm",
        "--allocation-report", "--opt-report", f"-O{level}", "-o", dest)
    expected = "{1,41,255,4294967295,19,17,9,255,-1,255,12,30}"
    abi = json.loads((dest / "cell_select.abi.json").read_bytes())
    before = (dest / "cell_select.before.ll").read_text()
    # Only one copy of every effect after the selection, even at -O0.
    for fn, loads, stores in (("guarded_3", 1, 2), ("ordered_2", 1, 2),
                              ("conditional_2", 2, 2),
                              ("record_1", 1, 1), ("nested_2", 0, 1)):
        body = before.split("@ebi_11_cell_select_" + fn + "(", 1)[1].split("\n}", 1)[0]
        assert body.count("@ebi_rt_v1_cell_alloc(") == body.count("@ebi_rt_v1_cell_take(") == 1
        assert body.count("@ebi_rt_v1_cell_load(") == loads
        assert body.count("@ebi_rt_v1_cell_store(") == stores
    assert "phi i9" in before  # -1 and the full unsigned byte domain
    args = ["-fsanitize=address,undefined"] if SANITIZE else []
    wrappers = ["-Wl,--wrap=ebi_rt_v1_" + name for name in
                ("cell_alloc", "cell_load", "cell_store", "cell_take", "cell_free", "drop")]
    for runtime, flags in ((RT, []), (FAULTS, ["-DEBI_RT_TESTING"])):
        driver = root / "select.o"
        exe = dest / "run-select"
        run(CXX, "-std=c++20", "-O2", *args, *flags, f"-DREASON_ENOMEM={abi['atoms']['enomem']}",
            "-I", ROOT / "src/runtime", "-pthread", "-c", CASES / "cell_select_native.cpp",
            "-o", driver)
        run(CXX, *args, driver, dest / "cell_select.o", *wrappers, runtime, "-pthread", *LINK,
            "-o", exe)
        assert run(exe) == expected
    print(f"-O{level} case, if and conditional selections, effects and cleanup passed")


def payloads(level):
    dest = root / f"payloads-{level}"
    module = "cell_payloads"
    run(EBI, "build", CASES / f"{module}.ebi", "--backend", "llvm", "--emit-interface",
        "--layout-report", "--emit-llvm", f"-O{level}", "-o", dest)
    abi = json.loads((dest / f"{module}.abi.json").read_bytes())
    interface = (dest / f"{module}.ebii").read_text()
    assert abi["abi"].endswith("+resources-v1+cells-v2")
    assert json.loads((dest / f"{module}.layout.json").read_bytes())["cells"] == abi["cells"]
    assert 'constraint 1" parameter="T" abi=cells-v2' in interface
    cells = abi["cells"]
    before = (dest / f"{module}.before.ll").read_text()
    descriptors = re.findall(r"^@cell\.layout(?:\.\d+)? = ", before, re.M)
    assert len(descriptors) == len({(c["identity"], c["shape"]) for c in cells})
    for cell in cells:
        assert cell["abi"] == 2 and cell["logical_bytes"] == cell["payload"]["bytes"]
    formats = {"u8": "1", "u16": "2", "u32": "4", "u64": "8", "u128": "Q", "usize": "S",
               "i8": "b", "i16": "h", "i32": "i", "i64": "l", "i128": "q", "isize": "s",
               "f32": "f", "f64": "d"}

    def instance(identity, shape, width, count=None):
        sites = [cell for cell in cells if cell["identity"] == identity]
        assert {s["operation"] for s in sites} == {"alloc", "load", "store", "take", "free"}
        for site in sites:
            payload = site["payload"]
            assert site["shape"] == shape and payload["alignment"] == width, site
            assert site["logical_bytes"] == (width if count is None else count * width), site
            if count is not None:
                assert payload["stride"] == width and payload["length"] == count, site

    for name, shape in formats.items():
        width = 8 if name.endswith("size") else int(name[1:]) // 8
        instance(name, shape, width)
        assert (f'cell_payloads:pair_{name}/2 call 1 cell_payloads:forward/2 constraint 1" '
                f'identity={name} shape="{shape}" bytes={width} align={width} ') in interface
    assert 'cell_payloads:via_ref/2 call 1 cell_payloads:forward/2 constraint 1" identity=i64' in interface
    for caller, count, name, width in (("floats", 3, "f32", 4), ("wide", 2, "i128", 16)):
        identity = f"array.{count}.{len(name)}_{name}"
        shape = f"[{count}:{formats[name]}]"
        assert (f'cell_payloads:{caller}/2 call 1 cell_payloads:replace_all/2 constraint 1" '
                f'identity={identity} shape="{shape}" bytes={width * count} align={width} ') in interface
        instance(identity, shape, width, count)
    for site, count in enumerate((0, 3), 1):
        assert (f'cell_payloads:by_length/2 call {site} cell_payloads:words/1 constraint 1" '
                f'identity=array.{count}.3_u32 shape="[{count}:4]" bytes={4 * count} ') in interface
    assert 'cell_payloads:prepare/2 result.1.2" parameter="ebi:array(ebi:succ(N), T)"' in interface
    assert ('cell_payloads:indexed/2 call 1 cell_payloads:prepare/2 constraint 1" '
            'identity=array.3.3_u32 shape="[3:4]" bytes=12 align=4 ') in interface
    if level == 2:
        runtime = run(EBI, "check", CASES / f"{module}.ebi", "--no-partial-specialization",
                      "--no-normalization-cache", "--dump-runtime",
                      "--require-interface", dest / f"{module}.ebii")
        assert "function cell_payloads:indexed/2 (ebi:array(2, ebi:u32()), ebi:array(3, ebi:u32()))" in runtime
        assert "function cell_payloads:read_last/1 (ebi:unique(ebi_heap:cell(ebi:array(3, ebi:u32()))))" in runtime

    def layout(shape):
        sites = [cell for cell in cells if cell["shape"] == shape]
        assert len({s["identity"] for s in sites}) == 1, sites
        return sites[0]["payload"]

    packet = layout("(8((14)2))")
    assert packet["bytes"] == 24 and packet["offsets"] == [0, 8] and packet["tag"] == "packet"
    body = packet["fields"][1]["layout"]
    entry = body["fields"][0]["layout"]
    assert body["offsets"] == [0, 8] and entry["offsets"] == [0, 4] and entry["tag"] == "entry"
    assert layout("(h(8h))")["offsets"] == [0, 8]
    choice = layout("{()([3:4])(14)()()}")
    assert (choice["tag_bits"], choice["payload_offset"], choice["bytes"]) == (8, 4, 16)
    assert [(c["tag"], c["tuple"]) for c in choice["constructors"]] == [
        ("none", False), ("some", True), ("entry", True), ("done", True), ("", False)]
    assert choice["constructors"][2]["layout"] == entry
    array = choice["constructors"][1]["layout"]["fields"][0]["layout"]
    assert array == layout("[3:4]") and array["stride"] == 4 and array["length"] == 3
    assert layout("[0:4]")["bytes"] == layout("()")["bytes"] == 0
    assert layout("([3:4])")["fields"][0]["layout"] == array
    assert layout("(1[20:8])")["bytes"] == 168
    for shape, tags, size in (("{({()()})()}", ["error", "ok"], 2),
                              ("{(4)({()()})}", ["ok", "error"], 8)):
        status = layout(shape)
        assert status["bytes"] == size
        assert [arm["tag"] for arm in status["constructors"]] == tags
    flags = ["-fsanitize=address,undefined"] if SANITIZE else []
    for runtime, extra in ((RT, []), (FAULTS, ["-DEBI_RT_TESTING"])):
        driver = root / (runtime.stem + "-payloads.o")
        if not driver.exists():
            run(CXX, "-std=c++20", "-O2", *flags, *extra, "-I", ROOT / "src/runtime",
                "-c", CASES / "cell_payloads_native.cpp", "-o", driver)
        exe = dest / "run-payloads"
        run(CXX, *flags, driver, dest / f"{module}.o", runtime, "-pthread", *LINK, "-o", exe)
        assert run(exe) == "PASS cell payloads"
    print(f"-O{level} machine formats, generic calls, products, tags, arrays and cleanup passed")


def tamper(level):
    source = CASES / "typed_sample.ebi"
    batch = root / f"probe-{level}"
    opt = f"-O{level}"
    run(PROBE, source, batch, opt)
    obj = batch / "typed_sample.o"
    bits = obj.read_bytes()
    report = json.loads((batch / "typed_sample.abi.json").read_text())
    identity = report["cells"][0]["identity"]
    changed = identity[:-2] + "75"
    assert identity != changed and identity.encode() in bits
    run(PROBE, source, batch, opt, "--verify-only")
    # Same exported symbol and signatures. Alter the last field name and a
    # same-length typed import while leaving every report untouched.
    for old, new in ((identity, changed), ("ebi_rt_v1_cell_take", "ebi_rt_v1_cell_load")):
        assert old.encode() in bits
        obj.write_bytes(bits.replace(old.encode(), new.encode()))
        run(PROBE, source, batch, opt, "--verify-only", reject="E_CELL_ARTIFACT:")
    obj.write_bytes(bits)
    path = batch / "typed_sample.before.ll"
    ir = path.read_text()
    run(PROBE, source, path, opt, "--verify-cell-ir")
    for pattern, replacement in [
            ("i32 2, i32 4, i64 8", "i32 1, i32 4, i64 8"),
            ("i32 2, i32 4, i64 8", "i32 2, i32 1, i64 8"),
            ("i32 2, i32 4, i64 8", "i32 2, i32 4, i64 5"),
            (r'c"\(14\)', 'c"(41)'),
            (re.escape(identity), changed),
            (r"call i32 @ebi_rt_v1_cell_take", "call i32 @ebi_rt_v1_cell_load"),
            (r", !ebi\.cell !\d+", "")]:
        altered = re.sub(pattern, replacement, ir, count=1)
        assert ir != altered, pattern
        path.write_text(altered)
        run(PROBE, source, path, opt, "--verify-cell-ir", reject="E_CELL_ARTIFACT:")
    print(opt, "modified descriptor, site identity and ELF rejected")


def tamper_expansion():
    source = ROOT / "tests" / "record_moves" / "payload.ebi"
    batch = root / "expansion"
    run(PROBE, source, batch, "-O2")
    path = batch / "payload.before.ll"
    ir = path.read_text()
    run(PROBE, source, path, "-O2", "--verify-cell-ir")
    sites = re.findall(r"(!ebi\.cell !\d+), (!ebi\.cell\.path !\d+)", ir)
    op, first = sites[0]
    other = next(trace for operation, trace in sites if operation == op and trace != first)
    # Identical operation, source value ID and layout. The second site
    # belongs to a different checked invocation.
    for edited in (ir.replace(", " + first, "", 1), ir.replace(first, other, 1)):
        path.write_text(edited)
        run(PROBE, source, path, "-O2", "--verify-cell-ir", reject="E_CELL_ARTIFACT:")


def tamper_cleanup(level):
    source = CASES / "typed_native.ebi"
    batch = root / f"cleanup-{level}"
    opt = f"-O{level}"
    run(PROBE, source, batch, opt)
    path = batch / "typed_native.before.ll"
    ir = path.read_text()
    run(PROBE, source, path, opt, "--verify-cell-ir")
    body = ir.split("define i32 @ebi_12_typed_native_guarded_2(", 1)[1].split("\n}", 1)[0]
    frees = re.findall(r"^  %\d+ = (call i32 @ebi_rt_v1_cell_free\([^\n]+)", body, re.MULTILINE)
    assert len(frees) >= 2 and len({line.split("!ebi.cell ")[1] for line in frees}) == 1, body
    call = frees[0]
    # Leave unrelated exits, operation IDs and the reports intact. The
    # edited module must be valid LLVM, then fail the independent audit.
    for edit, reason in [
            ("add i32 0, 0", "exit skips after"),
            (re.sub(r"i64 %[\w.]+", "i64 0", call), "wrong owner in after"),
            (call + "\n  %duplicate = " + call, "changed cell operation"),
            (call + "\n  br label %again\nagain:\n  %duplicate = " + call,
             "repeated cell operation")]:
        assert edit != call
        path.write_text(ir.replace(call, edit, 1))
        run(PROBE, source, path, opt, "--verify-cell-ir", reject="E_CELL_ARTIFACT: " + reason)
    print(opt, "missing, misdirected and duplicate cell releases rejected")


def execute(level):
    dest = root / f"O{level}"
    modules = [CASES / (m + ".ebi") for m in MODULES]
    client = root / "client.ebi"
    client.write_bytes((CASES / "client.ebi").read_bytes())
    interface = root / "provider/cell_owner.ebii"
    if not interface.is_file():
        run(EBI, "build", CASES / "cell_owner.ebi", "--backend", "llvm", "--emit-interface",
            "-o", interface.parent)
    run(EBI, "build", *modules, client, interface, "--backend", "llvm", "--emit-llvm", "--emit-interface",
        "--layout-report", "--opt-report", "--allocation-report", f"-O{level}", "-o", dest)
    assert (dest / "typed_counter.ebii").is_file()
    for name in ("client", "cell_owner", *MODULES):
        assert (dest / f"{name}.o").is_file()
    for module in MODULES:
        abi = json.loads((dest / (module + ".abi.json")).read_bytes())
        assert abi["abi"].endswith("+resources-v1+cells-v2"), abi["abi"]
        assert abi["stage"] == "relocatable ELF"
        assert "reproduced ELF, runtime unbound" in abi["cell_validation"]
        selected = [s for s in abi["cells"] if f"_{module}_" in s["function"]]
        assert selected and all(s["value_id"] and s["abi"] == 2 for s in selected)
        for suffix in ("layout", "allocation", "opt"):
            report = json.loads((dest / f"{module}.{suffix}.json").read_bytes())
            assert report["cells"] == abi["cells"]
        if module == "typed_sample":
            assert all(s["logical_bytes"] == 8 and s["shape"] == "(14)" and
                       s["payload"]["offsets"] == [0,4] and s["identity"].startswith("record.")
                       for s in selected)
        if module in ("typed_move", "typed_counter"):
            assert all(s["logical_bytes"] == 4 and s["shape"] == "4" and
                       s["identity"] == "u32" for s in selected)
        imports = {name for name in abi["runtime_imports"] if "_cell_" in name}
        expect = {"ebi_rt_v1_cell_" + op for op in ("alloc", "load", "store", "take")}
        assert expect <= imports
        if module == "typed_native":
            assert "ebi_rt_v1_cell_free" in imports
        before, after = [(dest / (module + ext)).read_text() for ext in (".before.ll", ".ll")]
        asm = run(OBJDUMP, "-dr", dest / (module + ".o"))
        for name in imports:
            assert name in before and name in after and name in asm, name
        assert "inttoptr" not in before
    reasons = [f"-DREASON_{key.upper()}={abi['atoms'][key]}"
               for key in ("enomem", "system_limit", "bounds")]
    for runtime, extra in ((RT, []), (FAULTS, ["-DEBI_RT_TESTING"])):
        args = ["-fsanitize=address,undefined"] if SANITIZE else []
        exe = dest / "run-cells"
        driver = root / "driver.o"
        run(CXX, "-std=c++20", "-O2", *args, *reasons, *extra, "-I", ROOT / "src/runtime",
            "-pthread", "-c", CASES / "native.cpp", "-o", driver)
        run(CXX, *args, driver, *sorted(dest.glob("*.o")), runtime, "-pthread", *LINK, "-o", exe)
        assert run(exe) == "ok"
    # A rejected operation or stale interface cannot replace any part of a batch.
    if level == 2:
        saved = artifacts(dest)
        source = root / "typed_counter.ebi"
        source.write_text(modules[0].read_text().replace(
            "swap(41, 42).", "Pid = self(), Pid ! {step, 1}, swap(41, 42)."))
        run(EBI, "build", source, "--backend", "llvm", "--emit-interface", "--emit-llvm",
            "--allocation-report", "-o", dest, reject="E_LLVM_UNSUPPORTED")
        assert artifacts(dest) == saved
        bad = root / "changed.ebii"
        bad.write_text(interface.read_text().replace("abi=cells-v2", "abi=cells-v1"))
        run(EBI, "build", *modules, client, bad, "--backend", "llvm", "--emit-interface",
            "--allocation-report", "-o", dest, reject="E_INTERFACE_CONTRACT")
        assert artifacts(dest) == saved
    print(f"-O{level} production, injected failures, typed layouts and ELF passed")


with TemporaryDirectory(prefix="ebi-cells-") as tmp:
    root = Path(tmp)
    reject_joins()
    tamper_expansion()
    for level in range(4):
        execute(level)
        tamper(level)
        tamper_cleanup(level)
        selections(level)
        payloads(level)
