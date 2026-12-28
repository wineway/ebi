"""Run identical Ebi calls in one module, from source, and through checked packages."""
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host
from module_contracts import inventory, package, source


LIBRARY = """-export_ebi([ratio/2, select/2, mark/1, forward/2]).
-check({ratio/2,[pure]}).
-spec ratio(i32(),i32()) -> integer().
ratio(X,Y) -> X div Y.
-spec mark(borrow_mut(buffer())) -> ok.
mark(B) -> ok=ebi_mem:write(B,0,<<90>>), ok.
-spec select(unique(buffer()),unique(buffer())) -> buffer().
select(_,B) -> B.
-spec forward(unique(buffer()),i32()) -> buffer().
forward(B,N) -> case N of 0 -> error(stopped); _ -> B end.
"""

CLIENT = """-export([compute/2, send_out/1]).
-check({compute/2,[pure]}).
-spec compute(i32(),i32()) -> integer().
compute(X,Y) -> ship:ratio(X,Y).
-spec send_out(i32()) -> binary().
send_out(N) ->
    {ok,A}=ebi_mem:alloc(1),
    {ok,B}=ebi_mem:alloc(1),
    ok=ebi_mem:write(A,0,<<70>>),
    ok=ship:mark(B),
    C=ship:select(A,B),
    D=ship:forward(C,N),
    ebi_mem:freeze(D).
"""


def execute(host, obj, dest, *, generic=False):
    abi = json.loads((dest / "client.abi.json").read_text())
    public = {e["function"] for e in abi["entries"] if e["visibility"] == "external"}
    assert public == {"client:compute/2", "client:send_out/1"}, public
    if generic:
        transfer, = [t for t in abi["transfers"] if t["function"].startswith("$ebi$inst$")]
    else:
        transfer, = [t for t in abi["transfers"] if t["function"] == "select"]
    assert transfer["input"] == 2 and transfer["destructor_inputs"] == [1]
    exe = dest / "host"
    host.link(exe, obj, *sorted(dest.glob("*.o")))
    host.run(exe, str(abi["status"]["badarith"]), str(abi["status"]["match"]),
             str(abi["error_atoms"]["stopped"]))


def run(root):
    host = Host(sys.argv[1:5] + [root] + sys.argv[5:])
    obj = root / "probe.o"
    host.compile(Path(__file__).with_suffix(".cpp"), obj)
    provider = source(root, "lib", "ship", LIBRARY)
    checked = package(root, provider, "dist")
    client = source(root, "front", "client", CLIENT)
    imported = source(root, "imports", "client",
                      "-import(ship,[ratio/2, select/2, mark/1, forward/2]).\n" + CLIENT.replace("ship:", ""))
    local = source(root, "one", "client", LIBRARY + CLIENT.replace("ship:", ""))
    for level in range(4):
        flags = [f"-O{level}"] + ([] if level % 2 else ["--no-inline"])
        for name, inputs in (("local", [local]), ("source", [client, provider]),
                             ("interface", [client, checked]), ("import", [imported, "-I", checked.parent])):
            dest = root / name / f"O{level}"
            host.run(host.ebi, "build", *inputs, *flags, "--emit-interface", "-o", dest)
            execute(host, obj, dest)
        # The earlier consumer still depends on the previous owner's identity.
        saved = inventory(dest)
        provider.write_text(provider.read_text().replace("select(_,B) -> B", "select(A,_) -> A"))
        host.run(host.ebi, "build", provider, *flags, "--emit-interface", "-o", dest,
                 error="E_INTERFACE_CONTRACT")
        assert inventory(dest) == saved
        provider.write_text("-module(ship).\n" + LIBRARY + "\n")
        print(f"O{level}: four builds, 324 arithmetic and 108 ownership checks")


if __name__ == "__main__":
    with TemporaryDirectory() as directory:
        run(Path(directory))
