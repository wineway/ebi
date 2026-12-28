"""Link the actual Ebi objects, then check the controlled ABI against pinned vectors."""

import argparse
import ctypes as c
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "benchmarks" / "ebi"
sys.path[0] = str(ROOT / "benchmarks")
from verify import digest, generate_fixtures, serialize
from native.controls import check_boundaries, checked_order
from native.measure import compare

parser = argparse.ArgumentParser(description=__doc__)
for argument in ("ebi", "cxx", "probe", "objdump"):
    parser.add_argument(argument, type=lambda p: Path(p).absolute())
parser.add_argument("--proofs-only", action="store_true",
                    help="exercise Rocq, erasure, publication and dependent entry guards")
CLI = parser.parse_args()
EBI, CXX, PROBE, OBJDUMP = CLI.ebi, CLI.cxx, CLI.probe, CLI.objdump
CHECK = EBI.parent / ("aot-proof-evidence" if CLI.proofs_only else "aot-evidence")
CHECK.mkdir(exist_ok=True)
OPTIONS = ["--emit-llvm", "--emit-asm", "--layout-report", "--allocation-report", "--opt-report"]
CXXFLAGS = ["-std=c++20", "-O3", "-fno-fast-math", "-ffp-contract=off",
            "-march=x86-64", "-fno-lto"]
COMMANDS = []


def run(*args, error=None, stdin="", env=None):
    command = list(map(str, args))
    COMMANDS.append(command)
    p = subprocess.run(command, cwd=CHECK, input=stdin, text=True, timeout=300 if CLI.proofs_only else 90,
                       env={**os.environ, **(env or {})}, capture_output=True)
    if (p.returncode != (1 if error else 0)) or (error and error not in p.stderr):
        raise AssertionError((command, p.returncode, p.stdout[:800], p.stderr[:2000]))
    return p.stdout


def read(path):
    return json.loads(path.read_text())


class Order(c.Structure):
    _fields_ = [("id", c.c_uint64), ("price", c.c_uint64), ("quantity", c.c_uint32),
                ("flags", c.c_uint16), ("side", c.c_uint8)]


class View(c.Structure):
    _fields_ = [("data", c.c_void_p), ("length", c.c_uint64)]


