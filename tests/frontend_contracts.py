"""Exercise A04, A08 and A09 from source attributes through the native ABI."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from textwrap import dedent

from frontend_cases import proof_enabled, run_scalar, runtime_enabled

EBI = str(Path(sys.argv[1]).resolve())


def test(source, *, action="check", error=None, line=None, filename="decl.ebi", proof=False, expect=()):
    path = root / "decl.ebi"
    path.write_text("-module(decl).\n" + dedent(source).strip() + "\n")
    args = [EBI, action, path.name, "-o", "out"]
    if action == "check":
        args.extend(["--dump-core", "--dump-runtime"])
    env = dict(os.environ)
    if not proof:
        env["EBI_ROCQ"] = str(root / "no-rocq")
    p = subprocess.run(args, cwd=root, env=env, capture_output=True, timeout=300, text=True)
    report = p.stdout + "\n" + p.stderr
    if p.returncode != (1 if error else 0):
        raise AssertionError(f"{path.read_text()}\nexpected {error or 'success'}, got {report}")
    if error:
        anchor = rf"{re.escape(filename)}:{line or '[0-9]+'}:[0-9]+: error: {error}"
        if not re.search(anchor, p.stderr) or (root / "out" / "decl.o").exists():
            raise AssertionError(f"expected {anchor!r} with no artifact\n{path.read_text()}{report}")
    for item in expect:
        if item not in report:
            raise AssertionError(f"missing {item!r}\n{report}")
    return p


with tempfile.TemporaryDirectory(prefix="ebi-contracts-") as directory:
    root = Path(directory)
    definition = "\n-spec f(integer()) -> integer().\nf(X) -> X."
    for attr in [
        "-check(f/1,[pure]).", "-check([f/1],[pure]).", "-check({[],[pure]}).",
        "-check({f/1,[]}).", "-check({f/1,pure}).", "-check({f/1,[X]}).",
        "-check({f/1,[pure],ok}).", "-check({f/-1,[pure]}).",
        "-check({f/256,[pure]}).", "-total([]).", "-native(f/1).",
    ]:
        test(attr + definition, error="E_CHECK_SHAPE", line=2)
    for req in ["proof", "layout", "unknown"]:
        test(f"-check({{f/1,[{req}]}})." + definition, error="E_CHECK_UNKNOWN", line=2)
    for target in ["f/0", "f/2", "[f/1,absent/1]"]:
        test(f"-check({{{target},[pure]}})." + definition, error="E_CHECK_TARGET", line=2)
    test("-check({f/1,[pure]}).\n-spec f(atom()) -> atom().", error="E_CHECK_TARGET", line=2)
    for req in ["-total([f/1]).", "-check({f/1,[native]}).", "-check({f/1,[total]})."]:
        test("-proof([f/1]).\n" + req + definition, error="E_CHECK_CONFLICT", line=2,
             expect=("decl.ebi:3:",))
    test("-export([f/1]).\n-export_ebi([f/1])." + definition,
         error="E_EXPORT_CONFLICT", line=3, expect=("decl.ebi:2:",))
    test("-export_ebi([])." + definition, error="expected a non-empty", line=2)
    test("-export_ebi([f/1]).\nf(X) -> X.", error="missing -spec", line=3)
    (root / "fake.hrl").write_text("-export_ebi([f/1]).\n-spec fake:f(atom()) -> atom().\n")
    test('-include("fake.hrl").' + definition, error="E_UNTRUSTED_INTERFACE",
         filename="fake.hrl", line=1)
    if proof_enabled():
        test("""
            -check({[start/0, next/1], [pure]}).
            -check({next/1, [total, pure, total]}).
            -total([next/1]).
            -total([next/1]).
            -spec start() -> nat().
            start() -> next(1).
            -spec next(nat()) -> ebi:nat().
            next(N) -> N + 1.
        """, proof=True, expect=("runtime decl:start/0", "total decl:next/1", "nat() -> ebi:nat/0"))
        print("PASS 1 Rocq totality and alias check")
    test("""
        -check({quot/2, [pure]}).
        -spec quot(integer(),integer()) -> integer().
        quot(X,Y) -> X div Y.
    """, expect=("runtime decl:quot/2",))
    for req in ["native", "zero_alloc", "no_alloc", "no_gc"]:
        for attr in [f"-check({{f/1,[{req}]}}).", f"-{req}([f/1])."]:
            test(attr + definition, action="build", error="E_TARGET_CAPABILITY", line=2,
                 expect=(req, "decl:f/1"))
    combined = test("""
        -check({[f/1,f/0], [pure, no_alloc]}).
        -zero_alloc([f/1]).
        -no_alloc([f/0]).
        -spec f(integer()) -> integer().
        f(X) -> X.
        -spec f() -> ok.
        f() -> ok.
    """, expect=("decl:f/1", "decl:f/0", "zero_alloc", "no_alloc", "pure"))
    if "no_gc" in combined.stdout:
        raise AssertionError("no_alloc must not imply no_gc")
    repeated = test("-check({[f/1,f/1],[pure,pure]})." + definition)
    for label in ("declared", "requires"):
        sites = re.search(rf"  {label} pure (.*)", repeated.stdout).group(1).split()
        if len(sites) != 2 or len(set(sites)) != 2:
            raise AssertionError(repeated.stdout)

    # Same spelling, three different declarations. Read the entire module
    # before resolving an unqualified type, including indirect alias uses.
    shadow = test("""
        -spec unwrap(unique(buffer())) -> binary().
        unwrap({tag,X}) -> X.
        -spec buffer() -> tag.
        buffer() -> tag.
        -type saved() :: ebi:unique(ebi_mem:buffer()).
        -type sized(N) :: buffer(N).
        -type saved_alias() :: saved().
        -type buffer() :: binary().
        -type unique(A) :: {tag,A}.
    """, expect=("buffer() -> decl:buffer/0 at decl.ebi:9:",
                 "unique(buffer()) -> decl:unique/1 at decl.ebi:10:",
                 "buffer(N) -> ebi:buffer/1", "ebi_mem:buffer() -> ebi_mem:buffer/0",
                 "ebi:unique(ebi_mem:buffer()) -> ebi:unique/1",
                 "runtime decl:unwrap/1 ({tag, binary()}) -> binary()",
                 "runtime decl:buffer/0"))
    if shadow.stderr.count("W_TYPE_SHADOW") != 2:
        raise AssertionError(shadow.stderr)
    test("""
        -type short(N,A) :: {array(N,A),slice(A),slice(N,A),vec(N,A),nat(N),fin(N)}.
        -type full(N,A) :: {ebi:array(N,A),ebi:slice(A),ebi:slice(N,A),ebi:vec(N,A),
                            ebi:nat(N),ebi:fin(N)}.
        -type modes() :: {borrow(buffer()),borrow_mut(buffer()),unique(buffer()),
                          local({byte()}),once(fun(() -> ok))}.
        -spec keep(array(4, u8())) -> ebi:array(4, ebi:u8()).
        keep(X) -> X.
    """, expect=("array(N, A) -> ebi:array/2", "ebi:array(N, A) -> ebi:array/2",
                 "fin(N) -> ebi:fin/1", "ebi:fin(N) -> ebi:fin/1",
                 "runtime decl:keep/1 (ebi:array(4, ebi:u8())) -> ebi:array(4, ebi:u8())"))
    test("-type invalid() :: array(integer(), byte()).", error="E_INDEX_KIND", line=2)
    test("-type invalid() :: once(integer()).", error="E_MODE_KIND", line=2)
    test("-type callback(F) :: once(F).\n-type invalid() :: callback(integer()).",
         error="E_MODE_KIND", line=3)
    for body in ["vec(N,ok)", "array(N,u8())", "buffer(N)", "slice(N,u8())",
                 "nat(N)", "fin(ebi:add(N,1))"]:
        test(f"-type sized(N) :: {body}.\n-type invalid() :: sized(bad).",
             error="E_INDEX_KIND", line=3)
    test("-type invalid() :: ebi:buffer().", error="unknown or malformed ebi type", line=2)

    formats = ["i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128",
               "usize", "isize", "f32", "f64"]
    test("\n".join(f"-spec pass_{fmt}({fmt}()) -> ebi:{fmt}().\npass_{fmt}(X) -> X."
                   for fmt in formats),
         expect=[f"runtime decl:pass_{fmt}/1 (ebi:{fmt}()) -> ebi:{fmt}()" for fmt in formats])
    test("-spec wide(u32(),u32()) -> u64().\nwide(A,B) -> A+B.")
    test("-spec narrow(u32(),u32()) -> u32().\nnarrow(A,B) -> A+B.",
         error="type mismatch", line=3)

    for enable in ["", "-ebi([arena]).\n"]:
        test(enable + """
            -export([main/0]).
            -spec main() -> {stack, arena, ok, done}.
            main() -> {stack,arena,stack(ok),arena(done)}.
            stack(X) -> X.
            arena(X) -> X.
        """, expect=("arg[0] atom stack :: stack", "arg[1] atom arena :: arena",
                     "arg[2] call stack -> decl:stack/1 :: ok",
                     "arg[3] call arena -> decl:arena/1 :: done"))
    test("f(X) -> stack {X}.", error="E_EXTENSION", line=2, expect=("stack:hint(Expr)",))
    test("-ebi([stack]).\nf(X) -> stack X.", error="E_EXTENSION", line=2,
         expect=("remove -ebi([stack])", "rebuild"))
    test("f(X) -> stack:hint(X).", error="E_STACK_SITE", line=2)
    test("f() -> stack:hint(g()).\ng() -> {1}.", error="E_STACK_SITE", line=2)
    test("f(stack:hint({X})) -> X.", error="E_STACK_SITE", line=2)
    test("f(X) -> stack:hint(stack:hint({X})).", error="E_STACK_SITE", line=2,
         expect=("duplicate", "construction at"))
    test("f(X) when stack:hint({X}) =:= X -> X.", error="E_STACK_SITE", line=2)
    test("f() -> stack:hint().", error="E_PLACEMENT", line=2)
    test("f(X) -> stack:hint(X,X).", error="E_PLACEMENT", line=2)
    test("f() -> fun stack:hint/1.", error="E_PLACEMENT", line=2)
    test("-import(stack,[hint/1]).\nf() -> hint({1}).", error="E_PLACEMENT", line=2)
    test("-spec stack:hint(u8()) -> u8().", error="E_PLACEMENT", line=2)
    test("f() -> gc:hint({1,2}).", error="E_TARGET_CAPABILITY", line=2)
    test("hint(X) -> X.\nf() -> hint(stack).", expect=("decl:hint/1",))
    test("f() -> arena 64 of A -> ebi_mem:alloc(A,8) end.", error="E_EXTENSION", line=2)
    test("-ebi([arena]).\nf(A) -> arena 64 of A -> ok end.", error="E_ARENA_BINDING", line=3)
    test("""
        -ebi([arena]).
        -spec f(boolean()) -> ok | {error,atom()}.
        f(Test) -> arena case Test of true -> 8; false -> 16 end of _ -> ok end.
    """)
    points = """
        -export([sum_coords/2, main/0]).
        -type point() :: {byte(), byte()}.
        -spec make_point(byte(), byte()) -> local(point()).
        make_point(X,Y) -> P = stack:hint({X,Y}), P.
        -spec sum_coords(byte(), byte()) -> 0..510.
        sum_coords(X,Y) when is_integer(X), X>=0, X=<255,
                             is_integer(Y), Y>=0, Y=<255 ->
            {A,B} = make_point(X,Y), A+B.
        -spec main() -> 0..510.
        main() -> sum_coords(1,2).
    """
    test(points, expect=("local(point()) -> ebi:local/1",))
    if runtime_enabled(EBI):
        test(points, action="build")
        abi = json.loads((root / "out/decl.abi.json").read_text())
        sites = {(row["kind"], row["bytes"]) for row in abi["stack_sites"]}
        assert sites == {("caller-construction", 2), ("caller-reservation", 2)}, abi
        assert {"ebi_rt_v1_stack_push", "ebi_rt_v1_stack_pop"} <= set(abi["runtime_imports"])
    else:
        test(points, action="build", error="E_TARGET_CAPABILITY", line=5, expect=("stack",))
    test("""
        -export([sum/2]).
        -check({sum/2,[pure]}).
        -spec sum(u8(),u8()) -> u32().
        sum(A,B) -> A+B.
    """, action="build")
    run_scalar(root, ["out/decl.o"], """
        #include <cstdint>
        extern "C" int32_t ebi_4_decl_sum_2(uint32_t*, uint8_t, uint8_t);
        int main() {
            for (unsigned a = 0; a < 256; ++a)
                for (unsigned b = 0; b < 256; ++b) {
                    uint32_t out = 0xffffffff;
                    if (ebi_4_decl_sum_2(&out, a, b) || out != a+b) return 1;
                }
            return 0;
        }
    """)

print("A04/A08/A09 frontend checks passed")
