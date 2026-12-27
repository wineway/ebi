"""B15. Check actual operations and all inherited equations for two instances."""

import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from law_fixtures import LAWS, OPS, instance
from llvm_host import check
from monad_fixtures import MONAD

EBI = Path(sys.argv[1]).resolve()
HERE = Path(__file__).resolve().parent


def invoke(work, *command, error=None, offline=False):
    env = os.environ.copy()
    if offline:
        env.update(EBI_ROCQ=str(work / "missing-rocq"), EBI_ROCQCHK=str(work / "missing-checker"))
    p = subprocess.run([EBI, *command], cwd=work, text=True, capture_output=True, env=env, timeout=600)
    check(p.returncode == int(bool(error)) and (error in p.stderr if error else not p.stderr)
          and not any(s in p.stderr for s in ("internal error", "Sanitizer", "runtime error:")),
          (command, error, p.returncode, p.stdout[-600:], p.stderr[-1400:]))
    if error:
        check("rocq verified" not in p.stdout and "rocq kernel" not in p.stdout
              and "runtime-core" not in p.stdout and "verified with" not in p.stdout, p.stdout[-1200:])
        return p.stderr
    return p.stdout


def declarations(model, out=None):
    expected, laws = set(), set()
    for name in ("option", "result"):
        module = "bind_" + name
        prefix = f"el_bind_5f{name}__{name}__1__"
        for op in OPS:
            expected.add(prefix + op)
        for group, equations in LAWS.items():
            for law in equations:
                expected.add(prefix + law)
                laws.add(f"  rocq verified law {module}:{name}/1 {group}.{law} by {prefix}{law}")
        check(prefix + "type@{u +} : Type@{u} -> Type@{u}" in model, name)
        check("fun A => " + ("option A" if name == "option" else "sum positive A") in model, name)
        check(f"{prefix}bind A B ({prefix}pure A x) f = f x" in model, name)
        check(f"{prefix}bind B C ({prefix}bind A B x f) g" in model, name)
        check(f"{prefix}bind (A -> B) B f (fun g => {prefix}map A B g x)" in model, name)
        check(f"{prefix}ap B C f ({prefix}ap A B g x)" in model, name)
    actual = re.findall(r"^Polymorphic Definition (el_\w+)@", model, re.M)
    check(set(actual) == expected and len(actual) == 34 and len(laws) == 24, actual)
    check("| inl y => (inl y)" in model and "| Some y => (f y)" in model, model[-2000:])
    check(not re.search(r"\b(Axiom|Admitted|Parameter|admit|Abort)\b", model), model[-2000:])
    if out is None:
        return
    claims = re.findall(r"^  rocq kernel (el_\w+) line=(\d+) source=(.+?) axioms=\[\]$", out, re.M)
    check(len(claims) == 34 and {name for name, _, _ in claims} == expected, claims)
    lines = model.splitlines()
    for name, line, origin in claims:
        check(lines[int(line)-1].startswith("Polymorphic Definition " + name + "@"), (name, line))
        module = "bind_option" if "5foption__" in name else "bind_result"
        check(f"{module}.ebi:" in origin, (name, origin))
        if not name.endswith(tuple("__" + op for op in OPS)):
            check(origin.endswith(f"{module}.ebi:3:9"), origin)
    actual = [row for row in out.splitlines() if row.startswith("  rocq verified law ")]
    check(len(actual) == len(laws) and set(actual) == laws, (laws - set(actual), set(actual) - laws))


