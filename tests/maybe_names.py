"""U18. Control words as names in ordinary calls, projections and maybe blocks."""
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable, run_scalar

EBI, = map(executable, sys.argv[1:])
SOURCES = Path(__file__).parent / "heap_updates"
WORDS = ("after", "begin", "case", "catch", "else", "end", "fun", "if", "maybe",
         "of", "receive", "try", "when", "arena")


def module(name, explicit):
    # The disambiguated reference quotes the call and inserts an initial
    # statement into the block. A mistaken call is observable for N = 0.
    lines = [f"-module({name}).",
             "-spec maybe(u32()) -> u32().", "maybe(N) -> _ = 1 div N, N."]
    exports = [word + "/0" for word in WORDS]
    entries = []
    for i, word in enumerate(WORDS):
        lines.extend([f"-record({word},{{{word} :: u32()}}).", f"-layout({word},native).",
                      f"-spec {word}() -> u32().", f"{word}() -> {100+i}."])
        for init, body, expected in (
            ("", f"#{word}.{word}", 2),
            (f"R=#{word}{{{word}={i}}}, ", f"R#{word}.{word}", i),
            ("", f"{name}:{word}()", 100+i),
            ("", f"?MODULE:{word}()", 100+i),
        ):
            for block in (False, True):
                fn = f"f{len(entries)}"
                if block:
                    start = "maybe ok, " if explicit else "maybe "
                    expr = f"{start}(N), {body} end"
                else:
                    start = "'maybe'" if explicit else "maybe"
                    expr = f"{start}(N), {body}"
                exports.append(fn + "/1")
                lines.extend([f"-spec {fn}(u32()) -> u32().", f"{fn}(N) -> {init}{expr}."])
                entries.append((fn, block, expected))
    lines.insert(1, "-export([" + ",".join(exports) + "]).")
    (work / (name + ".ebi")).write_text("\n".join(lines) + "\n")
    return entries


def run(*args):
    p = subprocess.run([EBI, *args], capture_output=True, text=True, cwd=work, timeout=90)
    if p.returncode or any(s in p.stderr for s in ("Sanitizer", "runtime error:", "internal error")):
        raise AssertionError((args, p.returncode, p.stdout[-1200:], p.stderr[-1200:]))
    return p.stdout.strip()


def choices(opts):
    # The source fixtures additionally cover sends, maps and handlers.
    # Check the order of call and block sites in erased Core independently
    # of whether their eventual returned values happen to coincide.
    dump = run("check", "maybe_names.ebi", "maybe_order.ebi", *opts, "--dump-runtime")
    expected = {
        "maybe_names:main/0": "BBBB", "maybe_names:index/0": "C", "maybe_names:field/0": "C",
        "maybe_names:qualified/0": "C", "maybe_names:remote/0": "C", "maybe_names:named/0": "C",
        "maybe_order:earliest/0": "BCBB", "maybe_order:plain/0": "CBBB",
        "maybe_order:inner/1": "BC", "maybe_order:grouped/0": "BBBC",
        "maybe_order:maps/0": "BCBBCCBB", "maybe_order:handlers/0": "BCBCCBC",
    }
    observed = {}
    for line in dump.splitlines():
        if line.startswith("  function "):
            current = line.split()[1]
        match = re.search(r"\] (call maybe -> |case maybe :: )", line)
        if match:
            kind = "C" if match[1].startswith("call") else "B"
            observed[current] = observed.get(current, "") + kind
    assert observed == expected, observed


def host(entries):
    declarations = ["#include <cstdint>"]
    checks = []
    for mod in ("words", "reference"):
        for fn, block, value in entries:
            symbol = f"ebi_{len(mod)}_{mod}_{fn}_1"
            declarations.append(f'extern "C" int32_t {symbol}(uint32_t*, uint32_t);')
            checks.append(f"    check({symbol}, {value}u, {str(block).lower()});")
    return "\n".join(declarations) + """
#include <cassert>
int main() {
    auto check = [](auto fn, uint32_t expected, bool block) {
        uint32_t out = 0xffffffff;
        assert(fn(&out, 7) == 0 && out == expected);
        out = 0xffffffff;
        assert(fn(&out, 0) == (block ? 0 : 1));
        assert(out == (block ? expected : 0xffffffff));
    };
""" + "\n".join(checks) + "\n}\n"


with TemporaryDirectory(prefix="ebi-names-") as folder:
    work = Path(folder)
    for name in ("maybe_names.ebi", "maybe_order.ebi"):
        (work / name).write_bytes((SOURCES / name).read_bytes())
    entries = module("words", False)
    assert module("reference", True) == entries
    for opts in ([], ["--no-normalization-cache"]):
        choices(opts)
        run("build", "words.ebi", "reference.ebi", *opts, "-o", "out")
        run_scalar(work, ["out/words.o", "out/reference.o"], host(entries))
        print(len(WORDS), "names,", len(entries)//2, "call/block pairs and explicit forms passed", opts)
