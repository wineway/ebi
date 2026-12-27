"""TH4 and SU2–SU4. Check object, operation, failure and cost evidence."""

import json
from pathlib import Path
import re
import shlex
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

EBI, PROBE, CXX, LLC, OBJDUMP, RUNTIME = (Path(v).absolute() for v in sys.argv[1:7])
SANITIZE = sys.argv[7].lower() in {"on", "1", "true"}
LINK = shlex.split(" ".join(sys.argv[8:]))
CASES = Path(__file__).resolve().parent / "heap_updates"
MODULES = "move_set renewset readback updates inline_rec update_paths".split()
RUNTIME_DIR = CASES.parents[1] / "src/runtime"


def run(*args, error=None):
    result = subprocess.run(args, text=True, capture_output=True, cwd=root, timeout=80)
    if result.returncode != int(error is not None) or (error and error not in result.stderr):
        raise AssertionError((args, result.returncode, result.stdout[-350:], result.stderr[:1500]))
    return result.stderr if error else result.stdout


def records(dest, module="move_set"):
    reports = [json.loads((dest / f"{module}.{kind}.json").read_text())
               for kind in ("abi", "allocation", "opt")]
    updates = reports[0]["updates"]
    assert all(report["updates"] == updates for report in reports)
    return {v["function"]: v for v in updates}


def check_updates(level):
    dest = root / level
    dump = run(EBI, "build", *(CASES / (name + ".ebi") for name in MODULES),
               "--backend", "llvm", "--dump-core", "--dump-runtime", "--emit-llvm",
               "--allocation-report", "--opt-report", level, "-o", dest)
    observed = records(dest)
    assert set(observed) == {"move_set:set/2", "renewset:set/2", "readback:set/2",
                             "update_paths:set/2", "update_paths:at_one/2"}
    for name, row in observed.items():
        assert row["storage_identity"] is None and row["generation"] is None
        assert row["pending"] and all(x == "not requested" for x in row["requirements"].values())
        assert row["old_payload_bytes_copied"] is None and row["native_allocations"] is None
        assert row["result_path"] == "root"
        snap = name.startswith("readback:")
        new = name.startswith("renewset:")
        assert row["source_write_on_return"] == ("unknown" if new else "established")
        assert row["result_source"] == ("fresh" if new else "input")
        assert row["old_payload"] == ("snapshot" if snap else "no snapshot observed")
        assert row["operations"][0]["snapshot_observed"] == snap
        assert row["operations"][0]["allocation_observed"] == new
        if snap or new:
            assert row["evidence"] == "checked source only" and "write" not in row
            continue
        assert "x86-64 ELF" in row["evidence"]
        write = row["write"]
        index = 2 if "at_one" in name else 1
        assert (row["input"], write["binary_input"], write["offset"]) == (index, 3-index, index-1)
        op = write["value_id"]
        assert op == row["operations"][0]["value_id"]
        assert write["source"] == row["operations"][0]["source"]
        assert dump.count(f"checked write v{op} offset={index-1} ") == 2
        assert f'failure=drop v{write["failure_drop"]}' in dump
        assert f'success=return v{write["success_result"]}' in dump
        for ext in ("before.ll", "ll"):
            ir = (dest / f"move_set.{ext}").read_text()
            assert f'@{row["symbol"]}(' in ir and "inttoptr" not in ir
        assert f'<{row["symbol"]}>:' in run(OBJDUMP, "-dr", dest / "move_set.o")
    exe = dest / "run"
    args = ["-fsanitize=address,undefined"] if SANITIZE else []
    wraps = ["-Wl,--wrap=ebi_rt_v1_" + operation for operation in ("alloc", "write", "freeze", "drop")]
    driver = root / "driver.o"
    run(CXX, "-std=c++20", "-O2", *args, "-I", RUNTIME_DIR, "-pthread",
        "-c", CASES / "updates_native.cpp", "-o", driver)
    run(CXX, *args, driver, *sorted(dest.glob("*.o")), *wraps, RUNTIME, "-pthread", *LINK, "-o", exe)
    assert run(exe).strip() == "ok"
    print(f"{level} same backing, fresh allocations, old snapshots, quota, failures and u8 domain passed")


