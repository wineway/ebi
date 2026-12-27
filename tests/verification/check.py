"""M01. Replay the frozen source obligations using Rocq."""
from argparse import ArgumentParser
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
CASES = HERE / "cases"
QUICK = ("plus_r", "plus_l", "plus_auto", "one", "at_mul", "at_mul_total", "prem_nm", "prem_mn")


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def load_cases():
    frozen = json.loads((HERE / "expectations.json").read_text(encoding="utf-8"))
    require(len(frozen) == 54 and set(frozen) == {p.stem for p in CASES.glob("*.ebi")},
            "expected exactly the 54 original source programs")
    require(sum("errors" in row for row in frozen.values()) == 32, "verdict count changed")
    require(sum(len(row["goals"]) for row in frozen.values()) == 92, "goal count changed")
    require(sum(len(row.get("errors", [])) for row in frozen.values()) == 34, "diagnostic count changed")
    require(sum("model" in row for row in frozen.values()) == 7, "model count changed")
    for case, row in frozen.items():
        raw = (CASES / (case + ".ebi")).read_bytes()
        require(sha(raw) == row["sha256"], f"{case}: source changed since RI0")
        row["source"] = raw.decode()
        row["module"] = re.search(r"^-module\((\w+)\)", row["source"], re.M)[1]
    return frozen


def declaration(function):
    # This fixed corpus uses only alphanumeric names and underscores.
    module, name, arity = re.split("[:/]", function)
    return "ef_" + "__".join(word.replace("_", "_5f") for word in (module, name, arity))


def expected_evidence(row):
    """Reconstruct the claim-to-declaration mapping from frozen Ebi, not the model."""
    sources, totals, claims = {}, [], []
    module = row["module"]
    for role, funcs in re.findall(r"^-(proof|total)\(\[([^]]+)]\)", row["source"], re.M):
        for label in funcs.split(","):
            function = module + ":" + label
            name = declaration(function)
            line = next(i for i, text in enumerate(row["source"].splitlines(), 1)
                        if text.startswith(label.split("/")[0] + "("))
            sources[name] = f"{module}.ebi:{line}:1"
            if role == "total":
                totals.append(f"total {function} by {name}")
    for n, goal in enumerate(row["goals"], 1):
        body = re.search(r" in definition (\S+)", goal)
        if body:
            name = declaration(body[1])
            require(name in sources, f"no source body for {name}")
        else:
            name = f"ebi_goal_{n}"
            sources[name] = goal.split()[0]
        claims.append(f"goal #{n} by {name}")
    return sources, totals + claims


def rocq_formula(term):
    """Independent translation of the finite set of expressions in the RI0 data."""
    term = term.replace("ebi:length(ebi:val(v2, ebi:vec(N, integer())))", "length_v2")
    term = term.replace("ebi:app(call_use:keep, N)", "(proj1_sig (ef_call_5fuse__keep__1 k_N))")
    term = re.sub(r"\b([IMNXY])\b", r"k_\1", term.replace("∨", r"\/"))
    term = re.sub(r"ebi:(add|mul)\((\w+), (\w+)\)", r"(ebi_\1 \2 \3)", term)
    term = term.replace("length_v2", "(List.length (proj1_sig k_v2))")
    term = term.replace("ebi:sub((ebi_add k_N 1), 1)", "(ebi_index_sub (ebi_add k_N 1) 1 (ebi_goal_1 k_N))")
    term = term.replace("ebi:sub(0, k_N)", "(ebi_index_sub 0 k_N (ebi_goal_1 k_N))")
    for n in (1, 2):
        term = term.replace("ebi:sub(k_N, k_I)",
                            f"(ebi_index_sub k_N k_I (ebi_goal_{n} k_I k_M k_N ltac:(ebi_auto)))", 1)
    return "(" + term + ")"


