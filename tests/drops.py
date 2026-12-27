#!/usr/bin/env python3
"""Check borrow provenance and the cleanup plans handed to native code generation."""

import argparse
from pathlib import Path
import re
import sys

from frontend_cases import Suite, artifacts, require

CASES = Path(__file__).resolve().parent / "drop_cases"


def invalid_borrows(s):
    header = (CASES / "borrows.ebi").read_text(encoding="utf-8") + "\n"
    read = "ebi_mem:read(V, 0, 1), ok."
    for name, diagnostic, body in (
        ("free", "E_USE_AFTER_MOVE", "V = view(B), ebi_mem:free(B), " + read),
        ("freeze", "E_USE_AFTER_MOVE", "V = view(B), ebi_mem:freeze(B), " + read),
        ("pass", "E_USE_AFTER_MOVE", "V = view(B), _Next = pass(B), " + read),
        ("alias", "E_USE_AFTER_MOVE", "R = view(B), V = view(R), ebi_mem:free(B), " + read),
        ("field", "E_USE_AFTER_MOVE", "A = fresh(3), V = second({A,B}), ebi_mem:free(B), " + read),
        ("tagged", "E_USE_AFTER_MOVE", "{borrowed,V} = wrap(B), ebi_mem:free(B), " + read),
        ("callback", "E_USE_AFTER_MOVE", "F = fun view/1, V = F(B), ebi_mem:free(B), " + read),
        ("choice_a", "E_USE_AFTER_MOVE", "A = fresh(3), V = choose(T,A,B), ebi_mem:free(A), " + read),
        ("choice_b", "E_USE_AFTER_MOVE", "A = fresh(3), V = choose(T,A,B), ebi_mem:free(B), " + read),
        ("write", "E_BORROW_CONFLICT", "V = view(B), ebi_mem:write(B, 0, <<1>>), " + read),
        ("exclusive", "E_BORROW_CONFLICT", "V = change(B), ebi_mem:read(B, 0, 1), " + read),
        ("copy", "E_BORROW_CONFLICT", "V = view(B), ebi_mem:copy(V, 0, B, 0, 1), ok."),
        ("pending", "E_BORROW_CONFLICT", "V = try view(B) after ebi_mem:free(B) end, " + read),
        ("temporary", "E_LOCAL_ESCAPE", "V = view(fresh(3)), " + read),
        ("temporary_field", "E_LOCAL_ESCAPE", "V = second({B, fresh(3)}), " + read),
        ("branch", "E_LOCAL_ESCAPE", "V = case fresh(3) of A -> view(A) end, " + read),
        ("lost_owner", "E_LOCAL_ESCAPE", "case T of true -> A = fresh(3), V = view(A), ok; "
                                         "false -> C = fresh(2), V = view(C), ok end, " + read),
        ("escaping", "E_LOCAL_ESCAPE", "view(B)."),
        ("arena", "E_REGION_ESCAPE", "arena 2 of A -> {ok,X} = ebi_mem:alloc(A,2), view(X) end."),
    ):
        with s.case("local_" + name, diagnostic):
            result = {"escaping": "local(buffer())", "arena": "local(buffer()) | {error,atom()}"}
            source = header + f"-spec bad(boolean()) -> {result.get(name, 'ok')}.\n"
            site = f"borrows.ebi:{len(source.splitlines()) + 1}:"
            s.input("borrows.ebi", source + f"bad(T) -> B = fresh(2), {body}\n")
            error = s.run(s.ebi, "build", "borrows.ebi", "-o", "out", status=1)
            require(site in error and diagnostic in error, error)
            if diagnostic == "E_USE_AFTER_MOVE":
                require("local borrow at " in error and "resource acquired from" in error, error)
            require(not artifacts(s.work), "target emitted after violating a local borrow")


def borrow_report(s, core):
    require("result inferred borrow local from argument 1.2\n" in core, "missing field provenance")
    require("from field.2 via argument 1\n" in core, "missing nested local return")
    events = s.record["local_borrow_events"] = {}
    for name in ("selected/1", "projected/0", "named/0", "mutable/0", "callback/0"):
        _, matched, body = core.partition(f"runtime borrows:{name} ")
        require(matched, f"missing {name}")
        rows = re.findall(r"^  (Borrow|Move) resource=(\d+) .*?ebi_mem:(read|freeze|free) at ",
                          body.split("\nruntime ", 1)[0], re.M)
        events[name] = rows
        borrowed = [resource for action, resource, _ in rows if action == "Borrow"]
        consumed = [resource for action, resource, _ in rows if action == "Move"]
        expected = 2 if name in ("selected/1", "projected/0") else 1
        require(len(set(consumed)) == expected, f"{name} lost a source owner: {rows}")
        ids = consumed[-1:] if name == "projected/0" else consumed
        require(sorted(borrowed) == sorted(ids), f"{name} rewrote the source identity: {rows}")


