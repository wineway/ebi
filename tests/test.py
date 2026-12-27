#!/usr/bin/env python3
"""Pre-V1.1 regressions, proof boundaries and native examples."""

import argparse
import json
import os
from pathlib import Path
import re
import sys

from frontend_cases import Suite, artifacts, executable, require, run_scalar
from repair.check import evidence

HERE = Path(__file__).resolve().parent
REPAIR = HERE / "repair"
CASES = REPAIR / "cases"
EXAMPLES = HERE.parent / "examples"
SHARED = {"plus_l", "plus_r", "plus_auto", "safe_sub", "symbolic"}
BAD_INDEX = ("E_UNTRUSTED_FACT", "E_INDEX_EVIDENCE")
REJECT = {
    "value_effect": ("R01", ("E_TOTAL_CALLBACK",), "fun pop", "F()"),
    "unary_effect": ("R01", ("E_TOTAL_CALLBACK",), "fun pop", "F(0)"),
    "effect": ("R01", ("E_TOTAL_CALLBACK",), "fun ping", "F()"),
    "effect_bind": ("R01", ("E_TOTAL_CALLBACK",), "fun ping", "F()"),
    "at": ("R03", BAD_INDEX, "ext:pos()"),
    "atwrap": ("R03", BAD_INDEX, "from_ext()"),
    "atgeneral": ("R03", BAD_INDEX, "ext:pos()"),
    "recheck": ("R03", BAD_INDEX, "ext:pos()"),
    "literal": ("R12", ("E_NAT_SUB",), "ebi:sub("),
    "symbolic": ("R12", ("E_NAT_SUB",), "ebi:sub("),
    "plus_l": ("R12", ("E_REFL",), "ebi:refl()"),
}
ORDINARY = {
    "plain_effect": ("R01", "apply :: non_neg_integer()", "binary_op -", "ref pop -> plain_effect:pop/0"),
    "extra": ("R06", "call accept -> extra:accept/1", "{extra, reference()}", "make_ref"),
}
ARITHMETIC = {
    "safe_sub": "ebi_index_sub (ebi_add k_N 1) 1",
    "plus_r": "((ebi_add k_N 0) = k_N)",
    "plus_auto": "((ebi_add 0 k_N) = k_N)",
}
# Check the original total definitions against both the Rocq evaluation
# and the executable entry. The guarded cases use an explicit host adapter.
MODELS = {
    "identity": ("R01", "0"),
    "unary_ok": ("R01", "0"),
    "shape": ("R02", "false", "{1, 2, 3}", "{1, {2, 3}}"),
    "shape_one": ("R02", "false", "{1}", "1"),
    "shape_double": ("R02", "false", "{{1}}", "{1}"),
    "shape_equal": ("R02", "true", "{1, {2, 3}}", "{1, {2, 3}}"),
}


def fixture(name):
    base = HERE / "verification" / "cases" if name in SHARED else CASES
    return base / (name + ".ebi")


def positions(path, token):
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        for match in re.finditer(re.escape(token), line):
            yield f"{path.name}:{number}:{match.start() + 1}"


def scalar_entry(s, module, value, boolean=False):
    """Link the generated native object and check the caller-owned result slot."""
    directory = s.work / "out"
    abi = json.loads((directory / f"{module}.abi.json").read_text())
    entry, = (e for e in abi["entries"] if e["function"] == f"{module}:main/0")
    payload = entry["payload"]
    require(entry["symbol"] == f"ebi_{len(module)}_{module}_main_0" and not entry["parameters"]
            and entry["visibility"] == "external" and payload["bytes"] == (1 if boolean else 16), entry)
    integer = "__int128" if payload["type"] == "integer()" else "unsigned __int128"
    if boolean:
        integer = "uint8_t"
    actual = run_scalar(s.work, [directory / f"{module}.o"], f"""
#include <cstdint>
#include <cstdio>
extern "C" uint32_t {entry["symbol"]}({integer}*);
int main() {{
    {integer} slot = 17;
    if ({entry["symbol"]}(&slot) || slot != {value}) return 1;
    std::printf("%d\\n", static_cast<int>(slot));
}}
""")
    require(actual == str(value), actual)
    s.record["actual"] = actual