def check_rocq(row, model, names):
    # Check generated declarations even for rejected programs. The audit and
    # a generated declaration could otherwise agree on a weakened translation.
    parts = re.split(r"^Definition (ef_\w+|ebi_goal_\d+)\b", model, flags=re.M)
    declarations = dict(zip(parts[1::2], (" ".join(s.split()) for s in parts[2::2])))
    require(len(parts[1::2]) == len(names) and declarations.keys() == names.keys(),
            "unexpected or repeated Rocq declarations")
    require(not re.search(r"\b(?:Admitted|Axiom|Parameter|admit|Fail)\b", model),
            "unsafe command in generated Rocq file")
    require(sum(body.count("eq_refl") for body in declarations.values())
            == row["source"].count("ebi:refl()"), "changed explicit reflexivity requests")

    for n, goal in enumerate(row["goals"], 1):
        owner = re.search(r" in definition (\S+)", goal)
        name = declaration(owner[1]) if owner else f"ebi_goal_{n}"
        body = declarations[name]
        statement = re.split(r" depends on | in definition | value=| bound@", goal)[0]
        params = re.findall(r"\((\w+) : ", statement)
        facts = re.findall(r"\[([^]]+)\]", statement)
        if facts:
            target = statement.rsplit("] ", 1)[1]
        elif params:
            marker = "ebi:vec(N, integer())) " if params[-1] == "v2" else "non_neg_integer()) "
            target = statement.rsplit(marker, 1)[1]
        else:
            target = statement.split(" ", 2)[2]
        if owner:
            # Named functions bind in source order. Standalone obligations
            # use the order of the captured variables recorded in the goal.
            function = owner[1].split(":")[1].split("/")[0]
            spec = re.search(r"^-spec " + function + r"\((.*?)\) ->", row["source"], re.M)[1]
            params = re.findall(r"ebi:(?:nat|val)\((\w+)", spec)
        binders = [f"(k_{x} : nat)" if x != "v2" else
                   "(k_v2 : {xs : list (Z) | List.length xs = k_N})" for x in params]
        binders += [f"(_ : {rocq_formula(fact)})" for fact in facts]
        typ = rocq_formula(target)
        if owner and " proposition " not in goal:
            # The proposition is bound within a total function.
            require(f" : {typ} :=" in body, f"{name}: missing local goal {target}")
            typ = "{r : nat | (r = (ebi_add 0 k_N))}" if function == "keep" else "nat"
        expected = " ".join([*binders, ":", typ])
        actual = re.sub(r"\([hp]_\d+ :", "(_ :", body.split(" :=", 1)[0])
        require(actual == expected, f"{name}: expected {expected}, got {actual}")


def audit(row, core, model, cache):
    prefix = "  rocq "
    lines = core.splitlines()
    sources, claims = expected_evidence(row)
    require(re.findall(r"^normalization-cache (\w+) ", core, re.M) == [cache],
            f"did not select cache={cache}")
    status = "Rocq 9.2"
    require(lines[-1] == "verified with " + status, "wrong proof provider")
    observed = [line for line in lines if re.match(r"^  (?:rocq )?verified (?:total|goal|memory) ", line)]
    require(observed == [prefix + "verified " + claim for claim in claims],
            f"missing, duplicate or misassigned claims: {observed}")
    declarations = model.splitlines()
    audits = [line for line in lines if re.match(r"^  (?:rocq )?kernel ", line)]
    for line in audits:
        match = re.fullmatch(prefix + r"kernel (\w+) line=(\d+) source=(\S+) axioms=\[(.*)]", line)
        require(match, f"malformed audit or unexpected provider: {line}")
        name, number, loc, axioms = match.groups()
        require(sources.pop(name, None) == loc and not axioms, f"unexpected audit: {line}")
        pos = int(number) - 1
        require(0 <= pos < len(declarations) and
                re.match(r"(?:Definition|Theorem|Lemma) " + name + r"\b", declarations[pos]),
                f"{line} points to the wrong declaration")
    require(not sources, f"missing audits for {list(sources)}")
    return observed + audits


def check_location(case, errors):
    # An existing location alone cannot distinguish the use of a proof from
    # the definition of the theorem it is passed to. Check the actual token.
    source = (HERE / "cases" / (case + ".ebi")).read_text()
    module = re.search(r"-module\((\w+)\)", source).group(1)
    lines = source.splitlines()
    reports = re.findall(r"^(\w+)\.ebi:(\d+):(\d+): error: (E_\w+):", errors, re.M)
    if not reports:
        raise AssertionError(f"{case} missing source diagnostic\n{errors}")
    tokens = {"E_NAT_SUB": "ebi:sub(", "E_PROOF": "ebi:auto()", "E_REFL": "ebi:refl()"}
    for name, row, col, code in reports:
        if name != module or not 1 <= int(row) <= len(lines) or int(col) < 1:
            raise AssertionError((case, name, row, col, code))
        line = lines[int(row) - 1]
        if case.startswith("member_"):
            if code != "E_INDEX_EVIDENCE" or not re.match(
                    r"main\(\) -> member\(\d+, \d+, $", line[:int(col) - 1]):
                raise AssertionError(f"{case} did not identify the membership argument\n{errors}")
        elif code not in tokens or not line.startswith(tokens[code], int(col) - 1):
            raise AssertionError(f"{case} did not identify the proof or index operation\n{errors}")
    if case == "at_total" and "ebi_add 0 k_N" not in errors:
        raise AssertionError(errors)


def inspect_model(case, row, model):
    # The line map is unavailable for failed checks. Still require the original
    # definitions and goals, including both operands of each union and premise.
    require(model.strip(), "missing generated model")
    names, _ = expected_evidence(row)
    check_rocq(row, model, names)
    if case.startswith("member_") and "_total_" in case:
        n, m, i = case[-3:]
        use = rocq_formula(row["goals"][1].split(" in definition ")[0].split(" ", 2)[2])
        proof = re.search(r"let (\w+) : " + re.escape(use) + " :=", model)
        require(proof and f"ef_checked__member__3 {n} {m} {i} {proof[1]})" in model,
                f"missing evidence for {use} in member call")


