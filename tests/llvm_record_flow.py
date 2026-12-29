"""Compare explicit and composed moves, including the physical release order."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check
from llvm_record_partial_move import instructions


HEADER = """-module(flow).
-export([chain/1, nested/1, pair/1, swapped/1, adjacent/1]).
-type cell() :: ebi_heap:cell(u32()).
-record(r, {t :: cell(), other :: u32()}).
-record(a, {r :: #r{}}).
-record(w, {a :: #a{}}).
-record(x, {w :: #w{}}).
-record(pair, {t :: cell(), other :: cell()}).
-record(both, {left :: #r{}, right :: #r{}}).

-spec f(unique(cell())) -> cell().
f(C) ->
    V = ebi_heap:load(C),
    ok = ebi_heap:store(C, V div 2 + 1), C.

-spec g(unique(cell()), integer()) -> cell().
g(C, _) ->
    V = ebi_heap:load(C),
    ok = ebi_heap:store(C, V div 3 + 5), C.

-spec chain(u32()) -> u32().
chain(N) ->
    {ok, C} = heap:new(N),
    R = #r{t = C, other = 7},
    N = ebi_heap:load(R#r.t),
    CHAIN,
    7 = RESULT#r.other,
    ebi_heap:take(RESULT#r.t).

-spec nested(u32()) -> u32().
nested(N) ->
    {ok, C} = heap:new(N),
    X = #x{w = #w{a = #a{r = #r{t = C, other = 7}}}},
    W0 = X#x.w, A0 = W0#w.a, R0 = A0#a.r,
    N = ebi_heap:load(R0#r.t),
    NESTED,
    7 = OUTER#x.w#w.a#a.r#r.other,
    ebi_heap:take(OUTER#x.w#w.a#a.r#r.t).

-spec adjacent(u32()) -> u32().
adjacent(N) ->
    {ok, A} = heap:new(N),
    {ok, B} = heap:new(N),
    X = #both{left = #r{t = A, other = 7}, right = #r{t = B, other = 8}},
    Old = X,
    L = X#both.left,
    ADJACENT,
    7 = Old#both.left#r.other,
    8 = Old#both.right#r.other,
    #both{left = P, right = Q} = OUTER,
    V = ebi_heap:take(P#r.t),
    V = ebi_heap:take(Q#r.t), V.
"""

PAIR = """
-spec NAME(u32()) -> u32().
NAME(N) ->
    ALLOCS,
    R = #pair{t = C, other = S},
    PAIR,
    1 div N,
    #pair{t = Updated, other = Sibling} = RESULT,
    N = ebi_heap:take(Sibling),
    ebi_heap:take(Updated).
"""


def program(explicit):
    src = HEADER
    fresh = ["{ok, C} = heap:new(N)", "{ok, S} = heap:new(N)"]
    for name in ("pair", "swapped"):
        src += PAIR.replace("NAME", name).replace("ALLOCS", ", ".join(fresh))
        fresh.reverse()
    if explicit:
        return (src.replace("CHAIN", "#r{t = T0, other = O} = R, T1 = f(T0), "
                            "T2 = g(T1, 1 div N), R1 = #r{t = T2, other = O}")
                .replace("NESTED", "#r{t = T0, other = O} = R0, T1 = f(T0), "
                         "X1 = #x{w = #w{a = #a{r = #r{t = T1, other = O}}}}")
                .replace("ADJACENT", "R = X#both.right, #r{t = Left, other = O1} = L, A1 = f(Left), "
                         "#r{t = Right, other = O2} = R, B1 = f(Right), "
                         "X1 = #both{left = #r{t = A1, other = O1}, right = #r{t = B1, other = O2}}")
                .replace("PAIR", "#pair{t = T0, other = O} = R, T1 = f(T0), "
                         "R1 = #pair{t = T1, other = O}")
                .replace("RESULT", "R1").replace("OUTER", "X1"))
    return (src.replace("CHAIN", "R := R#r{t = g(f(R#r.t), 1 div N)}")
            .replace("NESTED", "X := X#x{w = W0#w{a = A0#a{r = R0#r{t = f(R0#r.t)}}}}")
            .replace("ADJACENT", "X := X#both{left = L#r{t = f(L#r.t)}}, "
                     "R = X#both.right, X := X#both{right = R#r{t = f(R#r.t)}}")
            .replace("PAIR", "R := R#pair{t = f(R#pair.t)}")
            .replace("RESULT", "R").replace("OUTER", "X"))


def run(root):
    host = Host(sys.argv[1:5] + [root] + sys.argv[5:])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "host.o")
    src = root / "flow.ebi"
    for flags in ([], ["--no-inline"]):
        for level in range(4):
            for form in ("explicit", "composed"):
                src.write_text(program(form == "explicit"))
                out = root / form
                host.run(host.ebi, "build", src, "--emit-llvm", f"-O{level}", *flags, "-o", out)
                abi = json.loads((out / "flow.abi.json").read_bytes())
                host.link(root / "host", root / "host.o", out / "flow.o",
                          flags=["-Wl,--wrap=ebi_rt_v1_drop"])
                host.run(root / "host", str(abi["status"]["badarith"]))
                if form == "composed":
                    for suffix in ("before.ll", "ll", "o"):
                        read = Path.read_bytes if suffix == "o" else instructions
                        check(read(out / f"flow.{suffix}") == read(root / "explicit" / f"flow.{suffix}"),
                              (level, flags, suffix))


with TemporaryDirectory(prefix="ebi-flow-") as tmp:
    run(Path(tmp))
