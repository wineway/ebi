"""B13. Match checked length selections to native calls and run both paths."""

import json
from pathlib import Path
import re
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import runtime_function
from llvm_host import check


LENGTHS = (0, 3, 4, 8, 16, 17)
REQUESTED = (4, 8, 16)
OTHER = """-module(weights).
-export_ebi([skew/2]).
-total([skew/2]).
-specialize(skew/2, [{Width, 0}, {Width, 4}]).

-spec skew(ebi:vec(Width, integer()), ebi:vec(Width, integer())) -> integer().
skew([], []) -> 7;
skew([A | As], [B | Bs]) -> A * B - skew(As, Bs).
"""


def source():
    exports = ",".join(f"known{n}/2" for n in LENGTHS)
    module = """-module(norms).
-export([route/2, sample/0, variable/1, literal/1, diff/2, dynamic/2, checked/2, FIXED]).
-total([dot/2]).
-specialize(dot/2, [{N, 4}, {N, 8}, {N, 16}, {N, 4}]).

-spec dot(ebi:vec(N, integer()), ebi:vec(N, integer())) -> integer().
dot([], []) -> 0;
dot([X | Xs], [Y | Ys]) -> X * Y + dot(Xs, Ys).

-spec route(ebi:vec(M, integer()), ebi:vec(M, integer())) -> integer().
route(A, B) -> dot(A, B).
-spec dynamic(ebi:vec(M, integer()), ebi:vec(M, integer())) -> integer().
dynamic(A, B) -> weights:skew(A, B).
-spec diff(ebi:vec(4, integer()), ebi:vec(4, integer())) -> integer().
diff(A, B) -> weights:skew(A, B).
-spec sample() -> integer().
sample() -> weights:skew([], []).
-spec variable(integer()) -> integer().
variable(X) -> dot([X, 2, 3], [1, 2, 4]).
-spec literal(integer()) -> integer().
literal(X) -> dot([X, 2] ++ [3, 4], [5, 6, 7, -8]).
-spec checked(integer(), ebi:i32()) -> integer().
checked(X, D) -> dot([X + 1, 2, 3, 4], [0, 1 div D, 0, 0]).
""".replace("FIXED", exports)
    for n in LENGTHS:
        left = "ebi:add(2, 2)" if n == 4 else n
        module += f"""-spec known{n}(ebi:vec({left}, integer()), ebi:vec({n}, integer())) -> integer().
known{n}(A, B) -> dot(A, B).
"""
    return module