def check_result(case, row, result, code, cache):
    core, errors = result.stdout, result.stderr
    denied = "errors" in row
    require(result.returncode == int(denied), f"exit {result.returncode}: {errors[:600]}")
    require(not re.search(r"internal (?:compiler )?error|AddressSanitizer|runtime error:|"
                          r"terminate called|UNSUPPORTED|std::bad_alloc", core + errors, re.I),
            f"unrelated failure: {errors[:600]}")
    goals = [line for line in core.splitlines() if line.startswith("  goal ")]
    original = [f"  goal #{n} {goal}" for n, goal in enumerate(row["goals"], 1)]
    require(goals == original, f"original goals differ\nexpected {original}\nactual {goals}")
    diagnostics = re.findall(r"^(.+?: error: E_\w+):", errors, re.M)
    require(diagnostics == row.get("errors", []) and errors.count(": error: ") == len(diagnostics),
            f"unexpected source diagnostics: {errors[:600]}")
    model = code.decode()
    inspect_model(case, row, model)
    if denied:
        check_location(case, errors)
        require(core.startswith("unverified obligations\n") and not re.search(
            r"^(?:verified with |  (?:rocq )?(?:kernel |verified ))", core, re.M),
            "failed case received verification credit")
        return []
    return audit(row, core, model, cache)


def run_case(case, row, args, out):
    attempts = []
    for cache in ("on", "off"):
        work = out / f"{case}.{cache}"
        work.mkdir()
        filename = row["module"] + ".ebi"
        (work / filename).write_text(row["source"], encoding="utf-8")
        command = [args.compiler, "verify", filename]
        if args.prover:
            command.extend(["--prover", args.prover])
        if cache == "off":
            command.append("--no-normalization-cache")
        model = work / "Model.v"
        result = subprocess.run([*command, "--dump-core", "--emit-rocq", model.name],
                                cwd=work, text=True, capture_output=True, timeout=180)
        (work / "stdout.txt").write_text(result.stdout, encoding="utf-8")
        (work / "stderr.txt").write_text(result.stderr, encoding="utf-8")
        code = model.read_bytes() if model.is_file() else b""
        evidence = check_result(case, row, result, code, cache)
        record = dict(exit=result.returncode, source_sha256=row["sha256"], model_sha256=sha(code),
                      goals=len(row["goals"]), diagnostics=row.get("errors", []), evidence=evidence)
        if "model" in row:
            value = subprocess.run([*command, "--model"], cwd=work, text=True,
                                   capture_output=True, timeout=180)
            (work / "value.txt").write_text(value.stdout + value.stderr, encoding="utf-8")
            require(value.returncode == 0 and not value.stderr.strip() and value.stdout.strip() == row["model"],
                    f"unexpected model result: {value.stdout[:300]} {value.stderr[:300]}")
            record["value"] = value.stdout.strip()
        attempts.append(record)
    require(attempts[0] == attempts[1], "model bytes or evidence changed with cache disabled")
    return attempts[0]


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--prover", choices=("rocq",), help="pass --prover explicitly, otherwise use the compiler default")
    parser.add_argument("--quick", action="store_true")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--out", type=Path, help="save inputs, generated files and reports in a new directory")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    args.compiler = args.compiler.resolve()
    cases = load_cases()
    names = QUICK if args.quick else sorted(cases)
    results = {}
    with tempfile.TemporaryDirectory(prefix="ebi-m01-") as tmp:
        out = args.out or Path(tmp)
        if args.out:
            out.mkdir(parents=True, exist_ok=False)

        def worker(name):
            try:
                return run_case(name, cases[name], args, out)
            except (AssertionError, OSError, subprocess.TimeoutExpired) as exc:
                print(f"FAIL {name}: {exc}", flush=True)
                return {"failure": str(exc)}

        with ThreadPoolExecutor(args.jobs) as pool:
            results.update(zip(names, pool.map(worker, names)))
        if args.out:
            report = dict(compiler_sha256=sha(args.compiler.read_bytes()), prover="rocq",
                          cache_modes=["on", "off"], cases=results)
            (out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        failures = sum("failure" in r for r in results.values())
        if failures:
            raise SystemExit(f"M01 failed for {failures} of {len(names)} cases")
        passed = sum(r["exit"] == 0 for r in results.values())
        print(f"PASS M01 Rocq: {len(names)} cases × 2 cache modes, "
              f"{passed} accepted and {len(names)-passed} rejected per mode, "
              f"{sum('value' in r for r in results.values())} models per mode")


if __name__ == "__main__":
    main()