def versioned_aliases(level):
    source = root / "aliased_updates.ebi"
    template = (CASES / source.name).read_text()
    dest = root / ("aliases" + level)
    # Exercise a zero-extended 32-bit immediate, a full-width immediate and
    # the all-ones value, rendered as -1 in LLVM's signless i64 syntax.
    for offset in (2**31, 2**32 + 1, 2**64 - 1):
        source.write_text(template.replace(str(2**64 - 1), str(offset)))
        dump = run(EBI, "build", source, "--dump-core", "--dump-runtime", "--emit-interface",
                   "--emit-llvm", "--allocation-report", "--opt-report", level, "-o", dest)
        reports = records(dest, source.stem)
        wide = reports["aliased_updates:wide/2"]
        assert wide["input"] == 2 and wide["write"]["binary_input"] == 1
        assert wide["write"]["offset"] == offset and "x86-64 ELF" in wide["evidence"]
        assert dump.count(f'checked write v{wide["write"]["value_id"]} offset={offset} ') == 2
        package = (dest / "aliased_updates.ebii").read_text()
        assert f"write-offset={offset} bytes-from=1" in package
        assert reports["aliased_updates:scalar/2"]["write"]["scalar_input"] == 2
        assert reports["aliased_updates:replace/2"]["write"]["record_input"] == 1
        for suffix in ("before.ll", "ll"):
            path = dest / f"aliased_updates.{suffix}"
            run(PROBE, source, path, level, "--verify-update-ir")
            rendered = -1 if offset == 2**64 - 1 else offset
            actual = f", i64 {rendered}, ptr "
            original = path.read_text()
            assert original.count(actual) == 1
            other = root / "bad-offset.ll"
            other.write_text(original.replace(actual, ", i64 1, ptr "))
            error = run(PROBE, source, other, level, "--verify-update-ir", error="E_UPDATE_ARTIFACT")
            assert "byte range" in error
    print(level, "versioned aliases and unsigned write offsets passed")


def required_contracts():
    def snapshot(dest):
        return {p.relative_to(dest): p.read_bytes() for p in dest.rglob("*") if p.is_file()}

    original = (CASES / "move_set.ebi").read_text()
    source = root / "move_set.ebi"
    for level in ("-O0", "-O3"):
        dest = root / ("release" + level)
        cmd = (EBI, "build", source, "--backend", "llvm", level, "--emit-interface", "--emit-llvm",
               "--allocation-report", "--opt-report", "-o", dest)
        source.write_text(original)
        run(*cmd)
        saved = snapshot(dest)
        assert any(k.name.endswith(".ebii") for k in saved)
        assert any(k.name.endswith(".allocation.json") for k in saved)
        assert {Path("move_set.o"), Path("move_set.abi.json"), Path("move_set.ll")} <= saved.keys()
        for attrs in ("in_place", "no_copy", "in_place,no_copy", "in_place,no_copy,no_alloc"):
            source.write_text(original.replace("\n", "\n-check({set/2, [" + attrs + "]}).\n", 1))
            err = run(*cmd, error="E_TARGET_CAPABILITY:")
            assert "llvm/linux-x86_64" in err
            assert attrs.split(",")[0] in err
            assert snapshot(dest) == saved
        print(level, "unbound guarantees rejected, previous batch preserved")


def mutants(text):
    match = re.search(r"^define [^\n]+@ebi_8_move_set_set_2\(.*?^}", text, re.M | re.S)
    assert match
    start, body = match.start(), match.group()

    def change(pattern, replacement, extra=""):
        changed = re.sub(pattern, replacement, body, count=1)
        assert changed != body, (pattern, body)
        return text[:start] + changed + text[match.end():] + "\n" + extra

    yield "result", change(r"store i64 %\d+, ptr %out", "store i64 %2, ptr %out")
    yield "offset", change(r", i64 0, ptr %", ", i64 1, ptr %")
    yield "missing cleanup", change(r"(?:tail )?call i32 @ebi_rt_v1_drop\([^\n]+", "add i32 0, 0")
    yield "error-only helper", change("@ebi_rt_v1_drop", "@ebi_rt_v1_free",
                                      "declare i32 @ebi_rt_v1_free(ptr, i64)\n")
    yield "allocation", change("store i64", "%added = call i32 @ebi_rt_v1_alloc(ptr %out, ptr %context, i64 1)\n  store i64")
    yield "old copy", change("store i64", "%snapshot = alloca {ptr, i64}\n"
                             "  %read = call i32 @ebi_rt_v1_read(ptr %snapshot, ptr %context, i64 %0, i64 0, i64 1)\n"
                             "  store i64", "declare i32 @ebi_rt_v1_read(ptr,ptr,i64,i64,i64)\n")


