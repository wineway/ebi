"""Check the linked benchmark and attribute observed memory references on short paths."""

from collections import Counter
import gzip
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tests"))
from llvm_host import check
from record_reuse_machine import REGS, decode, linked


BATCH = "ebi_5_reuse_batch_4"
PREVIOUS = "ebi_5_reuse_previous_4"
WORKLOADS = ("overwrite", "mixed", "cross", "full", "retained")
COUNTS = {"boundary": 1, "batch": 8}


def inspect_host(assembly):
    """Require a direct kernel call inside the timed loop of each entry."""
    for runner, target in (("run_batch", BATCH), ("run_previous", PREVIOUS)):
        body = assembly.split(f"<{runner}>:\n")[1].split("\n\n")[0]
        calls = re.findall(r"^\s*([\da-f]+):\s+callq?\s+(?:0x)?[\da-f]+ <([^>]+)>", body, re.M)
        check(len(calls) == len(re.findall(r"\bcallq?\s", body)) == 3, body)
        check(calls[1][1] == target and calls[0][1] == calls[2][1] and
              "steady_clock" in calls[0][1], body)
        start, call, stop = (int(pc, 16) for pc, _ in calls)
        jumps = re.findall(r"^\s*([\da-f]+):\s+j\w+\s+(?:0x)?([\da-f]+)", body, re.M)
        check(any(start < int(dst, 16) <= call < int(src, 16) < stop for src, dst in jumps), body)


def walk(root):
    yield root
    for child in root.children:
        yield from walk(child)


def copies(root, code, bases):
    """Lower bound on directly observed 48-byte copies between distinct addresses.

    Match a memory load followed by a store of that register, with its size
    intact. Discard provenance on other operations. Require a whole table at
    a known argument/result address and identical byte offsets at both ends.
    """
    events = {i: (store, addr, size) for i, _, _, store, addr, size in root.events}
    loaded = {}
    spans = {}
    starts = {frame.start: frame.name for frame in walk(root)}
    active = {}
    for i, pc in enumerate(root.pcs):
        symbol, _, op, args = code[pc]
        if i in starts:
            active[symbol] = i
        if op == "mov" and i not in events:
            dst, src = args.split(", ", 1)
            if dst in REGS and src in REGS:
                # A full-width register move keeps the source and its provenance.
                if src in loaded:
                    loaded[dst] = loaded[src]
                else:
                    loaded.pop(dst, None)
                continue
        if op not in ("mov", "movaps", "movups", "movq") or i not in events:
            loaded.clear()
            continue
        dst, src = args.split(", ", 1)
        store, addr, width = events[i]
        if not store:
            loaded[dst] = (addr, width)
        elif src in loaded:
            origin, size = loaded[src]
            if size != width or width < 8 or abs(origin - addr) < 48:
                continue
            for base in bases:
                if base <= origin and origin + size <= base + 48:
                    pair = (active[symbol], base, addr - origin + base)
                elif base <= addr and addr + size <= base + 48:
                    pair = (active[symbol], origin - addr + base, base)
                else:
                    continue
                off = origin - pair[1]
                spans.setdefault(pair, Counter()).update(range(off, off + size))
                break
    output = root.regs["rdi"]
    volume = Counter(internal=0, publication=0)
    for (_, _, dest), count in spans.items():
        key = "publication" if dest in (output, output + 48) else "internal"
        volume[key] += 48 * min(count[i] for i in range(48))
    return dict(volume)


def retained_turns(root, code, trace, count):
    # A fully inlined loop can keep all versions as scalars. Match each
    # executed hash to its actual key and require every countdown step.
    check(len(root.children) == 1 and "_remember_5" in root.children[0].name and
          not root.children[0].children, "expected a scalar retained loop")
    keys, remaining = [], []
    low = dict(zip("al bl cl dl sil dil bpl".split(), "rax rbx rcx rdx rsi rdi rbp".split()))
    low.update({f"r{i}b": f"r{i}" for i in range(8, 16)})
    for pc, line in zip(root.pcs, trace.splitlines()[1:], strict=True):
        _, _, op, args = code[pc]
        regs = dict(zip(REGS, (int(x, 16) for x in line.split()), strict=True))
        if op == "imul":
            dst, src = args.split(", ", 1)
            if regs.get(src) == 0x9e3779b97f4a7c15:
                keys.append(regs[dst])
        if op == "dec":
            remaining.append(regs[low[args]] & 255)
    check(keys == [(root.regs["rcx"] >> (8 * i)) & 255 for i in range(count)], keys)
    check(remaining == list(range(count, 0, -1)), remaining)


