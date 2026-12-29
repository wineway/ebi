"""V3A. Compare native entries with standalone PIEs and check batch replay."""

import argparse
import ctypes as c
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import struct
import subprocess
from tempfile import TemporaryDirectory

from linked_updates import FLAGS, digest, elf_sections, functions_in


SOURCES = Path(__file__).resolve().parent / "standalone"
MODULES = ("launch", "math_ops")
SOURCES_IN_ORDER = ("launch.ebi", "math_ops.ebi")
REPORTS = ("--emit-interface", "--no-inline", *FLAGS)
SIDECARS = (".before.ll", ".ll", ".s", ".layout.json", ".allocation.json", ".opt.json")
DIFFERENCE = -(2**63) - (2**64 - 1)
ARTIFACT = "E_LINK_ARTIFACT:"
COLLISION = "E_OUTPUT_COLLISION:"
UNSUPPORTED = "E_LINK_UNSUPPORTED:"


def snapshot(directory):
    # Include metadata to catch replacement even with identical bytes.
    result = {}
    for p in (directory, *directory.rglob("*")):
        info = p.lstat()
        value = os.readlink(p) if p.is_symlink() else digest(p) if p.is_file() else None
        result[p.relative_to(directory)] = (info.st_ino, info.st_mode, info.st_mtime_ns, value)
    return result


def invoke(*args, error=None, preserve=None, cwd=None, mask=-1):
    if preserve:
        before = snapshot(preserve)
    env = dict(os.environ, EBI_ROCQ="/unavailable", EBI_ROCQCHK="/unavailable")
    p = subprocess.run(args, cwd=cwd or work, text=True, capture_output=True, env=env,
                       timeout=90, umask=mask)
    if (p.returncode != int(error is not None) or (error and error not in p.stderr)
            or (not error and p.stderr) or (error and "verified standalone" in p.stdout)
            or re.search(r"internal error|terminate called|Sanitizer|runtime error:", p.stderr)):
        raise AssertionError((args, error, p.returncode, p.stdout[-500:], p.stderr[-1200:]))
    if preserve:
        assert before == snapshot(preserve), args
    return p.stdout


def build(dest, *sources, level=2, flags=(), runtime=None):
    return (ebi, "build", *sources, "--standalone", "--link-runtime", runtime or library,
            f"-O{level}", *flags, "-o", dest)


def replay(command, error=None):
    dest = command[-1]
    out = invoke(*command, "--verify-only", error=error, preserve=dest)
    if not error:
        name = Path(command[2]).stem
        assert out == (f"verified standalone batch {name} (read-only, private dependencies checked, "
                       f"future_loads=unbound)\n"), out


def run(image, *args, code=0):
    # Keep the launch independent of the compiler's search paths and working directory.
    env = dict(PATH="/unavailable", HOME=str(image.parent), LANG="C",
               EBI_ROCQ="/unavailable", EBI_ROCQCHK="/unavailable")
    p = subprocess.run([image, *args], cwd=image.parent, env=env, capture_output=True,
                       text=True, timeout=15)
    assert p.returncode == code, (image, args, p.returncode, p.stdout, p.stderr)
    if code:
        assert not p.stdout and p.stderr, (p.stdout, p.stderr)
        return p.stderr
    assert not p.stderr, p.stderr
    return p.stdout


def imports(image):
    """Read the dynamic string table directly, including each loaded library."""
    sections = elf_sections(image)
    dynamic, = [section for section in sections if section[1] == 6]
    _, _, _, _, offset, size, strings, _, _, step = dynamic
    names = {1: [], 14: []}  # DT_NEEDED, DT_SONAME
    for pos in range(offset, offset + size, step):
        tag, value = struct.unpack_from("<QQ", image, pos)
        if tag in names:
            start = sections[strings][4] + value
            names[tag].append(image[start:image.index(b"\0", start)].decode())
    return names[1], names[14]