def tamper(level):
    base = CASES / "move_set.ebi"
    original = root / ("original" + level)
    fake = root / ("changed" + level)
    fake.mkdir()
    run(EBI, "build", base, "--backend", "llvm", "--emit-llvm", level, "-o", original)
    run(PROBE, base, original, level, "--verify-only")
    for suffix in ("before.ll", "ll"):
        path = original / f"move_set.{suffix}"
        run(PROBE, base, path, level, "--verify-update-ir")
        if suffix == "before.ll":
            run(LLC, "-filetype=obj", "-relocation-model=pic", "-O=" + level[-1],
                path, "-o", fake / "move_set.o")
            run(PROBE, base, fake, level, "--verify-only")
        for kind, model in mutants(path.read_text()):
            edited = fake / "altered.ll"
            edited.write_text(model)
            message = run(PROBE, base, edited, level, "--verify-update-ir", error="E_UPDATE_ARTIFACT")
            assert "write v" in message, (kind, message)
            if suffix != "before.ll":
                continue
            # Lower each valid altered module independently. Verify the ELF
            # against the original checked source, without relying on any report.
            run(LLC, "-filetype=obj", "-relocation-model=pic", "-O=" + level[-1],
                edited, "-o", fake / "move_set.o")
            message = run(PROBE, base, fake, level, "--verify-only", error="E_UPDATE_ARTIFACT")
            assert "ELF" in message, (kind, message)
    other = root / "move_set.ebi"
    other.write_text((CASES / "renewset.ebi").read_text().replace("renewset", "move_set"))
    run(EBI, "build", other, "--backend", "llvm", level, "-o", fake)
    run(PROBE, base, fake, level, "--verify-only", error="E_UPDATE_ARTIFACT")
    print(f"{level} pre/post IR mutations, recompiled objects and same-signature substitution rejected")


def entry(text, symbol):
    match = re.search(rf"^define [^\n]+@{symbol}\(.*?^}}", text, re.M | re.S)
    assert match, symbol
    return match


def edit_entry(text, match, pattern, replacement, count=1):
    body, changed = re.subn(pattern, replacement, match.group(), count=count)
    assert changed == count and body != match.group(), (pattern, match.group())
    return text[:match.start()] + body + text[match.end():]


def cell_mutations(text):
    def helper(bits):
        return entry(text, f"ebi_12_cell_updates_swap{bits}_2")

    def change(pattern, replacement, bits=32):
        return edit_entry(text, helper(bits), pattern, replacement)

    descriptor = r"(@ebi_rt_v1_cell_store\([^\n]+?)(@cell\.layout(?:\.\d+)?)"
    other = re.search(descriptor, helper(8).group())[2]
    yield "descriptor", change(descriptor, lambda match: match[1] + other)
    yield "entry", change(r"icmp (eq|ne) ptr %out, null",
                          lambda match: "icmp " + ("eq" if match[1] == "ne" else "ne") + " ptr %out, null")
    yield "new field", change(r"store i32 %\d+,", "store i32 42,")
    yield "width", change("zext i8", "sext i8", 8)
    yield "error status", change("i32 11,", "i32 12,")
    yield "store owner", change(r"(@ebi_rt_v1_cell_store\([^\n]+?i64 )%\d+", r"\g<1>0")
    yield "return owner", change(r"store i64 %\d+, ptr %out", "store i64 0, ptr %out")
    yield "drop owner", change(r"(@ebi_rt_v1_drop\([^\n]+?i64 )%\d+", r"\g<1>0")
    for name in ("drop", "cell_store"):
        call = rf"(?:tail )?call i32 @ebi_rt_v1_{name}\([^\n]+"
        yield "missing " + name, change(call, "add i32 0, 0")
        yield "duplicate " + name, change(call, r"\g<0>\n  %extra = \g<0>")


