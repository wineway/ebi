"""Run the concrete module-contract host against generic implementations."""
from itertools import product
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host
from llvm_module_contracts import execute
from module_contracts import inventory, package, source


PROVIDER = """-export_ebi([checked/2, look/1, touch/1, select/2, forward/2]).
-spec keep(A,B) -> A when B :: ebi:copy().
keep(X,_) -> X.
-spec checked(i32(),T) -> i32().
checked(X,T) -> keep(X,T).
-spec look(A) -> ok.
look(_) -> ok.
-spec touch(borrow_mut(A)) -> ok.
touch(_) -> ok.
-spec select(unique(A),unique(A)) -> A when A :: ebi:drop().
select(_,B) -> B.
-spec forward(unique(A),i32()) -> A.
forward(B,N) -> case N of 0 -> error(stopped); _ -> B end.
"""

REQUESTS = """-specialize(keep/2, [[{A,i32()}, {B,i32()}]]).
-specialize(select/2, [{A,buffer()}]).
-specialize(forward/2, [{A,buffer()}]).
"""

CLIENT = """-export([compute/2, send_out/1]).
-check({compute/2,[pure]}).
-spec compute(i32(),i32()) -> integer().
compute(X,Y) -> ship:checked(X,Y) div Y.
-spec left(borrow_mut(buffer()),i32()) -> i32().
left(A,N) -> ok=ebi_mem:write(A,0,<<70>>), N.
-spec right(borrow_mut(buffer()),i32()) -> i32().
right(B,N) -> ok=ebi_mem:write(B,0,<<90>>), %s.
-spec send_out(i32()) -> binary().
send_out(N) ->
    {ok,A}=ebi_mem:alloc(1),
    {ok,B}=ebi_mem:alloc(1),
    ok=ship:touch(B),
    ok=ship:look(A),
    V=ship:checked(left(A,N),right(B,N)),
    C=ship:select(A,B),
    D=ship:forward(C,V),
    ebi_mem:freeze(D).
"""


def run(root):
    host = Host(sys.argv[1:5] + [root] + sys.argv[5:])
    obj = root / "probe.o"
    host.compile(Path(__file__).with_name("llvm_module_contracts.cpp"), obj)
    count = 0
    for requests in ("", REQUESTS):
        path = root / ("explicit" if requests else "automatic")
        provider = source(path, "lib", "ship", PROVIDER + requests)
        checked = package(path, provider, "dist")
        saved = inventory(checked.parent)
        # Throw either in the second operand or after the transfer. The
        # host checks the byte count of both writes even on failure.
        for second in ("case N of 0 -> error(stopped); _ -> N end", "N"):
            body = CLIENT % second
            client = source(path, "front", "client", body)
            local = source(path, "one", "client", PROVIDER + requests + body.replace("ship:", ""))
            inputs = [(local,), (client, provider), (client, checked)]
            for level, partial, files in product(range(4), (True, False), inputs):
                flags = [f"-O{level}", "--dump-core"]
                if level < 2:
                    flags.append("--no-inline")
                if not partial:
                    flags.append("--no-partial-specialization")
                with TemporaryDirectory(dir=path) as directory:
                    dest = Path(directory) / "out"
                    core = host.run(host.ebi, "build", *files, *flags, "-o", dest)
                    expected = ("specialization partial A=ebi:i32()" if partial
                                else "partial specialization disabled")
                    assert expected in core, core
                    assert f"A=ebi_mem:buffer() requests={int(bool(requests))}" in core, core
                    execute(host, obj, dest, generic=True)
                    count += 1
        assert saved == inventory(checked.parent)
    print(f"PASS argument order, transfer, cleanup and failed result delivery on {count} native builds")


if __name__ == "__main__":
    with TemporaryDirectory() as directory:
        run(Path(directory))
