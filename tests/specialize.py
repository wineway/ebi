#!/usr/bin/env python3
"""B06/B07/B13. Explicit, partial and checked generic specialization paths."""
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

EBI = Path(sys.argv[1]).resolve()
ID = """-spec id(A) -> A.
id(X) -> X.
"""
PAIR = """-spec transform(A,B) -> {A,B}.
transform(X,Y) -> {X,Y}.
"""


def invoke(program, *flags, action="check", code=None):
    path = work / "special.ebi"
    path.write_text("-module(special).\n" + program)
    env = dict(os.environ, EBI_ROCQ=str(work / "no-rocq-for-ordinary-types"))
    result = subprocess.run((EBI, action, path, *flags), cwd=work, env=env,
                            text=True, capture_output=True, timeout=45)
    output = (result.stdout + result.stderr).strip()
    if result.returncode != int(code is not None) or (code and (
            not re.search(rf"\.(ebi|hrl):\d+:\d+: error: {code}\b", output)
            or re.search("internal error|terminate called|Sanitizer|runtime error:", output))):
        raise AssertionError(f"expected {code or 'success'}\n{output}\n{program}")
    return output


def expect(text, *needles):
    for needle in needles:
        if needle not in text:
            raise AssertionError(f"missing {needle!r}\n{text}")


