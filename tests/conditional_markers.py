"""Check explicit opt-in, preserved source checking and the unchanged call ABI."""

import ctypes as c
from itertools import groupby, product
import json
from pathlib import Path
import re

from llvm_entry_contracts import run
from llvm_host import check
from llvm_record_loops import batches_source
from variant_local import function_ir


SRC = Path(__file__).with_name("conditional_memory")


def diagnostics(ebi, root):
    path = root / "invalid.ebi"
    head = """-module(invalid).
-export([test/0]).
-record(line, {n :: u32()}).
-spec local() -> boolean().
local() -> true.
-spec test() -> boolean().
test() -> """
    for body, reason in [
        ("ebi:unpredictable()", "expected ebi:unpredictable/1"),
        ("ebi:unpredictable(true, false)", "expected ebi:unpredictable/1"),
        ("ebi:unpredictable(0), true", "type mismatch"),
        ("ebi:unpredictable(local)()", "type mismatch"),
        ("case true of ebi:unpredictable(true) -> true end", "requires an expression"),
        ("ebi:unpredictable(#line.n), true", "type mismatch"),
        ("ebi:unpredictable(#line{n=1}), true", "type mismatch"),
        ("R = #line{n=1}, ebi:unpredictable(R#line.n), true", "type mismatch"),
        ("R = #line{n=1}, ebi:unpredictable(R#line{n=2}), true", "type mismatch"),
        ("case #line{n=1} of ebi:unpredictable(#line{}) -> true end", "requires an expression"),
        ("maybe ebi:unpredictable(#line{}) ?= false, true end", "requires an expression"),
        ("maybe ebi:unpredictable(X) ?= erlang:error(bad), true end", "requires an expression"),
        ("maybe true ?= false, case true of ebi:unpredictable(true) -> true end end",
         "requires an expression"),
        ("if ebi:unpredictable(local()) -> true; true -> false end", "not allowed in a guard"),
        ("if ebi:unpredictable(ebi_slice:length(A) > 0) -> true; true -> false end",
         "E_ARRAY_CONTEXT"),
    ]:
        path.write_text(head + body + ".\n")
        run(ebi, "check", path, error=reason)

    # Check explicit source uses even if the checker expands the expression
    # or supplies its type directly. All must fail before invoking Rocq.
    for source in [
        """-type result(A) :: {ok,A} | {error,atom()}.
-spec test(result(u32())) -> result({u32()}).
test(X) -> ebi:unpredictable(ebi:tuple_all({X})).""",
        """-inductive([item/1]).
-type item(A) :: absent | {present,A}.
-spec test(u32()) -> item(u32()).
test(N) -> {ebi:unpredictable(present), N}.""",
        """-proof([same/3]).
-spec same(ebi:nat(X), ebi:nat(Y), ebi:eq(X,Y)) -> ebi:eq(X,Y).
same(_,_,_) -> ebi:auto().
-spec test(ebi:nat(N)) -> ebi:nat().
test(N) -> same(N, N, ebi:unpredictable(ebi:refl())), N.""",
    ]:
        path.write_text("-module(invalid).\n" + source + "\n")
        run(ebi, "check", path, error="type mismatch")

    # A default literal has a known type even if no record is constructed.
    path.write_text(head.replace("n :: u32()", "n = ebi:unpredictable(1) :: u32()") + "true.\n")
    run(ebi, "check", path, error="E_RECORD_DEFAULT")

    # The record construction moves into the continuation of bind/2.
    path.write_text("""-module(invalid).
-record(line, {n :: u32()}).
-spec test(u32()) -> boolean().
test(N) ->
    R = #line{n=N},
    maybe R := ebi:unpredictable(R#line{n <- plainid:pure(R#line.n)}),
          plainid:pure(R#line.n > 0) end.
""")
    run(ebi, "check", path, SRC.parent / "variants/plainid.ebi",
        SRC.parents[1] / "examples/laws/monad.ebi", error="type mismatch")


