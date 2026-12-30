"""Observe executed load and store addresses in linked Linux x86-64 fixtures."""

from dataclasses import dataclass, field
import json
import re

from llvm_cpu_dispatch import disassemble
from llvm_entry_contracts import frames
from llvm_host import check
from variant_local import command


REGS = "rip rax rbx rcx rdx rdi rsi rbp rsp r8 r9 r10 r11 r12 r13 r14 r15".split()
SIZES = {"byte": 1, "word": 2, "dword": 4, "qword": 8, "xmmword": 16}
SENTINEL = 0xa5a5a5a5a5a5a5a5


def public_calls(objdump, obj, code):
    """Bind unresolved calls to exported fixture definitions by ELF relocation."""
    pending = bytes.fromhex("e8 00 00 00 00")
    if not any(raw == pending for ops in code.values() for raw, _, _ in ops):
        return {}
    table = command(objdump, "-rt", obj).stdout
    starts = {name: int(pc, 16) for pc, name in re.findall(
        r"^([\da-f]+)\s+\w+\s+F\s+\.text\s+\w+\s+(\S+)$", table, re.M)}
    text = table.split("RELOCATION RECORDS FOR [.text]:")[1].split("\n\n")[0]
    targets = {int(offset, 16): target for offset, target in re.findall(
        r"^([\da-f]+)\s+R_X86_64_PLT32\s+(\w+)-0x4$", text, re.M)}
    calls = {}
    for name, ops in code.items():
        offset = 0
        for raw, op, _ in ops:
            if raw == pending:
                check(op == "call", (name, offset, op))
                calls[name, offset] = targets[starts[name] + offset + 1]
            offset += len(raw)
    return calls


def linked(objdump, image, objects, *, exports=None):
    # Check linked instruction bytes, resolving only declared calls and
    # PC-relative constant-pool displacements.
    bodies = {}
    calls = {}
    for obj in objects:
        code, public = disassemble(objdump, obj)
        if exports is not None and obj in exports:
            expected = exports[obj]  # Separately compiled C++ reference.
        else:
            abi = json.loads(obj.with_suffix(".abi.json").read_text())
            expected = {e["symbol"] for e in abi["entries"] if e["visibility"] == "external"}
        check(public == expected, (obj, public))
        check(bodies.keys().isdisjoint(code), obj)
        calls.update(public_calls(objdump, obj, code))
        bodies.update(code)
    dump = command(objdump, "-d", "--disassemble-symbols=" + ",".join(bodies), image).stdout
    starts = {name: int(pc, 16) for pc, name in re.findall(r"^([\da-f]+) <(.+)>:$", dump, re.M)}
    actual = {int(pc, 16): bytes.fromhex(raw) for pc, raw in re.findall(
        r"^\s*([\da-f]+):((?: [\da-f]{2})+)", dump, re.M)}
    result = {}
    for name, ops in bodies.items():
        pc = starts[name]
        for raw, op, args in ops:
            args = args.partition("#")[0].rstrip()
            if target := calls.get((name, pc - starts[name])):
                displacement = starts[target] - (pc + len(raw))
                raw = raw[:1] + displacement.to_bytes(4, "little", signed=True)
                args = f"{starts[target]:#x} <{target}>"
            if "[rip]" in args:
                check(raw[-4:] == bytes(4) and actual[pc][:-4] == raw[:-4], (name, op, args))
                offset = int.from_bytes(actual[pc][-4:], "little", signed=True)
                args = args.replace("[rip]", f"[{pc + len(raw) + offset}]")
            else:
                check(actual.get(pc) == raw, (name, hex(pc), raw, actual.get(pc)))
            result[pc] = name, pc == starts[name], op, args
            pc += len(raw)
    return result


