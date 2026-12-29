"""Execute record and conditional ownership paths with reusable quotas."""

import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check


def publish(host, root, text):
    header = text[text.index("-type cell()"):text.index("-spec update(")]
    on_t = text[text.index("-spec on_t("):text.index("-spec callback(")]
    update = text[text.index("-spec update("):text.index("-spec attempt(")]
    callback = text[text.index("-spec callback("):text.index("-spec halve(")]
    library = root / "modify.ebi"
    library.write_text("-module(modify).\n-export_ebi([on_t/2]).\n" + header + on_t)
    client = root / "entry.ebi"
    client.write_text("-module(entry).\n-export([callback/1]).\n" + header + update +
                      callback.replace("on_t(R,", "modify:on_t(R,"))
    host.run(host.ebi, "check", client, library)
    host.run(host.ebi, "check", library, "--emit-interface", "-o", root / "interface")
    library.unlink()
    package = root / "interface" / "modify.ebii"
    original = package.read_bytes()
    for field, forged in ((b"calls 2 maximum=one", b"calls 2 maximum=many"),
                          (b"parameter 1 permission=unique", b"parameter 1 permission=read"),
                          (b"local=0 once=1", b"local=0 once=0")):
        magic, size, name, length, body = original.split(b"\n", 4)
        n = int(length)
        summary = body[:n].replace(field, forged)
        check(summary != body[:n], field)
        package.write_bytes(b"\n".join([magic, size, name, str(len(summary)).encode(),
                                        summary + body[n:]]))
        host.run(host.ebi, "check", client, "-I", package.parent, error="E_INTERFACE_CONTRACT")
    package.write_bytes(original)
    return client


def typed_client(host, root, src):
    package = root / "interface"
    host.run(host.ebi, "check", src.with_name("transform.ebi"), "--emit-interface", "-o", package)
    client = root / "typed.ebi"
    original = src.with_name("typed.ebi").read_text()
    for use in ("Saved = Old", "ebi_heap:load(Old#r.item)", "transform:finish(Old#r.item)"):
        client.write_text(original.replace("N = Old#r.hint", use))
        host.run(host.ebi, "check", client, "-I", package, error="E_USE_AFTER_MOVE")
    client.write_text(original)
    return client


def run(root):
    host = Host(sys.argv[1:5] + [root] + sys.argv[5:])
    host.compile(Path(__file__).with_suffix(".cpp"), root / "host.o")
    src = Path(__file__).with_name("record_moves") / "paths.ebi"
    payload = src.with_name("payload.ebi")
    client = publish(host, root, payload.read_text())
    typed = typed_client(host, root, src)
    for level in range(4):
        out = root / "build"
        host.run(host.ebi, "build", src, "--emit-llvm", f"-O{level}", "-o", out)
        flags = ["--no-inline"] if level in (0, 3) else []
        host.run(host.ebi, "build", payload, "--emit-llvm", f"-O{level}", *flags, "-o", out)
        host.run(host.ebi, "build", client, "-I", root / "interface", "--emit-llvm",
                 f"-O{level}", *flags, "-o", out)
        host.run(host.ebi, "build", typed, "-I", root / "interface", "--emit-llvm",
                 f"-O{level}", *flags, "-o", out)
        sites = json.loads((out / "typed.abi.json").read_bytes())["cells"]
        cells = [site for site in sites if site["shape"] == "{((14))(4)}"]
        check({c["operation"] for c in cells} == {"alloc", "load", "store", "take"}, sites)
        check(len({c["identity"] for c in cells}) == 1 and
              all(c["logical_bytes"] == 12 for c in cells), cells)
        abi = json.loads((out / "paths.abi.json").read_bytes())
        ids = {h["holder"] for h in abi["handoffs"]
               if h["symbol"].endswith("_choose_2") and h["kind"] == "consume"}
        check(len(ids) == 2, ids)
        host.link(root / "host", root / "host.o", out / "paths.o", out / "payload.o",
                  out / "entry.o", out / "modify.o", out / "typed.o", out / "transform.o",
                  flags=["-Wl,--wrap=ebi_rt_v1_drop"])
        host.run(root / "host", str(abi["status"]["badarith"]), str(abi["status"]["match"]),
                 str(abi["atoms"]["zero"]))


with TemporaryDirectory(prefix="ebi-paths-") as folder:
    run(Path(folder))
