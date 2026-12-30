"""Verify self-tail record versions from the initial IR to executed x86-64 instructions."""

from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory

from llvm_host import check
from llvm_record_reuse import BLOCK, SRC, TRAY as PANEL, calls, slots
from record_reuse_loops import batch_source
from record_reuse_machine import SENTINEL, commit, decode, linked, probes, put_path, sizes
from record_reuse_table import ENTRIES
from variant_local import command, function_ir


TURNS, BATCHES, ZERO = "ebi_5_turns_", "ebi_7_batches_", "ebi_4_zero_"
METERS = "ebi_6_meters_"
TRAY = "{ i16, i32, i16 }"
TRAY_FIELDS = [0, 1, 4, 5, 6, 7, 8, 9]
VALUE = r"(%[-\w.]+)"
PHI = (VALUE + r" = phi ptr \[ " + VALUE + r", " + VALUE + r" \], \[ "
       + VALUE + r", " + VALUE + r" \]")
INLINE = ("O2", "O3")


def carried(body, target, layout, count, identity):
    """Each carried pointer starts in its own complete snapshot of the corresponding input."""
    before, loop = body.split("\nloop:")
    blocks = dict(re.findall(r"^([-\w.]+):[^\n]*\n(.*?)(?=^[-\w.]+:|^\}|\Z)",
                             body, re.M | re.S))
    head = blocks["loop"]
    incoming = re.findall(PHI, head)
    check(len(incoming) == count, head)
    parameters, initial, starts, following, ends = zip(*incoming)
    check(len(set(starts)) == len(set(ends)) == 1, head)
    fields = {p: (base, i) for p, base, i in re.findall(
        VALUE + r" = getelementptr .*?, ptr " + VALUE + r", i32 0, i32 (\d+)", body)}
    reads = dict(re.findall(VALUE + r" = load i\d+, ptr " + VALUE, body))
    header = before.splitlines()[0]
    output, *inputs = re.findall(r"ptr " + VALUE, header)
    counter = re.search(r"i(?:8|32) %[-\w.]+", header)[0]
    check(len(inputs) == count, header)

    def copies(text):
        stores = re.findall(r"store i\d+ " + VALUE + r", ptr " + VALUE, text)
        check(len(stores) == text.count("store "), text)
        return sorted((fields[dest], fields[reads[value]]) for value, dest in stores)

    def snapshot(dest, source):
        return [((dest, str(i)), (source, str(i))) for i in range(layout.count(",") + 1)]

    gate = re.search(VALUE + r" = icmp eq " + re.escape(counter)
                     + r", 0\s+br i1 \1, label " + VALUE + r", label " + VALUE, before)
    if identity is None:
        # earlier/3 constructs a new value. In zero.ebi a checked
        # operation or cleanup still runs before the result can be published.
        check(not gate, before)
        seed = before
    else:
        check(gate, before)
        validation = before[:gate.start()]
        check(re.findall(r"icmp ne ptr " + VALUE + r", null", validation) == [output, *inputs]
              and "store " not in validation, validation)
        dispatch = "%" + re.findall(r"^([-\w.]+):", validation, re.M)[-1]
        delivery, seed = blocks[gate[2][1:]], blocks[gate[3][1:]]
        check(gate[3] == starts[0] and seed.strip().endswith("br label %loop"), seed)
        # The result address has exactly two incoming edges. A zero count
        # uses the validated argument. On loop exit it uses that parameter's
        # current version, which can reside in a different physical slot.
        [(address, host, entry, current, back)] = re.findall(PHI, delivery)
        check((host, entry) == (inputs[identity], dispatch)
              and (current, back) == (parameters[identity], "%loop"), delivery)
        kind, arg = counter.split()
        countdown = re.search(VALUE + rf" = phi {kind} \[ {arg}, {re.escape(gate[3])} \]", head)
        check(countdown and re.search(VALUE + rf" = icmp eq {kind} 0, {countdown[1]}"
                                      + r"\s+br i1 \1, label " + re.escape(gate[2]) + ",", head),
              head)
        # Every use after the PHI must project one field for the result.
        expected = snapshot(output, address)
        refs = re.findall(re.escape(address) + r"(?![-\w.])", body)
        check(copies(delivery) == expected and len(refs) == 1 + len(expected)
              and delivery.count("load ") == len(expected) and "call " not in delivery
              and delivery.strip().endswith("ret i32 0"), delivery)
    check(slots(before, layout) == set(initial) and len(set(initial)) == count, body)
    expected = [field for slot, host in zip(initial, inputs) for field in snapshot(slot, host)]
    check(copies(seed) == sorted(expected), seed)
    # The new version of parameter zero travels to the last position, with
    # all other parameters shifting simultaneously, including three-way cycles.
    check(following == parameters[1:] + parameters[:1], body)
    check(calls(loop, target + ".local") == [[parameters[0]]] and not calls(loop, target), body)
    check("alloca " not in loop and "store {" not in loop and "store ptr " not in body
          and "memcpy" not in body and "memmove" not in body and "musttail" not in body, body)