def indirect(ebi, root):
    # A taken reference is a use of the helper even if later lowering
    # resolves that callback to a direct call.
    path = root / "func.ebi"
    template = """-module(func).
-export([direct/1, indirect/1]).
-spec choose(boolean()) -> u32().
choose(true) -> 1;
choose(false) -> 0.
-spec direct(boolean()) -> u32().
direct(B) -> choose(ebi:unpredictable(B)).
-spec indirect(boolean()) -> u32().
indirect(B) -> """
    for body, active in [("choose(ebi:unpredictable(B))", True),
                         ("F = fun choose/1, F(ebi:unpredictable(B))", False)]:
        path.write_text(template + body + ".\n")
        folder = root / "callbacks"
        run(ebi, "build", path, "-O3", "--no-inline", "--emit-llvm", "-o", folder)
        ir = (folder / "func.before.ll").read_text()
        check(("!ebi.unpredictable" in function_ir(ir, "ebi_4_func_choose_1")) == active, ir)


# LLVM can replace a guard with the conjunction of adjacent tests while
# keeping metadata from the first branch. Only a marked whole expression
# authorizes its combined result, even for an inlined private dispatch.
GUARDS = {
    "first": "ebi:unpredictable(G), F",
    "last": "G, ebi:unpredictable(F)",
    "both": "ebi:unpredictable(G), ebi:unpredictable(F)",
    "part": "ebi:unpredictable(G) andalso F",
    "whole": "ebi:unpredictable(G andalso F)",
    "either": "ebi:unpredictable(G orelse F)",
    "negated": "ebi:unpredictable(not G)",
    "dispatch": "G, F",
}


def guarded():
    exports = [key + "/3" for key in GUARDS if key != "dispatch"]
    source = f"-module(gates).\n-export([{', '.join(exports)}, via/3]).\n"
    for name, guard in GUARDS.items():
        source += f"""
-spec {name}(boolean(), boolean(), slice(u32())) -> u32().
{name}(G, F, A) ->
    case ebi_slice:length(A) > 4 of
        true -> if {guard} -> {{ok, X}} = ebi_slice:at(A, 1), X;
                   true -> {{ok, X}} = ebi_slice:at(A, 4), X end;
        false -> case F of true -> 0; false -> 1 end
    end.
"""
    return source + """
-spec via(boolean(), boolean(), slice(u32())) -> u32().
via(G, F, A) -> dispatch(ebi:unpredictable(G), F, A).
"""


def check_guards(cxx, folder, marked, direct):
    so = folder / "gates.so"
    run(cxx, "-shared", folder / "gates.o", "-o", so)
    image = c.CDLL(str(so))
    ir = (folder / "gates.ll").read_text()
    data = (c.c_uint32 * 5)(17, 11, 33, 24, 89)
    for name in GUARDS:
        caller = "via" if name == "dispatch" else name
        body = function_ir(ir, f"ebi_5_gates_{name if direct else caller}_3")
        converted = marked and name in ("whole", "either", "negated")
        check(body.count("load i32,") == (1 if converted else 2), body)
        fn = getattr(image, f"ebi_5_gates_{caller}_3")
        fn.argtypes = [c.POINTER(c.c_uint32), c.c_uint8, c.c_uint8, c.POINTER(c.c_uint32), c.c_uint64]
        for g in (0, 1):
            for f in (0, 1):
                match = {"negated": not g, "either": g or f}.get(name, g and f)
                out = c.c_uint32(0)
                check(fn(c.byref(out), g, f, data, 5) == 0 and
                      out.value == data[1 if match else 4], (name, g, f, out.value))


