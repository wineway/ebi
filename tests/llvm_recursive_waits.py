"""Cross-check recursive wait layouts and actual completion on a small native stack."""

import json
from pathlib import Path
import re
import sys

from frontend_cases import runtime_function
from llvm_frames import validate_frames
from llvm_host import Host, check

SOURCE = Path(__file__).resolve().with_suffix("")


def receive_failures(host):
    # The outer N is read only on registration failure after the child
    # returns. The timed and untimed receives need the same live binding.
    driver = host.out / "receive_failure.o"
    host.compile(SOURCE / "receive_failure.cpp", driver)
    for level in (0, 3):
        directory = host.out / f"receive_failure_O{level}"
        dump = host.run(host.ebi, "build", SOURCE / "receive_failure.ebi", f"-O{level}",
                        "--emit-llvm", "--dump-runtime", "-o", directory)
        for name in ("timed", "untimed"):
            body = runtime_function(dump, f"receive_failure:{name}/1")
            [target] = re.findall(r"flow \d+ receive .*? exception=(\d+)", body)
            check(f"flow {target} handle " in body, body)
        abi = json.loads((directory / "receive_failure.abi.json").read_text())
        validate_frames(abi, (directory / "receive_failure.before.ll").read_text())
        check(len(abi["invokes"]) == len(abi["receives"]) == 2, abi["invokes"])
        check({s["timeout_ms"] for s in abi["receives"]} == {None, 0}, abi["receives"])
        for site in abi["invokes"]:
            check(site["recursive"] and not site["tail"] and len(site["bindings"]) == 1, site)
            [receive] = [r for r in abi["receives"]
                         if r["callback"].startswith(site["callback"] + ".")]
            check(set(site["bindings"]) < set(receive["bindings"]), receive)
        binary = directory / "failures"
        host.link(binary, driver, directory / "receive_failure.o",
                  flags=("-Wl,--wrap=ebi_rt_v1_receive_frame",))
        host.run(binary)
    print("PASS recursive catches retain inputs on timed and untimed receive failures")


def audit(directory):
    abi, allocation, opt = (json.loads((directory / f"recursive_waits.{kind}.json").read_text())
                            for kind in ("abi", "allocation", "opt"))
    for key in ("invokes", "receives", "yields", "frame_abi"):
        check(abi[key] == allocation[key] == opt[key], key)
    before = (directory / "recursive_waits.before.ll").read_text()
    frames = validate_frames(abi, before)
    check("@llvm.memcpy" not in before and "alloca <{" not in before, directory)
    check("ebi_rt_v1_sync_enter" not in abi["runtime_imports"], directory)
    walk, recover, mutual, relay, callback = (
        "ebi_15_recursive_waits_" + key
        for key in ("walk_3", "recover_3", "mutual_1", "relay_1", "callback_1"))
    edges = {(e["function"].split(".yield.")[0], e["target"]): e for e in abi["invokes"]}
    check(len(edges) == len(abi["invokes"]), abi["invokes"])
    helper = next(target for caller, target in edges if caller == callback)
    check(set(edges) == {(walk, walk), (recover, walk), (mutual, relay), (relay, mutual),
                         (callback, helper), (helper, callback)}, edges)
    for (caller, target), site in edges.items():
        check(site["recursive"] == (caller != recover), site)
        check(site["tail"] == (caller in (mutual, callback)), site)
        if not site["tail"]:
            check(not site["saved_bytes"] and site["frame_bytes"] == frames[caller], site)
            check(site["scalar_result_offset"] == frames[caller] - 16, site)
    return [frames[name] for name in (walk, recover, mutual, relay, callback, helper)]


def main():
    ebi, cxx, runtime, faults, sanitize, directory, *flags = sys.argv[1:]
    host = Host([ebi, cxx, runtime, sanitize, directory, *flags])
    receive_failures(host)
    for kind in ("production", "faults"):
        defines = ["-DEBI_RT_TESTING"] if kind == "faults" else []
        host.compile(SOURCE / "driver.cpp", host.out / f"{kind}.o", *defines)
    for level in range(4):
        for extra in ([], ["--no-inline"]):
            directory = host.out / (f"O{level}" + ("-no-inline" if extra else ""))
            host.run(ebi, "build", SOURCE / "recursive_waits.ebi", "--emit-llvm",
                     "--allocation-report", "--opt-report", f"-O{level}", *extra,
                     "-o", directory)
            sizes = audit(directory)
            for kind, library in (("production", runtime), ("faults", faults)):
                host.runtime = Path(library)
                binary = directory / kind
                host.link(binary, host.out / f"{kind}.o", directory / "recursive_waits.o")
                host.run(binary, *map(str, sizes))
            print(f"{directory.name} recursive waits, 4,097 callers and growth failures passed")


if __name__ == "__main__":
    main()
