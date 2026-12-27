"""RI7 and M08. Replay an allocation contract across checked package boundaries."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from llvm_host import Host, check


EBI = Path(sys.argv[1]).resolve()
NATIVE = len(sys.argv) > 2
FIXTURES = Path(__file__).resolve().parent / "rocq"
SOURCE = (FIXTURES / "local_size.ebi").read_bytes()
MANIFEST = (FIXTURES / "local_size.memory").read_bytes()
LIBRARY = "library/local_size.ebii"
CLIENT = "release/aa_client.ebii"

# The unrelated definition and the caller precede local_size in the combined
# program. This changes the global value and binding numbers of reserve/1.
CALLER = """-module(aa_client).
-export([run/1]).
-spec extra(byte()) -> byte().
extra(X) -> X.
-spec run(non_neg_integer()) -> {ok,non_neg_integer()} | {error,atom()}.
run(N) -> local_size:reserve(N).
"""
USER = """-module(app).
-export([main/0]).
-spec main() -> {ok,non_neg_integer()} | {error,atom()}.
main() -> aa_client:run(7).
"""
DRIVER = r"""#include "ebi_runtime.h"
#include <cassert>
#include <cstdlib>

extern "C" int32_t ebi_10_local_size_reserve_1(__int128*, ebi_rt_context*, __int128);
extern "C" int32_t ebi_9_aa_client_run_1(__int128*, ebi_rt_context*, __int128);