def batches_source(root, mode):
    """Vary the users of the private updater and reader independently."""
    source = batch_source(root)
    text = source.read_text()
    if mode in INLINE or mode == "direct":
        text = text.replace("replace_group(T, Which =:= 1, Next)",
                            "replace_group(T, ebi:unpredictable(Which =:= 1), Next)")
        source.write_text(text)
    if mode == "shared":
        # The same local updater now has a selected acyclic caller as well.
        step = ENTRIES[:ENTRIES.index("-spec borrowed(")]
        source.write_text(text.replace("caught/4]", "caught/4, step/3]") + step)
    elif mode == "duplicate":
        # Two separate loop-only updaters would both expand the same reader.
        put = text[text.index("-spec put("):text.index("-spec batch(")]
        prefix, alternate = text.split("-spec alternate(")
        alternate = alternate.replace("U = put(", "U = write(", 1)
        source.write_text(prefix + "-spec alternate(" + alternate + put.replace("put(", "write("))
    return source


def inlining(before, after, mode, users, reader):
    """Only proven call sites may be forced. Ordinary definitions stay unchanged."""
    tags = dict(re.findall(r"^attributes (#\d+) = \{ (.*) \}", before, re.M))

    def hints(line):
        attrs = " ".join(tags[t] for t in re.findall(r"#\d+", line))
        return {"alwaysinline", "noinline"}.intersection((line + " " + attrs).split())

    forced = Counter()
    for line in before.splitlines():
        call = re.search(r"\bcall\b.*?@([-\w.]+)\(", line)
        if call:
            forced.update((call[1], tag) for tag in hints(line))
    updates = set(users.values())
    qualified = mode in INLINE
    expected = Counter()
    if qualified:
        expected.update((target, "noinline") for target in users.values())
        expected[reader, "alwaysinline"] = 1
    check(forced == expected, (mode, forced, expected))
    for symbol in {reader, *updates}:
        head = function_ir(before, symbol).splitlines()[0]
        check(hints(head) == ({"noinline"} if mode == "direct" else set()), head)
    for target in updates:
        local = function_ir(before, target)
        [[dest, slot]] = calls(local, reader)
        check(slot == re.search(r"\(ptr " + VALUE, local)[1] and dest != slot, local)
        if qualified or mode == "direct":
            optimized = function_ir(after, target)
            check(len(calls(optimized, reader)) == int(mode == "direct"), optimized)
    for name, target in users.items():
        body = function_ir(after, name)
        keep = mode == "direct" or qualified
        check(len(calls(body, target)) == int(keep)
              and len(calls(body, reader)) == int(not keep), body)