class Native:
    def __init__(self, level):
        out = CHECK / f"O{level}"
        out.mkdir(exist_ok=True)
        reports = {}
        self.artifacts = {}
        objects = []
        for module in ("bench_order", "bench_sum", "bench_f32", "bench_parse"):
            source = SOURCE / f"{module}.ebi"
            directory = out / module
            if module == "bench_parse":
                # Its result borrows from an input. Only the private test target
                # can expose this entry to a controlled, statically linked caller.
                dump = run(PROBE, source, directory, f"-O{level}")
            else:
                dump = run(EBI, "build", source, "--backend", "llvm", *OPTIONS, f"-O{level}",
                           "--dump-core", "--dump-runtime", "-o", directory,
                           env={"EBI_ROCQ": "/missing-rocq", "EBI_ROCQCHK": "/missing-rocqchk"})
            core, marker, runtime = dump.partition("runtime-core entry=")
            assert core and marker and runtime.startswith(module)
            (directory / f"{module}.core").write_text(core)
            (directory / f"{module}.runtime").write_text(marker + runtime)
            ids = {int(value) for value in re.findall(r"\bvalue=(\d+)", runtime)}
            artifacts = self.artifacts[module] = {".ebi": digest(source.read_bytes())}
            for suffix in [".before.ll", ".ll", ".s", ".o", ".abi.json", ".layout.json",
                           ".opt.json", ".allocation.json", ".core", ".runtime"]:
                path = directory / (module + suffix)
                assert path.stat().st_size
                artifacts[suffix] = digest(path.read_bytes())
            report = read(directory / f"{module}.abi.json")
            assert report["optimization"] == level
            assert report["target"] == "x86_64-unknown-linux-gnu"
            assert report["compiler"].startswith("LLVM 21.1.")
            assert report["operations"] and all(op["value_id"] in ids for op in report["operations"])
            assert read(directory / f"{module}.layout.json")["entries"] == report["entries"]
            assert read(directory / f"{module}.opt.json")["after"]
            assert read(directory / f"{module}.allocation.json")["gc_heap_words"] is None
            reports[module] = report
            objects.append(directory / (module + ".o"))

        pages = out / "pages"
        run(CXX, *CXXFLAGS, ROOT / "tests" / "llvm_pages.cpp", *objects, "-o", pages)
        run(pages)
        order = reports["bench_order"]["entries"][0]["parameters"][0]
        self.layout = " ".join(map(str, [order["bytes"], order["alignment"], *order["offsets"]]))
        assert self.layout == "24 8 0 8 16 20 22"
        assert c.sizeof(Order) == order["bytes"] == order["stride"]
        assert c.alignment(Order) == order["alignment"]
        assert [getattr(Order, k).offset for k, _ in Order._fields_] == order["offsets"]
        # Check the typed layout independently of the generated ABI and host.
        core = (out / "bench_order/bench_order.core").read_text().splitlines()
        assert core.count(
            "  bench_order:#order {order, ebi:u64(), ebi:u64(), ebi:u32(), ebi:u16(), ebi:u8()}"
            " on linux-x86_64 size=24 align=8 stride=24 id@0 price@8 quantity@16 flags@20 side@22"
        ) == 1
        parse = reports["bench_parse"]
        assert parse["entries"][0]["visibility"] == "test-hidden"
        self.reasons = {v: k for k, v in parse["atoms"].items()}
        self.status = {v: k for k, v in parse["status"].items()}
        loops = reports["bench_sum"]["loop_versions"]
        optimized = [item for item in loops if item["applied"]]
        if level >= 2:
            assert len(optimized) == 1 and optimized[0]["length_limit"] == 4294967297, loops
            assert optimized[0]["fallback"] == "original checked operations"
        else:
            assert not optimized

        # The shim checks the host FP environment and forwards the one hidden
        # test symbol. It performs no arithmetic, validation or data traversal.
        shim = out / "shim.cpp"
        shim.write_text("""
#include <cfenv>
#include <cstdint>
#include <xmmintrin.h>
extern "C" int valid_fp() {
    return std::fegetround() == FE_TONEAREST && (_mm_getcsr() & 0x8040) == 0;
}
extern "C" unsigned ebi_11_bench_parse_parse_2(void*, const void*, uint64_t, uint64_t);
extern "C" unsigned parse_probe(void* result, const void* bytes, uint64_t count, uint64_t cap) {
    return ebi_11_bench_parse_parse_2(result, bytes, count, cap);
}
""")
        so = out / "kernels.so"
        run(CXX, *CXXFLAGS, "-shared", "-fPIC", "-Wl,--no-undefined", shim, *objects, "-o", so)
        disassembly = run(OBJDUMP, "-d", so)
        (out / "linked.asm").write_text(disassembly)
        assert not re.search(r"\bv?f(n?madd|msub)", disassembly)
        assert re.search(r"\bv?mulss\b", disassembly) and re.search(r"\bv?addss\b", disassembly)
        text = (out / "bench_f32" / "bench_f32.ll").read_text()
        assert "fmul float" in text and "fadd float" in text
        assert not re.search(r"\bf(mul|add) (fast|contract|reassoc|nsz|nnan|ninf)", text)
        self.lib = c.CDLL(str(so))
        assert self.lib.valid_fp()
        self.order = self.lib.ebi_11_bench_order_value_1
        self.order.argtypes = [c.c_void_p, c.POINTER(Order)]
        self.sum = self.lib.ebi_9_bench_sum_sum_1
        self.sum.argtypes = [c.c_void_p, c.c_void_p, c.c_uint64]
        self.dot = self.lib.ebi_9_bench_f32_dot_2
        self.dot.argtypes = [c.c_void_p, c.c_void_p, c.c_uint64, c.c_void_p, c.c_uint64]
        self.parse = self.lib.parse_probe
        self.parse.argtypes = [c.c_void_p, c.c_void_p, c.c_uint64, c.c_uint64]
        self.boundaries()

    def boundaries(self):
        untouched = c.c_uint64(1234)
        assert self.sum(c.byref(untouched), None, 1) == 2 and untouched.value == 1234
        assert self.sum(c.byref(untouched), None, 0) == 0 and untouched.value == 0
        assert self.dot(c.byref(untouched), None, 1, None, 2) == 5
        assert self.dot(c.byref(untouched), None, 1, None, 1) == 2
        assert self.sum(c.byref(untouched), None, 2**62) == 2

    def evaluate(self, case):
        op, *fields = case.line.split()
        data = list(map(int, fields))
        if op == "layout":
            return self.layout
        if op in ("order", "batch"):
            count = data.pop(0) if op == "batch" else 1
            # A batch checksum is only an observation of changing per-order
            # calls. It is not evidence for an Ebi-generated batch loop.
            checksum = 0
            for i in range(count):
                record = checked_order(Order, ("order", *data[5*i:5*i+5]))
                value = (c.c_uint64 * 2)()
                assert self.order(value, c.byref(record)) == 0
                checksum = (checksum + (value[1] << 64) + value[0]) % (1 << 128)
            return f"{checksum >> 64} {checksum % (1 << 64)}"
        if op == "sum":
            n, *items = data
            array = (c.c_uint32 * (n + 1))(0, *items)
            out = c.c_uint64()
            # Start one scalar into the backing array for non-vector alignment.
            assert self.sum(c.byref(out), c.byref(array, 4), n) == 0
            return str(out.value)
        if op == "dot":
            n, m, *items = data
            a = (c.c_uint32 * n)(*items[:n])
            b = (c.c_uint32 * m)(*items[n:])
            bits = c.c_uint32(0xDEADBEEF)
            status = self.dot(c.byref(bits), a, n, b, m)
            if status:
                assert bits.value == 0xDEADBEEF, "failed dot published a value"
                return self.status[status]
            return str(bits.value)
        if op == "parse":
            cap, length, *items = data
            source = (c.c_uint8 * length)(*items)
            frame = View(None, 1234)
            status = self.parse(c.byref(frame), source, length, cap)
            if status:
                assert not frame.data and frame.length == 1234
                return self.reasons[status]
            assert frame.data == c.addressof(source) + 2 and frame.length <= length - 2
            consumed = frame.length + 2
            assert c.string_at(frame.data, frame.length) == bytes(items[2:consumed])
            return f"ok 2 {frame.length} {consumed} {length - consumed}"
        raise AssertionError(op)