def inspect(directory, dump, level):
    abi = json.loads((directory / "norms.abi.json").read_text())
    check(abi["optimization"] == level and not abi["resource_context"]
          and abi["variant_options"]["inline"] == (level != 0), abi)
    entries = {row["function"]: row for row in abi["entries"]}
    ir = (directory / "norms.before.ll").read_text()
    attributes = dict(re.findall(r"^attributes #(\d+) = \{ (.*?) \}", ir, re.M))

    def body(name):
        symbol = re.escape(entries[name]["symbol"])
        [(group, code)] = re.findall(rf"^define [^\n]*@{symbol}\([^\n]+#(\d+) \{{\n(.*?)^\}}",
                                     ir, re.M | re.S)
        # Only nonempty list constructors reserve a private array. Its
        # frame budget must stay separate even with inlining enabled.
        scratch = name in {"norms:variable/1", "norms:literal/1", "norms:checked/2"}
        check(("alloca [" in code) == scratch and
              ("noinline" in attributes[group].split()) == (scratch or level == 0), name)
        return code

    calls = [(f"known{n}/2", "dot", n if n in REQUESTED else None) for n in LENGTHS]
    calls += [("route/2", "dot", None), ("variable/1", "dot", None),
              ("literal/1", "dot", 4), ("checked/2", "dot", 4),
              ("dynamic/2", "skew", None), ("diff/2", "skew", 4), ("sample/0", "skew", 0)]
    selected = {}
    for caller, name, extent in calls:
        key = "norms:" + caller
        [target] = re.findall(r"body\[0\] call \S+ -> (\S+)", runtime_function(dump, key))
        check(selected.setdefault((name, extent), target) == target, (caller, target))
        [actual] = re.findall(r"call i32 @(ebi[^ (]+)\(", body(key))
        check(actual == entries[target]["symbol"], (key, target, actual))

    # Match private instances by their target and constant trip count. The
    # numbering of unrelated generated functions has no semantic meaning.
    check(len(set(selected.values())) == len(selected) == 7, selected)
    private = {e["function"] for e in entries.values() if e["symbol"].startswith("ebi.private.")}
    check(private == {v for (_, n), v in selected.items() if n is not None}, (private, selected))
    for (name, extent), target in selected.items():
        original = "norms:dot/2" if name == "dot" else "weights:skew/2"
        check((target == original) == (extent is None), (target, original))
        check(re.findall(r"\] call \S+ -> (\S+)", runtime_function(dump, target)) == [original],
              (target, original))
        row = entries[target]
        length = extent if extent is not None else ("N" if name == "dot" else "Width")
        check(row["visibility"] == "internal" and row["payload"]["type"] == "integer()"
              and row["payload"]["bytes"] == 16 and len(row["parameters"]) == 2
              and all(p["type"] == f"ebi:vec({length}, integer())"
                      and p["passing"] == "pointer and count" and p["stride"] == 16
                      for p in row["parameters"]), row)
        code = body(target)
        [count] = re.findall(r"%remaining = phi i64 \[ (\S+),", code)
        check(count.startswith("%") if extent is None else count == str(extent), (target, count))
        op = "add" if name == "dot" else "sub"
        check(code.count("load i128, ptr ") == 2 and "mul i256 " in code
              and f"{op} i257 " in code and "trunc i257 " in code and "call i32 @" not in code,
              (target, code))


HOST = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

using I = __int128;
using Pair = uint32_t(I*, const void*, uint64_t, const void*, uint64_t);
extern "C" {
Pair ebi_5_norms_route_2, ebi_5_norms_dynamic_2, ebi_5_norms_diff_2, DECLARATIONS;
uint32_t ebi_5_norms_sample_0(I*);
uint32_t ebi_5_norms_literal_1(I*, I);
uint32_t ebi_5_norms_variable_1(I*, I);
uint32_t ebi_5_norms_checked_2(I*, I, int32_t);
}