def selected_stores(body):
    """Hit and insertion share the updated value but have distinct write sets."""
    choices = {index: (test, int(yes), int(no)) for index, test, yes, no in re.findall(
        VALUE + r" = select i1 " + VALUE + r", i64 (\d+), i64 (\d+)", body)}
    # The two projected sides are complementary. Only the later one
    # needs to survive through the fallback, with the existing toggle.
    [later] = re.findall(VALUE + r" = zext i1 %[-\w.]+ to i8", body)
    [toggle] = re.findall(VALUE + r" = select i1 %[-\w.]+, i8 0, i8 1", body)
    check(f"xor i8 {later}, {toggle}\n" in body, body)
    # Each probe reads the control before the key. The final update reads
    # the value first, so both earlier fields use negative displacements.
    check(len({test for test, _, _ in choices.values()}) == 3, body)
    check(Counter((a, b) for _, a, b in choices.values()) == {(24, 0): 2, (40, 16): 1}, body)
    for index, op, prior, step in re.findall(
            VALUE + r" = (add|sub) i64 " + VALUE + r", (\d+)\b", body):
        if prior in choices:
            test, yes, no = choices[prior]
            delta = int(step) if op == "add" else -int(step)
            choices[index] = (test, yes + delta, no + delta)
    selected = {ptr: choices[index] for ptr, index in re.findall(
        VALUE + r" = getelementptr [^\n]*?i8, ptr %slot, i64 " + VALUE, body)}
    reads = re.findall(r"load i64, ptr " + VALUE + r", align 1\b", body)
    check(Counter(selected[p] for p in reads) == Counter(choices.values()), body)
    check(Counter(selected[p][1:] for p in reads) == {(24, 0): 3, (32, 8): 3, (40, 16): 1}, body)
    stores = re.findall(r"store i64 " + VALUE + r", ptr " + VALUE + r", align 1\b", body)
    check(len(stores) == body.count("store ") == 4, body)
    # Each store must use the same selected address as the prior field
    # read. The probe's home group can differ from the actual destination.
    check(all(ptr in selected and reads.count(ptr) == 1 for _, ptr in stores), body)
    [test] = {selected[ptr][0] for _, ptr in stores}
    check(f"br i1 {test}," not in body, body)
    paths = []
    for block in body.split("\n\n"):
        path = [selected[ptr][1:] for ptr in re.findall(r"store i64 %[-\w.]+, ptr " + VALUE, block)]
        if path:
            paths.append(path)
    check(sorted(paths) == [[(24, 0), (32, 8), (40, 16)], [(40, 16)]], body)
    check(len({(value, ptr) for value, ptr in stores if selected[ptr][1] == 40}) == 1, body)


def asymmetric_stores(body, longer):
    """Without matching accesses on each side, both decisions must survive."""
    counts = sorted(block.count("store ") for block in body.split("\n\n") if "store " in block)
    check(counts == [1, 1, longer, longer] and body.count("br i1 ") == 3, body)