def integration():
    # Requiring the LLVM target explicitly must produce the same native release.
    demo = ROOT / "examples" / "demo.ebi"
    default = CHECK / "default"
    explicit = CHECK / "explicit"
    run(EBI, "build", demo, "-o", default)
    run(EBI, "build", demo, "--backend", "llvm", "-o", explicit)

    def files(directory):
        return {p.relative_to(directory): p.read_bytes() for p in directory.rglob("*") if p.is_file()}

    previous = files(default)
    assert {Path("demo.o"), Path("demo.abi.json")} <= previous.keys()
    assert files(explicit) == previous
    so = CHECK / "demo.so"
    run(CXX, "-shared", default / "demo.o", "-o", so)
    result = (c.c_uint64 * 2)()
    assert c.CDLL(str(so)).ebi_4_demo_main_0(result) == 0 and list(result) == [42, 0]
    rejected = CHECK / "rejected.ebi"
    rejected.write_text("""-module(rejected).
-export([main/0]).
-spec main() -> u32().
main() -> Pid = self(), Pid ! {step, 1}, 42.
""")
    run(EBI, "build", demo, rejected, "-o", default, error="E_LLVM_UNSUPPORTED")
    assert files(default) == previous
    run(EBI, "build", demo, "--backend", "llvm", "--lto", "thin", error="E_LLVM_OPTION")
    native = CHECK / "native"
    run(EBI, "build", demo, "--backend", "llvm", "--cpu", "native", "-o", native)
    cpu = read(native / "demo.abi.json")
    assert cpu["cpu"] and "+sse2" in cpu["features"]

    ordinary = CHECK / "ordinary"
    run(EBI, "build", SOURCE / "bench_parse.ebi", "--backend", "llvm", "-o", ordinary)
    meta = read(ordinary / "bench_parse.abi.json")
    assert meta["entries"][0]["visibility"] == "internal"
    assert "ebi_11_bench_parse_parse_2" not in run(OBJDUMP, "-t", ordinary / "bench_parse.o")
    hard = CHECK / "order.ebi"
    text = (SOURCE / "bench_order.ebi").read_text().replace("bench_order", "order")
    hard.write_text(text.replace("-spec", "-check({value/1,[native,zero_alloc]}).\n-spec"))
    certified = CHECK / "certified-order"
    run(EBI, "build", hard, "--backend", "llvm", "-o", certified)
    contract, = read(certified / "order.abi.json")["entry_contracts"]
    assert contract["symbol"] == "ebi_5_order_value_1"
    assert set(contract["requirements"]) == {"native", "zero_alloc"}
    image = CHECK / "order.so"
    run(CXX, "-shared", certified / "order.o", "-o", image)
    value = c.CDLL(str(image)).ebi_5_order_value_1
    value.argtypes = [c.c_void_p, c.POINTER(Order)]
    record = checked_order(Order, ("order", 7, 2**64 - 1, 2**32 - 1, 0, 1))
    assert value(result, c.byref(record)) == 0
    assert result[0] + (result[1] << 64) == (2**64 - 1) * (2**32 - 1)

    # A checked-only export has no ordinary host entry to certify.
    before = files(certified)
    hard.write_text(hard.read_text().replace("-export(", "-export_ebi("))
    run(EBI, "build", hard, "-o", certified, error="E_TARGET_CAPABILITY")
    assert files(certified) == before

    # The checked cross-module call must stay private after linking.
    caller, callee = CHECK / "customer.ebi", CHECK / "private_calc.ebi"
    caller.write_text("""-module(customer).
-export([main/0]).
-spec main() -> non_neg_integer().
main() -> private_calc:apply_number(40).
""")
    callee.write_text("""-module(private_calc).
-export_ebi([apply_number/1]).
-spec apply_number(u32()) -> non_neg_integer().
apply_number(X) -> X + 2.
""")
    cross = CHECK / "cross"
    run(EBI, "build", caller, callee, "--backend", "llvm", "-O0", "-o", cross)
    library = cross / "test.so"
    run(CXX, "-shared", cross / "customer.o", cross / "private_calc.o", "-o", library)
    interface = c.CDLL(str(library))
    assert interface.ebi_8_customer_main_0(result) == 0 and list(result) == [42, 0]
    assert not hasattr(interface, "ebi_12_private_calc_apply_number_1")


