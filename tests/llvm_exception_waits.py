"""C15. Check exceptional binds across process data stack suspension and cancellation."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_frames import validate_frames
from llvm_host import Host, check


SOURCE = Path(__file__).resolve().parent / "llvm_exceptions"


def repeated(host, root):
    # Each bind must share its success continuation between the handler and
    # normal return. A separate copy of the suffix would grow exponentially.
    for position in ("body", "cleanup"):
        for n in (5, 20):
            src = root / "repeated.ebi"
            prefix = "erlang:yield(), " if position == "body" else ""
            suffix = " after erlang:yield()" if position == "cleanup" else ""
            steps = "".join(f" X{i+1} = try {prefix}10 div X{i} catch error:badarith -> 3"
                            f"{suffix} end,\n" for i in range(n))
            src.write_text("-module(repeated).\n-export([run/1]).\n"
                           "-spec run(byte()) -> byte().\nrun(X0) ->\n" + steps + f" X{n}.\n")
            out = root / f"{position}-{n}"
            host.run(host.ebi, "build", src, "--emit-llvm", "-O0", "-o", out)
            abi = json.loads((out / "repeated.abi.json").read_text())
            validate_frames(abi, (out / "repeated.before.ll").read_text())
            sites = abi["yields"]
            check(len(sites) == n and len({s["value_id"] for s in sites}) == n, (position, n))
            check(all(s["after_depth"] == 1 for s in sites), sites)
            print(f"{position}: {n} binds, {len(sites)} static yields, {abi['object_bytes']} bytes")


def main():
    host = Host(sys.argv[1:])
    with TemporaryDirectory(dir=host.out) as tmp:
        root = Path(tmp)
        repeated(host, root)
        # A captured runtime value cannot refer to the old SSA segment.
        src = root / "bad.ebi"
        src.write_text("""-module(bad).
-export([run/1]).
-spec run(i32()) -> integer().
run(X) ->
    F = fun(Z) -> Z + X end,
    F(try erlang:yield(), X after ok end).
""")
        host.run(host.ebi, "build", src, "-o", root / "bad",
                 error="cannot preserve a dynamic callback capture")
    driver = host.out / "driver.o"
    host.compile(SOURCE / "driver.cpp", driver, "-Wall", "-Wextra", "-Werror")
    for level in range(4):
        out = host.out / f"O{level}"
        host.run(host.ebi, "build", SOURCE / "resume.ebi", "--emit-llvm", f"-O{level}", "-o", out)
        abi = json.loads((out / "resume.abi.json").read_text())
        frames = validate_frames(abi, (out / "resume.before.ll").read_text())
        check(abi["yields"] and abi["receives"] and abi["invokes"], frames)
        for name in ("operand", "argument", "multiple", "protected", "pending"):
            check(f"ebi_6_resume_{name}_2" in frames, frames)
        exe = out / "test"
        host.link(exe, driver, out / "resume.o", flags=["-Wl,--wrap=ebi_rt_v1_send_atom"])
        print(f"O{level}: {host.run(exe)}", end="")


if __name__ == "__main__":
    main()