def structure(out, module, mode):
    selected, direct = mode != "O0", mode == "direct"
    before = (out / f"{module}.before.ll").read_text()
    after = (out / f"{module}.ll").read_text()
    if module == "turns":
        prefix, layout, helper = TURNS, TRAY, "step_2"
        roots = {"advance_2": 1, "exchange_3": 2, "ring_4": 3, "earlier_3": 1, "checked_4": 1}
        # Two backedges need a proof for both permutations. In pause/3
        # the second edge does not even decrease the unsigned counter.
        refused = ("paths_3", "pause_3", "later_3", "shared_3", "joined_3",
                   "duplicate_2", "rescued_4", "pending_2")
    elif module == "zero":
        prefix, layout, helper = ZERO, TRAY, "step_2"
        roots = {"other_3": 2, "checked_3": 1, "cleanup_4": 1}
        refused = ()
    elif module == "meters":
        prefix, layout, helper = METERS, PANEL, "adjust_3"
        roots = {"act_3": 1}
        refused = ()
    else:
        prefix, layout, helper = BATCHES, BLOCK, "put_3"
        roots = {"batch_4": 1, "alternate_5": 2}
        refused = ("remember_5", "caught_4")
    for suffix in refused:
        body = function_ir(before, prefix + suffix)
        check(".local" not in body and "loop.slot" not in body, body)
    report = json.loads((out / f"{module}.opt.json").read_text())
    rows = {r["symbol"]: r for r in report.get("record_reuse", [])}
    if selected:
        expected = {prefix + suffix for suffix in roots}
        if module == "batches" and mode == "shared":
            step = BATCHES + "step_3"
            check(len(calls(function_ir(before, step), BATCHES + "put_3.local")) == 1, step)
            expected.add(step)
        check(set(rows) == expected, rows)
    users = {}
    for suffix, count in roots.items():
        target = prefix + ("fragile_3" if suffix == "checked_4" else helper)
        if suffix == "alternate_5" and mode == "duplicate":
            target = BATCHES + "write_3"
        name = prefix + suffix
        body = function_ir(before, name)
        if not selected:
            [[dest, source]] = calls(body, target)
            check(source != dest and len(slots(body, layout)) == count + 1
                  and body.count("store " + layout) == count and not rows, body)
            continue
        identity = {"earlier_3": None, "checked_3": None, "cleanup_4": None, "other_3": 1}
        carried(body, target, layout, count, identity.get(suffix, 0))
        users[name] = target + ".local"
        result = function_ir(after, name)
        check(name in rows and not calls(result, target) and not calls(result, name), result)
        if direct:
            check(calls(result, target + ".local") and len(slots(result, layout)) == count,
                  result)
    if not selected:
        check(".local" not in before and ".local" not in after, module)
    elif module == "batches":
        inlining(before, after, mode, users, BATCHES + "locate_3")
        if mode in INLINE:
            selected_stores(function_ir(after, BATCHES + "put_3.local"))
        elif direct:
            [writer] = re.findall(r"^define .*?@(" + BATCHES + r"replace_group_3\.local\.\d+)\(",
                                  after, re.M)
            asymmetric_stores(function_ir(after, writer), 3)
    elif module == "meters":
        inlining(before, after, "direct" if direct else "O3", users, METERS + "signal_2")
        if mode in INLINE:
            asymmetric_stores(function_ir(after, METERS + "adjust_3.local"), 2)
    return rows


def bounds(code, frames, rows):
    """Independently charge the full decoded body and every possible call site."""
    instructions, targets = Counter(), defaultdict(list)
    for name, _, op, args in code.values():
        instructions[name] += 1
        if op == "call" or op.startswith("j"):
            target = re.search(r"<([^+>]+)", args)[1]
            if target != name:
                targets[name].append(target)

    def cost(name):
        # All arguments here fit in registers. Include the return address
        # and the System V red zone once per simultaneously live frame.
        children = [cost(child) for child in targets[name]]
        work = instructions[name] + sum(w for w, _ in children)
        space = frames[name] + 8 + 128 + max((s for _, s in children), default=0)
        return work, space

    for name, row in rows.items():
        work, space = cost(name)
        turns = 1 if name == BATCHES + "step_3" else 1 << (8 if name.startswith(BATCHES) else 32)
        check(row["instruction_bound"] == work * turns and row["native_bound_bytes"] == space,
              (row, work, space))


def overlap(event, base, size):
    address, width = event[-2:]
    return address < base + size and address + width > base


def active_bytes(root, size):
    # The turn and zero fixtures have padding. Panel is also 12 bytes
    # but its two adjacent u16 fields leave no padding.
    return TRAY_FIELDS if root.name.startswith((TURNS, ZERO)) else list(range(size))