def execute(cxx, folder):
    so = folder / "markers.so"
    run(cxx, "-shared", folder / "markers.o", "-o", so)
    image = c.CDLL(str(so))
    data = (c.c_uint32 * 5)(99, 0xabcdef, 23, 57, 0xdeadbeef)
    for name in ("via_if", "via_guard", "via_field", "propagated", "second", "alias"):
        fn = getattr(image, "ebi_7_markers_" + name + "_2")
        fn.argtypes = [c.POINTER(c.c_uint32), c.c_uint8, c.POINTER(c.c_uint32), c.c_uint64]
        for n in (0, 4, 5):
            for flag in (0, 1, 2, 255):
                out = c.c_uint32(0xffffffff)
                status = fn(c.byref(out), flag, data, n)
                if flag > 1:
                    check(status == 2 and out.value == 0xffffffff, (name, n, flag))
                else:
                    expected = data[1 if flag else 4] if n == 5 else 1 - flag
                    check(not status and out.value == expected, (name, n, flag, status))
    for d in (0, 1, 4):
        out = c.c_uint32(0xffffffff)
        result = image.ebi_7_markers_checked_2(c.byref(out), d, 11)
        check((result, out.value) == ((1, 0xffffffff) if not d else (0, 7 if d > 1 else 11)), d)
        out = c.c_uint32(0xffffffff)
        result = image.ebi_7_markers_fail_2(c.byref(out), d, 11)
        check((result, out.value) == ((1, 0xffffffff) if not d else (0, 7 if d > 1 else 11)), d)
        for keep in (0, 1):
            out = c.c_uint32(0xffffffff)
            status = image.ebi_7_markers_cleanup_2(c.byref(out), d, keep)
            expected = (0, 7 if d > 1 else 11) if d else (1, 0xffffffff)
            check((status, out.value) == (expected if keep else (2, 0xffffffff)), (d, keep))
    twins = image.ebi_7_markers_twins_3
    twins.argtypes = [c.POINTER(c.c_uint32), c.c_uint8, c.c_uint8, c.POINTER(c.c_uint32), c.c_uint64]
    for gate in (0, 1):
        for flag in (0, 1):
            out = c.c_uint32(0xffffffff)
            status = twins(c.byref(out), gate, flag, data, 5)
            check(not status and out.value == data[1 if flag else 4], (gate, flag))
    one = c.c_uint8()
    check(image.ebi_7_markers_literal_0(c.byref(one)) == 0 and one.value == 1, one.value)


def stereo(cxx, folder, marked, direct):
    ir = (folder / "stereo.ll").read_text()
    body = function_ir(ir, "ebi_6_stereo_read_6")
    # With no inlining the projections stay inside a separate helper.
    check(("xor i8 " in ir) == (marked and not direct), ir)
    check(("call fastcc void @ebi_6_stereo_channel_5" in body) == direct, body)
    if not direct:
        check(body.count("load i32,") == (1 if marked else 2), body)
    image = folder / "stereo.so"
    run(cxx, "-shared", folder / "stereo.o", "-o", image)
    read = c.CDLL(str(image)).ebi_6_stereo_read_6
    ptr = c.POINTER(c.c_uint32)
    read.argtypes = [ptr, c.c_uint32, *([c.c_uint16] * 4), ptr, c.c_uint64]
    data = (c.c_uint32 * 5)(0, 0x8050, 11, 12, 0xc0010001)
    for phase, mode, n in product((0, 0x7fffffff, 0x80000000, 0xffffffff), range(5), (0, 4, 5)):
        for left, right, mono in ((0, 0, 0), (0, 8, 65535), (11, 12, 13)):
            high = phase >= 1 << 31
            if mode in (1, 3):
                wanted = data[1 if high == (mode == 1) else 4] if n == 5 else 0
            else:
                fallback = mono if mode == 2 else left or right
                first = high if mode == 2 or left else not high
                wanted = data[1 if first else 4] if n == 5 and fallback else fallback
            out = c.c_uint32(0xffffffff)
            status = read(c.byref(out), phase, mode, left, right, mono, data if n else None, n)
            check((status, out.value) == (0, wanted), (phase, mode, n, status, out.value, wanted))
    out = c.c_uint32(9)
    check(read(c.byref(out), 0, 1, 1, 1, 1, None, 5) == 2 and out.value == 9, "null frame")


