"""B11. Separate arbitrary-length laws from finite tuple observations."""

import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import require

EBI = Path(sys.argv[1]).resolve()
ROOT = Path(__file__).resolve().parents[1] / "examples/tuples"
SOURCE = (ROOT / "result.ebi").read_text()
REQUEST = "-lawful(tuple_all, [all/1])."
PREFIX = "et_result__all__1__"
OPERATIONS = ("mapped", "promote", "first", "collect", "all", "cases")
LAWS = ("length", "round_trip", "success_iff", "first_error")


def run(work, *args, error=None, offline=False):
    env = os.environ.copy()
    if offline:
        env.update(EBI_ROCQ=str(work / "no-prover"), EBI_ROCQCHK=str(work / "no-checker"))
    p = subprocess.run(args, cwd=work, text=True, capture_output=True, timeout=610, env=env)
    require(p.returncode == int(bool(error)) and (error in p.stderr if error else not p.stderr)
            and not re.search(r"Sanitizer|runtime error:|terminate called|internal error", p.stderr),
            (args, error, p.returncode, p.stdout[-400:], p.stderr[-1400:]))
    if error:
        require(not any(s in p.stdout for s in ("rocq verified", "rocq kernel", "runtime-core")),
                p.stdout[-600:])
    return p.stdout


def declarations(model, core=None):
    names = {PREFIX + name for name in (*OPERATIONS, *LAWS)}
    actual = re.findall(r"^Polymorphic Definition (et_\w+)@\{u \+\}", model, re.M)
    require(len(actual) == 10 and names == set(actual), actual)
    require(not re.search(r"\b(Axiom|Parameter|Admitted|Abort|admit)\b", model), model[-1200:])
    for expected in ("list Type@{u}", "induction ts as [|A rest IH]", "inr (value, values)",
                     "| inl reason => inl reason", "inl e => reason = e",
                     "length ($mapped ts) = length ts",
                     "$all ts (tuple _ ($promote ts (fields _ v))) = inr v",
                     "$all ts x = inr v <-> x = tuple _ ($promote ts (fields _ v))",
                     "$all ts x = inl r <-> $first ts (fields _ x) r"):
        require(expected.replace("$", PREFIX) in model, expected)
    if core is None:
        return
    expected = {f"result:all/1 TupleAll.{law} by {PREFIX}{law}" for law in LAWS}
    reports = re.findall(r"^  rocq verified law (.+)$", core, re.M)
    require(len(reports) == 4 and set(reports) == expected, reports)
    sites = re.findall(r"^  rocq kernel (et_\w+) line=(\d+) source=.*result\.ebi:(\d+):\d+ axioms=\[\]$",
                       core, re.M)
    require(len(sites) == 10 and {s[0] for s in sites} == names, sites)
    for name, line, origin in sites:
        op = name.removeprefix(PREFIX)
        want = 4 if op in (*LAWS, "cases") else 8 if op == "mapped" else 9
        require(model.splitlines()[int(line) - 1].startswith("Polymorphic Definition " + name + "@")
                and int(origin) == want, (name, line, origin))


def offline(work):
    source = work / "result.ebi"
    source.write_text(SOURCE.replace(REQUEST, ""))
    out = run(work, EBI, "check", "collect.ebi", "--dump-runtime", "--dump-core", offline=True)
    require("  instance result:all/1" in out and "rocq kernel" not in out, out[-800:])
    for old, new, error in (
        (REQUEST, REQUEST + "\n" + REQUEST, "E_LAW_INSTANCE"),
        (REQUEST, "-lawful(tuple_all, [all/2]).", "E_LAW_INSTANCE"),
        (REQUEST, "-lawful(tuple_all, [result/1]).", "E_LAW_INSTANCE"),
        ("-export_ebi([all/1]).", "", "E_LAW_INSTANCE"),
        ("ebi:tuple_map(result, Ts)", "unique(ebi:tuple_map(result, Ts))", "E_LAW_INSTANCE"),
        ("ebi:tuple_all(Items)", "ebi:tuple_all(Unrelated)", "E_TUPLE_MAP"),
        ("ebi:tuple_all(Items)", "ok, ebi:tuple_all(Items)", "E_TUPLE_MAP"),
        ("{error, atom()}", "{error, binary()}", "E_TUPLE_RESULT"),
    ):
        require(SOURCE.count(old) == 1, old)
        source.write_text(SOURCE.replace(old, new))
        run(work, EBI, "check", source, offline=True, error=error)
    source.write_text("-module(result).\n-export_ebi([all/1]).\n" + REQUEST +
                      "\n-spec all(i32()) -> i32().\nall(X) -> X.\n")
    run(work, EBI, "check", source, offline=True, error="E_LAW_INSTANCE")
    source.write_text(SOURCE)
    previous = None
    for index, args in enumerate((("result.ebi",), ("collect.ebi",), ("many.ebi", "collect.ebi"))):
        name = f"Rendered{index}.v"
        run(work, EBI, "verify", *args, "--emit-rocq", name, offline=True, error="E_ROCQ_TOOL")
        model = (work / name).read_text()
        declarations(model)
        require(previous in (None, model), "template depends on a finite set of calls")
        previous = model
    source.write_text(SOURCE.replace("all/1", "gather/1").replace(" all(", " gather(")
                      .replace("\nall(", "\ngather("))
    run(work, EBI, "verify", "result.ebi", "--emit-rocq", "Renamed.v", offline=True,
        error="E_ROCQ_TOOL")
    require((work / "Renamed.v").read_text() == previous.replace(PREFIX, "et_result__gather__1__"),
            "renamed source must select the same intrinsic")
    print("PASS B11 request checks, renamed function and unchanged model for zero or many calls")