def accesses(op, args, regs):
    """Decode only the operand forms used by the pinned x86-64 profile."""
    if op in ("lea", "nop"):
        return ()
    if op in ("call", "push", "pop", "ret"):
        check("[" not in args, (op, args))
    if op in ("call", "push"):
        return ((True, regs["rsp"] - 8, 8),)
    if op in ("ret", "pop"):
        return ((False, regs["rsp"], 8),)
    if "[" not in args:
        check(op in ("add", "and", "cmp", "dec", "div", "imul", "inc", "mov", "movabs", "movzx",
                     "movd", "movq", "pshufd", "neg", "not",
                     "or", "sar", "sbb", "shl", "shr", "sub", "test", "xor", "xorps")
              or op.startswith(("j", "cmov", "set")), (op, args))
        return ()
    operand = re.search(r"(\w+) ptr \[([^]]+)\]", args)
    check(operand and args.count("[") == 1, (op, args))
    store = operand.start() == 0 and op not in ("cmp", "test")
    arithmetic = op in ("add", "and", "dec", "inc", "neg", "not", "or", "sub", "xor")
    check(arithmetic or op in ("mov", "movups", "movaps", "movsd", "movlps", "movss", "movq")
          or (store and op.startswith("set") and operand[1] == "byte")
          or (not store and (op in ("cmp", "test", "movzx", "paddq", "imul")
                             or op.startswith("cmov"))), (op, args))
    address = 0
    for term in operand[2].replace(" - ", " + -").split(" + "):
        scale, _, base = term.rpartition("*")
        address += int(scale or "1") * (regs[base] if base in regs else int(base, 0))
    width = SIZES[operand[1]]
    if arithmetic and store:
        return (False, address, width), (True, address, width)
    return ((store, address, width),)


@dataclass
class Invocation:
    name: str
    regs: dict
    start: int
    tail: bool
    children: list = field(default_factory=list)
    pcs: list = field(default_factory=list)
    events: list = field(default_factory=list)
    peak_stack: int = 0

    @property
    def instructions(self):
        return len(self.pcs)

    @property
    def memory(self):
        return [event[2:] for event in self.events]

    def touches(self, base, size, stores=True):
        return [(name, address - base, width) for name, write, address, width in self.memory
                if write == stores and address < base + size and address + width > base]

    def extent(self, base, size, stores=True):
        return sorted(i for _, offset, width in self.touches(base, size, stores)
                      for i in range(offset, offset + width))

    def traffic(self):
        # Count bytes from entry through return, including all descendant
        # calls, stack spills, pushes and pops. The parent owns the call.
        return tuple(sum(size for _, write, _, size in self.memory if write == mode)
                     for mode in (False, True))


def decode(code, sample, words=6):
    """Bind each executed instruction to the linked object and its actual operands."""
    header, *steps = sample.splitlines()
    status, *out = header.split()
    stack = []
    previous = ""
    for i, row in enumerate(steps):
        regs = dict(zip(REGS, (int(x, 16) for x in row.split()), strict=True))
        pc, sp = regs["rip"], regs["rsp"]
        name, at_entry, op, args = code[pc]
        tail = previous.startswith("j") and name != stack[-1].name
        if i == 0 or previous == "call" or tail:
            check(at_entry, (name, args))
            frame = Invocation(name, regs, i, tail)
            if stack:
                stack[-1].children.append(frame)
            else:
                root = frame
            stack.append(frame)
        check(stack and name == stack[-1].name, (name, op, args))
        events = accesses(op, args, regs)
        # Include stack pointer movement and the actually touched System V
        # red zone below it. Do not charge unrelated data or constant pools.
        bottom = min([sp] + [a for _, a, _ in events if sp - 128 <= a < sp])
        for frame in stack:
            frame.pcs.append(pc)
            frame.peak_stack = max(frame.peak_stack, frame.regs["rsp"] - bottom)
            frame.events.extend((i, pc, name, *event) for event in events)
        if op == "ret":
            while True:
                returning = stack.pop()
                check(sp == returning.regs["rsp"], returning.name)
                if not returning.tail:
                    break
        previous = op
    check(steps and not stack and previous == "ret" and len(out) == words, header)
    return root, int(status), [int(x, 16) for x in out]


