"""M03. Interpose faulty workers on the real Rocq protocol, failing at each boundary."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


def worker(tool, args):
    fault = os.environ["FAULT"]
    binary = os.environ["REAL_" + tool.upper()]
    if args == ["--version"]:
        if fault == "version-" + tool:
            print("wrong version")
            return
        if fault == "closed-pipe":
            os.close(1)
            os.close(2)
            time.sleep(30)
        if fault == "held-pipe":
            if os.fork() == 0:
                time.sleep(30)
                os._exit(0)
            return
        if fault == "flood":
            sys.stdout.write("." * (9 << 20))
            return
        os.execv(binary, [binary, *args])
    if tool == "rocqchk":
        assert args[:2] == ["-silent", "-o"] and args[2].startswith("EbiAudit_")
        if fault == "empty-context":
            return
        if fault == "truncated-context":
            print("CONTEXT SUMMARY\n===============\n* Axioms: <none>")
            return
        if fault == "exit-check":
            sys.exit(3)
        os.execv(binary, [binary, *args])

    assert args[:-1] == ["compile", "-q", "-color", "no"]
    source = Path(args[-1])
    is_model = source.name.startswith("EbiModel_")
    obj = source.with_suffix(".vo")
    original = source.read_text()
    if is_model:
        if fault == "missing-vo":
            source.with_suffix(".vos").write_bytes(b"not a full object")
            return
        if fault == "changed-file":
            source.write_text(original + "\n")
            return
        if fault == "previous-vo":
            shutil.copyfile(source, "Previous.v")
            subprocess.run([binary, *args[:-1], "Previous.v"], check=True)
            Path("Previous.vo").rename(obj)
            return
        # Keep the real compiler and restore the original .v after building
        # a different .vo. A byte comparison of the input alone cannot pass
        # these tests. The assumption and type audits run on the .vo itself.
        edits = {
            "weakened": ("((ebi_add k_N 0) = k_N) :=\n  eq_refl.", "True := I."),
            "same-type": ("  42.", "  41."),
            "extra-premise": ("__main__0 : nat", "__main__0 (extra : True) : nat"),
            "different-op": ("Nat.div n m.", "Nat.add n m."),
            "admitted": ("Definition ef_plus_5fr__plus_5fzero__1",
                         "Axiom unchecked : False.\nDefinition ef_plus_5fr__plus_5fzero__1"),
            "global-axiom": ("  42.", "  42.\nAxiom stray : False."),
            "tuple-equality": ("andb (Nat.eqb a b) (ebi_tuple_eqb u v)",
                               "ebi_tuple_eqb u v"),
        }
        if fault in edits:
            before, after = edits[fault]
            assert original.count(before) == 1
            code = original.replace(before, after)
            if fault == "admitted":
                code = code.replace("  eq_refl.", "  False_rect _ unchecked.")
            source.write_text(code)
        if fault in {"law-true", "law-omitted"}:
            marker = "Polymorphic Definition el_bind_5foption__option__1__left_identity"
            start = original.index(marker)
            end = original.index("Polymorphic Definition", start + len(marker))
            altered = marker + " : True := I.\n" if fault == "law-true" else ""
            source.write_text(original[:start] + altered + original[end:])
        if fault.startswith("collection-"):
            prefix = "Polymorphic Definition et_result__all__1__"
            if fault == "collection-atom":
                # All four laws are still provable with a different error
                # carrier. The checked translation must keep the atom codes.
                start = original.index(prefix + "mapped")
                altered = original[start:].replace("positive", "nat")
            else:
                start = original.index(prefix + "first_error")
                altered = (prefix + "first_error : True := I.\n"
                           if fault == "collection-true" else "")
            source.write_text(original[:start] + altered)
        if fault == "law-carrier":
            # All equations still hold for this *different* implementation.
            # Only the independent replay of the frozen definitions binds
            # the proof to the actual Option constructor and pattern arms.
            code = original
            for old, new in (("fun A => option A.", "fun A => sum positive A."),
                             ("(Some x).", "(inr x)."), ("| Some y => (f y)", "| inr y => (f y)"),
                             ("| None => None", "| inl reason => inl reason")):
                assert code.count(old) == 1, old
                code = code.replace(old, new)
            source.write_text(code)
        if fault == "weaken-contract":
            # Keep the declaration and the type of ebi_memory_reserve intact.
            # Replace only the underlying predicate and proof of the rule.
            field = " : Prop :=\n"
            body = original.index(field, original.index("Definition valid (")) + len(field)
            end = original.index("Lemma release_step", body)
            start = original.index("Proof.", original.index("Theorem certify "))
            rest = original.index("End EbiReserve.", start)
            source.write_text(original[:body] + "  True.\n\n" + original[end:start]
                              + "Proof. intros. exact I. Qed.\n" + original[rest:])
    try:
        r = subprocess.run([binary, *args], text=True, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
    finally:
        if is_model and source.read_text() != original:
            source.write_text(original)
    output = r.stdout
    if r.returncode:
        print(output, end="")
        sys.exit(r.returncode)
    if is_model:
        if fault == "corrupt-vo":
            obj.write_bytes(obj.read_bytes()[:96])
        if fault == "linked-vo":
            obj.rename("other.vo")
            obj.symlink_to("other.vo")
    else:
        assert source.name.startswith("EbiAudit_")
        if fault == "truncated-audit":
            output = output.split("EBI_AUDIT_DONE")[0]
        elif fault == "added-axiom":
            output = output.replace("Closed under the global context", "Axioms:\n  bogus : False", 1)
        elif fault == "extra-report":
            output += "Closed under the global context\n"
        elif fault == "malformed-value":
            output = output.replace("EBI_MODEL 42", "EBI_MODEL 0x2a")
        elif fault in {"wrong-witness", "lost-field", "missing-end"}:
            prefix = "EBI_MODEL_BEGIN\nEBI_ITEM 2\nEBI_ITEM 3\nEBI_ITEM 3\n"
            assert prefix in output and output.endswith("EBI_MODEL_DONE\n"), output
            if fault == "wrong-witness":
                output = output.replace(prefix, prefix.replace("EBI_ITEM 3", "EBI_ITEM 2", 1))
            elif fault == "lost-field":
                output = output.replace("EBI_ITEM 5\n", "")
            else:
                output = output.removesuffix("EBI_MODEL_DONE\n")
        elif fault == "replaced-vo":
            next(Path.cwd().glob("EbiModel_*.vo")).write_bytes(b"changed")
    print(output, end="")


def check(root, ebi, iris):
    original = Path(__file__).resolve().parent / "cases/plus_r.ebi"
    source = root / original.name
    shutil.copyfile(original, source)
    batch = root / "previous"
    batch.mkdir()
    previous = {"plus_r.o": b"original", "plus_r.abi.json": b"original", "Model.v": b"original"}
    for name, content in previous.items():
        (batch / name).write_bytes(content)
    env = os.environ.copy()
    for tool in ("rocq", "rocqchk"):
        path = root / tool
        path.write_text("#!" + sys.executable + "\n" + Path(__file__).read_text())
        path.chmod(0o755)
        key = "EBI_" + tool.upper()
        env["REAL_" + tool.upper()] = str(Path(os.environ[key]).resolve())
        env[key] = str(path)
    if iris:
        case = Path(__file__).resolve().parents[1] / "rocq/local_size.ebi"
        p = subprocess.run([ebi, "verify", case, "--prover", "rocq", "--verify-memory",
                            case.with_suffix(".memory"), "--dump-core", "--dump-runtime"],
                           env=dict(env, FAULT="weaken-contract"), cwd=root,
                           text=True, capture_output=True, timeout=300)
        if (p.returncode != 1 or "local_size.ebi:6:10: error: E_ROCQ_AUDIT:" not in p.stderr
                or "contract" not in p.stderr
                or "Traceback" in p.stderr or "verified memory" in p.stdout
                or "runtime-core" in p.stdout):
            raise AssertionError((p.returncode, p.stdout[-350:], p.stderr[-1200:]))
        print("PASS constant True hidden under the expected memory predicate")
        return
    fixtures = Path(__file__).resolve().parents[1]
    sys.path.insert(0, str(fixtures))
    from law_fixtures import instance
    from monad_fixtures import MONAD
    (root / "monad.ebi").write_text(MONAD)
    (root / "bind_option.ebi").write_text(instance("option"))
    cases = {
        "TOOL": ("version-rocq", "version-rocqchk", "bad-timeout", "flood"),
        "TIMEOUT": ("closed-pipe", "held-pipe"),
        "AUDIT": ("missing-vo", "linked-vo", "corrupt-vo", "changed-file", "previous-vo",
                  "weakened", "extra-premise", "same-type", "different-op", "admitted",
                  "truncated-audit", "added-axiom", "extra-report", "replaced-vo", "tuple-equality",
                  "law-true", "law-omitted", "law-carrier",
                  "collection-true", "collection-omitted", "collection-atom"),
        "MODEL": ("malformed-value", "wrong-witness", "lost-field", "missing-end"),
        "CHECK": ("empty-context", "truncated-context", "exit-check", "global-axiom"),
    }
    for code, faults in cases.items():
        for fault in faults:
            env["FAULT"] = fault
            env["EBI_ROCQ_TIMEOUT_MS"] = ("350" if code == "TIMEOUT"
                                          else "0" if fault == "bad-timeout" else "240000")
            run = ["verify", source, "--model"] if code == "MODEL" else [
                "build", source, "-o", batch, "--emit-rocq", batch / "Model.v"]
            if fault in {"tuple-equality", "wrong-witness", "lost-field", "missing-end"}:
                pair = Path(__file__).resolve().parents[2] / "examples/sigma.ebi"
                run = ["verify", pair, "--model"]
            if fault.startswith("law-"):
                run = ["check", "bind_option.ebi", "--emit-interface", "-o", batch,
                       "--emit-rocq", batch / "Model.v"]
            if fault.startswith("collection-"):
                run = ["check", fixtures.parent / "examples/tuples/result.ebi",
                       "--emit-interface", "-o", batch, "--emit-rocq", batch / "Model.v"]
            p = subprocess.run([ebi, *run, "--prover", "rocq", "--dump-core", "--dump-runtime"],
                               cwd=root, env=env, text=True, capture_output=True, timeout=300)
            diagnostic = "E_ROCQ_" + code + ":"
            if (p.returncode != 1 or diagnostic not in p.stderr or "Traceback" in p.stderr
                    or any(x in p.stdout for x in ("verified goal", "verified total", "verified law", "rocq kernel",
                                                   "runtime-core", "42\n", "{3,[2,3,5]}"))
                    or {f.name: f.read_bytes() for f in batch.iterdir()} != previous):
                raise AssertionError((fault, diagnostic, p.returncode, p.stdout[-300:], p.stderr[-900:]))
            if fault == "global-axiom" and "stray" not in p.stderr:
                raise AssertionError(("checker failed to detect the unused axiom", p.stderr))
            expected_site = {"weakened": 6, "extra-premise": 8, "same-type": 8, "admitted": 6}
            if fault in expected_site and (
                    f"plus_r.ebi:{expected_site[fault]}:1: error: E_ROCQ_AUDIT:" not in p.stderr):
                raise AssertionError(("lost Ebi source location", fault, p.stderr))
            print("PASS", fault, diagnostic, flush=True)


if __name__ == "__main__":
    name = Path(sys.argv[0]).name
    if name in ("rocq", "rocqchk"):
        worker(name, sys.argv[1:])
    else:
        with tempfile.TemporaryDirectory(prefix="ebi proof audit ") as work:
            check(Path(work), Path(sys.argv[1]).resolve(), sys.argv[2:] == ["--iris"])