def single_proof():
    log = CHECK / "rocq-calls.jsonl"
    log.write_text("")

    def recorder(tool):
        executable = shutil.which(os.getenv("EBI_" + tool.upper(), tool))
        if not executable:
            raise RuntimeError(f"{tool} is required for the native proof suite")
        wrapper = CHECK / ("record-" + tool)
        wrapper.write_text(f"""#!{sys.executable}
import json, os, sys
with open({str(log)!r}, "a") as output:
    print(json.dumps([{tool!r}, *sys.argv[1:]]), file=output)
os.execv({executable!r}, [{executable!r}, *sys.argv[1:]])
""")
        wrapper.chmod(0o700)
        return str(wrapper)

    out = CHECK / "single-proof"
    original = ROOT / "examples" / "arithmetic.ebi"
    options = ["--dump-runtime", "--emit-interface", "--allocation-report", "-o", out]
    staged_model = out / "models" / "Arithmetic.v"
    runtime = run(EBI, "build", original, *options, "--emit-rocq", staged_model,
                  env={"EBI_ROCQ": recorder("rocq"), "EBI_ROCQCHK": recorder("rocqchk")})
    assert "plus_zero" not in runtime and runtime.count("runtime-core entry=") == 1
    calls = [json.loads(line) for line in log.read_text().splitlines()]
    assert [c[:2] for c in calls] == [
        ["rocq", "--version"], ["rocqchk", "--version"], ["rocq", "compile"],
        ["rocq", "compile"], ["rocqchk", "-silent"]], calls
    model_name = calls[2][-1]
    assert model_name.startswith("EbiModel_") and model_name.endswith(".v")
    assert calls[3][-1] == "EbiAudit_" + model_name.removeprefix("EbiModel_")
    assert calls[4][-1] == Path(calls[3][-1]).stem
    obj = out / "arithmetic.o"
    assert "plus_zero" not in run(OBJDUMP, "-t", obj)
    library = CHECK / "arithmetic.so"
    run(CXX, "-shared", obj, "-o", library)
    result = (c.c_uint64 * 2)(0, 99)
    assert c.CDLL(str(library)).ebi_10_arithmetic_main_0(result) == 0
    assert list(result) == [42, 0]
    # A rejected proof may leave a requested external diagnostic model.
    # It cannot reach lowering or replace part of the published batch.
    def published():
        return {p.relative_to(out).as_posix(): p.read_bytes() for p in out.rglob("*") if p.is_file()}

    previous = published()
    assert {"arithmetic.ebii", "models/Arithmetic.v", "arithmetic.o",
            "arithmetic.abi.json", "arithmetic.allocation.json"} <= previous.keys()
    assert "((ebi_add k_N 0) = k_N)" in staged_model.read_text()
    candidate = CHECK / "arithmetic.ebi"
    failures = {
        "E_REFL": (original.read_text().replace("ebi:add(N, 0)", "ebi:add(0, N)"), "((ebi_add 0 k_N) = k_N)"),
        "E_PROOF": (original.read_text() + """
-proof([bound/3]).
-spec bound(ebi:nat(N),ebi:nat(M),ebi:val(I, ebi:fin(N) | ebi:fin(M))) -> ebi:lt(I,N).
bound(_,_,_) -> ebi:auto().
""", r"k_I < k_N \/ k_I < k_M"),
    }
    for code, (text, evidence) in failures.items():
        candidate.write_text(text)
        model = CHECK / (code + ".v")
        model.unlink(missing_ok=True)
        core = run(EBI, "build", candidate, *options, "--dump-core", "--emit-rocq", model,
                   error=code)
        assert core.startswith("unverified obligations\n") and "runtime-core" not in core
        assert evidence in model.read_text() and published() == previous
        run(EBI, "build", candidate, *options, "--emit-rocq", staged_model, error=code)
        assert published() == previous
    return {"status": "passed", "verification_runs": 1, "rollback": sorted(failures)}