def elf_dependencies(path, report):
    image = path.read_bytes()
    assert image[:6] == b"\x7fELF\x02\x01" and image[16:20] == b"\x03\0>\0"
    entry, phoff = struct.unpack_from("<QQ", image, 24)
    stride, count = struct.unpack_from("<HH", image, 54)
    programs = [struct.unpack_from("<IIQQQQQQ", image, phoff + i * stride) for i in range(count)]
    assert any(kind == 1 and flags & 1 and start <= entry < start + size
               for kind, flags, _, start, _, size, _, _ in programs)
    offsets = report["entry_offsets"]
    assert entry == report["elf_entry"] == offsets["_start"]
    assert {"main", report["symbol"], "ebi_boot_main", "ebi_rt_abi_version"} <= offsets.keys()
    functions = functions_in(image)
    for symbol, address in offsets.items():
        if symbol.startswith("ebi_"):
            assert functions[symbol][0] == address, (symbol, address)
    interpreter, = [image[pos:pos + size - 1].decode()
                    for kind, _, pos, _, _, size, _, _ in programs if kind == 3]
    needed, _ = imports(image)
    assert Path(interpreter).is_absolute() and needed
    assert not any(re.search(r"/|ebi|rocq|llvm", name, re.I) for name in needed), needed
    return interpreter, needed


def dependencies(image, report):
    interpreter, needed = elf_dependencies(image, report)
    assert report["interpreter"] == interpreter and sorted(report["needed"]) == sorted(needed)
    assert report["pie"] and report["eager_binding"] and report["relro"]
    assert not report["executable_stack"]
    lines = run(image, "--ebi-dependencies").splitlines()
    assert lines and len(set(lines)) == len(lines) and all(Path(p).is_absolute() for p in lines), lines
    actual = {Path(p).resolve(strict=True) for p in lines}
    assert Path(interpreter).resolve(strict=True) in actual
    recorded = report["loaded"]
    assert len(recorded) == len(actual)
    assert sorted(row["path"] for row in recorded) == sorted(lines)
    edges = {}
    for row in recorded:
        path = Path(row["path"])
        assert path.resolve() == Path(row["real_path"]) and digest(path) == row["sha256"], row
        libraries, names = imports(path.read_bytes())
        assert names == [row["soname"]] and sorted(libraries) == sorted(row["needed"]), row
        edges[names[0]] = libraries
    todo, seen = [*needed, Path(interpreter).name], set()
    while todo:
        name = todo.pop()
        if name not in seen:
            seen.add(name)
            todo.extend(edges[name])
    assert seen == edges.keys() and len(seen) == len(actual)


def check_batch(dest, modules, level, reports=False):
    first = modules[0]
    image, link = dest / (first + ".run"), dest / (first + ".link.json")
    assert stat.S_IMODE(image.stat().st_mode) == 0o755
    report = json.loads(link.read_bytes())
    assert report["schema"] == 3 and report["stage"] == "standalone ELF"
    assert report["module"] == first and report["entry"] == first + ":main/0"
    assert report["symbol"] == f"ebi_{len(first)}_{first}_main_0"
    assert report["runtime_abi"] == 1 and report["future_loads"] == "unbound"
    assert report["load"] == "private dependency probe"
    assert report["scheduler"] == "cooperative process group" and not report["process_group"]
    assert report["system_fibers_per_group"] == 1 and report["process_affinity"] == "lifetime"
    assert report["work_stealing"] is False
    assert report["optimization"] == level and report["target"] == "x86_64-unknown-linux-gnu"
    assert report["runtime_sha256"] == digest(library) and report["image_sha256"] == digest(image)
    for key in ("startup_sha256", "adapter_sha256", "processes_sha256", "input_sha256"):
        assert re.fullmatch("[0-9a-f]{64}", report[key]) and report[key] != "0" * 64, key
    assert [row["module"] for row in report["members"]] == sorted(modules)
    files = {first + ".ebii"} if reports else set()
    for member in report["members"]:
        name = member["module"]
        obj = dest / (name + ".o")
        abi = json.loads((dest / (name + ".abi.json")).read_bytes())
        assert member["object_sha256"] == digest(obj) and abi["object_bytes"] == obj.stat().st_size
        assert abi["module"] == name and abi["optimization"] == level and abi["cpu"] == "x86-64"
        assert abi["link_inputs_sha256"] == report["input_sha256"] and not abi["host_calls"]
        if len(modules) > 1:
            assert abi["linked_batch"] == dict(entry=first, modules=sorted(modules),
                                               link_sha256=digest(link))
        suffixes = list(SIDECARS) if reports else []
        if name == first:
            suffixes.extend([".run", ".link.json"])
            selected, = [row for row in abi["entries"] if row["function"] == report["entry"]]
            assert selected["symbol"] == report["symbol"] and selected["visibility"] == "external"
            assert selected["payload"] == report["result"]
            assert abi["resource_context"] == report["resource_context"]
            assert abi["error_atoms"] == report["error_atoms"]
            assert not selected["parameters"] and not selected["tagged"]
        assert abi["companion_sha256"] == {ext: digest(dest / (name + ext)) for ext in suffixes}
        files.update(name + ext for ext in [".o", ".abi.json", *suffixes])
    assert {p.name for p in dest.iterdir()} == files, (dest, files)
    dependencies(image, report)
    return report