def frontend(s):
    for name in ("demo", "collections", "mailbox", "narrow"):
        filename = name + ".ebi"
        with s.case(name, "ordinary Core without any prover", EXAMPLES / filename):
            core = s.run(s.ebi, "check", filename, "--dump-core", "--dump-runtime")
            require(f"{name}:main/0" in core and f"{filename}:" in core and
                    f"runtime-core entry={name}" in core, core)
            if name == "demo":
                s.run(s.ebi, "build", filename, "-o", "out")
                scalar_entry(s, name, 42)
            else:
                error = s.run(s.ebi, "build", filename, "-o", "out", status=1)
                require(f"{filename}:" in error and "E_LLVM_UNSUPPORTED:" in error and
                        not artifacts(s.work), error)
    with s.case("arity", "arity out of range at arity.ebi:2:12"):
        s.input("arity.ebi", "-module(arity).\n-export([f/256]).\nf() -> ok.\n")
        error = s.run(s.ebi, "check", "arity.ebi", status=1)
        require("arity.ebi:2:12" in error and "arity from 0 to 255" in error, error)


def static(s):
    for name, (group, codes, token, *uses) in REJECT.items():
        source = fixture(name)
        sites = list(positions(source, token))
        require(sites, f"missing diagnostic token {token!r} in {source}")
        # The new call in recheck cannot borrow the guard on the earlier call.
        site = sites[-1] if name == "recheck" else sites[0]
        calls = [loc for use in uses for loc in positions(source, use)]
        require(not uses or calls, f"missing callback use in {source}")
        expected = {"codes": codes, "position": site, "callback_uses": calls}
        extras = [CASES / "ext.hrl", CASES / "general.hrl"] if group == "R03" else []
        with s.case(name, expected, source, *extras):
            s.record["group"] = group
            error = s.run(s.ebi, "build", source.name, "--emit-rocq", "generated.v",
                          "--dump-core", "-o", "out", status=1)
            require(not artifacts(s.work), "unexpected target after failed build")
            locations = re.findall(r"\b\w+\.ebi:\d+:\d+", error)
            require(any(f"{site}: error: {code}:" in error for code in codes), error)
            require(not calls or any(loc in locations for loc in calls), error)
            require("rocq verified goal" not in error, error)
            if group == "R12":
                model = (s.work / "generated.v").read_text()
                raw = "((ebi_add 0 k_N) = k_N)" if name == "plus_l" else "(1 <= 0)" if name == "literal" else "(k_N <= 0)"
                require(raw in model, model)


def dependent(s):
    for name, (group, *checks) in ORDINARY.items():
        with s.case(name, checks, fixture(name)):
            s.record["group"] = group
            ir = s.run(s.ebi, "verify", name + ".ebi", "--dump-runtime")
            require(all(check in ir for check in checks), ir)
            if group == "R01":
                require(ir.count("apply :: non_neg_integer()") == 2, ir)

    for name, (group, expected, *shapes) in MODELS.items():
        with s.case(name, expected, fixture(name)):
            s.record["group"] = group
            path = name + ".ebi"
            result = s.run(s.ebi, "verify", path, "--model", "--emit-rocq", "model.v",
                           "--dump-core")
            require(result.splitlines()[0] == expected, result)
            model = (s.work / "model.v").read_text()
            goals = evidence(result, model)
            output = s.run(s.ebi, "build", path, "--dump-core", "--dump-runtime",
                           "--emit-rocq", "generated.v", "-o", "out")
            require((s.work / "generated.v").read_text() == model, output)
            require(evidence(output, model) == goals, output)
            ir = output.split("runtime-core entry=")[-1]
            if group == "R01":
                require(len(goals) >= 2 and ir.count("apply :: non_neg_integer()") == 2, output)
                scalar_entry(s, name, 0)
            else:
                operands = re.findall(r"^        arg\[[01]\] .+? :: (.+?) value=", ir, re.M)
                require("binary_op =:=" in ir and operands == shapes, ir)
                scalar_entry(s, name, int(expected == "true"), boolean=True)

    for name in ("guarded", "precise"):
        from llvm_host_integer import HOST, exercise
        with s.case(name, "guarded index", fixture(name), CASES / "ext.hrl", CASES / "general.hrl"):
            s.record["group"] = "R03"
            output = s.run(s.ebi, "verify", name + ".ebi", "--dump-core",
                           "--dump-runtime", "--emit-rocq", "generated.v")
            require(evidence(output, (s.work / "generated.v").read_text()), output)
            require(re.search(r"\[external(\d+) >= 0\] \[external\1 < 1\].*external\1 < 1",
                              output), output)
            require(f"rocq verified total {name}:index/2" in output, output)
            release = s.run(s.ebi, "build", name + ".ebi", "-o", "out", *HOST, "-O2",
                            "--emit-llvm", "--emit-rocq", "out/Model.v", "--dump-core")
            model = (s.work / "out/Model.v").read_text()
            require(model == (s.work / "generated.v").read_text() and evidence(release, model), release)
            exercise(s.work, s.work / "out", name)
            s.record["actual"] = "0 -> ok, 1 -> bad_index"

    for name, original in ARITHMETIC.items():
        with s.case(name, "42", fixture(name)):
            s.record["group"] = "R12"
            core = s.run(s.ebi, "build", name + ".ebi", "--dump-core", "--emit-rocq",
                         "generated.v", "-o", "out")
            model = (s.work / "generated.v").read_text()
            require(evidence(core, model) and original in model, model)
            scalar_entry(s, name, 42)


