#!/usr/bin/env python3
"""Replay all 24 repair inputs with the native compiler."""

from pathlib import Path
import re
import subprocess
import sys


def evidence(core, model):
    """Check that every original goal is attached to a closed Rocq declaration."""
    goals = re.findall(r"^  goal #(\d+) (\S+\.ebi:\d+:\d+) ", core, re.M)
    verified = re.findall(r"^  rocq verified goal #(\d+) by (\w+)$", core, re.M)
    declarations = re.findall(
        r"^  rocq kernel (\w+) line=(\d+) source=(\S+\.ebi:\d+:\d+) axioms=\[\]$", core, re.M)
    lines = model.splitlines()
    if not declarations or len(declarations) != core.count("  rocq kernel "):
        raise AssertionError("missing or unclosed Rocq declaration")
    names = {}
    for name, line, loc in declarations:
        index = int(line) - 1
        if (name in names or not 0 <= index < len(lines) or
                not re.match(rf"^(Definition|Fixpoint) {re.escape(name)}\b", lines[index])):
            raise AssertionError((name, line, loc))
        names[name] = loc
    if ([int(i) for i, _ in goals] != list(range(1, len(goals) + 1)) or
            [i for i, _ in goals] != [i for i, _ in verified] or len(goals) != core.count("  goal #")):
        raise AssertionError((goals, verified))
    for (number, loc), (_, name) in zip(goals, verified):
        if name not in names or (name.startswith("ebi_goal_") and
                                 (name != f"ebi_goal_{number}" or names[name] != loc)):
            raise AssertionError((number, loc, name))
    for symbol in re.findall(r"^  rocq verified (?:total|family) .* by (\w+)$", core, re.M):
        if symbol not in names:
            raise AssertionError(f"unchecked definition {symbol}")
    return dict(verified)


if __name__ == "__main__":
    test = Path(__file__).resolve().parents[1] / "test.py"
    raise SystemExit(subprocess.call([sys.executable, "-B", test, "repair", *sys.argv[1:]]))