def record_mutations(text):
    packet = entry(text, "ebi_14_record_updates_replace_2")
    mirror = entry(text, "ebi_14_record_updates_reverse_2")

    def change(pattern, replacement, count=1):
        return edit_entry(text, packet, pattern, replacement, count)

    # Match the values feeding the actual store, including the second unpack
    # in the unoptimized emitter. Altering an unused load may vanish in llc.
    slots = re.findall(r"store i32 (%\d+), ptr (%\d+),", packet.group())
    assert len(slots) == 5
    left, right = slots[2][0], slots[3][0]
    yield "swap equal widths", change(rf"store i32 ({left}|{right}),",
                                      lambda m: f"store i32 {right if m[1] == left else left},", 2)
    yield "duplicate byte", change(f"store i32 {slots[1][0]},", f"store i32 {slots[0][0]},")
    yield "partial field", change(rf"{left} = load i32, ptr (%\d+), align 1",
                                  rf"%part = load i8, ptr \1, align 1" + f"\n  {left} = zext i8 %part to i32")
    mark = re.search(rf"{slots[4][0]} = zext i8 (%\d+) to i32", packet.group())[1]
    yield "padding", change(rf"{mark} = load i8, ptr %\d+,",
                            f"%gap = getelementptr inbounds i8, ptr %1, i64 2\n  {mark} = load i8, ptr %gap,")
    yield "sign extension", change("zext i8", "sext i8")
    yield "null input", change(r"icmp ne ptr %1, null", "icmp ne ptr %context, null")
    descriptor = r"(@ebi_rt_v1_cell_store\([^\n]+?)(@cell\.layout(?:\.\d+)?)"
    other = re.search(descriptor, mirror.group())[2]
    yield "same layout", change(descriptor, lambda m: m[1] + other)
    yield "shifted fields", change(descriptor + r"(, ptr (?:nonnull )?)%\d+",
                                   lambda m: m[1] + m[2] + m[3] + slots[1][1])
    yield "error status", change("i32 11,", "i32 12,")
    yield "missing cleanup", change(r"(?:tail )?call i32 @ebi_rt_v1_drop\([^\n]+", "add i32 0, 0")


def string_relocations(image):
    # Resolve ELF64 RELA offsets via the linked symbol table. Yield offsets
    # into the file for the descriptor field, relocation and target string.
    shoff, = struct.unpack_from("<Q", image, 40)
    stride, count = struct.unpack_from("<HH", image, 58)
    sections = [struct.unpack_from("<IIQQQQIIQQ", image, shoff + i * stride) for i in range(count)]
    for _, kind, _, _, start, size, link, target, _, step in sections:
        if kind != 4:  # SHT_RELA
            continue
        symbols = sections[link]
        for offset in range(start, start + size, step):
            address, info, addend = struct.unpack_from("<QQq", image, offset)
            if info & 0xffffffff != 1:  # R_X86_64_64
                continue
            sym = symbols[4] + (info >> 32) * symbols[9]
            section, value = struct.unpack_from("<HQ", image, sym + 6)
            yield sections[target][4] + address, offset, sections[section][4] + value + addend


def descriptor_edits(image):
    layout = struct.pack("<IIQ", 1, 4, 4)
    assert image.count(layout) == image.count(b"u32\0") == 1
    yield "identity", image.replace(b"u32\0", b"u31\0")
    for fields in ((2, 4, 4), (1, 1, 4), (1, 4, 1)):
        yield "descriptor", image.replace(layout, struct.pack("<IIQ", *fields))
    # Redirect each string pointer independently through its RELA addend.
    descriptor = image.index(layout)
    found = set()
    for address, offset, _ in string_relocations(image):
        field = address - descriptor
        if field in (16, 24):
            assert field not in found
            found.add(field)
            edited = bytearray(image)
            addend, = struct.unpack_from("<q", image, offset + 16)
            struct.pack_into("<q", edited, offset + 16, addend + 1)
            yield "identity", edited
    assert found == {16, 24}


def record_descriptor_edits(image, identities):
    refs = {image[target:image.index(0, target)]: (address, offset)
            for address, offset, target in string_relocations(image)}
    field, ref = refs[identities[0].encode()]
    edited = bytearray(image)
    struct.pack_into("<Q", edited, field - 8, 11)  # logical field bytes instead of layout size
    yield "descriptor", edited
    # Substitute the mirror's identity without changing code, descriptor
    # bytes, field widths or even the set of strings in the object.
    other = refs[identities[1].encode()][1]
    widths = next(offset for pos, offset, _ in string_relocations(image) if pos == field + 8)
    for dest, src in ((ref, other), (widths, refs[b"4444"][1])):
        edited = bytearray(image)
        edited[dest + 8:dest + 24] = image[src + 8:src + 24]
        yield "identity", edited


