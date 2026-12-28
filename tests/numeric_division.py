"""C15. Establish one floating-point format for / before proofs and LLVM."""

from itertools import product
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


EBI = Path(sys.argv[1]).resolve()
FORMATS = ("float", "f32", "f64")
MODES = ("check", "verify", "build")


def source(types, args, result, body, extra=""):
    arity = len(args.split(",")) if args else 0
    return (f"-module(division).\n-export([f/{arity}]).\n{extra}"
            f"-spec f({types}) -> {result}.\nf({args}) {body}.\n")


def reject(root, text, modes=("check",), options=()):
    (root / "division.ebi").write_text(text)
    prefix = text[:text.rindex(" / ") + 1]
    line = prefix.count("\n") + 1
    column = len(prefix.rsplit("\n", 1)[1]) + 1
    where = f"division.ebi:{line}:{column}: error: E_NUMERIC_FORMAT: /"
    for mode in modes:
        command = [EBI, mode, "division.ebi", "-o", "out", *options]
        if mode == "build":
            command += ["--emit-llvm", "--emit-interface", "-O3"]
        p = subprocess.run(command, cwd=root, text=True, capture_output=True)
        assert p.returncode == 1 and where in p.stderr, (text, command, p.stdout, p.stderr)
        assert "E_LLVM" not in p.stderr and "E_ROCQ" not in p.stderr, p
        assert not (root / "out").exists(), command


def incompatible(root):
    for expr in ("7 / 2", "7 / 2.0", "7.0 / 2", "-7 / -2", "1 / 0", "0.0 / 0",
                 "7 / erlang:error(boom)", "erlang:error(boom) / 7"):
        reject(root, source("", "", "float()", "-> " + expr), MODES)
    for a, b in product((*FORMATS, "i32", "u64", "integer"), repeat=2):
        if a == b and a in FORMATS:
            continue
        reject(root, source(f"{a}(), {b}()", "X,Y", "float()", "-> X / Y"))
    for types, args, output, body in (
        ("f32()", "X", "f32()", "-> X / 2"),
        ("f64()", "X", "f64()", "-> 2 / X"),
        ("float()", "X", "float()", "-> N = 2, X / N"),
        ("f32()", "X", "f32()", "-> N = 2.0, X / N"),
        ("f64()", "X", "f64()", "-> N = 2.0, N / X"),
        ("f32(), f64()", "X,Y", "boolean()", "when X / Y > 0.0 -> true; f(_,_) -> false"),
        ("i32()", "X", "boolean()", "-> false andalso X / X > 0.0"),
        ("f32()", "X", "boolean()", "-> true orelse X / 2 > 0.0"),
        ("number()", "X", "float()", "-> X / X"),
        ("term()", "X", "float()", "-> X / 1.0"),
        ("f32() | f64()", "X", "float()", "-> X / X"),
        ("float() | f64()", "X", "float()", "-> X / 2.0"),
        ("A, A", "X,Y", "float()", "-> X / Y"),
    ):
        reject(root, source(types, args, output, body), options=("--no-normalization-cache",))
    reject(root, source("single(), f64()", "X,Y", "f64()", "-> X / Y",
                        "-type single() :: f32().\n"), MODES)
    reject(root, source("", "", "float()", "-> 7 / 2", "-total([f/0]).\n"), MODES)


def compatible(root):
    for kind in FORMATS:
        expected = "float()" if kind == "float" else f"ebi:{kind}()"
        for operands, args, body in (
            (f"{kind}(), {kind}()", "X,Y", "-> X / Y"),
            (f"{kind}()", "X", "-> X / 2.0"),
            (f"{kind}()", "X", "-> 1.0 / X"),
            ("", "", "-> 7.0 / 2.0"),
        ):
            text = source(operands, args, f"{kind}()", body)
            (root / "division.ebi").write_text(text)
            p = subprocess.run([EBI, "check", "division.ebi", "--dump-core", "--dump-runtime"],
                               cwd=root, text=True, capture_output=True, check=True)
            assert re.search(r" / value=\d+ :: " + re.escape(expected), p.stdout), p.stdout
            assert "binary_op /" in p.stdout, p.stdout
    for program in (
        source("single(), f32()", "X,Y", "single()", "-> X / Y", "-type single() :: f32().\n"),
        source("number(), float()", "X,Y", "float()",
               "when is_float(X) -> X / Y; f(_,_) -> 0.0"),
        source("float()", "X", "float()", "-> half(X)", "half(A) -> A / 2.0.\n"),
        source("float()", "X", "float()", "-> invert(X)", "invert(A) -> 1.0 / A.\n"),
        source("float()", "X", "float()", "-> X / erlang:error(boom)"),
    ):
        (root / "division.ebi").write_text(program)
        subprocess.run([EBI, "check", "division.ebi"], cwd=root, check=True)


def imports(root):
    library = root / "library"
    library.mkdir()
    (library / "ratio.ebi").write_text("-module(ratio).\n-export([value/0]).\n"
                                      "-spec value() -> f32().\nvalue() -> 2.0.\n")
    subprocess.run([EBI, "check", "library/ratio.ebi", "--emit-interface", "-o", "dist"],
                   cwd=root, check=True)
    for directory in ("library", "dist"):
        reject(root, source("f64()", "X", "f64()", "-> X / ratio:value()"), MODES,
               options=("-I", directory))
        (root / "division.ebi").write_text(source("f32()", "X", "f32()", "-> X / ratio:value()"))
        subprocess.run([EBI, "check", "division.ebi", "-I", directory], cwd=root, check=True)


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        incompatible(root)
        compatible(root)
        imports(root)
