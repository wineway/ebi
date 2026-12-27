"""Cross-check generated resident frames against the waiting call sites."""

from collections import Counter
import re

from llvm_host import check


def validate_frame(site):
    """Validate the physical offsets and logical payload of one non-tail wait."""
    size = site["frame_bytes"]
    live = site["live_bytes"]
    slots = site["slot_offsets"]
    roots = site.get("byte_root_offsets", [])
    check(site["state_storage"] == "process-stack" and site["saved_bytes"] == 0, site)
    check(type(size) is int and size >= 16 and size % 16 == 0, site)
    check(type(live) is int and 0 <= live <= size - 16, site)
    check(isinstance(slots, list) and all(type(p) is int and 16 <= p < size for p in slots), site)
    check(bool(slots) == bool(live), site)
    if "start" in site:
        link = site["call_offset"]
        check(link == size - 64 and link >= 16 and live <= link - 16 and
              all(p < link for p in slots), site)
        if site["slot"]:
            check("scalar_result_offset" not in site, site)
        else:
            check(site["scalar_result_offset"] == size - 16, site)
    check(isinstance(roots, list) and len(set(roots)) == len(roots) and 8 * len(roots) <= live, site)
    check(all(type(p) is int and p in slots and p % 8 == 0 and p + 8 <= size for p in roots), site)


def _owner(symbol):
    return re.split(r"\.(?:yield|resume|complete)\.", symbol, maxsplit=1)[0].removesuffix(".owned")


def _check_slots(ir, sites):
    """Count definition stores once, even when several waits reuse a slot."""
    # A link occupies the first 16 bytes. Pair each payload GEP with the
    # actual access through its result, excluding loads of the link itself.
    address = (r"^ +(%[-\w.]+) = getelementptr i8, ptr %(?:state|process\.frame), "
               r"i64 (\d+)\n +")
    load = re.compile(address + r"%[-\w.]+ = load (.+?), ptr \1, align (\d+)", re.M)
    store = re.compile(address + r"store .+?, ptr \1, align (\d+)", re.M)
    writes = Counter()
    reads = {}
    for fn, body in re.findall(r"^define [^\n]+@([-\w.]+)\([^\n]*\{\n(.*?)^\}", ir, re.M | re.S):
        reads[fn] = [(int(p), ty, int(a)) for _, p, ty, a in load.findall(body) if int(p) >= 16]
        writes.update((_owner(fn), int(p), int(a)) for _, p, a in store.findall(body)
                      if int(p) >= 16)

    slots = set()
    for site in sites:
        callback = site["callback"]
        accesses = reads[callback]
        check([p for p, _, _ in accesses] == site["slot_offsets"], (site, accesses))
        widths = []
        for offset, ty, alignment in accesses:
            # Round odd integer widths up to their ABI allocation size.
            width = {"ptr": 8, "double": 8, "float": 4}.get(ty)
            if re.fullmatch(r"i\d+", ty):
                bits = int(ty[1:])
                width = ((bits + 8 * alignment - 1) // (8 * alignment)) * alignment
            if width is not None:
                widths.append(width)
            check(offset % alignment == 0 and offset + (width or alignment) <= site["frame_bytes"],
                  (site, accesses))
            if offset in site.get("byte_root_offsets", []):
                check((ty, alignment) == ("i64", 8), (site, accesses))
            slots.add((_owner(callback), offset, alignment))
        if len(widths) == len(accesses):
            check(sum(widths) == site["live_bytes"], (site, accesses))
        if "start" in site:
            check(set(reads[site["start"]]) <= set(accesses), site)
    check(writes == Counter(slots), ("resident stores", Counter(slots) - writes,
                                     writes - Counter(slots)))


def validate_frames(abi, ir=None):
    """Return each function's frame size after validating all reported registrations."""
    imports = set(abi["runtime_imports"])
    names = ("yield", "receive", "invoke")
    layouts = {}
    expected = Counter()
    sites = []
    for kind in names:
        prefix = "ebi_rt_v1_" + kind
        check(prefix not in imports, ("copying wait ABI", prefix))
        if ir is not None:
            check(f"@{prefix}(" not in ir, ("copying wait IR", prefix))
        for site in abi.get(kind + "s", []):
            if site.get("tail"):
                continue
            validate_frame(site)
            sites.append(site)
            check(prefix + "_frame" in imports, (site, imports))
            callback = site["callback"]
            owner = _owner(callback)
            size = site["frame_bytes"]
            check(layouts.setdefault(owner, size) == size, (owner, layouts[owner], site))
            start = site["start"] if kind == "invoke" else None
            expected[kind, size, start, callback] += 1

    if expected:
        check(abi["frame_abi"] == "ebi-resident-frame-v1", abi.get("frame_abi"))
        required = {"ebi_rt_v1_frame_" + suffix for suffix in ("cursor", "grow", "shrink")}
        check(required <= imports, ("missing frame operations", required - imports))
    if ir is not None:
        # Read the actual pointer operands of each call, including both halves
        # of an invoke. Metadata and a matching callback name alone do not suffice.
        calls = Counter()
        for line in ir.splitlines():
            match = re.search(r"call i32 @ebi_rt_v1_(yield|receive|invoke)_frame\(", line)
            if match:
                args = re.search(r"ptr %(?:state|process\.frame), i64 (\d+), (?:ptr @([-\w.]+), )?"
                                 r"ptr @([-\w.]+)\)", line)
                check(args, line)
                calls[match[1], int(args[1]), args[2], args[3]] += 1
        check(calls == expected, ("frame registrations", expected - calls, calls - expected))
        if sites:
            _check_slots(ir, sites)
    return layouts
