"""Execute record and conditional ownership paths with reusable quotas."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check


def run(root):
    host = Host(sys.argv[1:5] + [root] + sys.argv[5:])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "host.o")
    src = Path(__file__).with_name("record_moves") / "paths.ebi"
    for level in range(4):
        out = root / "build"
        host.run(host.ebi, "build", src, "--emit-llvm", f"-O{level}", "-o", out)
        abi = json.loads((out / "paths.abi.json").read_bytes())
        ids = {h["holder"] for h in abi["handoffs"]
               if h["symbol"].endswith("_choose_2") and h["kind"] == "consume"}
        check(len(ids) == 2, ids)
        host.link(root / "host", root / "host.o", out / "paths.o",
                  flags=["-Wl,--wrap=ebi_rt_v1_drop"])
        host.run(root / "host", str(abi["status"]["badarith"]), str(abi["status"]["match"]),
                 str(abi["atoms"]["zero"]))


with TemporaryDirectory(prefix="ebi-paths-") as folder:
    run(Path(folder))
