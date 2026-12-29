"""Record lowering, native ABI layouts and proof queries."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from textwrap import dedent

from frontend_cases import proof_enabled, run_scalar, runtime_function

EBI = str(Path(sys.argv[1]).resolve())


def compile_source(module, text, action="check", *, error=None, line=None, proof=False, args=()):
    src = root / f"{module}.ebi"
    src.write_text(f"-module({module}).\n" + dedent(text).strip() + "\n")
    command = [EBI, action, src.name, *args]
    if action == "check":
        command.extend(("--dump-core", "--dump-runtime"))
    if action == "build":
        command.extend(("-o", "out"))
    env = dict(os.environ)
    if not proof:
        env["EBI_ROCQ"] = str(root / "missing-rocq")
    p = subprocess.run(command, env=env, cwd=root, text=True, capture_output=True, timeout=300)
    if p.returncode != (1 if error else 0):
        raise AssertionError(f"{src.read_text()}\nexpected {error or 'success'}\n{p.stdout}\n{p.stderr}")
    if error:
        position = rf"{re.escape(src.name)}:{line or '[0-9]+'}:[0-9]+: error: "
        if not re.search(position + error, p.stderr):
            raise AssertionError(f"expected {position}{error}\n{p.stderr}")
        for suffix in (".o", ".abi.json"):
            assert not (root / "out" / (module + suffix)).exists(), p.stderr
    return p.stdout


def main_body(module, source):
    return runtime_function(compile_source(module, source), f"{module}:main/0")


def layout_fields(module, source, expected, *, proof=False):
    dump = compile_source(module, source, proof=proof)
    body = runtime_function(dump, f"{module}:main/0")
    actual = [int(v) for v in re.findall(r"arg\[\d+\] int (\d+) ::", body)]
    assert actual == expected, body
    return dump


with TemporaryDirectory(prefix="ebi-records-") as path:
    root = Path(path)
    order = """
        -export([value/1,main/0]).
        -record(order, {id :: u64(), price :: u64(), quantity :: u32(),
                        flags = 0 :: u16(), side :: u8()}).
        -layout(order, native).
        -spec value(borrow(#order{})) -> u128().
        value(#order{quantity=Q,price=P}) -> P*Q.
        -spec main() -> tuple().
        main() ->
            O = #order{quantity=4,id=7,price=125,side=1},
            O2 = O#order{quantity=5},
            {O,value(O),value(O2),O2#order.flags,#order.side,
             ebi:sizeof(#order{}),ebi:alignof(#order{}),ebi:offsetof(#order{},side)}.
    """
    body = main_body("order", order)
    assert "tuple :: {{order, 7, 125, 4, 0, 1}, ebi:u128(), ebi:u128(), 0, 6, 24, 8, 22}" in body, body
    assert "tuple #order :: {order, 7, 125, 5, 0, 1}" in body, body
    compile_source("order", order, "build", error="E_LLVM_UNSUPPORTED")
    # Only the record-valued argument has a fixed native layout. Exercise the
    # original value/1 separately from main/0's heterogeneous result tuple.
    native = order.split("-spec main", 1)[0].replace(",main/0", "")
    compile_source("orders", native, "build")
    run_scalar(root, ["out/orders.o"], """
        #include <cstdint>
        #include <initializer_list>
        #include <cstddef>
        struct Order {
            uint64_t id, price;
            uint32_t quantity;
            uint16_t flags;
            uint8_t side;
        };
        static_assert(sizeof(Order) == 24 && alignof(Order) == 8 && offsetof(Order, side) == 22);
        extern "C" int ebi_6_orders_value_1(unsigned __int128*, const Order*);
        int main() {
            for (Order o : {Order{7,125,4,0,1}, Order{7,125,5,0,1},
                            Order{7,UINT64_MAX,UINT32_MAX,0,1}}) {
                unsigned __int128 result = 0;
                if (ebi_6_orders_value_1(&result, &o) ||
                    result != static_cast<unsigned __int128>(o.price) * o.quantity) return 1;
            }
        }
    """)
    # A valid fixed-layout entry does not grant the neighboring tuple an ABI.
    requirement = "-check({value/1,[native,zero_alloc]}).\n"
    compile_source("native_order", requirement + order, "build", error="E_LLVM_UNSUPPORTED",
                   line=11)
    compile_source("tuple_order", "-check({main/0,[native]}).\n" + order,
                   "build", error="E_TARGET_CAPABILITY", line=2)
    compile_source("native_order", requirement + native, "build")
    contract, = json.loads((root / "out/native_order.abi.json").read_text())["entry_contracts"]
    assert contract["function"] == "native_order:value/1" and contract["gc_heap_words"] == 0
    assert set(contract["requirements"]) == {"native", "zero_alloc"}
    body = main_body("record_order", """
        -export([main/0]).
        -record(rec, {left :: integer(), right :: integer()}).
        -spec take() -> integer().
        take() -> receive X when is_integer(X) -> X end.
        -spec original() -> #rec{}.
        original() -> #rec{left=take(),right=take()}.
        -spec main() -> tuple().
        main() ->
            self() ! 1, self() ! 2, self() ! 3,
            self() ! 4, self() ! 5, self() ! 6,
            _EbiRecord1 = 123,
            R = #rec{right=take(),left=take()},
            U = (original())#rec{left=take()},
            {R,U,take(),_EbiRecord1}.
    """)
    assert re.findall(r"call (\w+) -> record_order:", body) == [
        "take", "take", "original", "take", "take"], body
    assert "arg[1] var _EbiRecord3" in body and "arg[2] var _EbiRecord2" in body, body
    assert "arg[3] var _EbiRecord1 :: 123" in body, body
    body = main_body("nested", """
        -export([main/0]).
        -spec main() -> tuple().
        main() ->
            X = #container{pair=#inner{a=2}},
            #container{pair=#inner{a=A}} = X,
            {X,A,X#container.pair#inner.b,#inner.a}.
        -record(container, {pair :: #inner{}}).
        -record(inner, {a :: byte(), b = ok :: ok}).
    """)
    assert "tuple :: {{container, {inner, 2, ok}}, 2, ok, 2}" in body, body
    layout_fields("refinements", """
        -export([main/0]).
        -record(r, {tag :: u8(), value :: u32()}).
        -layout(r, native).
        -type small() :: #r{tag :: 1, value :: 0..7}.
        -type compact() :: small().
        -layout(compact, packed).
        -type optional() :: none | compact().
        -layout(optional, native).
        -spec main() -> tuple().
        main() ->
            {ebi:sizeof(small()),ebi:alignof(small()),ebi:offsetof(small(),value),
             ebi:sizeof(compact()),ebi:offsetof(compact(),value),
             ebi:sizeof(optional()),ebi:alignof(optional()),ebi:offsetof(optional(),payload)}.
    """, [8, 4, 4, 5, 1, 6, 1, 1])
    body = main_body("reordered_float", """
        -export([main/0]).
        -record(pair,{a :: f32(), b :: f32()}).
        -spec main() -> #pair{}.
        main() -> #pair{b=16777217.0,a=2.0}.
    """)
    assert re.findall(r"float (\d+) :: ebi:f32", body) == ["16777216", "2"], body
    assert "arg[1] var _EbiRecord2" in body and "arg[2] var _EbiRecord1" in body, body
    layout_fields("alias_chain", """
        -export([main/0]).
        -type aligned(A) :: A.
        -layout(aligned/1,{align,32}).
        -type nested(A) :: aligned(A).
        -record(pair,{x :: u8(),y :: u32()}).
        -spec main() -> tuple().
        main() ->
            {ebi:sizeof(aligned(u8())),ebi:sizeof(nested(u8())),ebi:sizeof(nested(#pair{})),
             ebi:alignof(nested(#pair{})),ebi:offsetof(nested(#pair{}),y)}.
    """, [32, 32, 32, 32, 4])
    shapes = """
        -export([main/0]).
        -record(point,{x :: f32(),y :: f32()}).
        -layout(point, native).
        -layout(pair/2,c).
        -type pair(A,B) :: {A,B}.
        -layout(padded,{align,32}).
        -type padded() :: {u8(),u64(),f32()}.
        -layout(packed,packed).
        -type packed() :: {u8(),u64(),f32()}.
        -layout(wrapper,transparent).
        -type wrapper() :: {u16()}.
        -layout(opt/1,native).
        -type opt(A) :: none | {some,A}.
        -spec main() -> tuple().
        main() ->
            {ebi:sizeof(#point{}),ebi:offsetof(#point{},y),
             ebi:sizeof(pair(u8(),u128())),ebi:alignof(pair(u8(),u128())),ebi:offsetof(pair(u8(),u128()),2),
             ebi:sizeof(padded()),ebi:alignof(padded()),ebi:offsetof(padded(),3),
             ebi:sizeof(packed()),ebi:alignof(packed()),ebi:offsetof(packed(),2),
             ebi:sizeof(wrapper()),ebi:alignof(wrapper()),ebi:sizeof(opt(u32())),
             ebi:sizeof(array(4,packed())),ebi:sizeof({wrapper(),packed()}),
             ebi:sizeof(array(0,u32()))}.
    """
    dump = layout_fields("layouts", shapes, [8, 4, 32, 16, 16, 32, 32, 16, 13, 1, 1, 2, 2, 8, 52, 16, 0])
    for item in ["layout layouts:pair/2 c", "layout layouts:#point native",
                 "ebi:sizeof(packed()) = 13 observable", "ebi:alignof(padded()) = 32 observable"]:
        if item not in dump:
            raise AssertionError(f"missing {item} in layout dump\n{dump}")

    for source, category in [
        ("-record(r,{x,x}).", "E_RECORD_FIELD"),
        ("-record(r,{x}).\nf() -> #r{x=1,x=2}.", "E_RECORD_FIELD"),
        ("-record(r,{x}).\nf() -> #r{y=1}.", "E_RECORD_FIELD"),
        ("-record(r,{x}).\nf() -> #r.y.", "E_RECORD_FIELD"),
        ("-record(r,{x}).\nf(#r{y=Y}) -> Y.", "E_RECORD_FIELD"),
        ("-record(r,{x :: byte()}).\nf() -> #r{x=256}, ok.", "type mismatch"),
        ("-record(r,{x :: byte()}).\nf() -> #r{}, ok.", "type mismatch"),
        ("-record(r,{x :: byte()}).\nf() -> (wrong)#r.x.", "type mismatch"),
        ("-record(r,{x :: byte()}).\nf() -> (wrong)#r{x=0}.", "type mismatch"),
        ("-record(r,{x :: #r{}}).", "E_LAYOUT_CYCLE"),
        ("-inductive([tree/1]).\n-type tree(A) :: {leaf,A} | {node,tree(A),tree(A)}.\n"
         "-layout(tree/1,native).", "E_LAYOUT_CYCLE"),
        ("-record(r,{x = 256 :: u8()}).", "E_RECORD_DEFAULT"),
        ("-record(r,{x = X}).\nf(X) -> #r{}.", "E_RECORD_DEFAULT"),
        ("-record(r,{x = #r{}}).\nf() -> #r{}.", "E_RECORD_DEFAULT"),
        ("f() -> #missing{}.", "E_RECORD"),
        ("-type p() :: {u8(),u8()}.\n-layout(p,transparent).", "E_LAYOUT"),
        ("-type p() :: {u8()}.\n-layout(p,{align,0}).", "E_LAYOUT_ALIGN"),
        ("-type p() :: {u8()}.\n-layout(p,{align,3}).", "E_LAYOUT_ALIGN"),
        ("-type p() :: {u8()}.\n-layout(p,unknown).", "E_LAYOUT_MODE"),
        ("-layout(missing/0,native).", "E_LAYOUT_TARGET"),
        ("-type p() :: {u8()}.\n-record(p,{x :: u8()}).\n-layout(p,native).", "E_LAYOUT_TARGET"),
        ("-type p() :: {u8()}.\n-layout(p,c).\n-layout(p/0,native).", "E_LAYOUT_TARGET"),
        ("-type p() :: {integer()}.\n-layout(p,c).", "E_LAYOUT"),
        ("-record(p,{x :: u8()}).\nf() -> ebi:offsetof(#p{},missing).", "E_LAYOUT_FIELD"),
        ("f() -> ebi:sizeof(array(18446744073709551616,u8())).", "E_LAYOUT"),
        ("f() -> ebi:sizeof(array(18446744073709551616,{})).", "E_LAYOUT"),
    ]:
        compile_source("bad", source, "build", error=category)
    proof = """
        -type header() :: {u32(),u32(),u64()}.
        -layout(header,native).
        -proof([header_size/0]).
        -spec header_size() -> ebi:eq(ebi:sizeof(header()),16).
        header_size() -> ebi:refl().
    """
    if proof_enabled():
        dump = compile_source("proof", proof, proof=True)
        if "ebi:sizeof(header()) = 16 type" not in dump:
            raise AssertionError(dump)
        compile_source("bad", proof.replace("()),16", "()),15"), "build",
                       error="E_REFL", line=6, proof=True)
        print("PASS 2 Rocq checks for header layout")
    enum = """
        -inductive([maybe/1]).
        -type maybe(A) :: none | {some,A}.
        -layout(maybe/1,native).
        -type compact(A) :: maybe(A).
        -layout(compact/1,packed).
        -export([main/0]).
        -spec main() -> tuple().
        main() ->
            {ebi:sizeof(maybe(u32())),ebi:alignof(maybe(u32())),ebi:offsetof(maybe(u32()),payload),
             ebi:sizeof(maybe(u64())),ebi:sizeof(compact(u32()))}.
    """
    if proof_enabled():
        dump = layout_fields("enums", enum, [8, 4, 4, 16, 5], proof=True)
        assert "verified family enums:maybe/1" in dump
    compile_source("unsupported", enum.replace("{some,A}", "{some,fun(() -> A)}")
                   .split("-layout", 1)[0], error="E_ROCQ_UNSUPPORTED", line=3)
    layout_fields("enums", enum.replace("-inductive([maybe/1]).", ""), [8, 4, 4, 16, 5])

print("Record construction, native ABI and layout queries passed")
