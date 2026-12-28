"""Compare the AOT waiting-call analysis with an independent reachability matrix."""

from itertools import product
import json
from pathlib import Path
import random
import subprocess
import sys
from tempfile import TemporaryDirectory
from typing import NamedTuple

from llvm_host import check


class Edge(NamedTuple):
    caller: int
    callee: int
    yields: bool
    tail: bool


def reachable(n, edges):
    # No length-zero paths. A true diagonal entry proves a cycle.
    matrix = [[False] * n for _ in range(n)]
    for edge in edges:
        matrix[edge.caller][edge.callee] = True
    for k in range(n):
        for i in range(n):
            for j in range(n):
                matrix[i][j] |= matrix[i][k] and matrix[k][j]
    return matrix


def patterns():
    # Exhaust all placements of yield on the edges joining three functions.
    for mask in product([False, True], repeat=6):
        yield [Edge(i, (i + k + 1) % 3, mask[2 * i + k], True)
               for i in range(3) for k in (0, 1)]
    # Add self edges, parallel edges, non-tail calls and distinct recursive groups.
    rng = random.Random(42)
    for _ in range(144):
        n = rng.randrange(2, 7)
        yield [Edge(i, rng.randrange(n), rng.random() < 0.7, rng.random() < 0.8)
               for i in range(n) for _ in range(2)]
    for n in range(2, 7):
        for retain in (False, True):
            yield [edge for i in range(n) for edge in (
                Edge(i, (i + 1) % n, i == 0, not retain or i != n - 1),
                Edge(i, i, True, True))]


def program(edges, n):
    exports = ",".join(f"f{i}/1" for i in range(n))
    src = ["-module(waitgraph).", f"-export([{exports}])."]
    locations = {}
    for i in range(n):
        # The base case makes each function potentially suspending, including
        # functions whose outgoing calls all execute before a yield.
        src += [f"-spec f{i}(u32()) -> byte().", f"f{i}(0) -> erlang:yield(), 3;"]
        for k, edge in enumerate(edges[2 * i:2 * i + 2]):
            prefix = "erlang:yield(), " if edge.yields else ""
            call = f"f{edge.callee}({'N-1' if k else '0'})"
            if not edge.tail:
                call = f"A = {call}, A"
            arm = f"f{i}(N) when N > 1 -> " if k else f"f{i}(1) -> "
            src.append(arm + prefix + call + ("." if k else ";"))
            locations[len(src)] = edge
    return "\n".join(src) + "\n", locations


def verify(compiler, directory):
    directory.mkdir(exist_ok=True, parents=True)
    report = directory / "graphs.json"
    report.unlink(missing_ok=True)
    cases = []
    with TemporaryDirectory(dir=directory) as folder:
        path = Path(folder) / "waitgraph.ebi"
        for number, edges in enumerate(patterns()):
            n = len(edges) // 2
            reach = reachable(n, edges)
            immediate = reachable(n, [e for e in edges if not e.yields])
            uninterrupted = any(immediate[i][i] for i in range(n))
            retained = any(not e.tail and reach[e.callee][e.caller] for e in edges)
            # A retained caller consumes a resident frame. Only a cycle
            # within one scheduler turn can grow the native call stack.
            reject = uninterrupted
            source, locations = program(edges, n)
            path.write_text(source)
            opt = "-O0" if number % 2 == 0 else "-O3"
            out = Path(folder) / str(number)
            result = subprocess.run([compiler, "build", path, "--backend", "llvm", opt, "-o", out],
                                    capture_output=True, text=True, timeout=45)
            check(result.returncode == int(reject) and "Sanitizer" not in result.stderr
                  and "runtime error:" not in result.stderr, (number, source, result.stderr))
            if reject:
                check("E_LLVM_UNSUPPORTED" in result.stderr and "recursive" in result.stderr
                      and not (out / "waitgraph.o").exists(), (number, source, result.stderr))
            else:
                abi = json.loads((out / "waitgraph.abi.json").read_text())
                for item in abi["invokes"]:
                    edge = locations.pop(int(item["source"].rsplit(":", 2)[1]))
                    check(item["target"] == f"ebi_9_waitgraph_f{edge.callee}_1"
                          and item["tail"] == edge.tail
                          and item["recursive"] == reach[edge.callee][edge.caller],
                          (number, edge, item))
                check(not locations, (number, locations))
            cases.append(dict(edges=[edge._asdict() for edge in edges], accepted=not reject,
                              immediate_cycle=uninterrupted, non_tail_cycle=retained, optimization=opt))
    report.write_text(json.dumps(cases, indent=2) + "\n")
    print("PASS", len(cases), "waiting call graphs,", sum(c["accepted"] for c in cases), "accepted")


if __name__ == "__main__":
    verify(sys.argv[1], Path(sys.argv[2]))