def host(dest, modules, expected):
    """Call the same pure objects through the public ABI in a separate host image."""
    name = modules[0]
    abi = json.loads((dest / (name + ".abi.json")).read_bytes())
    main, = [entry for entry in abi["entries"] if entry["function"] == name + ":main/0"]
    assert not abi["resource_context"] and not main["parameters"]
    # A distinct filename prevents dlopen from returning a prior iteration.
    with TemporaryDirectory(dir=work) as scratch:
        so = Path(scratch) / "host.so"
        invoke(cxx, "-shared", "-Wl,-z,defs", *(dest / (m + ".o") for m in modules), "-o", so)
        entry = getattr(c.CDLL(str(so)), main["symbol"])
    entry.argtypes, entry.restype = [c.c_void_p], c.c_int32
    slot = c.c_longdouble()
    c.memset(c.byref(slot), 0xa5, c.sizeof(slot))
    status = entry(c.byref(slot))
    if isinstance(expected, tuple):
        code, reason = expected
        assert status == code == {**abi["status"], **abi["error_atoms"]}[reason]
        return
    assert status == 0
    raw = bytes(slot)[:main["payload"]["bytes"]]
    if isinstance(expected, float):
        assert struct.unpack("<f" if len(raw) == 4 else "<d", raw)[0] == expected
    else:
        value = abi["atoms"][expected] if isinstance(expected, str) else expected
        assert int.from_bytes(raw, "little", signed=value < 0) == value, (main, raw, expected)


def compare(dest, modules, expected):
    host(dest, modules, expected)
    image = dest / (modules[0] + ".run")
    if isinstance(expected, tuple):
        code, reason = expected
        diagnostic = run(image, code=1)
        assert reason in diagnostic and re.search(rf"(?<![-\d]){code}(?!\d)", diagnostic), diagnostic
    else:
        output = run(image)
        if isinstance(expected, float):
            assert output.endswith("\n") and len(output.splitlines()) == 1 and float(output) == expected
        else:
            text = str(expected).lower() if isinstance(expected, bool) else str(expected)
            assert output == text + "\n", (output, expected)


def scalars():
    for width in (8, 16, 32, 64, 128):
        for prefix, value in (("i", -(2**(width - 1))), ("u", 2**width - 1)):
            yield f"{prefix}{width}()", str(value), value
    yield "integer()", str(-(2**127)), -(2**127)
    yield "non_neg_integer()", str(2**127 - 1), 2**127 - 1
    yield "-7..3", "-3", -3
    yield "1..127 | -128..-3", "-128", -128
    yield "0..10 | 12..255", "255", 255
    yield f"1 | {2**128 - 1}", str(2**128 - 1), 2**128 - 1
    yield "boolean()", "true", True
    yield "boolean()", "false", False
    yield "'Ready Now'", "'Ready Now'", "Ready Now"
    yield "f32()", "-13.375", -13.375
    yield "f32()", "16777217.0", 16777216.0
    yield "f64()", "16777217.0", 16777217.0
    yield "f64()", "-12345.875", -12345.875
    yield "integer()", "42 div 0", (1, "badarith")
    yield "integer()", "erlang:error(badarg)", (2, "badarg")
    yield "integer()", str(2**127), (4, "integer_limit")
    yield "integer()", "erlang:error(problem)", (-1, "problem")