def offline(work, programs):
    file = work / programs[0]
    request = "-lawful(monad, [option/1])."
    valid = instance("option")
    file.write_text(valid.replace(request, ""))
    ordinary = invoke(work, "check", file, "--dump-core", offline=True)
    check("rocq kernel" not in ordinary, ordinary[-300:])
    bad = [
        (request, request + "\n" + request, "E_LAW_INSTANCE"),
        (request, "-lawful(monad, [option/2]).", "E_LAW_INSTANCE"),
        (request, "-lawful(applicative, [option/1]).", "E_LAW_INSTANCE"),
        (request, "-lawful(monad, [other/1]).", "E_LAW_INSTANCE"),
        ("-behaviour(monad, [option/1]).", "", "E_LAW_INSTANCE"),
        ("-export_type([option/1]).", "", "E_LAW_INSTANCE"),
        ("pure(X) -> {ok, X}", "pure(X) -> self() ! touched, {ok, X}", "E_LAW_UNSUPPORTED"),
        ("F(X);", "F(X), F(X);", "E_LAW_UNSUPPORTED"),
        ("pure(X) -> {ok, X}", "pure(X) -> pure(X)", "E_LAW_UNSUPPORTED"),
    ]
    for old, new, error in bad:
        check(valid.count(old) == 1, old)
        file.write_text(valid.replace(old, new))
        invoke(work, "check", file, error=error, offline=True)
    file.write_text(valid)
    interface = work / "monad.ebi"
    for key in ("pure", "bind"):
        interface.write_text("".join(line for line in MONAD.splitlines(keepends=True)
                                     if not line.startswith(f"-callback {key}(")))
        error = invoke(work, "check", file, error="E_LAW_INSTANCE", offline=True)
        check("declare both pure/1 and bind/2" in error, error)
    interface.write_text(MONAD)
    header = work / "unsafe.hrl"
    header.write_text("-module(unsafe).\n" + request + "\n")
    invoke(work, "check", header, error="E_UNTRUSTED_INTERFACE", offline=True)
    expected = None
    for sources in (programs, programs[::-1]):
        invoke(work, "verify", *sources, "--emit-rocq", "Model.v", "--dump-core",
               error="E_ROCQ_TOOL", offline=True)
        model = (work / "Model.v").read_text()
        declarations(model)
        check(expected is None or expected == model, "law ordering depends on input order")
        expected = model
    print("PASS B15 local selection, untrusted requests, uncovered effects and 34 frozen declarations")


def kernel(work, programs):
    source = HERE / "verification/cases/plus_r.ebi"
    out = invoke(work, "verify", source, *programs, "--dump-core", "--model", "--emit-rocq", "Model.v")
    declarations((work / "Model.v").read_text(), out)
    check("rocq verified goal #1" in out and "42" in out.splitlines(), out[-1400:])
    print("PASS B15 two universal instances alongside a total model and a source proof")
    for name, old, new, term, law in (
        ("option", "pure(X) -> {ok, X}", "pure(_) -> none", "fun A x => None", "left_identity"),
        ("option", "F(X);", "none;", "| Some y => None", "left_identity"),
        ("result", "{error, Why};", "{error, lost};", "| inl y => (inl ", "right_identity"),
    ):
        source = instance(name)
        check(source.count(old) == 1, old)
        path = work / f"bind_{name}.ebi"
        path.write_text(source.replace(old, new))
        error = invoke(work, "verify", path.name, "--dump-core", "--emit-rocq", "Refused.v",
                       error="E_LAW_PROOF")
        check(f"bind_{name}.ebi:3:9: error:" in error and
              f"bind_{name}:{name}/1 LawfulMonad.{law}" in error, error[-1500:])
        model = (work / "Refused.v").read_text()
        check(term in model and model.count("Polymorphic Definition el_") == 17, model[-1500:])
        print(f"PASS B15 rejected {name} {new} at LawfulMonad.{law}")


with TemporaryDirectory(prefix="ebi-laws-") as folder:
    root = Path(folder)
    (root / "monad.ebi").write_text(MONAD)
    files = []
    for kind in ("option", "result"):
        files.append("bind_" + kind + ".ebi")
        (root / files[-1]).write_text(instance(kind))
    if sys.argv[2:] == ["--offline"]:
        offline(root, files)
    else:
        kernel(root, files)