def scalar_cells(level):
    source = CASES / "cell_updates.ebi"
    dest = root / ("cell" + level)
    dump = run(PROBE, source, dest, level)
    run(PROBE, source, dest, level, "--verify-only")
    reports = records(dest, "cell_updates")
    assert len(reports) == 2
    # Also retain ordinary private functions with the opposite argument
    # orders. Their machine register assignments differ from the probe's.
    ordinary = root / "cell_updates.ebi"
    ordinary.write_text(source.read_text()
                        .replace("u8(), unique(ebi_heap:cell(u8()))", "unique(ebi_heap:cell(u8())), u8()")
                        .replace("swap8(V,C)", "swap8(C,V)")
                        .replace("unique(ebi_heap:cell(u32())), u32()", "u32(), unique(ebi_heap:cell(u32()))")
                        .replace("swap32(C,V)", "swap32(V,C)"))
    private = root / ("private" + level)
    run(EBI, "build", ordinary, "--backend", "llvm", "--emit-llvm", "--allocation-report",
        "--opt-report", level, "-o", private)
    private_rows = records(private, "cell_updates")
    assert private_rows.keys() == reports.keys()
    # A plain store and a widening conversion remain legal ordinary code.
    # Neither is covered by the exact scalar input / 'ok' match contract.
    ordinary.write_text(source.read_text().replace("ok = ebi_heap:store(C1,V1)",
                                                   "ebi_heap:store(C1,V1)")
                                         .replace(")), u32()) ->", ")), u8()) ->"))
    other = root / ("ordinary" + level)
    run(PROBE, ordinary, other, level)
    outside = records(other, "cell_updates")
    assert outside.keys() == reports.keys()
    assert all(r["evidence"] == "checked source only" and "write" not in r for r in outside.values())
    for bits, owner in ((8, 2), (32, 1)):
        reverse = private_rows[f"cell_updates:swap{bits}/2"]
        assert reverse["input"] == 3-owner and reverse["write"]["scalar_input"] == owner
        assert reverse["write"]["scalar_bits"] == bits
        row = reports[f"cell_updates:swap{bits}/2"]
        assert row["input"] == owner and row["resource"] == "cell"
        assert row["result_source"] == "input" and row["source_write_on_return"] == "established"
        assert row["pending"] and row["generation"] is row["storage_identity"] is None
        assert row["native_allocations"] is row["old_payload_bytes_copied"] is None
        assert row["new_data_bytes_written"] is None
        write = row["write"]
        op = write["value_id"]
        assert op == row["operations"][0]["value_id"]
        assert write["source"] == row["operations"][0]["source"]
        assert write["source"].endswith("cell_updates.ebi:8:10" if bits == 8 else "cell_updates.ebi:14:10")
        assert write["operation"] == "ebi_rt_v1_cell_store" and write["destructor"] == "ebi_rt_v1_drop"
        assert write["scalar_input"] == 3-owner and write["scalar_bits"] == bits
        assert write["length"] == bits//8 and write["identity"] == f"u{bits}"
        assert write["offset"] == 0 and "binary_input" not in write
        assert write["validation"] == dict.fromkeys(("before_ir", "after_ir", "elf"), "checked")
        assert dump.count(f"checked store v{op} cell=u{bits} value=arg{3-owner}") == 2

    check_cells(source, level, dest)


def record_cells(level):
    source = CASES / "record_updates.ebi"
    dest = root / ("records" + level)
    dump = run(PROBE, source, dest, level)
    run(PROBE, source, dest, level, "--verify-only")
    reports = records(dest, source.stem)
    assert len(reports) == 4
    names = ("tag", "mode", "left", "right", "mark")
    identities = []
    for function, owner, tag, fields, widths, offsets in (
            ("replace", 1, "packet", names, "11441", [0, 1, 4, 8, 12]),
            ("reverse", 2, "mirror", names, "11441", [0, 1, 4, 8, 12]),
            ("packed", 2, "quad", "abcd", "4444", [0, 4, 8, 12]),
            ("empty", 1, "empty", (), "", [])):
        identity = "record." + ".".join(s.encode().hex() for s in (source.stem, tag, *fields))
        identities.append(identity)
        row = reports[f"record_updates:{function}/2"]
        assert row["input"] == owner and row["resource"] == "cell"
        assert row["result_source"] == "input" and row["source_write_on_return"] == "established"
        assert row["storage_identity"] is row["generation"] is row["new_data_bytes_written"] is None
        op, = row["operations"]
        write = row["write"]
        assert write["source"] == op["source"] and write["value_id"] == op["value_id"]
        assert write["identity"] == identity and write["record_input"] == 3 - owner
        assert write["operation"] == "ebi_rt_v1_cell_store" and write["destructor"] == "ebi_rt_v1_drop"
        assert write["field_bytes"] == sum(map(int, widths))
        assert (write["layout_bytes"], write["alignment"]) == ((16, 4) if fields else (0, 1))
        assert write["fields"] == [
            {"index": i + 1, "offset": off, "slot_offset": 4 * i, "bits": 8 * int(widths[i])}
            for i, off in enumerate(offsets)]
        assert write["validation"] == dict.fromkeys(("before_ir", "after_ir", "elf"), "checked")
        assert dump.count(f'checked store v{op["value_id"]} cell={identity} '
                          f'value=arg{3 - owner} widths={widths} ') == 2
    check_cells(source, level, dest, identities)