def source(result, body, *, export="main/0", prefix=""):
    text = (f"-module(sample).\n{prefix}-export([{export}]).\n"
            f"-spec main() -> {result}.\nmain() -> {body}.\n")
    (work / "sample.ebi").write_text(text)
    return "sample.ebi"


def matrix():
    dest = work / "numbers"
    inputs, startups = set(), set()
    for level in range(4):
        for result, body, expected in scalars():
            command = build(dest, source(result, body), level=level)
            invoke(*command)
            report = check_batch(dest, ["sample"], level)
            assert report["input_sha256"] not in inputs, (level, result, body)
            inputs.add(report["input_sha256"])
            startups.add(report["startup_sha256"])
            compare(dest, ["sample"], expected)
        replay(command)
        print(f"PASS -O{level} scalar results and exceptions against the native host", flush=True)
    assert len(startups) == 1


def complete_batches():
    for level in range(4):
        for modules, value in ((MODULES, DIFFERENCE), (MODULES[::-1], 77)):
            dest = work / modules[0]
            command = build(dest, *(m + ".ebi" for m in modules), level=level, flags=REPORTS)
            invoke(*command, mask=0o077)
            check_batch(dest, modules, level, reports=True)
            compare(dest, modules, value)
            replay(command)
    image = work / "launch/launch.run"
    run(image, "unexpected", code=64)
    run(image, "--ebi-dependencies", "extra", code=64)
    print("PASS both main/0 selections, all native companions and entry arguments", flush=True)


def options():
    dest = work / "invalid"
    invoke(*build(dest, source("u8()", "31")))

    def reject(error, *args):
        invoke(*args, error=error, preserve=dest)

    assert "--standalone" in invoke(ebi, "--help")
    for action in ("check", "verify"):
        reject("--standalone requires build", ebi, action, "sample.ebi", "--standalone")
    reject(UNSUPPORTED, ebi, "build", "sample.ebi", "--standalone", "-o", dest)
    command = build(dest, "sample.ebi")
    reject("duplicate option --standalone", *command, "--standalone")
    reject("unknown LLVM target", *command, "--llvm-target", "linux-aarch64")
    reject(UNSUPPORTED, *command, "--cpu", "native")
    reject(UNSUPPORTED, *build(dest, "required.ebi"))
    source("integer()", "external:counter()", prefix='-include("external.hrl").\n')
    reject(UNSUPPORTED, *command, "--host-integer", "external:counter/0")
    bad = "E_STANDALONE_ENTRY:"
    (work / "sample.ebi").write_text("-module(sample).\n-export([main/1]).\n"
                                     "-spec main(u8()) -> u8().\nmain(N) -> N.\n")
    reject(bad, *command)
    for export in ("", "-export_ebi([main/0]).\n"):
        source("u8()", "7", export="caller/0",
               prefix=export + "-spec caller() -> u8().\ncaller() -> main().\n")
        # A public main/0 in a second module cannot supply a missing entry.
        reject(bad, *build(dest, "sample.ebi", "math_ops.ebi"))
    for kind, value in (("atom()", "ready_now"), ("{u8(),u8()}", "{41,42}"),
                        ("borrow(u8())", "1"), ("'two\\nlines'", "'two\\nlines'"),
                        ("{ok,u8()} | {error,not_found}", "{ok,42}"), ("binary()", "<<42>>")):
        source(kind, value)
        reject(bad, *command)
    source("unique(buffer())", "{ok,B} = heap:zalloc(1), B")
    reject("E_EXPORT_RESOURCE:", *command)
    assert run(dest / "sample.run") == "31\n"
    print("PASS invalid options, mandatory updates and unsupported entry signatures", flush=True)