def run(cxx, objdump, out, source, arguments):
    objects = [out / (module + ".o") for module in ("live", "weave", "probes")]
    image = out / "observe"
    command(cxx, "-std=c++20", "-O2", "-no-pie", source, *objects, "-o", image)
    code = linked(objdump, image, objects)
    trace = command(image, *(f"{x:x}" for x in arguments)).stdout.split("case ")
    check(not trace[0] and len(trace) > 1, "missing fixture trace")
    return (decode(code, sample) for sample in trace[1:])


def sizes(objdump, out, modules=("live", "weave", "probes")):
    result = {}
    for module in modules:
        obj = out / (module + ".o")
        records = frames(objdump, obj)
        symbols = command(objdump, "-t", obj).stdout
        for pc, name in re.findall(r"^([0-9a-f]+)\s+[lg]\s+F\s+\.text\s+\w+\s+(\S+)$",
                                   symbols, re.M):
            result[name] = records[int(pc, 16)]
        report = json.loads(obj.with_suffix(".opt.json").read_text())
        for row in report["record_reuse"]:
            check(row["frame_bytes"] == result[row["symbol"]], row)
    return result


def commit(update, slot, size, name, fields):
    check(update.regs["rdi"] == slot, update.name)
    writer = update.children[-1]
    check(writer.name.startswith(name + ".local.") and writer.regs["rdi"] == slot, writer.name)
    expected = sorted(i for start, width in fields for i in range(start, start + width))
    stores = update.touches(slot, size)
    # A vector store may cover adjacent fields. Check each byte with
    # multiplicity so that redundant or overlapping stores fail as well.
    check(update.extent(slot, size) == expected and len(stores) <= len(fields)
          and all(owner == writer.name for owner, _, _ in stores), (update.name, stores))
    # No other writes, including copies to a shifted temporary, in the leaf writer.
    check(len(expected) == writer.traffic()[1], writer.memory)


def put_path(put, prefix, slot, home, destination, hit):
    check(put.name == prefix + "put_3.local" and put.regs["rdi"] == slot, put.name)
    hashed, locate, *rest = put.children
    check(hashed.name == prefix + "hash_1" and locate.name == prefix + "locate_3"
          and locate.regs["rsi"] == slot, put.name)
    full = destination is None
    groups = [home] + ([1 - home] if destination != home else [])
    readers = [c for c in locate.children if c.name == prefix + "group_2"]
    if full:
        check(not rest and not put.touches(slot, 48), put.name)
    else:
        readers.append(rest[0])
        groups.append(destination)
        names = ["group_2", "replace_byte_3"]
        if not hit:
            names.extend(("tag_1", "replace_byte_3", "replace_byte_3"))
        check([c.name for c in rest[:-1]] == [prefix + key for key in names], put.name)
        offsets = (16,) if hit else (0, 8, 16)
        commit(put, slot, 48, prefix + "replace_group_3",
               [(24 * destination + offset, 8) for offset in offsets])
    # Each table read belongs to a selected group. Cross-group probes may
    # legitimately visit both groups, but no other helper may copy the table.
    reads = []
    for reader, group in zip(readers, groups, strict=True):
        check(reader.regs["rsi"] == slot and reader.extent(slot, 48, False)
              == list(range(group * 24, group * 24 + 24)), reader.name)
        reads.extend(reader.touches(slot, 48, False))
    check(reads == put.touches(slot, 48, False), put.name)