def proofs(s):
    with s.case("reference", "14 closed theorems and a clean kernel audit", REPAIR / "Model.v"):
        output = s.run(s.rocq, "compile", "-q", "Model.v")
        require(output.splitlines() == ["Closed under the global context"] * 14, output)
        s.run(s.rocqchk, "-silent", "-o", "Model")
        record = s.record["commands"][-1]["stderr"]
        require([line.strip() for line in record.splitlines() if line.strip()] == [
            "CONTEXT SUMMARY",
            "===============",
            "* Theory: Set is predicative",
            "* Theory: Rewrite rules are not allowed",
            "* Axioms: <none>",
            "* Constants/Inductives relying on type-in-type: <none>",
            "* Constants/Inductives relying on unsafe (co)fixpoints: <none>",
            "* Inductives whose positivity is assumed: <none>",
        ], record)


def examples(s):
    for name in ("arithmetic", "properties"):
        with s.case(name, "42", EXAMPLES / (name + ".ebi")):
            core = s.run(s.ebi, "verify", name + ".ebi", "--model", "--dump-core",
                         "--emit-rocq", "generated.v")
            require(core.splitlines()[0] == "42" and evidence(core, (s.work / "generated.v").read_text()), core)
    with s.case("vectors", "[{1,3},{2,2},{3,1}]", EXAMPLES / "vectors.ebi"):
        core = s.run(s.ebi, "verify", "vectors.ebi", "--model", "--dump-core",
                     "--emit-rocq", "generated.v")
        require(core.splitlines()[0] == "[{1,3},{2,2},{3,1}]", core)
        require(len(evidence(core, (s.work / "generated.v").read_text())) == 27, core)
    with s.case("client", "checked dependency", EXAMPLES / "client.ebi", EXAMPLES / "vectors.ebi"):
        core = s.run(s.ebi, "verify", "client.ebi", "--dump-core", "--emit-rocq", "generated.v")
        require(evidence(core, (s.work / "generated.v").read_text()), core)
        error = s.run(s.ebi, "verify", "client.ebi", "--model", status=1)
        require("--model requires an exported -total runtime entry" in error, error)
    with s.case("sigma", "{3,[2,3,5]}", EXAMPLES / "sigma.ebi"):
        core = s.run(s.ebi, "verify", "sigma.ebi", "--model", "--dump-core",
                     "--emit-rocq", "generated.v")
        require(core.splitlines()[0] == "{3,[2,3,5]}" and "rocq verified total sigma:pack/1" in core,
                core)
        require(evidence(core, (s.work / "generated.v").read_text()), core)
    for name, answer, symbols in [
        ("families", "2", ("family families:chain/2", "total families:count/1")),
        ("payload", "1", ("total payload:payload/1", "total payload:initial/1")),
    ]:
        with s.case(name, answer, EXAMPLES / (name + ".ebi")):
            core = s.run(s.ebi, "verify", name + ".ebi", "--model", "--dump-core",
                         "--emit-rocq", "generated.v")
            require(core.splitlines()[0] == answer and all("rocq verified " + symbol in core
                                                          for symbol in symbols), core)
            evidence(core, (s.work / "generated.v").read_text())


def repair(s):
    static(s)
    dependent(s)
    require(len(s.report["cases"]) == 24, "repair corpus size changed")


def main():
    suites = {"frontend": frontend, "static": static, "dependent": dependent,
              "proofs": proofs, "examples": examples, "repair": repair}
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("suite", choices=suites)
    parser.add_argument("ebi", nargs="?", default=os.environ.get("EBI", "ebi"), type=executable)
    args = parser.parse_args()
    args.rocq = os.environ.get("EBI_ROCQ", "rocq")
    args.rocqchk = os.environ.get("EBI_ROCQCHK", "rocqchk")
    suite = Suite(args)
    if args.suite == "frontend":
        suite.env["EBI_ROCQ"] = suite.env["EBI_ROCQCHK"] = str(suite.output / "absent")
        required = ("ebi",)
    else:
        required = ("ebi", "rocq", "rocqchk")
    if not suite.tools(*required):
        return suite.save()
    suites[args.suite](suite)
    return suite.save()


if __name__ == "__main__":
    sys.exit(main())