def indexed_entries():
    source = ROOT / "tests" / "llvm_inputs" / "indexed_abi.ebi"
    cases_per_level = 1236
    for level in (0, 3):
        out = CHECK / f"indices-O{level}"
        # Exercise the default and explicitly requested proof checker.
        options = ["--prover", "rocq"] if level == 3 else []
        run(EBI, "build", source, "--backend", "llvm", *options, f"-O{level}", "--emit-llvm", "-o", out)
        executable = out / "verify-indices"
        run(CXX, *CXXFLAGS, ROOT / "tests" / "llvm_indices.cpp", out / "indexed_abi.o",
            "-o", executable)
        assert run(executable).strip() == str(cases_per_level)

    # Neither the unknown index nor its value survives erasure. A plain
    # caller cannot supply enough information to validate membership.
    missing = CHECK / "irrecoverable.ebi"
    missing.write_text("""-module(irrecoverable).
-export([choose/2]).
-total([choose/2]).
-spec choose(ebi:index(N), ebi:fin(N)) -> non_neg_integer().
choose(_, I) -> I.
""")
    run(EBI, "build", missing, "--backend", "llvm", "-o", CHECK / "no-index",
        error="E_EXPORT")
    nested = CHECK / "nested_abi.ebi"
    nested.write_text("""-module(nested_abi).
-export([wrapped/2]).
-spec wrapped(ebi:nat(N), {wrapped, ebi:fin(N)}) -> non_neg_integer().
wrapped(_, _) -> 42.
""")
    run(EBI, "build", nested, "--backend", "llvm", "-o", CHECK / "no-index",
        error="E_EXPORT")
    assert not (CHECK / "no-index").exists()
    return {"cases_per_level": cases_per_level, "levels": [0, 3], "native": True}