def tracks(cxx, folder, marked):
    class Sample(c.Structure):
        _fields_ = [("left", c.c_uint32), ("mid", c.c_uint16), ("right", c.c_uint32)]

    ir = (folder / "tracks.ll").read_text()
    for name, widths in [("track_3", [32, 16, 32]), ("order_2", [16, 16])]:
        body = function_ir(ir, "ebi_6_tracks_" + name)
        loads = [int(width) for width in re.findall(r"load i(\d+), ptr ", body)]
        check(loads == widths if marked else len(loads) == 2 * len(widths), body)
    checked = function_ir(ir, "ebi_6_tracks_checked_3")
    check(checked.count("load i16,") == 4 and "udiv i16 " in checked, checked)
    so = folder / "tracks.so"
    run(cxx, "-shared", folder / "tracks.o", "-o", so)
    image = c.CDLL(str(so))
    track, order = image.ebi_6_tracks_track_3, image.ebi_6_tracks_order_2
    div = image.ebi_6_tracks_checked_3
    head = [c.c_void_p, c.c_uint8, c.c_void_p, c.c_uint64]
    track.argtypes = head + [c.c_void_p, c.c_uint64]
    order.argtypes = head
    div.argtypes = head + [c.c_uint16]
    a = (c.c_uint32 * 6)(0xf0000000, 9, 99, 1, 2, 0x80000123)
    b = (c.c_uint16 * 6)(7, 65530, 19, 21, 23, 99)
    for flag, n in product((0, 1), (0, 5, 6)):
        for m in (0, 4, 5):
            out = Sample()
            expected = (a[1], b[3], a[2]) if flag else (a[0], b[2], a[5])
            status = track(c.byref(out), flag, a if n else None, n, b if m else None, m)
            check(not status and (out.left, out.mid, out.right) ==
                  (expected if n == 6 and m == 5 else (7, 9, 11)), (n, m, flag))
        row = (c.c_uint16 * 3)()
        expected = [b[1], b[1], b[2]] if flag else [b[0], b[5], b[5]]
        check(not order(row, flag, b, n) and row[:] ==
              (expected if n == 6 else [7, 9, 11]), (n, flag))
        for d in (0, 3):
            result = (c.c_uint16 * 2)(13, 17)
            status = div(result, flag, b, n, d)
            expected = ((0, [7, 11]) if n < 5 else (0, [b[0], b[2]]) if not flag
                        else (0, [b[1] // d, b[4]]) if d else (1, [13, 17]))
            check((status, result[:]) == expected, (n, flag, d))


def retained(cxx, folder, active):
    from record_reuse_machine import SENTINEL, probes

    ir = (folder / "rolling.ll").read_text()
    body = function_ir(ir, "ebi_7_rolling_remember_5")
    # The peel combines reads with carried values. The body has only scalar joins.
    rows = (re.search(r"select i1 (%[^,]+), i64 %", line) for line in body.splitlines())
    groups = [(len(list(group)), key) for key, group in
              groupby(row and row[1] for row in rows) if key]
    large = sorted((n, key) for n, key in groups if n >= 6)
    check([n for n, _ in large] == ([6, 12] if active else []), body)
    check(not any(f"br i1 {key}," in body for _, key in large), body)
    if active:
        reads = re.findall(r"(%[\w.-]+) = select i1 " + re.escape(large[1][1]) +
                           r", ptr .*\n  %[^ ]+ = load i64, ptr \1,", body)
        check(len(reads) == 6, body)
    so = folder / "rolling.so"
    run(cxx, "-shared", folder / "rolling.o", "-o", so)
    previous = c.CDLL(str(so)).ebi_7_rolling_previous_4
    word = c.c_uint64
    previous.argtypes = [c.POINTER(word), c.c_uint8, c.POINTER(word), word, word]

    def case(n, initial, keys, values, expected):
        src, out = (word * 6)(*initial), (word * 12)(*([SENTINEL] * 12))
        status = previous(out, n, src, keys, values)
        wanted = (-1, [SENTINEL] * 12) if expected is None else (0, expected)
        check(src[:] == initial and (status, out[:]) == wanted, (n, initial, keys, status, out[:]))

    for path, _, _, _, args, expected in probes():
        initial = args[:6]
        case(1, initial, *args[6:], None if path == "full" else initial + expected)
        if path == "full":
            case(2, initial, 0x0520, 0x3151, None)  # hit first, then fail
    state = before = [0] * 6
    keys = 0x0003030000030300
    for n in range(9):
        case(n, [0] * 6, keys, 0x1817161514131211, before + state)
        before, state = state, state.copy()
        k = keys >> (8 * n) & 255
        at = 3 if k else 0
        state[at:at + 3] = [191 if k else 128, k, 17 + n]


def signature(folder, name, objdump):
    abi = json.loads((folder / f"{name}.abi.json").read_text())
    before = (folder / f"{name}.before.ll").read_text()
    # Compare every definition, call, access and status in unoptimized IR,
    # including private signatures. Only the decision token may differ.
    plain = re.sub(r", !ebi\.unpredictable !\d+", "", before)
    plain = re.sub(r"^!\d+ = distinct !\{\}$", "", plain, flags=re.M)
    symbols = run(objdump, "--syms", folder / f"{name}.o").splitlines()
    external = {line.split()[-1] for line in symbols if " g " in line or "*UND*" in line}
    contract = {k: abi[k] for k in ("calling_convention", "data_layout", "atoms", "entries")}
    return contract, plain.strip(), external


def verify(ebi, cxx, objdump, root):
    root.mkdir()
    diagnostics(ebi, root)
    indirect(ebi, root)
    batches = batches_source(root, "direct")
    rolling = (batches.read_text().split("-spec alternate(")[0]
               .replace("module(batches)", "module(rolling)").replace(", alternate/5, caught/4", ""))
    fixture = (SRC / "markers.ebi").read_text()
    for direct in (True, False):
        args = ["-O3", "--emit-llvm"] + (["--no-inline"] if direct else [])
        for name, data in (("markers", fixture), ("batches", batches.read_text()),
                           ("rolling", rolling), ("tracks", (SRC / "tracks.ebi").read_text()),
                           ("stereo", (SRC / "stereo.ebi").read_text()), ("gates", guarded())):
            path = root / f"{name}.ebi"
            pair = []
            for version in ("plain", "marked"):
                folder = root / f"{version}-{direct}"
                path.write_text(data if version == "marked" else data.replace("ebi:unpredictable(", "("))
                run(ebi, "build", path, *args, "-o", folder)
                pair.append(signature(folder, name, objdump))
                before = (folder / f"{name}.before.ll").read_text()
                check(("!ebi.unpredictable" in before) == (version == "marked"), (name, version))
                check("!ebi.copy" not in (folder / f"{name}.ll").read_text(), name)
                if name == "tracks":
                    tracks(cxx, folder, version == "marked")
                elif name == "rolling":
                    retained(cxx, folder, version == "marked" and not direct)
                elif name == "stereo":
                    stereo(cxx, folder, version == "marked", direct)
                elif name == "gates":
                    check_guards(cxx, folder, version == "marked", direct)
                elif name == "markers":
                    execute(cxx, folder)
                    ir = (folder / "markers.ll").read_text()
                    callees = ["private"] if direct else ["propagated", "second"]
                    field = function_ir(before, "ebi_7_markers_via_field_2")
                    check(field.count("!ebi.unpredictable") == int(version == "marked"), field)
                    for fn in ["via_guard", "via_if", "via_field", "alias", *callees]:
                        body = function_ir(ir, "ebi_7_markers_" + fn + "_2")
                        converted = version == "marked" and fn != "alias"
                        check(body.count("load i32,") == (1 if converted else 2), body)
                    twins = function_ir(ir, "ebi_7_markers_twins_3")
                    check(twins.count("load i32,") == (3 if version == "marked" else 4), twins)
                    check(before.count("call i32 @ebi_7_markers_decide_1(") == 1, name)
                else:
                    check("ebi_7_batches_replace_group_3.local." in before, name)
            check(pair[0] == pair[1], ("unexpected ABI or evaluation change", name, direct))

    # A second, unmarked direct caller rules out private dispatch even after inlining.
    path = root / "rolling.ebi"
    path.write_text(rolling.replace("-export([", "-export([via/3, ") + """
-spec via(#table{}, boolean(), #group{}) -> #table{}.
via(T, B, G) -> replace_group(T, B, G).
""")
    run(ebi, "build", path, "-O3", "--emit-llvm", "-o", root / "extra")
    retained(cxx, root / "extra", False)

    # All direct incoming uses must agree, and only the bound Boolean
    # parameter can dispatch. A public entry has unknown external users.
    private = fixture[fixture.index("private(B, A) ->"):fixture.index("-spec propagated")]
    rebound = private.replace(" ->\n", " ->\n    R = B,\n", 1).replace("case B of", "case R of")
    for kind, data in {
        "mixed": fixture.replace("private(ebi:unpredictable(B), A)", "private(B, A)", 1),
        "external": fixture.replace("-export([", "-export([private/2, "),
        "rebound": fixture.replace(private, rebound),
    }.items():
        path = root / "markers.ebi"
        path.write_text(data)
        run(ebi, "build", path, "-O3", "--no-inline", "--emit-llvm", "-o", root / kind)
        for suffix in ("before.ll", "ll"):
            ir = (root / kind / ("markers." + suffix)).read_text()
            body = function_ir(ir, "ebi_7_markers_private_2")
            check("!ebi.unpredictable" not in body and body.count("load i32,") == 2, (kind, body))
