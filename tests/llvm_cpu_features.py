"""Check CPU and OS prerequisite decisions without executing an unsupported ISA."""

import ctypes as c
import itertools
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_host import check

SOURCE = Path(__file__).resolve().parents[1] / "benchmarks/ebi/bench_sum.ebi"
LEAF1 = (0, 9, 19, 20, 23, 26, 27, 28)  # SSE3 through AVX, including OSXSAVE
EXTRA = (12, 29)  # FMA and F16C
YMM = (1, 2)
ZMM = (5, 6, 7)


def bits(indices):
    return sum(1 << i for i in indices)


def check_short_inputs(ir, clang, work, limit):
    # A public query would initialize the cache. Read it without perturbing
    # the choice, in a private test link of the emitted IR.
    probe = """
define i32 @read_cache() {
  %tier = load atomic i32, ptr @ebi.cpu.choice monotonic, align 4
  ret i32 %tier
}
"""
    lib = work / "cache.so"
    subprocess.run([clang, "-x", "ir", "-", "-O3", "-shared", "-fPIC", "-o", lib],
                   input=ir + probe, text=True, check=True)
    host = c.CDLL(str(lib))
    run = host.ebi_9_bench_sum_sum_1
    run.argtypes = [c.POINTER(c.c_uint64), c.POINTER(c.c_uint32), c.c_uint64]
    words = (c.c_uint32 * 65)(*range(65))
    total = c.c_uint64()
    chosen = -1
    for n in (0, 31, 63, 64, 65, 63, 0):
        check(run(c.byref(total), words, n) == 0 and total.value == n * (n - 1) // 2, n)
        if n == 64:
            chosen = host.read_cache()
            check(0 <= chosen <= (1 if limit == "avx2" else 2), chosen)
        check(host.read_cache() == chosen, (n, host.read_cache(), chosen))
    check(host.ebi_cpu_v1_9_bench_sum() == chosen, chosen)


def check_inlining(ebi, work, limit):
    # Only the short call can inline. The selector must retain its baseline
    # alternative, and --no-inline keeps a second call on the short edge.
    disabled = work.parent / (limit + "-no-inline")
    subprocess.run([ebi, "build", SOURCE, "-O3", "--cpu", "dispatch", "--cpu-limit",
                    limit, "--no-inline", "--emit-llvm", "-o", disabled], check=True)
    for directory, expected in ((work, 1), (disabled, 2)):
        ir = (directory / "bench_sum.ll").read_text()
        body = re.search(r"^define [^\n]*@ebi_9_bench_sum_accumulate_3\.dispatch\(.*?^}",
                         ir, re.S | re.M)
        calls = r"call [^\n]*@ebi_9_bench_sum_accumulate_3\.baseline\("
        check(body and len(re.findall(calls, body[0])) == 1 and
              len(re.findall(calls, ir)) == expected, directory)


def detector(ebi, clang, root, limit):
    work = root / limit
    subprocess.run([ebi, "build", SOURCE, "-O3", "--cpu", "dispatch", "--cpu-limit",
                    limit, "--emit-llvm", "-o", work], check=True)
    ir = (work / "bench_sum.before.ll").read_text()
    check_short_inputs(ir, clang, work, limit)
    check_inlining(ebi, work, limit)
    body = re.search(r"^define internal i32 @ebi\.cpu\.detect\(\).*? \{\n(.*?)^}",
                     ir, re.S | re.M)
    check(body, "missing CPU feature detector")
    # Isolate the actual decision tree. Replace just the hardware reads by
    # explicit register values. The test library contains no kernel bodies.
    observed = []

    def substitute(match):
        result, layout, op, inputs = match.groups()
        key = (op, inputs)
        observed.append(key)
        value, offset = {
            ("cpuid", "i32 0, i32 0"): ("leaf", 0),
            ("cpuid", "i32 1, i32 0"): ("cx", 2),
            ("cpuid", "i32 7, i32 0"): ("bx", 1),
            ("xgetbv", "i32 0"): ("state", 0),
        }[key]
        mark = "store i32 1, ptr %read\n  " if op == "xgetbv" else ""
        return f"{mark}{result} = insertvalue {layout} zeroinitializer, i32 %{value}, {offset}"

    code = re.sub(r'(%\S+) = call (\{ [^}]+\}) asm sideeffect "(cpuid|xgetbv)", "[^"]+"\(([^)]+)\)',
                  substitute, body[1])
    check(len(observed) == len(set(observed)) == 4 and "asm " not in code, observed)
    lib = work / "decision.so"
    src = "define i32 @choose(i32 %leaf, i32 %cx, i32 %bx, i32 %state, ptr %read) {\n" + code + "}\n"
    subprocess.run([clang, "-O3", "-march=x86-64", "-shared", "-fPIC", "-x", "ir",
                    "-Wno-override-module", "-", "-o", lib], input=src, text=True, check=True)
    choose = c.CDLL(str(lib)).choose
    choose.argtypes = [c.c_uint32] * 4 + [c.POINTER(c.c_uint32)]
    choose.restype = c.c_uint32
    return choose


def test(choose, ceiling):
    cx = bits(LEAF1 + EXTRA)
    bx = bits((5, 16))  # AVX2, AVX-512F
    state = bits(YMM + ZMM)
    cases = 0
    # Include the minimum sufficient masks and the effect of missing any
    # single prerequisite, with all unrelated bits both clear and set.
    for leaf, fill, dc, db, ds in itertools.product(
        (0, 6, 7, 32), (0, 0xffffffff), (0, *(1 << i for i in LEAF1 + EXTRA)),
        (0, 1 << 5, 1 << 16), (0, *(1 << i for i in YMM + ZMM))
    ):
        probe = leaf >= 7 and not (dc & bits(LEAF1))
        base = probe and db != 1 << 5 and not (ds & bits(YMM))
        wide = base and not (dc or db or ds)
        inputs = (leaf, (cx | fill) ^ dc, (bx | fill) ^ db, (state | fill) ^ ds)
        read = c.c_uint32()
        level = choose(*inputs, c.byref(read))
        expected = min(ceiling, int(base) + int(wide))
        check(level == expected and read.value == int(probe), (inputs, level, expected, read.value))
        cases += 1
    return cases


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-cpu-flags-") as tmp:
        for cap, name in enumerate(("avx2", "avx512"), 1):
            count = test(detector(sys.argv[1], sys.argv[2], Path(tmp), name), cap)
            print(f"PASS {name} selector decisions and XGETBV guard for {count} register sets")