def abi_checks():
    class Item(c.Structure):
        _fields_ = [("score", c.c_uint32), ("flags", c.c_uint8), ("reading", c.c_float)]

    source = ROOT / "tests" / "llvm_inputs" / "test_abi.ebi"
    for level in (0, 3):
        directory = CHECK / f"abi-O{level}"
        run(EBI, "build", source, "--backend", "llvm", *OPTIONS, f"-O{level}", "-o", directory)
        report = read(directory / "test_abi.abi.json")
        lib = directory / "abi.so"
        run(CXX, "-shared", directory / "test_abi.o", "-o", lib)
        api = c.CDLL(str(lib))
        out = c.c_uint32(0)
        ok = c.c_uint8(0)
        f, d = c.c_float, c.c_double
        assert api.ebi_8_test_abi_exact_2(c.byref(ok), f(+0.), f(-0.)) == 0 and ok.value == 0
        assert api.ebi_8_test_abi_soft_2(c.byref(ok), f(+0.), f(-0.)) == 0 and ok.value == 1
        assert api.ebi_8_test_abi_neq_2(c.byref(ok), d(+0.), d(-0.)) == 0 and ok.value == 1
        assert api.ebi_8_test_abi_valid_1(c.byref(ok), 2) == 2 and ok.value == 1
        assert api.ebi_8_test_abi_yes_1(c.byref(ok), 0) == 2 and ok.value == 1
        assert api.ebi_8_test_abi_only_1(c.byref(ok), 0) == 2 and ok.value == 1
        assert api.ebi_8_test_abi_only_1(c.byref(ok), report["atoms"]["ready"]) == 0
        assert ok.value == 7
        assert api.ebi_8_test_abi_score_1(c.byref(out), c.byref(Item(42, 1, 1.25))) == 0
        assert out.value == 42
        assert api.ebi_8_test_abi_score_1(c.byref(out), c.byref(Item(17, 2, 1.25))) == 2
        assert api.ebi_8_test_abi_score_1(c.byref(out), c.byref(Item(17, 1, float("inf")))) == 6
        assert out.value == 42
        assert api.ebi_8_test_abi_guarded_2(c.byref(ok), 1, 0) == 1 and ok.value == 7
        assert api.ebi_8_test_abi_guarded_2(c.byref(ok), 1, 2) == 0 and ok.value == 0
        assert api.ebi_8_test_abi_guarded_2(c.byref(ok), 6, 2) == 0 and ok.value == 1
        wide = (c.c_uint64 * 2)(999, 3)
        assert api.ebi_8_test_abi_quotient_2(wide, 10, 0) == 1 and list(wide) == [999, 3]
        assert api.ebi_8_test_abi_quotient_2(wide, 10, 2) == 0 and list(wide) == [5, 0]


