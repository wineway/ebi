"""Check lifetime and native cleanup of borrowed, owned and returned callbacks."""

import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check

SOURCE = Path(__file__).with_name("permissions") / "captures.ebi"


def publish(host, root):
    text = SOURCE.read_text()
    helpers = text.index("-spec run(")
    clients = text.index("-spec reader(")
    library = root / "holder.ebi"
    exports = "run/1,relay/1,keep/1,defer/1,optional/2,discard/1,later/2,make_reader/1,make_writer/1"
    library.write_text(f"-module(holder).\n-export_ebi([{exports}]).\n" +
                       text[text.index("-type cell()"):clients])
    client = root / "captures.ebi"
    entry = text[clients:]
    for func in exports.split(","):
        entry = re.sub(rf"\b{func.split('/')[0]}\(", lambda m: "holder:" + m[0], entry)
    entry = entry.replace("fun run/1", "fun holder:run/1")
    client.write_text(text[:helpers] + entry)
    package = root / "lib" / "holder.ebii"
    host.run(host.ebi, "check", library, "--emit-interface", "-o", package.parent)
    library.unlink()
    original = package.read_bytes()
    for old, new in ((b"storage=unique invoke=borrow ", b"storage=unique invoke=borrow_mut "),
                     (b"receives arg1 invoke=one", b"receives arg1 invoke=many"),
                     (b"retains arg1 in result.2/2[saved]", b"retains arg1 in result.1/2[saved]"),
                     (b"retains arg1 in result.capture", b"retains arg1 in result")):
        magic, size, name, length, tail = original.split(b"\n", 4)
        n = int(length)
        altered = tail[:n].replace(old, new, 1)
        check(altered != tail[:n], old)
        package.write_bytes(b"\n".join((magic, size, name, str(len(altered)).encode(),
                                        altered + tail[n:])))
        host.run(host.ebi, "check", client, "-I", package.parent, error="E_INTERFACE_CONTRACT")
    package.write_bytes(original)
    return client


def audit(host, root, probe):
    out = root / "probe"
    # Replay the production object input. Internal generic instances are
    # specialized, and never need an externally callable test entry.
    host.run(host.ebi, "build", SOURCE, "--emit-llvm", "-O2", "-o", out)
    path = out / "captures.before.ll"
    host.run(probe, SOURCE, path, "-O2", "--verify-cell-ir")
    ir = path.read_text()
    # A repeated load has one origin and two specialization paths.
    sites = re.findall(r"(!ebi\.cell !\d+), (!ebi\.cell\.path !\d+)", ir)
    op, first, second = next((op, p, other) for op, p in sites
                             for o, other in sites if o == op and p != other)
    for replacement in (op, f"{op}, {second}"):
        altered = ir.replace(f"{op}, {first}", replacement, 1)
        check(altered != ir, first)
        path.write_text(altered)
        host.run(probe, SOURCE, path, "-O2", "--verify-cell-ir", error="E_CELL_ARTIFACT:")


def run(root):
    host = Host(sys.argv[1:5] + [root] + sys.argv[6:])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "host.o")
    client = publish(host, root)
    audit(host, root, sys.argv[5])
    for level in range(4):
        for inline in (False, True):
            imported = inline == (level % 2 == 0)
            out = root / ("imported" if imported else "local")
            inputs = [client, "-I", root / "lib"] if imported else [SOURCE]
            flags = [] if inline else ["--no-inline"]
            host.run(host.ebi, "build", *inputs, "--emit-llvm", "--allocation-report",
                     f"-O{level}", *flags, "-o", out)
            abi = json.loads((out / "captures.abi.json").read_bytes())
            data = json.loads((out / "captures.allocation.json").read_bytes())
            check(data["handoffs"] == abi["handoffs"] and abi["handoffs"], data)
            for h in abi["handoffs"]:
                check(not any(h["transfer"].values()), h)
            ir = (out / "captures.ll").read_text()
            check(not re.search(r"\bcall\b[^\n]*(?:@malloc\b|%[\w.]+\()", ir), "indirect call")
            libs = [out / "holder.o"] if imported else []
            host.link(root / "host", root / "host.o", out / "captures.o", *libs,
                      flags=["-Wl,--wrap=ebi_rt_v1_drop"])
            host.run(root / "host", str(abi["status"]["badarith"]), str(abi["status"]["resource_trap"]))


with TemporaryDirectory(prefix="ebi-captures-") as folder:
    run(Path(folder))