def working_set(root, updates, count, size, row, zero, inlined=None):
    """Bind the actual helper addresses and all intermediate machine accesses to the rotation."""
    if not updates:
        return
    addresses = [u.regs["rdi" if inlined is None else "rsi"] for u in updates]
    locations = addresses[:count]
    check(all(address == locations[i % count] for i, address in enumerate(addresses)),
          (root.name, addresses))
    begin = updates[0].start
    end = updates[-1].start + updates[-1].instructions
    top = root.regs["rsp"]
    for i, slot in enumerate(locations):
        check(top - row["frame_bytes"] <= slot <= top - size
              and all(abs(slot - other) >= size for other in locations[:i]), (root.name, slot))
        # Check the actual nonzero frame offsets in a separate invocation.
        # A loop with zero turns must not initialize or read a working copy.
        if zero:
            zero_slot = zero.regs["rsp"] + slot - top
            check(not any(overlap(e, zero_slot, size) for e in zero.events), zero.name)
        events = [e for e in root.events if overlap(e, slot, size)]
        initial = sorted(b - slot for index, _, _, store, a, n in events
                         if store and index < begin for b in range(a, a + n))
        check(initial == active_bytes(root, size), (root.name, initial))
        if inlined is not None:
            # put is inlined. Each retained locate call observes the input
            # version before a hit, insertion or failure. Track every store
            # until the next probe, including writes to an inactive slot.
            for j, (locate, (_, group, hit)) in enumerate(zip(updates, inlined, strict=True)):
                check(locate.name == BATCHES + "locate_3", locate.name)
                limit = updates[j + 1].start if j + 1 < len(updates) else root.instructions
                actual = sorted(b - slot for index, _, _, store, a, n in events
                                if store and locate.start <= index < limit for b in range(a, a + n))
                expected = []
                if j % count == i and group is not None:
                    expected = list(range(24 * group + (16 if hit else 0), 24 * (group + 1)))
                check(actual == expected, (root.name, j, actual, expected))
            continue
        # Every access between the first and last update belongs to the
        # helper that owns this slot on that particular iteration.
        middle = [e for e in events if begin <= e[0] < end]
        expected = [e for call in updates[i::count] for e in call.events if overlap(e, slot, size)]
        check(middle == expected and not any(e[3] and e[0] >= end for e in events), root.name)


def boundary(root, count, size, status, out, rows):
    row = rows[root.name]
    check(root.peak_stack <= row["native_bound_bytes"] and
          root.instructions <= row["instruction_bound"], (root.name, root.peak_stack, row))
    fields = active_bytes(root, size)
    # Nonzero turns take one snapshot for each parameter even for identical
    # addresses. Zero delivers just the selected validated argument.
    inputs = Counter(root.regs[reg] for reg in ("rdx", "rcx", "r8")[:count])
    zero = root.regs["rsi"] == 0
    returned = "rcx" if root.name == ZERO + "other_3" else "rdx"
    if zero:
        check(status == 0 and not root.children, root.name)
    first = root.children[0].start if root.children else root.instructions
    for address, multiplicity in inputs.items():
        extent = root.extent(address, size, False)
        check(not root.touches(address, size)
              and all(e[0] < first for e in root.events if overlap(e, address, size)), root.name)
        if zero and address != root.regs[returned]:
            check(extent == sorted(set(extent)) and set(extent) <= set(fields), root.name)
        else:
            check(extent == sorted(fields * multiplicity), (root.name, extent))
    result = root.regs["rdi"]
    check(root.extent(result, 48) == ([] if status else fields), root.name)
    if status:
        check(out == [SENTINEL] * 6, out)
    if root.children:
        last = root.children[-1]
        check(all(e[0] >= last.start + last.instructions for e in root.events
                  if e[3] and overlap(e, result, 48)), root.name)


def turns(samples, rows, direct):
    peaks, zero = {}, {}
    entries = ((TURNS + "advance_2", 1), (TURNS + "exchange_3", 2),
               (TURNS + "ring_4", 3), (ZERO + "other_3", 2))
    cases = [(n, name, count, False) for n in (0, 1, 7, 13) for name, count in entries]
    for n, name, count, same in cases + [(8, TURNS + "exchange_3", 2, True)]:
        root, status, out = next(samples)
        check(root.name == name and status == 0 and root.regs["rsi"] == n, root.name)
        original = (n + (name == ZERO + "other_3")) % count
        index = 0 if same else original
        middle = 101 * (index + 1)
        for i in range(n - original, 0, -count):
            middle = (middle * 33 + i) & 0xffffffff
        check((out[0] & 65535, out[0] >> 32, out[1] & 65535)
              == (5 + index, middle, 11 * (index + 1)), (name, n, out))
        boundary(root, count, 12, status, out, rows)
        if not n:
            zero[name] = root
        if direct:
            check(len(root.children) == n, (name, n))
            working_set(root, root.children, count, 12, rows[name], zero[name])
            for i, step in enumerate(root.children):
                slot = step.regs["rdi"]
                prefix = ZERO if name.startswith(ZERO) else TURNS
                check(step.name == prefix + "step_2.local"
                      and step.regs["rsi"] & 0xffffffff == n - i
                      and step.extent(slot, 12) == [4, 5, 6, 7], step.name)
        if n >= 7:
            check(peaks.setdefault(name, root.peak_stack) == root.peak_stack, (n, name, peaks))
    print("stack peaks in bytes", peaks)