def reductions(cases):
    # Keep the checked version at exactly the same optimization level.
    directory = CHECK / "O3-checked" / "bench_sum"
    source = SOURCE / "bench_sum.ebi"
    run(EBI, "build", source, "--backend", "llvm", *OPTIONS, "-O3",
        "--no-loop-versioning", "-o", directory)
    original = read(directory / "bench_sum.opt.json")
    assert not any(v["applied"] for v in original["loop_versions"])
    checked = directory / "sum.so"
    run(CXX, "-shared", directory / "bench_sum.o", "-o", checked)
    routine = c.CDLL(str(checked)).ebi_9_bench_sum_sum_1
    routine.argtypes = [c.c_void_p, c.c_void_p, c.c_uint64]
    for case in cases:
        if case.op != "sum":
            continue
        n, *data = map(int, case.line.split()[1:])
        out = c.c_uint64()
        assert routine(c.byref(out), (c.c_uint32 * n)(*data), n) == 0
        assert str(out.value) == case.expected

    # A narrow accumulator makes both sides of the guard affordable. Changing
    # the stride invalidates the induction proof even with an identical body.
    template = source.read_text().replace("bench_sum", "narrowfold").replace("accumulate", "fold")
    template = template.replace("u32", "u8").replace("u64", "u8")
    for variant, text, answers in [
        ("unit", template, [([], 0), ([255], 255), ([200, 55], 255), ([200, 56], None)]),
        ("stride", template.replace("I + 1", "I + 2"), [([2, 7, 5], 7)]),
        ("seed", template.replace("fold(Values, 0, 0)", "fold(Values, 0, 7)"),
         [([], 7), ([249], None)])]:
        module = CHECK / "narrowfold.ebi"
        module.write_text(text)
        path = CHECK / f"fold-{variant}"
        run(EBI, "build", module, "--backend", "llvm", *OPTIONS, "-O3", "-o", path)
        report = read(path / "narrowfold.abi.json")
        limits = [v["length_limit"] for v in report["loop_versions"] if v["applied"]]
        assert limits == ([] if variant == "stride" else [1]), limits
        lib = path / "fold.so"
        run(CXX, "-shared", path / "narrowfold.o", "-o", lib)
        fold = c.CDLL(str(lib)).ebi_10_narrowfold_sum_1
        fold.argtypes = [c.c_void_p, c.c_void_p, c.c_uint64]
        for data, expected in answers:
            out = c.c_uint8(47)
            status = fold(c.byref(out), (c.c_uint8 * len(data))(*data), len(data))
            if expected is None:
                assert status == report["atoms"]["overflow"] and out.value == 47
            else:
                assert status == 0 and out.value == expected


def main():
    report = {"schema": "ebi.aot.v1"}
    if CLI.proofs_only:
        report["single_proof"] = single_proof()
        report["indexed_entries"] = indexed_entries()
        report["status"] = "passed"
        report["commands"] = COMMANDS
        (CHECK / "results.json").write_text(json.dumps(report, indent=2) + "\n")
        print("Rocq publication, proof rejection, erasure and indexed native entries passed")
        return
    cases = generate_fixtures(report, None)
    reference = CHECK / "cpp"
    run(CXX, *CXXFLAGS, ROOT / "benchmarks" / "reference.cpp", "-o", reference)
    observed = run(reference, stdin=serialize(case.line for case in cases).decode()).splitlines()
    assert observed == [case.expected for case in cases]
    integration()
    report["builds"] = {}
    for level in (0, 3):
        native = Native(level)
        check_boundaries(native, Order, View)
        answers = []
        for case in cases:
            actual = native.evaluate(case)
            if actual != case.expected:
                raise AssertionError((level, case.name, actual, case.expected))
            answers.append(actual)
        report["builds"][f"O{level}"] = {"answers": answers, "cpp_equal": answers == observed,
                                        "sha256": native.artifacts}
        print(f"Ebi AOT -O{level}: 379 protocol cases plus one batch checksum passed")
    reductions(cases)
    abi_checks()
    compare(CHECK, run, CXX, CXXFLAGS, OBJDUMP, report["seed"], EBI)
    for case, actual in zip(report["cases"] + [report["batch"]], answers, strict=True):
        case["actual"] = actual
    report["status"] = "passed"
    report["commands"] = COMMANDS
    report["compiler"] = run(CXX, "--version").splitlines()[0]
    (CHECK / "results.json").write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