with TemporaryDirectory(prefix="ebi-specialize-") as tmp:
    work = Path(tmp)
    body = """-export([main/0]).
-specialize(id/1, [{A, integer()}, {A, binary()}, {A, integer()}]).
-specialize(transform/2, [[{B, atom()}, {A, integer()}]]).
-specialize(transform/2, [[{A, integer()}, {B, atom()}]]).
""" + ID + PAIR + """
-spec fixed(B) -> {integer(),B}.
fixed(V) -> transform(7,V).
-spec main() -> {integer(), binary(), ok, {integer(),ready}, {integer(),binary()}}.
main() -> {id(42),id(<<1>>),id(ok),fixed(ready),fixed(<<2>>)}.
"""
    dump = invoke(body, "--dump-core")
    expect(dump, "specialization full A=integer() requests=2",
           "specialization full A=binary() requests=1", "specialization full A=ok",
           "specialization full A=integer() B=atom() requests=2",
           "specialization partial A=7", "specialization generic automatic_limit=")
    if dump.count("specialization full A=integer() requests=2") != 1:
        raise AssertionError(f"duplicate requests must share an instance\n{dump}")
    off = invoke(body, "--dump-core", "--no-partial-specialization")
    expect(off, "partial specialization disabled", "specialization full A=integer() requests=2")
    if "specialization partial" in off:
        raise AssertionError(f"unexpected partial instance\n{off}")
    for flags in ((), ("--no-partial-specialization",)):
        runtime = invoke(body, *flags, "--dump-runtime")
        expect(runtime, "function special:main/0", "atom ready", "int 42", "atom ok")
        entry = runtime.split("function special:main/0", 1)[1].split("  function ", 1)[0]
        results = re.findall(r"arg\[\d+\] call \S+ -> special:\S+/1 :: (.+?) value=", entry)
        assert results == ["42", "binary()", "ok", "{integer(), ready}", "{integer(), binary()}"], entry
    print("PASS requests, deduplication, partial instances and erased call sites")

    # The generic body and a concrete caller must agree about ownership even
    # when an optimization is disabled. This specialization has no call site.
    requested = """-specialize(pass/1, [{A, buffer()}]).
-spec pass(unique(A)) -> A.
pass(X) -> X.
"""
    expect(invoke(requested, "--dump-core", "--no-partial-specialization"),
           "specialization full A=ebi_mem:buffer() requests=1",
           "result inferred unique from argument 1")
    identity = "-specialize(id/1,[{A,buffer()}]).\n" + ID
    expect(invoke(identity, "--dump-core"), "parameter 1 inferred unique",
           "result inferred unique from argument 1")
    rejected = identity.replace("-spec id(A)", "-spec id(borrow(A))")
    expect(invoke(rejected, code="E_SPECIALIZE"), "special:id/1", ": declaration here",
           "E_PERMISSION", "cannot return a borrowed resource")
    print("PASS explicit resource specialization is rechecked")

    residual = """-spec assign(A,B) -> {A,B} when B :: ebi:copy().
assign(X,Y) -> {X,Y}.
-spec fixed(T) -> {integer(),T}.
fixed(Z) -> assign(7,Z).
"""
    summary = invoke(residual, "--dump-core")
    expect(summary, "specialization partial A=7")
    if summary.count("usage B requires Copy") != 2:
        raise AssertionError(f"partial instance dropped the constraint on B\n{summary}")
    invalid = residual + """-spec use(unique(buffer())) -> ok.
use(B) -> fixed(B), ok.
"""
    for flags in ((), ("--no-partial-specialization",)):
        expect(invoke(invalid, *flags, code="E_COPY"), "does not satisfy Copy")
    print("PASS abstract constraints survive partial specialization and fallback")

    for target, bindings, function, reason in [
        ("id/1", "[{Z,integer()}]", ID, "unknown parameter"),
        ("id/1", "[[{A,integer()},{A,atom()}]]", ID, "conflicting binding"),
        ("id/1", "[{A,B}]", ID, "concrete runtime type"),
        ("transform/2", "[{A,integer()}]", PAIR, "missing binding for B"),
        ("transform/2", "[{A,integer()},{B,atom()}]", PAIR, "missing binding for B"),
        ("id/1", "[{A,integer()}]", "id(X) -> X.\n", "with -spec"),
        ("id/1", "[{A,integer()}]", "-spec id(integer()) -> integer().\nid(X) -> X.\n",
         "no type parameters"),
        ("id/1", "[{A,binary()}]", ID.replace("-> A.", "-> A when A :: integer()."),
         "violates integer()"),
        ("id/1", "[{A,buffer()}]", ID.replace("-> A.", "-> A when A :: ebi:copy()."),
         "does not satisfy Copy"),
    ]:
        message = invoke(f"-specialize({target}, {bindings}).\n" + function, code="E_SPECIALIZE")
        expect(message, reason, ": declaration here")
    invoke("-specialize(absent/1,[{A,integer()}]).\n" + ID, code="E_SPECIALIZE")
    for bindings in ("[]", "[[]]"):
        invoke(f"-specialize(id/1,{bindings}).\n" + ID, code="E_SPECIALIZE_SHAPE")
    (work / "fake.hrl").write_text("-specialize(id/1,[{A,integer()}]).\n")
    invoke('-include("fake.hrl").\n' + ID, code="E_UNTRUSTED_INTERFACE")
    print("PASS invalid requests and untrusted headers")

    # Binding validation runs before proof generation. This constant body
    # needs no coverage or equality proof, even for an unused instance.
    indexed = """-spec score(vec(Width, integer()), vec(Width, integer())) -> integer().
score(_, _) -> 0.
"""
    valid = "-specialize(score/2, [{Width,0}, {Width,4}, {Width,4}]).\n" + indexed
    report = invoke(valid, "--dump-core")
    expect(report, "specialization full Width=0 requests=1", "specialization full Width=4 requests=2")
    assert report.count("  instance special:score/2") == 2, report
    for binding, reason in [
        ("{N,4}", "unknown parameter N"),
        ("[{Width,4},{Width,8}]", "conflicting binding for Width"),
        ("[{Width,4},{Width,4}]", "conflicting binding for Width"),
        ("{Width,-1}", "nonnegative integer literal"),
        ("{Width,Length}", "nonnegative integer literal"),
        ("{Width,integer()}", "nonnegative integer literal"),
        ("{Width,ebi:add(2,2)}", "nonnegative integer literal"),
        ("{Width,3..5}", "nonnegative integer literal"),
    ]:
        source = f"-specialize(score/2, [{binding}]).\n" + indexed
        expect(invoke(source, code="E_SPECIALIZE"), reason, "special:score/2", ": declaration here")
    for wrong in (
        indexed.replace("Width", "Other", 1),
        indexed.replace("Width", "ebi:add(Width,0)", 1),
        indexed.replace("integer()", "A", 1),
        indexed.replace("-> integer()", "-> non_neg_integer()"),
        indexed.replace("vec(Width, integer())", "ebi:nat(Width)"),
    ):
        source = "-specialize(score/2, [{Width,4}]).\n" + wrong
        expect(invoke(source, code="E_SPECIALIZE"), "sharing a length parameter", ": declaration here")
    print("PASS length parameters require a shared index and a nonnegative integer literal")

    recursion = """-spec loop(A) -> ok.
loop(X) -> loop({X,X}).
-spec test() -> ok.
test() -> loop(test).
"""
    expect(invoke(recursion, "--dump-core"), "growing recursion")
    stable = """-spec loop(A) -> ok.
loop(X) -> loop(X).
-spec test() -> ok.
test() -> loop(test).
"""
    expect(invoke(stable, "--dump-core"), "specialization full A=test requests=0 reused=1")
    many = ID + "-export([main/0]).\n-spec main() -> ok.\nmain() -> "
    many += ", ".join(f"id(item{i})" for i in range(40)) + ", ok.\n"
    report = invoke(many, "--dump-core")
    expect(report, "generic reuse 8 (automatic limit)")
    if report.count("instance special:id/1") != 32 or "atom ok" not in invoke(many, "--dump-runtime"):
        raise AssertionError(f"automatic limit must retain the checked generic body\n{report}")
    print("PASS recursive instances and checked fallback")

    # Required instances must not silently fall back to an unverified
    # representation. Counting shared type nodes alone misses this growth.
    expanding = """-spec loop(A) -> ok.
loop(X) -> loop({X,X}).
-spec invoke(fun((buffer()) -> ok)) -> ok.
invoke(F) -> loop(F).
"""
    expect(invoke(expanding, code="E_INSTANCE_LIMIT"), "recursive shape limit",
           "special:loop/1 -> special:loop/1")
    print("PASS mandatory recursive shape limit")