int main(int argc, char** argv) {
    assert(argc == 3);
    ebi_rt_context* ctx{};
    assert(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 8, 1 << 20) == EBI_RT_OK);
    auto exercise = [&](auto reserve, int enomem) {
        assert(enomem != 0);
        __int128 result = -1;
        assert(reserve(&result, ctx, 7) == 0 && result == 8);
        result = -1;
        assert(reserve(&result, ctx, 8) == enomem && result == -1);
        assert(reserve(&result, ctx, 0) == 0 && result == 1);
    };
    exercise(ebi_10_local_size_reserve_1, std::atoi(argv[1]));
    exercise(ebi_9_aa_client_run_1, std::atoi(argv[2]));
    ebi_rt_stats stats{};
    assert(ebi_rt_v1_stats(&stats, ctx) == EBI_RT_OK);
    assert(stats.allocations == 4 && stats.releases == 4 && stats.implicit_drops == 4);
    assert(stats.zeroed_bytes == 18 && !stats.live_handles && !stats.charged_bytes);
    ebi_rt_v1_context_destroy(ctx);
}
"""


def run(root, *args, error=None, dump=True, **env):
    flags = ("--dump-core", "--dump-runtime") if dump else ()
    result = subprocess.run([EBI, *args, *flags], cwd=root,
                            env={**os.environ, **env}, text=True, capture_output=True, timeout=600)
    fault = re.search(r"Sanitizer|runtime error:|internal error|terminate called", result.stderr)
    check(result.returncode == int(error is not None) and not fault
          and (not error or error in result.stderr),
          (args, error, result.returncode, result.stdout[-600:], result.stderr[-1800:]))
    if error:
        check("rocq verified" not in result.stdout and "runtime-core" not in result.stdout,
              result.stdout[-900:])
    return result


def inventory(batch):
    return {p.relative_to(batch).as_posix(): p.read_bytes()
            for p in batch.rglob("*") if p.is_file()}


def package(data, caller=False):
    header, marker, sources = data.partition(b"DEFINITIONS\n")
    check(marker and header.startswith(b"EBI-INTERFACE 4\n"), header)
    for item in (b"PROOF-SEMANTICS 1\nMEMORY-CONTRACT 1\n1\n2\n", MANIFEST.strip(),
                 b"operation=8 theorem=ebi_memory_reserve word-bits=64 single-local-allocation",
                 b'ordinary "local_size:reserve/1"',
                 b'inferred "local_size:reserve/1" now={drop,resource}'):
        check(header.count(item) == 1, header)
    check(sources.count(SOURCE) == 1 and sources.count(CALLER.encode()) == int(caller), sources)
    check(b"Theorem ebi_memory_reserve" not in data and b"EbiReserve.valid" not in data, header)


def replay(core, model, prefix=""):
    site = prefix + "local_size.ebi:6:10"
    check(core.count("rocq verified memory ") == 1 and
          core.count("rocq verified goal #1 by ebi_goal_1") == 1, core[-1200:])
    report = re.search(r"rocq verified memory reserve-v1 local_size:reserve/1 "
                       rf"by ebi_memory_reserve allocation={re.escape(site)} "
                       r"value=(\d+) resource=1 success=(\d+) failure=(\d+) drop=1", core)
    check(report, core[-1600:])
    value, success, failure = map(int, report.groups())
    check(success == value + 2 and failure == value + 8, report.group())
    check(f"Acquire resource=1 value={value} ebi_mem:alloc at {site}" in core and
          f"cleanup scope v{success} resource=1 exit=normal+exception" in core, report.group())
    binding = re.search(r"arg\[0\] var C .*?binding=(\d+) .*?local_size.ebi:6:24", core)
    check(binding, core[-2000:])
    size = "v" + binding[1]
    statement = (f"forall n : nat, let {size} := (ebi_add n 1) in "
                 f"EbiReserve.valid n {size} {size} 1 {value} true 1")
    check(f"memory obligation local_size:reserve/1 {statement}" in core, statement)
    kernel = re.search(rf"rocq kernel ebi_memory_reserve line=(\d+) source={re.escape(site)} "
                       r"axioms=\[\]", core)
    claim = f"Theorem ebi_memory_reserve : {statement}."
    check(kernel and model.count(claim) == 1 and
          model.splitlines()[int(kernel[1]) - 1] == claim, model[-1000:])
    return value


def execute(root, imported):
    host = Host([EBI, *sys.argv[2:5], root, *sys.argv[5:]], strict=True)

    def audit(module, directory, value, prefix):
        batch = root / directory
        abi = json.loads((batch / f"{module}.abi.json").read_bytes())
        events = [(e["action"], e["value_id"], e["resource_id"], e["source"])
                  for e in abi["ownership"]]
        check(events == [("acquire", value, 1, prefix + "local_size.ebi:6:10"),
                         ("drop", value + 2, 1, prefix + "local_size.ebi:7:9")], events)
        return batch / f"{module}.o", str(abi["atoms"]["enomem"])

    (root / "driver.cpp").write_text(DRIVER)
    host.compile(root / "driver.cpp", root / "host.o")
    caller, client_error = audit("aa_client", "release", imported, LIBRARY + "/")
    for directory, value, prefix in (("required", 8, ""), ("release", imported, LIBRARY + "/")):
        producer, error = audit("local_size", directory, value, prefix)
        host.link(root / "probe", root / "host.o", producer, caller)
        host.run(root / "probe", error, client_error)
    print("PASS LLVM reserve, quota, failure payload and scope drops", flush=True)


def main(root):
    action = "build" if NATIVE else "check"
    (root / "local_size.ebi").write_bytes(SOURCE)
    (root / "local_size.memory").write_bytes(MANIFEST)
    (root / "aa_client.ebi").write_text(CALLER)
    (root / "app.ebi").write_text(USER)

    def outputs(directory):
        return "--emit-interface", "-o", directory, "--emit-rocq", directory + "/Model.v"

    producer = run(root, "check", "local_size.ebi", "--verify-memory", "local_size.memory",
                   *outputs("library"))
    library = inventory(root / "library")
    check(library.keys() == {"Model.v", "local_size.ebii"}, library.keys())
    original = library["local_size.ebii"]
    package(original)
    check(replay(producer.stdout, library["Model.v"].decode()) == 8, producer.stdout)

    # Replay the interface without the producer's manifest and proof file.
    (root / "local_size.memory").unlink()
    (root / "library/Model.v").unlink()
    required = run(root, action, "local_size.ebi", "--require-interface", LIBRARY,
                   *outputs("required"))
    checked = inventory(root / "required")
    check(library.items() <= checked.items(), checked.keys())
    check(replay(required.stdout, checked["Model.v"].decode()) == 8, required.stdout)
    (root / "local_size.ebi").unlink()
    print("PASS v4 producer and source replay via --require-interface", flush=True)

    client = (action, "aa_client.ebi", "-I", "library", *outputs("release"))
    result = run(root, *client)
    release = inventory(root / "release")
    expected = {"aa_client.ebii", "Model.v"}
    if NATIVE:
        expected.update({"aa_client.o", "aa_client.abi.json", "local_size.o", "local_size.abi.json"})
    check(release.keys() == expected, release.keys())
    package(release["aa_client.ebii"], caller=True)
    value = replay(result.stdout, release["Model.v"].decode(), LIBRARY + "/")
    check(value != 8 and f"interface local_size rechecked {LIBRARY} modules=1" in result.stdout,
          result.stdout[:500])
    if NATIVE:
        execute(root, value)

    def reject(args, reason, **env):
        failure = run(root, *args, error=reason, **env)
        check(inventory(root / "release") == release, f"release changed after {reason}")
        check(inventory(root / "required") == checked, f"producer changed after {reason}")
        return failure

    def missing(args, tool, prefix):
        absent = str(root / "absent" / tool)
        failure = reject(args, "E_ROCQ_TOOL", **{tool: absent})
        check(absent in failure.stderr
              and "memory obligation local_size:reserve/1" in failure.stderr
              and f"{prefix}/local_size.ebi:7:24" in failure.stdout, failure)

    missing(client, "EBI_ROCQ", LIBRARY)
    # Change only the effect summary, then only the allocation operand. The
    # second mutation preserves every byte count and the arithmetic theorem.
    current = root / LIBRARY
    current.write_bytes(original.replace(b"now={drop,resource}", b"now={read,resource}"))
    diff = reject(client, "E_INTERFACE_CONTRACT", EBI_ROCQ=str(root / "absent"))
    check("now={read,resource}" in diff.stderr and "now={drop,resource}" in diff.stderr, diff)
    current.write_bytes(original.replace(b"alloc(C)", b"alloc(N)"))
    conflict = reject(("check", "app.ebi", CLIENT, LIBRARY), "E_INTERFACE_BINDING",
                      EBI_ROCQ=str(root / "absent"))
    check(all(name in conflict.stderr for name in (CLIENT, LIBRARY, "local_size.ebi")), conflict)
    bad = reject(client, "E_MEMORY_PROOF")
    check(f"{LIBRARY}/local_size.ebi:6:10" in bad.stderr and
          re.search(rf"EbiReserve.valid n n v\d+ 1 {value} true 1", bad.stderr), bad.stderr)
    print("PASS missing tool, stale effect summary, invalid allocation and rollback", flush=True)

    current.unlink()
    # An ordinary replacement can compile without proof tools. It must still
    # fail publication when it would drop an existing replay requirement.
    standalone = CALLER.replace("local_size:reserve(N)", "{ok,N}")
    (root / "aa_client.ebi").write_text(standalone)
    downgrade = reject((action, "aa_client.ebi", "--emit-interface", "-o", "release"),
                       "E_INTERFACE_MEMORY", dump=False, EBI_ROCQ=str(root / "absent"))
    check("cannot remove or change the memory contract" in downgrade.stderr, downgrade.stderr)
    (root / "aa_client.ebi").unlink()
    missing(("check", "app.ebi", CLIENT, *outputs("release")), "EBI_ROCQCHK", CLIENT)
    # The flattened re-export, the original library and a matching explicit
    # request agree. All three requests must share a single kernel declaration.
    current.write_bytes(original)
    (root / "local_size.memory").write_bytes(MANIFEST)
    deep = run(root, "verify", "app.ebi", CLIENT, LIBRARY, "--verify-memory", "local_size.memory",
               "--no-normalization-cache", "--emit-rocq", "Deep.v")
    check("verified with Rocq 9.2 + Iris" in deep.stdout, deep.stdout[-900:])
    replay(deep.stdout, (root / "Deep.v").read_text(), CLIENT + "/")
    check(inventory(root / "release") == release, "verification modified the re-export")
    print("PASS downgrade rejected, re-export replayed and duplicate requests share one theorem")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="ebi-memory-interfaces-") as directory:
        main(Path(directory))