def check_cells(source, level, dest, identities=()):
    module = source.stem
    args = ["-fsanitize=address,undefined"] if SANITIZE else []
    driver = root / (module + "-driver.o")
    exe = dest / "run"
    if not driver.exists():
        run(CXX, "-std=c++20", "-O2", *args, "-I", RUNTIME_DIR, "-pthread", "-c",
            CASES / f"{module}_native.cpp", "-o", driver)
    run(CXX, *args, driver, dest / f"{module}.o", "-Wl,--wrap=ebi_rt_v1_cell_store",
        "-Wl,--wrap=ebi_rt_v1_drop", RUNTIME, "-pthread", *LINK, "-o", exe)
    assert run(exe, *identities).strip() == "ok"
    fake = root / (module + "-mutant" + level)
    fake.mkdir()
    object_file = fake / f"{module}.o"
    # Keep every function and instruction unchanged. The descriptor is
    # selected by a pair of relocations to string data, independent of IR.
    contents = (dest / object_file.name).read_bytes()
    if identities:
        edits, mutations = record_descriptor_edits(contents, identities), record_mutations
        kind, site = "record", "17:10"
    else:
        edits, mutations = descriptor_edits(contents), cell_mutations
        kind, site = "scalar", "14:10"
    for label, edited in edits:
        object_file.write_bytes(edited)
        reason = run(PROBE, source, fake, level, "--verify-only", error="E_UPDATE_ARTIFACT")
        assert f"changed ELF {kind} {label}" in reason and f"{source.name}:{site}" in reason, reason
    for suffix in ("before.ll", "ll"):
        path = dest / f"{module}.{suffix}"
        run(PROBE, source, path, level, "--verify-update-ir")
        # First check the unchanged module through the very same lowering
        # as every mutant, including llc on the unoptimized emitter output.
        run(LLC, "-filetype=obj", "-relocation-model=pic", "-O=" + level[-1],
            path, "-o", object_file)
        # The path audit must pass. The later exact cell replay must reject
        # a different (even equivalent) object produced without IR passes.
        expected = None if object_file.read_bytes() == contents else "E_CELL_ARTIFACT:"
        run(PROBE, source, fake, level, "--verify-only", error=expected)
        for label, model in mutations(path.read_text()):
            edited = fake / "altered.ll"
            edited.write_text(model)
            reason = run(PROBE, source, edited, level, "--verify-update-ir", error="E_UPDATE_ARTIFACT")
            location = f"{source.name}:" + ("8:10" if label == "width" else site)
            # Require a concrete dataflow diagnosis for these counterexamples
            # in both representations, even if the instruction mix changes.
            detail = {"duplicate byte": "changed source of field 2", "padding": "reading padding",
                      "partial field": "wrong field width", "error status": "wrong return status",
                      "missing cleanup": "missing write, result or failure cleanup"}.get(label, "")
            assert location in reason and detail in reason, (label, reason)
            run(LLC, "-filetype=obj", "-relocation-model=pic", "-O=" + level[-1],
                edited, "-o", object_file)
            # The independent dataflow audit runs before whole-batch replay.
            reason = run(PROBE, source, fake, level, "--verify-only", error="E_UPDATE_ARTIFACT")
            assert ("ELF" in reason or "descriptor" in reason), (label, reason)
            assert location in reason and detail in reason, (label, reason)
    print(f"{level} {kind} replacement, input order, store failures, IR and ELF mutations passed")


with TemporaryDirectory(prefix="ebi-updates-") as work:
    root = Path(work)
    required_contracts()
    for n in range(4):
        check_updates(f"-O{n}")
        versioned_aliases(f"-O{n}")
        tamper(f"-O{n}")
        scalar_cells(f"-O{n}")
        record_cells(f"-O{n}")