def failures(samples, rows, direct):
    zero, status, out = next(samples)
    check(zero.name == TURNS + "checked_4" and zero.regs["rsi"] == 0, zero.name)
    boundary(zero, 1, 12, status, out, rows)
    for error in (2, 1):
        root, status, out = next(samples)
        check(root.name == TURNS + "checked_4" and status == error and out == [SENTINEL] * 6,
              (root.name, status, out))
        boundary(root, 1, 12, status, out, rows)
        if direct:
            fragile = TURNS + "fragile_3.local"
            expected = [fragile, TURNS + "divisor_2"] * 4 + ([fragile] if error == 2 else [])
            check([c.name for c in root.children] == expected, root.name)
            working_set(root, root.children[::2], 1, 12, rows[root.name], zero)
            if error == 2:
                last = root.children[-1]
                check(not last.touches(last.regs["rdi"], 12), last.name)


def meters(samples, rows, direct):
    """Exercise a second reader, slot argument and field layout outside the table."""
    zero = {}
    for n in (0, 1, 2, 7):
        for selector in (0, 1):
            root, status, out = next(samples)
            check(root.name == METERS + "act_3" and status == 0 and len(root.children) == n
                  and root.regs["rsi"] == n and root.regs["rcx"] == selector, root.name)
            boundary(root, 1, 12, status, out, rows)
            if not n:
                zero[selector] = root
            working_set(root, root.children, 1, 12, rows[root.name], zero[selector])
            panel = [5, 6, 101, 202]
            for i, update in enumerate(root.children):
                slot = update.regs["rdi"]
                side = selector ^ (i & 1)
                check(update.name == METERS + "adjust_3.local"
                      and update.regs["rsi"] & 0xffffffff == n - i
                      and update.regs["rdx"] & 255 == side, update.name)
                phase = (panel[0] + panel[1] + n - i) & 65535
                value = ((3 * panel[2] + panel[3]) // 4 + phase) & 0xffffffff
                panel[3 - side] = value
                fields = [(8 - 4 * side, 4)]
                if phase % 2 == 0:
                    panel[side] = phase
                    fields.append((2 * side, 2))
                if direct:
                    signal, channel, _ = update.children
                    check(signal.name == METERS + "signal_2" and channel.name == METERS + "channel_2"
                          and signal.regs["rdx"] == channel.regs["rdx"] == slot, update.name)
                    commit(update, slot, 12, METERS + "publish_3", fields)
                else:
                    expected = sorted(b for a, size in fields for b in range(a, a + size))
                    check(not update.children and update.extent(slot, 12) == expected, update.name)
            check(panel == [out[0] & 65535, out[0] >> 16 & 65535, out[0] >> 32, out[1] & 0xffffffff],
                  (n, selector, panel, out))


def batches():
    values = 0x1817161514131211
    keys = 0x0003030000030300
    for count in (1, 2):
        for n in (0, 1, 8):
            tables = [[0] * 6 for _ in range(count)]
            attempts = []
            for i in range(n):
                key = (keys >> (8 * i)) & 255
                table = tables[i % count]
                group = int(key == 3)
                offset = 3 * group
                attempts.append((group, group, bool(table[offset])))
                table[offset:offset + 3] = [191 if group else 128, key, 17 + i]
            yield [count, n, keys, values] + [0] * 6, tables[n % count], attempts
    # Group B is full. Key 32 is found in A. Missing key 5 then fails,
    # before any of the six remaining bytes may start another update.
    full = next(args[:6] for path, _, _, _, args, _ in probes() if path == "full")
    yield [1, 8, 0x0520, values] + full, [SENTINEL] * 6, [(1, 0, True), (0, None, False)]
    yield [1, 8, 5, values] + full, [SENTINEL] * 6, [(0, None, False)]


def tables(samples, cases, rows, mode):
    zero = {}
    committed = defaultdict(dict)
    for args, expected, attempts in cases:
        count, n = args[:2]
        root, status, out = next(samples)
        name = BATCHES + ("batch_4" if count == 1 else "alternate_5")
        check(root.name == name and root.regs["rsi"] == n
              and status == (-1 if len(attempts) < n else 0) and out == expected,
              (root.name, status, out, args))
        boundary(root, count, 48, status, out, rows)
        check(len(root.children) == len(attempts), root.name)
        if not n:
            zero[name] = root
        working_set(root, root.children, count, 48, rows[name], zero[name],
                    attempts if mode in ("shared", "duplicate") else None)
        if mode == "direct":
            for put, info in zip(root.children, attempts, strict=True):
                put_path(put, BATCHES, put.regs["rdi"], *info)
        elif mode in INLINE:
            # Both locate and the final writer are now inside the retained
            # updater. Check the executed writes, including failed probes.
            for put, (_, group, hit) in zip(root.children, attempts, strict=True):
                check(put.name == BATCHES + "put_3.local" and not put.children, put.name)
                slot = put.regs["rdi"]
                stores = put.extent(slot, 48)
                expected = [] if group is None else list(range(24 * group + 16 * hit,
                                                                 24 * (group + 1)))
                check(stores == expected, (put.name, stores, expected))
                if group is not None:
                    # Across both destinations the same instructions must
                    # perform the writes, including after a cross-group probe.
                    pcs = [event[1] for event in put.events if event[3] and overlap(event, slot, 48)]
                    check(committed[hit].setdefault(group, pcs) == pcs, (hit, group, pcs))
        print(name, "n", n, "attempts", len(attempts), "peak", root.peak_stack,
              "instructions", root.instructions, "read/write bytes", root.traffic())
    if mode in INLINE:
        for hit in (False, True):
            paths = committed[hit]
            check(paths.keys() == {0, 1} and paths[0] == paths[1], (hit, paths))


def exercise(ebi, cxx, objdump, root):
    cases = list(batches())
    args = [f"{value:x}" for request, _, _ in cases for value in request]
    host = root / "loop_trace.o"
    command(cxx, "-std=c++20", "-O2", "-pthread", "-c", SRC / "loop_trace.cpp", "-o", host)
    for mode in ("O0", *INLINE, "direct", "shared", "duplicate"):
        out = root / mode
        sources = (SRC / "turns.ebi", SRC / "zero.ebi", SRC / "meters.ebi",
                   batches_source(root, mode))
        rows = {}
        direct = mode == "direct"
        flags = ["-" + mode if mode in ("O0", *INLINE) else "-O3"]
        if direct:
            flags.append("--no-inline")
        print("loop profile", mode)
        for source in sources:
            command(ebi, "build", source, *flags, "--emit-llvm", "--opt-report", "-o", out)
            rows.update(structure(out, source.stem, mode))
        if mode == "O0":
            continue
        frames = sizes(objdump, out, (source.stem for source in sources))
        objects = [out / (source.stem + ".o") for source in sources]
        image = out / "loops"
        command(cxx, "-no-pie", "-pthread", host, *objects, "-o", image)
        code = linked(objdump, image, objects)
        bounds(code, frames, rows)
        header, *traces = command(image, *args).stdout.split("case ")
        check(not header, header)
        samples = (decode(code, trace) for trace in traces)
        turns(samples, rows, direct)
        failures(samples, rows, direct)
        meters(samples, rows, direct)
        tables(samples, cases, rows, mode)
        check(next(samples, None) is None, image)


if __name__ == "__main__":
    with TemporaryDirectory() as directory:
        exercise(*sys.argv[1:], Path(directory))