def provenance():
    # No interface embeds the source. A comment still changes the identity of
    # the program, including one in an unused transitive header.
    dest = work / "provenance"
    command = build(dest, *SOURCES_IN_ORDER)
    invoke(*command)
    copy = work / "relocated runtime.a"
    shutil.copyfile(library, copy)
    moved = build(dest, *(work / p for p in SOURCES_IN_ORDER), runtime=copy,
                  flags=("--backend", "llvm", "--llvm-target", "linux-x86_64"))
    replay(moved)
    copy.write_bytes(copy.read_bytes() + b"!")
    replay(moved, "E_RUNTIME_BINDING:")
    invoke(*moved, error="E_RUNTIME_BINDING:", preserve=dest)
    for name in (*SOURCES_IN_ORDER, "external.hrl"):
        path = work / name
        previous = path.read_bytes()
        path.write_bytes(previous + b"% later revision\n")
        replay(command, ARTIFACT)
        path.write_bytes(previous)
    replay(build(dest, *SOURCES_IN_ORDER, level=3), ARTIFACT)
    replay(build(dest, *SOURCES_IN_ORDER, flags=("--no-inline",)), ARTIFACT)
    replay(command)
    print("PASS replay bound to source, included header, options and runtime bytes", flush=True)


def edited_report(command):
    # Recompute each affected inventory after changing the report. Independent
    # reproduction must catch even a mutually consistent set of hashes.
    dest = command[-1]
    link = dest / "launch.link.json"
    abis = [dest / (m + ".abi.json") for m in MODULES]
    originals = {p: p.read_bytes() for p in (link, *abis)}
    changes = {"system_fibers_per_group": 2, "work_stealing": True,
               "process_affinity": "temporary", "process_group": True,
               "scheduler": "shared queue"}
    for key in ("startup_sha256", "adapter_sha256", "processes_sha256", "loaded", "needed",
                *changes):
        report = json.loads(originals[link])
        report[key] = changes.get(key, report[key][1:] if isinstance(report[key], list) else "0" * 64)
        link.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
        for abi in abis:
            data = json.loads(originals[abi])
            data["linked_batch"]["link_sha256"] = digest(link)
            if ".link.json" in data["companion_sha256"]:
                data["companion_sha256"][".link.json"] = digest(link)
            abi.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")
        replay(command, ARTIFACT)
    for path, data in originals.items():
        path.write_bytes(data)


def read_only(command):
    dest = command[-1]
    for path in sorted(dest.iterdir()):
        original = path.read_bytes()
        path.write_bytes(original + b"extra")
        replay(command, ARTIFACT)
        path.write_bytes(original)
    for name in ("launch.run", "launch.link.json", "math_ops.o", "math_ops.abi.json"):
        item = dest / name
        copy = item.rename(work / ("saved-" + name))
        replay(command, ARTIFACT)
        item.symlink_to(copy)
        replay(command, ARTIFACT)
        item.unlink()
        copy.rename(item)
    for name, other in (("launch.run", work / "math_ops/math_ops.run"),
                        ("launch.o", dest / "math_ops.o")):
        path = dest / name
        original = path.read_bytes()
        path.write_bytes(other.read_bytes())
        replay(command, ARTIFACT)
        path.write_bytes(original)
    # Even the dependency query must never be directed at a submitted program.
    image = dest / "launch.run"
    original, marker = image.read_bytes(), work / "invoked"
    image.write_text("#!/bin/sh\n: > " + shlex.quote(str(marker)) + "\nexit 1\n")
    replay(command, ARTIFACT)
    assert not marker.exists()
    image.write_bytes(original)
    edited_report(command)
    replay(command)
    assert run(image) == f"{DIFFERENCE}\n"
    print("PASS read-only verification of all files and independently reconstructed inputs", flush=True)