def cleanup_report(s, output):
    """Check plans in erased code against the functions that own each anchor."""
    require("runtime-core entry=" in output, "missing runtime Core")
    sections = re.split(r"^  function (\S+) .+$", output.split("runtime-core entry=", 1)[1],
                        flags=re.M)
    report = s.record["cleanup_plans"] = {}
    for name, body in zip(sections[1::2], sections[2::2]):
        values = set(re.findall(r" value=(\d+) binding=", body))
        report[name] = []
        for row in re.findall(r"^    cleanup (.+)$", body, re.M):
            match = re.fullmatch(r"(scope|operand|binding|pending) v(\d+) resource=([1-9]\d*) "
                                 r"exit=(exception|normal\+exception) immediate=([01]) path=(root.*)", row)
            require(match and match[2] in values, f"{name} has invalid cleanup anchor {row}")
            report[name].append({"kind": match[1], "value": int(match[2]), "resource": int(match[3]),
                                 "exit": match[4], "immediate": match[5] == "1", "path": match[6]})

    def check(name, kind, path, *, exception_only=False, immediate=False, count=1):
        matches = [p for p in report.get(name, []) if p["kind"] == kind and p["path"] == path
                   and p["immediate"] == immediate and (p["exit"] == "exception") == exception_only]
        require(len(matches) == count and len({p["resource"] for p in matches}) == count,
                f"expected {count} {kind} plan(s) for {name} at {path}, found {report.get(name)}")

    ok = "root[2/2 tag=ok]"
    check("packet:encode/1", "scope", f"{ok} unless-forwarded={ok}")
    check("scopes:abandon/0", "scope", ok, immediate=True)
    check("scopes:keep/0", "scope", ok)
    check("scopes:arguments/1", "operand", "root", exception_only=True, count=2)
    check("scopes:loan/1", "operand", "root")
    check("scopes:embedded/0", "binding", "root binding=B", exception_only=True)
    check("scopes:pending/2", "pending", ok, exception_only=True)
    check("scopes:maybe/2", "scope", "root unless-forwarded=root[2/2 tag=kept][1/1]")
    check("scopes:existing/1", "scope", f"root unless-existing=A.{ok}", immediate=True)
    check("scopes:existing/1", "operand", f"root unless-existing=A.{ok}")
    check("scopes:observe/2", "scope", "root unless-existing=B.root")
    require(report.get("scopes:relay/1") == [], "plain transfer must have no cleanup plan")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi")
    args = parser.parse_args()
    args.suite = "drops"
    s = Suite(args)
    if not s.tools("ebi"):
        return s.save()
    s.env["EBI_ROCQ"] = str(s.output / "no-rocq")
    invalid_borrows(s)
    with s.case("repeated", "E_RESOURCE_CAPTURE"):
        s.input("repeated.ebi", """-module(repeated).
-spec f(unique(buffer())) -> ok.
f(B) ->
    [ebi_mem:free(B) || _ <- [1, 2]],
    ok.
""")
        error = s.run(s.ebi, "build", "repeated.ebi", "-o", "out", status=1)
        require("repeated.ebi:4:" in error and "E_RESOURCE_CAPTURE" in error, error)
        require(not artifacts(s.work), "target emitted after repeated ownership violation")
    with s.case("negative", "negative offset rejected before runtime"):
        s.input("negative.ebi", """-module(negative).
-spec bad(buffer()) -> {ok,binary()} | {error, atom()}.
bad(B) -> ebi_mem:read(B, -1, 0).
""")
        error = s.run(s.ebi, "build", "negative.ebi", "-o", "out", status=1)
        require("negative.ebi:3:28:" in error and "non_neg_integer()" in error and "-1" in error,
                error)
        require(not artifacts(s.work), "target emitted after negative offset")
    with s.case("consumed", "E_USE_AFTER_MOVE"):
        source = (CASES / "packet.ebi").read_text(encoding="utf-8")
        source = source.replace("ok -> Result", "ok -> ebi_mem:free(B), Result")
        s.input("packet.ebi", source)
        error = s.run(s.ebi, "build", "packet.ebi", "-o", "out", status=1)
        require(all(detail in error for detail in ("E_USE_AFTER_MOVE", "packet.ebi:12:40:",
                                                   "packet.ebi:12:23", "packet.ebi:7:10")), error)
        require(not artifacts(s.work), "target emitted after returning a released alias")
    for stale in ("B", "Alias", "Result"):
        with s.case("joined_" + stale, "E_USE_AFTER_MOVE"):
            action = "ebi_mem:free(Result)," if stale == "Result" else ""
            s.input("stale.ebi", f"""-module(stale).
-spec relay(unique(buffer())) -> buffer().
relay(B) -> B.
-spec test(boolean(), unique(buffer())) -> binary().
test(Flag, B) ->
    Alias = B,
    Result = case Flag of true -> relay(B); false -> B end,
    {action}
    ebi_mem:freeze({stale}).
""")
            error = s.run(s.ebi, "build", "stale.ebi", "-o", "out", status=1)
            moved, acquired = ("8:5", "7:35") if stale == "Result" else ("7:35", "5:12")
            require(all(detail in error for detail in ("E_USE_AFTER_MOVE", "stale.ebi:9:20:",
                                                       f"stale.ebi:{moved}", f"stale.ebi:{acquired}")), error)
            require(not artifacts(s.work), "target emitted after reusing a joined owner")
    with s.case("scopes", "ok", CASES / "packet.ebi", CASES / "scopes.ebi", CASES / "borrows.ebi"):
        for flags in ([], ["--no-normalization-cache"]):
            core = s.run(s.ebi, "check", "packet.ebi", "scopes.ebi", "borrows.ebi", *flags,
                         "--dump-core", "--dump-runtime")
            cleanup_report(s, core)
            borrow_report(s, core)
        require(not artifacts(s.work), "checking a cleanup plan must not publish native code")
    return s.save()


if __name__ == "__main__":
    sys.exit(main())