def observe(code, sample, name, n, local, cpp, boundary):
    expected, trace = sample.split("case ")
    hit, inserted, crossed, failed, status, *answer = expected.split()
    hits, inserts, crosses, failures = map(int, (hit, inserted, crossed, failed))
    attempts = hits + inserts + failures
    check(attempts == (1 if name == "early" else n), expected)
    check(failures == int(name in ("full", "early")), expected)
    check(crosses == (n if name == "cross" else 0), expected)
    check(inserts == 0 if name != "mixed" else inserts in ((0, 1) if n == 1 else (4,)), expected)
    retained = name == "retained"
    words = 12 if retained else 6
    root, actual, values = decode(code, trace, words)
    check(root.name == (PREVIOUS if retained else BATCH), root.name)
    check(actual == int(status) == -failures and values == [int(x, 16) for x in answer], expected)
    src, dest = root.regs["rdx"], root.regs["rdi"]
    check(root.regs["rsi"] & 255 == n and not root.touches(src, 48), root.name)
    check(root.extent(dest, words * 8) == ([] if failures else list(range(words * 8))), root.name)

    input_reads = root.extent(src, 48, stores=False)
    if local:
        check(input_reads == list(range(48)), (name, input_reads))
    calls = list(walk(root))
    puts = [c for c in calls if ("3putE" in c.name if cpp else "_put_3" in c.name)]
    # Inlining can leave only locate as a call on each turn. Its table
    # argument identifies the region for stores up to the next lookup.
    inlined = not puts and attempts and not cpp and not boundary
    turns = [c for c in calls if "_locate_" in c.name] if inlined else puts
    scalar = retained and inlined and not turns
    if scalar:
        retained_turns(root, code, trace, attempts)
    else:
        check(len(turns) == attempts, (name, n, [c.name for c in calls]))
    if boundary:
        for helper in ("hash", "locate", "replace_group"):
            actual_calls = sum((f"{len(helper)}{helper}E" in c.name if cpp else
                                f"_{helper}_" in c.name) for c in calls)
            check(actual_calls == attempts - (failures if helper == "replace_group" else 0),
                  (name, helper, actual_calls))
    bases = {src, dest}
    if retained:
        bases.add(dest + 48)
    stores = []
    for i, call in enumerate(turns):
        if inlined:
            # The retained path first looks into the caller's input, then
            # transfers the new table to the local used on the next turn.
            working = turns[min(i + 1, attempts - 1)].regs["rsi"]
            end = turns[i + 1].start if i + 1 < attempts else root.instructions
            offsets = sorted(offset for j, _, _, write, addr, size in root.events
                             if write and call.start <= j < end
                             for offset in range(addr - working, addr + size - working)
                             if 0 <= offset < 48)
        else:
            working = call.regs["rdi"]
            offsets = call.extent(working, 48)
        bases.add(working)
        check(working != src and working != dest, call.name)
        if not cpp and not inlined:
            check((".local" in call.name) == local, (name, call.name))
            if not local:
                bases.add(call.regs["rsi"])
        if failures and i == attempts - 1:
            check(not offsets, (name, offsets))
        elif cpp or local:
            check(working == turns[0].regs["rsi" if inlined else "rdi"], (name, i))
            check(offsets in (list(range(16, 24)), list(range(40, 48)),
                              list(range(24)), list(range(24, 48))), (name, offsets))
        else:
            check(offsets == list(range(48)), (name, offsets))
        stores.append(len(offsets))
    if cpp or local:
        check(stores.count(8) == hits and stores.count(24) == inserts, (name, stores))
    read, written = root.traffic()
    return {"workload": name, "count": n, "attempts": attempts, "status": actual,
            "hits": hits, "insertions": inserts, "cross_group_hits": crosses,
            "input_read_bytes": len(input_reads), "published_bytes": 0 if failures else words * 8,
            "put_result_store_bytes": None if scalar else stores, "instructions": root.instructions,
            "reads": read, "writes": written, "peak_stack": root.peak_stack,
            "direct_table_copy_bytes": copies(root, code, sorted(bases)),
            "calls": dict(Counter(c.name for c in calls))}


def costs(run, objdump, folder, mode, role):
    cpp = role == "cpp"
    obj = folder / "reuse.o"
    exports = {obj: {BATCH, PREVIOUS}} if cpp else None
    host, trace = folder / "host", folder / "trace"
    assembly = run(objdump, "-d", "--no-show-raw-insn", host)
    inspect_host(assembly)
    (folder / "linked.asm").write_text(assembly)
    # Each link is bound to the very same object, including PC-relative fixups.
    linked(objdump, host, [obj], exports=exports)
    code = linked(objdump, trace, [obj], exports=exports)
    # The kernels use only fixed-size stack state and the caller's buffers.
    # Reject any external reference, including an allocator or GC helper.
    symbols = run(objdump, "-t", obj)
    check("SYMBOL TABLE:" in symbols and "*UND*" not in symbols, symbols)
    sections = run(objdump, "-h", obj)
    text_size = int(re.search(r"\s+\.text\s+([\da-f]+)\s", sections)[1], 16)
    paths = []
    jobs = [(name, COUNTS[mode], 0) for name in WORKLOADS]
    jobs += [("abi", 0, 0), ("early", 8, 0)]
    if mode == "boundary":
        jobs += [("mixed", 1, 1), ("mixed", 8, 1)]
    for name, n, row in jobs:
        sample = run(trace, name, n, 2882, row)
        with gzip.open(folder / f"{name}-{n}-{row}.trace.gz", "wt") as f:
            f.write(sample)
        path = observe(code, sample, name, n, role in ("candidate", "pre_policy") and name != "retained",
                       cpp, mode == "boundary")
        if mode == "batch" and name != "retained" and n and role in ("candidate", "pre_policy"):
            helper = "put_3.local" if role == "candidate" else "locate_3"
            check(path["calls"] == {BATCH: 1, f"ebi_5_reuse_{helper}": path["attempts"]}, path)
        paths.append({**path, "row": row, "seed": 2882})
    return {"text_bytes": text_size, "paths": paths}
