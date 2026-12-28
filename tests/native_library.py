"""Check separate compilation, linking and cleanup for a native library consumer."""
import json
import os
from pathlib import Path
import shlex
from subprocess import run
import sys
from tempfile import TemporaryDirectory

from effects import summary

ROOT = Path(__file__).resolve().parents[1]
# Preserve the clang++ driver name even when it is a symlink to clang.
EBI, CXX, RUNTIME = [Path(p).absolute() for p in sys.argv[1:4]]
SANITIZE = sys.argv[4].upper() in {"ON", "TRUE", "1"}
LINK = shlex.split(" ".join(sys.argv[5:]))
EXAMPLE = ROOT / "examples" / "consumer"


def command(*args, status=0):
    r = run(args, text=True, cwd=work, capture_output=True, timeout=60,
            env={**os.environ, "EBI_ROCQ": "/missing/rocq", "EBI_ROCQCHK": "/missing/rocqchk"})
    if r.returncode != status or any(bad in r.stderr for bad in ("Sanitizer", "runtime error:", "internal error")):
        raise AssertionError(f"{args} got {r.returncode}\n{r.stdout[-500:]}\n{r.stderr}")
    return r


def metadata(path):
    return json.loads((work / path).read_text())


def cross_check(level, source=EXAMPLE / "relay.ebi", name=None):
    out = work / (name or level)
    command(EBI, "build", source, "-I", "package", "--backend", "llvm",
            "--emit-interface", "--allocation-report", "-" + level, "-o", out)
    package = out / "relay.ebii"
    if not package.read_bytes().startswith(b"EBI-INTERFACE 2\n"):
        raise AssertionError("missing v2 checked package")
    # Explicit target selection must not change the inferred effects or
    # move a destructor onto the function that only forwards the handle.
    dumps = [command(EBI, "check", source, "-I", "package", *options,
                     "--require-interface", package, "--dump-core", "--dump-runtime").stdout
             for options in ([], ["--backend", "llvm"])]
    if len(set(dumps)) != 1:
        raise AssertionError("different checked Core or Runtime IR for the same source package")
    summary(dumps[0], "packet:encode/1", "{drop,resource}")
    summary(dumps[0], "relay:deliver/1", "∅")
    summary(dumps[0], "relay:main/0", "{drop,resource}")
    abi = metadata(out / "relay.abi.json")
    [native] = metadata(out / "relay.allocation.json")["transfers"]
    if (abi["transfers"] != [native] or native["module"] != "relay" or
            native["function"] != "deliver" or native["arity"] != 1 or native["input"] != 1 or
            native["requirement"] != "zero_alloc" or native["destructor_inputs"] != [] or
            "ELF" not in native["evidence"]):
        raise AssertionError(native)
    zero = {"native_allocations": 0, "payload_bytes_copied": 0, "gc_heap_words": 0,
            "resource_table_updates": 0}
    if native["transfer"] != zero or native["whole_function"] != zero:
        raise AssertionError(native)
    entries = {e["function"]: e for e in abi["entries"]}
    if (entries["relay:main/0"]["symbol"] != "ebi_5_relay_main_0" or
            entries["relay:main/0"]["payload"]["release"] != "ebi_rt_v1_release_binary" or
            entries["packet:encode/1"]["visibility"] != "internal"):
        raise AssertionError(entries)
    sanitizers = ["-fsanitize=address,undefined"] if SANITIZE else []
    command(CXX, "-std=c++2c", "-Wall", "-Wextra", "-I", ROOT / "src/runtime",
            *sanitizers, "-pthread", "-c", EXAMPLE / "relay_main.cpp", "-o", out / "main.o")
    command(CXX, out / "main.o", out / "relay.o", RUNTIME, "-pthread", *sanitizers,
            *LINK, "-o", out / "relay")
    result = command(out / "relay", "3")
    if result.stdout != "EBI":
        raise AssertionError(result)
    failure = command(out / "relay", "2", status=1)
    if failure.stderr.strip() != f"Ebi status {abi['status']['match']}":
        raise AssertionError(failure)


with TemporaryDirectory(prefix="ebi-native-library-") as directory:
    work = Path(directory)
    provider = ROOT / "tests/drop_cases/packet.ebi"
    command(EBI, "check", provider, "--emit-interface", "-o", "package")
    command(EBI, "build", provider, "--backend", "llvm", "--emit-interface", "-o", "lib")
    package = work / "package/packet.ebii"
    if (list(package.parent.iterdir()) != [package] or
            package.read_bytes() != (work / "lib/packet.ebii").read_bytes()):
        raise AssertionError("interface-only and native builds must publish the same checked package")
    for optimization in ("O0", "O3"):
        cross_check(optimization)
    source = (EXAMPLE / "relay.ebi").read_text()
    direct = "deliver(Packet) -> Packet."
    if direct not in source:
        raise AssertionError("expected a direct handoff in the checked example")
    alias = work / "relay.ebi"
    alias.write_text(source.replace(direct, "deliver(Packet) -> First = Packet, Next = First, Next."))
    cross_check("O3", alias, "aliases")
print("checked package, production ABI, direct transfers and quota failures agree at O0 and O3")