int main() {
    auto check = [](int line, uint32_t status, I expected, auto fn, auto... args) {
        I out = 991;
        auto actual = fn(&out, args...);
        if (actual != status || out != (status ? 991 : expected)) {
            std::fprintf(stderr, "host line %d expected status %u, got %u, output match %d\n",
                         line, status, actual, out == (status ? 991 : expected));
            std::exit(1);
        }
    };
    auto route = ebi_5_norms_route_2;
    struct Fixed { unsigned n; Pair* fn; };
    const Fixed fixed[] = {ENTRIES};
    for (auto [n, fn] : fixed) {
        check(__LINE__, 5, 0, fn, nullptr, n + 1, nullptr, n + 1);
        check(__LINE__, 5, 0, fn, nullptr, n, nullptr, n + 1);
        for (int offset = -3; offset <= 3; ++offset) {
            I a[17], b[17], dot = 0, skew = 7;
            for (int i = int(n) - 1; i >= 0; --i) {
                a[i] = (i + offset) * (I(1) << 70);
                b[i] = 7 - 3 * i;
                dot += a[i] * b[i];
                skew = a[i] * b[i] - skew;
            }
            unsigned char unaligned[sizeof(a) + 1];
            std::memcpy(unaligned + 1, a, n * sizeof(I));
            check(__LINE__, 0, dot, fn, unaligned + 1, n, b, n);
            check(__LINE__, 0, dot, route, a, n, b, n);
            check(__LINE__, 0, skew, ebi_5_norms_dynamic_2, a, n, b, n);
            if (n == 4)
                check(__LINE__, 0, skew, ebi_5_norms_diff_2, a, n, b, n);
        }
    }
    check(__LINE__, 0, 7, ebi_5_norms_sample_0);
    check(__LINE__, 0, 0, route, nullptr, 0, nullptr, 0);
    check(__LINE__, 5, 0, route, nullptr, 1, nullptr, 2);
    check(__LINE__, 2, 0, route, nullptr, 1, nullptr, 1);
    check(__LINE__, 0, 11, ebi_5_norms_variable_1, I(-5));
    check(__LINE__, 0, -24, ebi_5_norms_literal_1, I(-5));
    constexpr I hi = std::numeric_limits<I>::max(), lo = std::numeric_limits<I>::min();
    check(__LINE__, 0, 2, ebi_5_norms_checked_2, I(0), 1);
    check(__LINE__, 1, 0, ebi_5_norms_checked_2, I(0), 0);
    check(__LINE__, 4, 0, ebi_5_norms_checked_2, hi, 0);

    // The product may exceed i128 if the whole step fits. Every recursive
    // return must still fit even when the outermost sum would cancel it.
    I a[] = {hi, -hi, 0, 0}, b[] = {2, 1, 1, 1};
    I c[] = {lo, hi, 1, 0}, ones[] = {1, 1, 1, 1};
    I d[] = {lo, 0, 0, 0}, negative[] = {-1, 0, 0, 0};
    for (auto fn : {route, ebi_5_norms_known4_2}) {
        check(__LINE__, 0, hi, fn, a, 4, b, 4);
        check(__LINE__, 0, lo, fn, d, 4, ones, 4);
        check(__LINE__, 4, 0, fn, c, 4, ones, 4);
        check(__LINE__, 4, 0, fn, d, 4, negative, 4);
        check(__LINE__, 4, 0, fn, d, 4, d, 4);
    }
    constexpr uint64_t large = INT64_MAX / sizeof(I) + 1;
    check(__LINE__, 2, 0, route, a, large, b, large);
    check(__LINE__, 2, 0, route, a, 1, reinterpret_cast<void*>(UINTPTR_MAX - 7), 1);
    std::vector<I> long_input(200000, -3);
    auto n = long_input.size();
    check(__LINE__, 0, 9 * n, route, long_input.data(), n, long_input.data(), n);
}
"""


def run(*args, error=None):
    result = subprocess.run(args, capture_output=True, text=True, timeout=460)
    check(result.returncode == int(error is not None) and (not error or error in result.stderr)
          and not re.search(r"Sanitizer|runtime error:|internal error", result.stderr),
          (args, result.returncode, result.stderr[-4000:], result.stdout[-1200:]))
    return result.stdout


def test(root, ebi, cxx, *flags):
    source_file = root / "norms.ebi"
    source_file.write_text(source())
    other = root / "weights.ebi"
    other.write_text(OTHER)
    host = root / "host.cpp"
    names = [f"ebi_5_norms_known{n}_2" for n in LENGTHS]
    entries = ", ".join(f"{{{n}, {fn}}}" for n, fn in zip(LENGTHS, names))
    host.write_text(HOST.replace("DECLARATIONS", ", ".join(names)).replace("ENTRIES", entries))
    for level in (0, 3):
        out = root / f"O{level}"
        options = ["--no-inline", "--no-partial-specialization"] if level == 0 else []
        dump = run(ebi, "build", source_file, other, f"-O{level}", *options, "--emit-llvm",
                   "--dump-core", "--dump-runtime", "-o", out)
        inspect(out, dump, level)
        run(cxx, "-std=c++20", "-O2", host, out / "norms.o", *shlex.split(" ".join(flags)),
            "-o", out / "host")
        run(out / "host")
        print(f"PASS O{level} native vector targets, checked right folds and ABI failures")

    bad = root / "excess.ebi"
    bad.write_text("""-module(excess).
-specialize(ignore/2, [{N, 576460752303423488}]).
-spec ignore(ebi:vec(N, integer()), ebi:vec(N, integer())) -> integer().
ignore(_, _) -> 0.
""")
    run(ebi, "build", bad, "-o", root / "failed", error="E_LLVM_RANGE: vector byte extent")
    check(not (root / "failed" / "excess.o").exists(), bad)
    print("PASS an unrepresentable requested extent prevents native publication")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-length-") as work:
        test(Path(work), *sys.argv[1:])
