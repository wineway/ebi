"""C14. Numeric comparison errors must precede proof generation and LLVM."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


EBI = Path(sys.argv[1]).resolve()
OPS = ("==", "/=", "<", "=<", ">", ">=")
ERROR = "E_NUMERIC_COMPARISON"


def source(types, args, body, extra=""):
    arity = len(args.split(",")) if args else 0
    return (f"-module(numbers).\n-export([f/{arity}]).\n{extra}"
            f"-spec f({types}) -> boolean().\nf({args}) {body}.\n")


def reject(root, program, marker, *, error=ERROR, modes=("check",), options=()):
    (root / "numbers.ebi").write_text(program)
    line = program[:program.rindex(marker)].count("\n") + 1
    column = len(program[:program.rindex(marker)].split("\n")[-1]) + 1
    for mode in modes:
        cmd = [EBI, mode, "numbers.ebi", "-o", "out", *options]
        if mode == "build":
            cmd += ["--emit-llvm", "--emit-interface", "-O3"]
        p = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
        where = f"numbers.ebi:{line}:{column}: error: {error}:"
        assert p.returncode == 1 and where in p.stderr, (cmd, program, p.stdout, p.stderr)
        assert "E_LLVM" not in p.stderr and "rocq verified" not in p.stdout, p
        assert not (root / "out").exists(), (mode, program)


def incompatible(root):
    for op in OPS:
        for x, y in (("1", "1.0"), ("1.0", "1")):
            reject(root, source("", "", f"-> {x} {op} {y}"), op,
                   modes=("check", "verify", "build"))
        for a, b in (("i32", "f64"), ("integer", "float"), ("u8", "u16"),
                     ("i32", "u32"), ("i32", "u64"), ("i64", "i128"),
                     ("u64", "usize"), ("byte", "u8"), ("integer", "i32"),
                     ("f32", "f64"), ("float", "f32"), ("float", "f64")):
            for left, right in (("X", "Y"), ("Y", "X")):
                reject(root, source(f"{a}(), {b}()", "X, Y", f"-> {left} {op} {right}"), op)
    for types, args, body, marker in (
        ("", "", "-> 9007199254740993 > 9007199254740992.0", ">"),
        ("i32()", "X", "-> X == 1.0", "=="),
        ("f32()", "X", "-> 1 == X", "=="),
        ("u8()", "X", "-> N = 1, X == N", "=="),
        ("f32()", "X", "-> N = 1.1, N == X", "=="),
        ("u8()", "X", "-> X == ebi:sizeof(u8())", "=="),
        ("u8()", "X", "-> X == ?LINE", "=="),
        ("integer(), u8()", "X,Y", "-> X = Y, X == Y", "=="),
        ("float(), f32()", "X,Y", "-> X = Y, X == Y", "=="),
        ("u16(), u8(), u8()", "X,X,Y", "-> X == Y; f(_,_,_) -> false", "=="),
        ("{integer()}, {u8()}", "X,Y", "-> X = Y, X == Y", "=="),
        ("[integer()], [u8()]", "X,Y", "-> X = Y, X == Y", "=="),
        ("[float()], f32()", "X,Y", "-> X = [Y], X == [Y]", "=="),
        ("#{a:=integer()}, u8()", "X,Y", "-> X = #{a=>Y}, X == #{a=>Y}", "=="),
        ("u8()", "X", "-> X == (case true of true -> 1 end)", "=="),
        ("u8()", "X", "-> X == 0 + 1", "=="),
        ("i32(), u64()", "X,Y", "when X < Y -> true; f(_,_) -> false", "<"),
        ("i32(), u64()", "X,Y", "-> false andalso X >= Y", ">="),
        ("f32(), f64()", "X,Y", "-> true orelse X /= Y", "/="),
        ("number()", "X", "-> X > 1", ">"),
        ("number()", "X", "-> 1.0 == X", "=="),
        ("u8() | u16()", "X", "-> X == 1", "=="),
        ("u8() | u16(), u16()", "X,Y", "-> X < Y", "<"),
        ("f32() | f64()", "X", "-> 1.1 == X", "=="),
        ("term()", "X", "-> X == 0", "=="),
        ("term()", "X", "-> X == {ok, 1}", "=="),
        ("tuple()", "X", "-> X == {ok, 1.0}", "=="),
        ("A, B", "X,Y", "-> X == Y", "=="),
        ("i32(), u64()", "X,Y", "-> {ok,{X}} == {ok,{Y}}", "=="),
        ("i32(), u64()", "X,Y", "-> [1, X] /= [1, Y]", "/="),
        ("[u8()]", "Xs", "-> [0, 1.0] == Xs", "=="),
        ("", "", "-> #{k => 1} == #{k => 1.0}", "=="),
        ("atom()", "K", "-> #{K => 1} == #{K => 1.0}", "=="),
        ("atom(), u32(), u8()", "K,X,Y", "-> A = #{K=>X}, B = #{K=>Y}, A == B", "=="),
        ("atom(), u8()", "K,Y", "-> A = #{K=>1}, A == #{K=>Y}", "=="),
        ("integer(), u8(), u16()", "K,X,Y", "-> B = #{a=>ok}, B#{K=>X} == B#{K=>Y}", "=="),
        ("integer(), u8()", "K,X", "-> B = #{K=>1}, B#{a=>ok} == #{K=>X, a=>ok}", "=="),
        ("atom(), u8(), u16()", "K,X,Y", "-> #{a=>Y, K=>X} == #{a=>Y}", "=="),
        ("boolean(), u8(), u16()", "B,X,Y",
         "-> M = case B of true -> #{a=>X,z=>ok}; false -> #{a=>Y} end, M == #{a=>Y}", "=="),
        ("boolean(), u8(), u16()", "B,X,Y",
         "-> M = case B of true -> #{a=>X,z=>ok}; false -> #{z=>ok,a=>Y} end, "
         "M == #{a=>Y,z=>ok}", "=="),
        ("boolean(), u8(), u16()", "B,X,Y",
         "-> M = case B of true -> #{a=>X}; false -> #{b=>Y} end, M#{k=>k} == #{a=>Y}", "=="),
        ("boolean(), u8(), u16()", "B,X,Y",
         "-> case B of true -> M=#{a=>X,z=>ok}; false -> M=#{z=>ok} end, "
         "M == #{a=>Y,z=>ok}", "=="),
        ("boolean(), atom(), u8(), u16()", "B,K,X,Y",
         "-> T = case B of true -> V=#{K=>X,z=>ok}, {V}; false -> {#{z=>ok}} end, "
         "T == {#{K=>Y,z=>ok}}", "=="),
        ("boolean(), u8()", "B,X",
         "-> M = case B of true -> #{a=>1}; false -> #{} end, M == #{a=>X}", "=="),
        ("", "", "-> #{1.0=>1.0} == #{1.0=>1}", "=="),
        ("", "", "-> {ok,{1}} == {ok,{1.0}}", "=="),
        ("", "", "-> {error(stop),1} == {a,1.0}", "=="),
        ("", "", "-> [error(stop),1] == [a,1.0]", "=="),
        ("", "", "-> {#{i=>error(stop),j=>1}} == {#{i=>a,j=>1.0}}", "=="),
        ("boolean(), u8(), u32()", "B,X,Y",
         "-> T = case B of true -> {ok,X}; false -> {ok,Y} end, element(2,T) == Y", "=="),
        ("boolean(), u8(), u32()", "B,X,Y",
         "-> L = case B of true -> [X]; false -> [Y] end, hd(L) == Y", "=="),
        ("boolean(), atom(), u8(), u32()", "B,K,X,Y",
         "-> M = case B of true -> #{K=>X}; false -> #{i=>Y} end, map_get(i,M) == Y", "=="),
        ("boolean(), atom(), u8(), u32()", "B,K,X,Y",
         "-> M = case B of true -> #{K=>X}; false -> #{i=>Y} end, #{i:=A} = M, A == Y", "=="),
        ("boolean(), u8(), u32()", "B,X,Y", "-> V = case B of true -> X; false -> Y end, V == Y", "=="),
        ("u32() | u8(), integer()", "X,Y", "when X =:= 1 -> X == Y; f(_,_) -> false", "=="),
        ("u32(), u8()", "X,Y", "-> if X > 0 -> X == Y; true -> false end", "=="),
        ("{u32()}, u8()", "{0},_", "-> false; f({X},Y) -> X == Y", "=="),
        ("u32(), u8()", "X,Y", "when X < 256 -> X == Y; f(_,_) -> false", "=="),
        ("u32(), u8()", "X,Y", "when X =:= 1 -> X == Y; f(_,_) -> false", "=="),
        ("u32(), u8()", "X,Y", "when X >= 256 -> false; f(X,Y) -> X == Y", "=="),
        ("u32(), u8()", "X,Y", "when X < 256 -> Z = X, Z == Y; f(_,_) -> false", "=="),
    ):
        reject(root, source(types, args, body), marker, options=("--no-normalization-cache",))
    for other in ("integer()", "u8()"):
        reject(root, source(other, "Y", "-> T = #r{x=1}, T#r.x == Y",
                            "-record(r, {x :: u32()}).\n"), "==")
    # A second join must preserve the comparison format of each possible
    # field, independently of which outer alternative is visited first.
    for x, y, read in (("{V}", "{Y}", "element(1,T)"),
                       ("[V]", "[Y]", "hd(T)"),
                       ("#{i=>V}", "#{i=>Y}", "map_get(i,T)"),
                       ("#{i=>V}", "M", "map_get(i,T)"),
                       ("#{i=>X,K=>Y}", "M", "map_get(i,T)")):
        for a, b in ((x, y), (y, x)):
            body = ("-> V = case D of true -> X; false -> Y end, "
                    f"T = case B of true -> {a}; false -> {b} end, {read} == Y")
            reject(root, source("boolean(),boolean(),u8(),u32(),atom(),#{i:=u32()}",
                                "B,D,X,Y,K,M", body), "==")
    for branch in ("#{other=>X}", "#{K=>X}"):
        for a, b in ((branch, "M"), ("M", branch)):
            body = f"-> T = case B of true -> {a}; false -> {b} end, map_get(other,T) == Y"
            reject(root, source("boolean(),atom(),u8(),u32(),#{atom()=>u32(),i=>u8()}",
                                "B,K,X,Y,M", body), "==")
    reject(root, source("u8()", "Y", "-> #r{x=1} == {r,Y}",
                        "-record(r, {x :: u32()}).\n"), "==")
    reject(root, source("narrow(), u16()", "X,Y", "-> X == Y", "-type narrow() :: u8().\n"),
           "==", modes=("check", "verify", "build"))
    reject(root, source("i32()", "X", "-> g(X)", "g(A) -> A == 1.0.\n"), "==")
    reject(root, source("", "", "-> {1.0} == {1}", "-total([f/0]).\n"), "==",
           modes=("check", "verify", "build"))
    for kind, test, literal in (("u8", "X < 256", "256"), ("u8", "-1 == X", "1"),
                                ("u8", "{error(stop),256} == {a,X}", "256"),
                                ("i8", "X /= -129", "129"), ("i8", "128 > X", "128"),
                                ("f32", "3.5e38 == X", "3.5e38")):
        reject(root, source(f"{kind}()", "X", "-> " + test), literal, error="E_NUMERIC_RANGE")


def compatible(root):
    for types, args, body in (
        ("byte(), 0..65535", "X,Y", "-> X < Y"),
        ("integer(), u8(), integer()", "X,Y,Z", "-> X = Y, X == Z"),
        ("float(), f32(), float()", "X,Y,Z", "-> X = Y, X == Z"),
        ("u16(), u8(), u16()", "X,X,Y", "-> X == Y; f(_,_,_) -> false"),
        ("[integer()], [u8()], [integer()]", "X,Y,Z", "-> X = Y, X == Z"),
        ("number()", "X", "when is_integer(X), X > 1 -> true; "
                          "f(X) when is_float(X), X > 1.0 -> true; f(_) -> false"),
        ("number()", "X", "-> is_float(X) andalso X > 0.0"),
        ("u32(), u32()", "X,Y", "when X < 256 -> X == Y; f(_,_) -> false"),
        ("u32(), u32()", "X,Y", "when X =:= 1 -> X == Y; f(_,_) -> false"),
        ("u32(), u8()", "X,Y", "-> X =:= Y"),
        ("i32(), u64()", "X,Y", "-> {X} /= {Y, 1.0}"),
        ("f32(), u8()", "X,Y", "-> [X, Y] == [1.1, 255]"),
        ("f32()", "X", "-> #{k=>X} == #{k=>1.1}"),
        ("atom(), u8()", "K,Y", "-> #{K=>Y} == #{K=>1}"),
        ("atom()", "K", "-> #{K=>1.0, K=>1} == #{K=>1}"),
        ("u8()", "X", "-> [error(stop),1] == [a,X]"),
        ("atom(), u8()", "K,Y", "-> A = #{K=>Y}, A == #{K=>1}"),
        ("", "", "-> #{1=>1.0} == #{1.0=>1}"),
        ("", "", "-> #{0.0=>1.0} == #{-0.0=>1}"),
        ("", "", "-> #{1.0=>1.0} == #{2.0=>1}"),
        ("integer(), u8()", "K,X", "-> B = #{K=>1.0}, B#{K=>X} == #{K=>X}"),
        ("integer(), u8()", "K,X", "-> B = #{}, B#{K=>X} == B#{K=>1}"),
        ("map(), u8()", "M,X", "-> M#{k=>X} == #{k=>X}"),
        ("atom(), u8(), u16()", "K,X,Y", "-> #{K=>X, a=>Y} == #{a=>Y}"),
        ("atom(), u8(), u16()", "K,X,Y", "-> #{a=>Y} == #{K=>X, a=>Y}"),
        ("boolean(), u8(), u16()", "B,X,Y",
         "-> M = case B of true -> #{a=>X}; false -> #{b=>Y} end, M#{a=>Y} == #{a=>Y}"),
        ("boolean(), u8()", "B,X",
         "-> M = case B of true -> #{a=>X}; false -> #{} end, M == #{a=>1}"),
        ("", "", "-> #{k=>1.0, k=>1} == #{k=>1}"),
        ("", "", "-> {1,{2.0}} =/= {1.0,{2}}"),
        ("", "", "-> {ok, 1} == {ok, 1}"),
    ):
        (root / "numbers.ebi").write_text(source(types, args, body))
        subprocess.run([EBI, "check", "numbers.ebi"], cwd=root, check=True)
    (root / "numbers.ebi").write_text(source("u32()", "Y", "-> T = #r{x=1}, T#r.x == Y",
                                             "-record(r, {x :: u32()}).\n"))
    subprocess.run([EBI, "check", "numbers.ebi"], cwd=root, check=True)
    (root / "numbers.ebi").write_text(source("word(), u32()", "X,Y", "-> X == Y",
                                             "-type word() :: u32().\n"))
    subprocess.run([EBI, "check", "numbers.ebi"], cwd=root, check=True)
    (root / "numbers.ebi").write_text(source("f32()", "X", "-> {ok,{X}} == {ok,{1.1}}"))
    p = subprocess.run([EBI, "check", "numbers.ebi", "--dump-core", "--dump-runtime"],
                       cwd=root, check=True, text=True, capture_output=True)
    assert p.stdout.count(":: {ok, {ebi:f32()}}") == 4 and "{float()}" not in p.stdout, p.stdout


def interfaces(root):
    supplier = root / "library" / "supplier.ebi"
    supplier.parent.mkdir()
    supplier.write_text("-module(supplier).\n-export([read/0]).\n"
                        "-spec read() -> u8().\nread() -> 1.\n")
    subprocess.run([EBI, "check", supplier, "--emit-interface", "-o", "dist"], cwd=root, check=True)
    for folder in ("library", "dist"):
        reject(root, source("u32()", "X", "-> supplier:read() == X"), "==",
               modes=("check", "verify", "build"), options=("-I", folder))


def publication(root):
    def inventory():
        return {p.name: p.read_bytes() for p in (root / "saved").iterdir() if p.is_file()}

    cmd = [EBI, "build", "numbers.ebi", "-o", "saved", "--emit-llvm", "--emit-interface"]
    (root / "numbers.ebi").write_text(source("u8()", "X", "-> X == 1"))
    subprocess.run(cmd, cwd=root, check=True)
    before = inventory()
    assert {"numbers.o", "numbers.ebii", "numbers.ll"} <= before.keys()
    (root / "numbers.ebi").write_text(source("u8()", "X", "-> X == 1.0"))
    p = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
    assert p.returncode == 1 and ERROR in p.stderr, p
    assert inventory() == before


with TemporaryDirectory(prefix="ebi-comparisons-") as tmp:
    folder = Path(tmp)
    incompatible(folder)
    compatible(folder)
    interfaces(folder)
    publication(folder)