def rollback(command):
    dest = command[-1]
    ordinary = (ebi, "build", *SOURCES_IN_ORDER, "--emit-interface", "-o", dest)
    invoke(ebi, "check", *SOURCES_IN_ORDER, "--emit-interface", "-o", dest,
           error=COLLISION, preserve=dest)
    for args in (build(dest, "math_ops.ebi"), (ebi, "build", "math_ops.ebi", "-o", dest)):
        invoke(*args, error=COLLISION, preserve=dest)
    image = dest / "launch.run"
    original = image.read_bytes()
    for mode in (0o644, 0o700, 0o775):
        image.chmod(mode)
        replay(command, ARTIFACT)
        invoke(*ordinary, error=COLLISION, preserve=dest)
        invoke(*command, error=COLLISION, preserve=dest)
    image.chmod(0o755)
    image.write_bytes(original + b"extra")
    invoke(*ordinary, error=COLLISION, preserve=dest)
    invoke(*command, error=COLLISION, preserve=dest)
    image.write_bytes(original)
    orphan = work / "unmanaged"
    orphan.mkdir()
    (orphan / "launch.run").write_text("existing file\n")
    for args in (command, ordinary, (ebi, "check", "launch.ebi", "--emit-interface", "-o", dest)):
        invoke(*args[:-1], orphan, error=COLLISION, preserve=orphan)
    # A late failure during directory exchange must also preserve the batch.
    stop = dest / "stop"
    os.mkfifo(stop)
    invoke(*build(dest, *SOURCES_IN_ORDER, level=0, flags=REPORTS),
           error="cannot preserve special file", preserve=dest)
    stop.unlink()
    replay(command)
    note = dest / "unrelated.run"
    note.write_bytes(b"not a batch member")
    invoke(*ordinary)
    assert note.read_bytes() == b"not a batch member"
    assert {p.name for p in dest.iterdir()} == {
        "launch.o", "launch.ebii", "launch.abi.json", "math_ops.o", "math_ops.abi.json", note.name,
    }
    for m in MODULES:
        abi = json.loads((dest / (m + ".abi.json")).read_bytes())
        assert not abi["companion_sha256"]
        assert "linked_batch" not in abi and "link_inputs_sha256" not in abi
    print("PASS permission changes, incomplete replacement, rollback and ordinary retirement", flush=True)


def record_examples():
    examples = SOURCES.parents[1] / "examples"
    for name, imports in (
        ("record_move", ()),
        ("record_retry", (examples / "heap/step_result.ebi", examples / "laws/monad.ebi")),
    ):
        dest = work / name
        command = build(dest, examples / "heap" / (name + ".ebi"), *imports,
                        flags=("--emit-llvm", "--allocation-report"))
        invoke(*command)
        assert run(dest / (name + ".run")) == "42\n"
        report = json.loads((dest / (name + ".allocation.json")).read_bytes())
        assert report["handoffs"] and all(not any(h["transfer"].values()) for h in report["handoffs"])
        replay(command)


def isolated():
    dest = work / "probe"
    command = build(dest, "blocked.ebi")
    invoke(*command)
    report = check_batch(dest, ["blocked"], 2)
    assert report["resource_context"] and report["mailbox"]
    replay(command)
    # Discard the actual inputs, tool copies and all companion files before launch.
    empty = work / "no toolchain"
    empty.mkdir()
    with TemporaryDirectory(dir=work) as scratch:
        root = Path(scratch)
        for path in SOURCES.iterdir():
            shutil.copyfile(path, root / path.name)
        shutil.copy2(ebi, root / "compiler")
        shutil.copyfile(library, root / "runtime.a")
        invoke(root / "compiler", "build", *SOURCES_IN_ORDER, "--standalone", "--link-runtime",
               "runtime.a", "-o", "out", cwd=root)
        program = (root / "out/launch.run").rename(empty / "application")
    assert run(program) == f"{DIFFERENCE}\n"
    assert list(empty.iterdir()) == [program]
    print("PASS dependency-only launch and execution after removing compiler, inputs and objects")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi", type=Path)
    parser.add_argument("runtime", type=Path)
    parser.add_argument("cxx", nargs="?", default="c++")
    config = parser.parse_args()
    ebi, library = config.ebi.resolve(), config.runtime.resolve()
    cxx = shutil.which(config.cxx)
    if not cxx:
        parser.error("the host comparison requires a C++ compiler")
    with TemporaryDirectory(prefix="ebi-standalone-") as tmp:
        work = Path(tmp)
        for path in SOURCES.iterdir():
            shutil.copyfile(path, work / path.name)
        options()
        complete_batches()
        provenance()
        selected = build(work / "launch", *SOURCES_IN_ORDER, level=3, flags=REPORTS)
        read_only(selected)
        rollback(selected)
        record_examples()
        isolated()
        matrix()