def kernel(work):
    core = run(work, EBI, "verify", "collect.ebi", "many.ebi", "--dump-core", "--dump-runtime",
               "--emit-rocq", "Original.v")
    model = (work / "Original.v").read_text()
    declarations(model, core)
    require(core.count("  instance result:all/1") >= 4, core[-800:])
    # Check shape boundaries and values independently of the induction proof.
    observer = """
Example empty : $all [] (tuple ($mapped []) tt) = inr (tuple [] tt) := eq_refl.
Example one : $all [nat] (tuple ($mapped [nat]) (inr 9, tt)) =
    inr (tuple [nat] (9, tt)) := eq_refl.
Example pair : $all [nat; nat] (tuple ($mapped [nat; nat]) (inr 4, (inr 9, tt))) =
    inr (tuple [nat; nat] (4, (9, tt))) := eq_refl.
Example nested : $all [bool; ETuple [nat]]
    (tuple ($mapped [bool; ETuple [nat]]) (inr true, (inr (tuple [nat] (7, tt)), tt))) =
    inr (tuple [bool; ETuple [nat]] (true, (tuple [nat] (7, tt), tt))) := eq_refl.
Example first : $all [nat; bool; nat]
    (tuple ($mapped [nat; bool; nat]) (inr 4, (inl 3%positive, (inl 5%positive, tt)))) = inl 3%positive := eq_refl.
Fail Definition wrong : $all [nat; nat] (tuple ($mapped [nat; nat]) (inr 4, (inr 9, tt))) =
    inr (tuple [nat; nat] (9, (4, tt))) := eq_refl.
Fail Definition wrong_reason : $all [nat; bool; nat]
    (tuple ($mapped [nat; bool; nat]) (inr 4, (inl 3%positive, (inl 5%positive, tt)))) = inl 5%positive := eq_refl.
""".replace("$", PREFIX)
    (work / "Observations.v").write_text(model + observer)
    rocq = os.environ["EBI_ROCQ"]
    run(work, rocq, "compile", "-q", "-color", "no", "Observations.v")
    # Keep the original induction statements. A different failure policy
    # must invalidate their proofs before any concrete examples are added.
    marker = "| inl reason => inl reason"
    require(model.count(marker) == 1, marker)
    for num, replacement in enumerate(("inl 1%positive", """
          match go rest (snd xs) with
          | inl later => inl later
          | inr _ => inl reason
          end""")):
        name = f"Changed{num}.v"
        changed = model.replace(marker, "| inl reason => " + replacement)
        (work / name).write_text(changed)
        run(work, rocq, "compile", "-q", "-color", "no", name, error="Tactic failure")
    print("PASS B11 ten declarations, four universal laws, five observations and four counterexamples")


with TemporaryDirectory(prefix="ebi-tuple-law-") as temp:
    work = Path(temp)
    for file in ("collect.ebi", "result.ebi"):
        (work / file).write_text((ROOT / file).read_text())
    code = "-module(many).\n"
    for n in (0, 1, 12):
        shape = ",".join(["i32()"] * n)
        inputs = ",".join(f"{{ok, {i + 1}}}" for i in range(n))
        code += f"-spec f{n}() -> result:result({{{shape}}}).\n"
        code += f"f{n}() -> result:all({{{inputs}}}).\n"
    (work / "many.ebi").write_text(code)
    if sys.argv[2:] == ["--offline"]:
        offline(work)
    else:
        kernel(work)