def live(samples, bounds):
    prefix = "ebi_4_live_"
    for key in ("latest", "saved", "both", "alias_old"):
        root, status, output = next(samples)
        check(root.name == prefix + key + "_2" and status == 0, (root.name, status))
        check(root.extent(root.regs["rdi"], 48) == [0, 1], root.name)
        check(output[0] & 65535 == (207 if key == "latest" else 19 * 256 + 207), output)
        empty, first, *rest = root.children
        second = rest[1] if key == "saved" else rest[0]
        slot, top = empty.regs["rdi"], root.regs["rsp"]
        check(empty.name == prefix + "empty_0" and top - bounds[root.name] <= slot <= top - 48,
              (root.name, slot, top))
        put_path(first, prefix, slot, 1, 1, False)
        if key in ("latest", "saved"):
            put_path(second, prefix, slot, 1, 1, True)
        else:
            dest = second.regs["rdi"]
            check(second.name == prefix + "put_3" and second.regs["rsi"] == slot
                  and top - bounds[root.name] <= dest <= top - 48 and abs(slot - dest) >= 48
                  and second.extent(dest, 48) == list(range(48))
                  and not second.touches(slot, 48), root.name)
        check(root.touches(slot, 48) == empty.touches(slot, 48) + first.touches(slot, 48)
              + second.touches(slot, 48), root.name)
        print(root.name, "frame", bounds[root.name], "read/write bytes", root.traffic())


def weave(samples):
    for name in ("woven", "selector", "index", "version", "late"):
        for select in (0, 1):
            for value in (0, 1, 2):
                root, status, out = next(samples)
                error = (1 if not value else 2 if not select else 0) if name == "late" else 0
                check(root.name == "ebi_5_weave_" + name + "_2" and status == error, root.name)
                check((root.regs["rsi"], root.regs["rdx"]) == (select, value), root.name)
                seed, update = root.children
                slot = seed.regs["rdi"]
                if name == "woven":
                    fields = [(4 if select else 8, 4)]
                    if not value:
                        fields.append((2 if select else 0, 2))
                    commit(update, slot, 12, "ebi_5_weave_write_3", fields)
                else:
                    check(".local" not in update.name and not update.touches(slot, 12), root.name)
                payload = [] if error else list(range(12))
                check(root.extent(root.regs["rdi"], 48) == payload, root.name)
                if error:
                    check(out == [SENTINEL] * 6, out)


def probes():
    # Build both groups directly. The low seven hash bits only use 0x15.
    def pack(items):
        words = []
        for start in (0, 8):
            lanes = [(128 + (k * 0x15 & 127), k, v) if k is not None else (0, 0, 0)
                     for k, v in items[start:start + 8]]
            words.extend(int.from_bytes(bytes(xs), "little") for xs in zip(*lanes))
        return words

    for key, home in ((5, 0), (226, 1)):
        for path in ("insert", "hit", "cross-insert", "cross-hit", "full"):
            group = 1 - home if path.startswith("cross") else home
            hit = path.endswith("hit")
            table = [(i + 32, i + 160) for i in range(16)]
            index = group * 8 + 6
            if path == "full":
                yield path, home, None, False, pack(table) + [key, 93], [SENTINEL] * 6
            else:
                table[index] = (key, 47) if hit else (None, None)
                args = pack(table) + [key, 93]
                table[index] = key, 93
                yield path, home, group, hit, args, pack(table)


def trace_tables(cxx, objdump, out, source):
    bounds = sizes(objdump, out)
    cases = list(probes())
    arguments = [x for _, _, _, _, args, _ in cases for x in args]
    samples = run(cxx, objdump, out, source, arguments)
    live(samples, bounds)
    weave(samples)
    for path, home, group, hit, args, expected in cases:
        root, status, result = next(samples)
        check(root.name == "ebi_6_probes_step_3" and status == (-1 if group is None else 0)
              and result == expected, (path, home, status, result))
        init, put = root.children
        slot, top = init.regs["rdi"], root.regs["rsp"]
        check(top - bounds[root.name] <= slot <= top - 48, root.name)
        check(init.name == "ebi_6_probes_init_1" and not root.touches(root.regs["rsi"], 48),
              root.name)
        put_path(put, "ebi_6_probes_", slot, home, group, hit)
        check(root.touches(slot, 48) == init.touches(slot, 48) + put.touches(slot, 48), root.name)
        check(root.extent(root.regs["rdi"], 48) == ([] if status else list(range(48))), root.name)
        print("step", path, "key", args[6], "put read/write bytes", put.traffic(),
              "table stores", [(offset, size) for _, offset, size in put.touches(slot, 48)])
    check(next(samples, None) is None, "unexpected machine traces")
