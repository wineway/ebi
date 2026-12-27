#!/usr/bin/env python3
"""C03, D12, D13 and PH10. Check exclusive byte views in the Ebi frontend."""

import argparse
import re
from textwrap import dedent

from frontend_cases import Suite, artifacts, call_targets, executable, require


EDITOR = """-module(editor).
-export_ebi([paint/2,both/2,observe/2]).
-spec paint(borrow_mut(slice(u8())),u8()) -> ok | {error,bounds}.
paint(S,X) -> ebi_slice:put(S,0,X).
-spec both(borrow_mut(slice(2,u8())),borrow_mut(slice(2,u8()))) -> ok.
both(L,R) -> ok=ebi_slice:put(L,1,11), ok=ebi_slice:put(R,0,22), ok.
-spec observe(borrow_mut(slice(2,u8())),slice(2,u8())) -> u8().
observe(L,R) -> ok=ebi_slice:put(L,0,11), ebi_slice:get(R,0).
"""


def program(body):
    return "-module(views).\n" + dedent(body).strip() + "\n"


def check(s, body, *, status=0):
    source = program(body)
    s.input("views.ebi", source)
    files = ["views.ebi"]
    if "editor:" in source:
        s.input("editor.ebi", EDITOR)
        files.append("editor.ebi")
    result = s.run(s.ebi, "check", *files, "--dump-core", "--dump-runtime", status=status)
    require(not artifacts(s.work) and "  rocq " not in result, result)
    return result


def accept(s, name, body, *, calls=(), facts=(), loans=()):
    with s.case(name, "accepted exclusive byte loans"):
        dump = check(s, body)
        core, _, runtime = dump.partition("runtime-core entry=views ")
        require(runtime, dump)
        for op in set(re.findall(r"\b(ebi_slice:\w+)\(", body)):
            require(f" call {op} " in runtime, (op, runtime))
        for fact in facts:
            require(fact in core, (fact, core))
        if loans:
            origins = re.findall(
                r"BorrowMut resource=(\d+) value=\d+ loan=(\d+) ebi_slice:checked_sub_mut at", core)
            require(tuple(int(owner) for owner, _ in origins) == loans, origins)
            require(len({loan for _, loan in origins}) == len(loans), origins)
        if calls:
            actual = call_targets(dump, "views:main/0")
            require(actual == list(calls), (name, actual, calls))


def reject(s, name, body, code="E_BORROW_CONFLICT", *, site=None, detail=None):
    codes = (code,) if isinstance(code, str) else code
    with s.case(name, list(codes)):
        error = check(s, body, status=1)
        require("runtime-core entry=" not in error, error)
        position = r"\d+"
        if site:
            source = program(body)
            require(site in source, site)
            position = str(source.count("\n", 0, source.rindex(site)) + 1)
        require(any(re.search(rf"views\.ebi:{position}:\d+: error: " + re.escape(c), error)
                    for c in codes), error)
        if detail:
            require(detail in error, error)


def owners(s):
    accept(s, "alias_and_last_use", """
        -export([main/0]).
        -spec main() -> {u8(),binary()}.
        main() ->
            {ok,B}=ebi_mem:alloc(6), Alias=B,
            {ok,S}=ebi_slice:checked_sub_mut(Alias,1,3), T=S,
            ok=ebi_slice:put(T,1,255),
            X=ebi_slice:get(S,1),
            ok=ebi_mem:write(B,2,<<8>>),
            {X,ebi_mem:freeze(Alias)}.
    """, calls=("ebi_mem:alloc", "ebi_slice:checked_sub_mut", "ebi_slice:put",
                "ebi_slice:get", "ebi_mem:write", "ebi_mem:freeze"),
           loans=(1,), facts=("{ok, ebi:slice(3, ebi:u8())} | {error, bounds}",
                             "ok | {error, bounds}", "Move resource=1"))

    accept(s, "adjacent_loans", """
        -export([main/0]).
        -spec main() -> u8().
        main() ->
            {ok,B}=ebi_mem:alloc(8), Alias=B,
            {ok,L}=ebi_slice:checked_sub_mut(B,0,2),
            {ok,R}=ebi_slice:checked_sub_mut(Alias,2,2),
            {ok,Read}=ebi_slice:checked_sub(B,4,2),
            {ok,_}=ebi_mem:read(B,6,2),
            ok=ebi_mem:write(B,6,<<7,8>>),
            ok=editor:both(L,R),
            ok=ebi_mem:write(B,0,<<1,2>>),
            ok=editor:paint(R,30),
            X=ebi_slice:get(Read,1),
            ebi_mem:free(B), X.
    """, calls=("ebi_mem:alloc", "ebi_slice:checked_sub_mut", "ebi_slice:checked_sub_mut",
                "ebi_slice:checked_sub", "ebi_mem:read", "ebi_mem:write", "editor:both/2",
                "ebi_mem:write", "editor:paint/2", "ebi_slice:get", "ebi_mem:free"),
           loans=(1, 1), facts=("parameter 1 explicit borrow_mut", "parameter 2 explicit borrow_mut"))

    accept(s, "independent_owners", """
        -spec f() -> u8().
        f() ->
            {ok,A}=heap:zalloc(2), {ok,B}=heap:zalloc(2),
            {ok,L}=ebi_slice:checked_sub_mut(A,0,2),
            {ok,R}=ebi_slice:checked_sub_mut(B,0,2),
            X=editor:observe(L,R),
            ok=editor:both(L,R), X.
    """, loans=(1, 2))
    accept(s, "dynamic_buffer_parameter", """
        -export_ebi([edit/5]).
        -spec edit(borrow_mut(buffer()),integer(),integer(),integer(),u8()) ->
            ok | {error,bounds}.
        edit(B,Offset,Count,I,X) ->
            case ebi_slice:checked_sub_mut(B,Offset,Count) of
                {ok,S} -> ebi_slice:put(S,I,X);
                {error,bounds} -> {error,bounds}
            end.
    """, facts=("parameter 1 explicit borrow_mut", "{ok, ebi:slice(ebi:u8())} | {error, bounds}"))
    accept(s, "private_fixed_parameter", """
        -spec paint(borrow_mut(slice(2,u8()))) -> ok | {error,bounds}.
        paint(S) -> ebi_slice:put(S,1,0).
        -spec run(borrow_mut(buffer())) -> u8().
        run(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,1,2),
            ok=paint(S), ebi_slice:get(S,1).
    """, facts=("parameter 1 explicit borrow_mut",))
    accept(s, "arena", """
        -ebi([arena]).
        -spec f() -> u8() | {error,atom()}.
        f() ->
            arena 8 of A ->
                {ok,B}=arena:zalloc(A,5),
                {ok,S}=ebi_slice:checked_sub_mut(B,2,2),
                ok=ebi_slice:put(S,0,6), ebi_slice:get(S,0)
            end.
    """)
    accept(s, "empty_and_boundary_indices", """
        -spec f() -> usize().
        f() ->
            {ok,B}=ebi_mem:alloc(4),
            {ok,S}=ebi_slice:checked_sub_mut(B,0,4),
            {ok,E}=ebi_slice:checked_sub_mut(B,4,0),
            {ok,Z}=ebi_slice:checked_sub_mut(B,2,0),
            {error,bounds}=ebi_slice:put(E,0,7),
            {error,bounds}=ebi_slice:put(S,-1,7),
            {error,bounds}=ebi_slice:put(S,18446744073709551616,7),
            ok=ebi_slice:put(S,2,7),
            ok=ebi_mem:write(B,0,<<1,2,3,4>>),
            ebi_slice:length(Z).
    """)
    accept(s, "dynamic_empty_range", """
        -spec f(unique(buffer()),usize()) -> usize().
        f(B,I) ->
            {ok,P}=ebi_slice:checked_sub_mut(B,1,4),
            {ok,E}=ebi_slice:checked_sub_mut(B,I,0),
            {error,bounds}=ebi_slice:put(E,0,8),
            {error,bounds}=ebi_slice:put(P,4,1),
            ok=ebi_slice:put(P,1,4), ebi_slice:length(E).
    """)


def children(s):
    accept(s, "mutable_child", """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,P}=ebi_slice:checked_sub_mut(B,1,5), Alias=P,
            {ok,Child}=ebi_slice:checked_sub_mut(Alias,1,2), T=Child,
            ok=ebi_slice:put(P,0,4),
            ok=ebi_slice:put(Child,1,7),
            X=ebi_slice:get(T,1),
            ok=ebi_slice:put(P,2,9), X.
    """)
    accept(s, "sibling_children", """
        -spec f(borrow_mut(slice(4,u8()))) -> u8().
        f(P) ->
            {ok,L}=ebi_slice:checked_sub_mut(P,0,2),
            {ok,R}=ebi_slice:checked_sub_mut(P,2,2),
            ok=editor:both(L,R), ebi_slice:get(P,1).
    """)
    accept(s, "overlapping_readers", """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,P}=ebi_slice:checked_sub_mut(B,2,4),
            R=ebi_slice:sub(P,1,2), Alias=R,
            {ok,T}=ebi_slice:checked_sub(P,2,2),
            ok=ebi_slice:put(P,0,3),
            X=ebi_slice:get(T,0), ebi_slice:get(Alias,1),
            ok=ebi_slice:put(P,2,6), X.
    """)
    accept(s, "narrow_parent_after_final_use", """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,P}=ebi_slice:checked_sub_mut(B,1,5),
            {ok,Child}=ebi_slice:checked_sub_mut(P,2,1),
            ok=ebi_mem:write(B,1,<<10,11>>),
            ok=ebi_slice:put(Child,0,4),
            ebi_slice:get(Child,0).
    """)
    for name, parameter in (("reader", "slice(4,u8())"), ("writer", "borrow_mut(slice(4,u8()))")):
        window = f"""
            -spec window({parameter}) -> slice(1,u8()).
            window(X) -> ebi_slice:sub(X,2,1).
            -spec f(unique(buffer())) -> u8().
            f(B) ->
                {{ok,P}}=ebi_slice:checked_sub_mut(B,1,4), R=window(P),
        """
        accept(s, f"{name}_returns_adjacent", window + """
                ok=ebi_slice:put(P,1,19), ebi_slice:get(R,0).
        """)
        reject(s, f"{name}_returns_overlap", window + """
                ok=ebi_slice:put(P,2,19), ebi_slice:get(R,0).
        """, site="ebi_slice:put(P")
        reject(s, f"{name}_returns_readonly", window + """
                ok=ebi_slice:put(R,0,19), ebi_slice:get(R,0).
        """, "E_SLICE_PERMISSION", site="ebi_slice:put(R")

    nested = """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,P}=ebi_slice:checked_sub_mut(B,1,4),
            {ok,C}=ebi_slice:checked_sub_mut(P,1,2),
            {ok,D}=ebi_slice:checked_sub_mut(C,1,1),
    """
    accept(s, "grandchild_restores_parent", nested + """
            ok=ebi_slice:put(P,0,9),
            ok=ebi_slice:put(C,0,8),
            ok=ebi_slice:put(D,0,7),
            ok=ebi_slice:put(P,2,6), ebi_slice:get(P,1).
    """)
    reject(s, "grandparent_overlap", nested + """
            ok=ebi_slice:put(P,2,9), ebi_slice:get(D,0).
    """, site="ebi_slice:put(P")


def paths(s):
    accept(s, "failed_check_has_no_loan", """
        -spec f(unique(buffer()),usize()) -> ok | {error,bounds}.
        f(B,I) ->
            R=ebi_slice:checked_sub_mut(B,I,1),
            case R of {ok,_} -> ok; {error,bounds} -> ebi_mem:free(B) end,
            case R of {ok,S} -> ebi_slice:put(S,0,9); {error,bounds} -> {error,bounds} end.
    """)
    accept(s, "cleanup_after_last_access", """
        -spec f(unique(buffer())) -> ok | {error,bounds}.
        f(B) ->
            try ebi_slice:checked_sub_mut(B,1,2) of
                {ok,S} -> ebi_slice:put(S,1,9);
                {error,bounds} -> {error,bounds}
            after ebi_mem:free(B)
            end.
    """)
    accept(s, "branch_local_end", """
        -spec f(unique(buffer()),boolean()) -> ok.
        f(B,Which) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,0,2),
            case Which of
                true -> ok=ebi_slice:put(S,0,2);
                false -> ok=ebi_mem:write(B,0,<<8>>)
            end,
            ebi_mem:free(B).
    """)
    accept(s, "yield_after_last_use", """
        -spec f(unique(buffer())) -> ok.
        f(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,1,2),
            ok=ebi_slice:put(S,0,3),
            erlang:yield(), ebi_mem:free(B).
    """)

    # The only continuing branch determines whether the tentative loan
    # conflicts with an earlier view. Exercise the owner and a reborrow.
    for name, setup, source, previous in (
        ("owner", "", "B", "P"),
        ("child", "{ok,C}=ebi_slice:checked_sub_mut(P,1,2),", "P", "C"),
    ):
        prelude = f"""
            -spec f(unique(buffer()),usize()) -> u8().
            f(B,I) ->
                {{ok,P}}=ebi_slice:checked_sub_mut(B,1,4), {setup}
                case ebi_slice:checked_sub_mut({source},I,1) of
        """
        accept(s, f"only_failure_continues_{name}", prelude + f"""
                    {{ok,_}} -> error(unexpected);
                    {{error,bounds}} -> ok
                end,
                ebi_slice:get({previous},0).
        """)
        reject(s, f"only_success_continues_{name}", prelude + f"""
                    {{ok,_}} -> ok;
                    {{error,bounds}} -> error(unexpected)
                end,
                ebi_slice:get({previous},0).
        """, site="case ebi_slice:checked_sub_mut")

    accept(s, "catch_restores_parent", """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,P}=ebi_slice:checked_sub_mut(B,1,4),
            try
                {ok,C}=ebi_slice:checked_sub_mut(P,1,2),
                ok=ebi_slice:put(C,1,4), error(bad)
            catch error:bad -> ebi_slice:get(P,1)
            end.
    """)
    accept(s, "catch_restores_grandparent", """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,P}=ebi_slice:checked_sub_mut(B,1,4),
            try
                {ok,C}=ebi_slice:checked_sub_mut(P,1,2),
                {ok,D}=ebi_slice:checked_sub_mut(C,1,1),
                ok=ebi_slice:put(D,0,4), error(bad)
            catch error:bad -> ok
            end,
            ok=ebi_slice:put(P,2,8), ebi_slice:get(P,2).
    """)
    def handler(offset):
        return f"""
            -spec f(unique(buffer())) -> u8().
            f(B) ->
                {{ok,P}}=ebi_slice:checked_sub_mut(B,1,4),
                {{ok,A}}=ebi_slice:checked_sub_mut(P,{offset},1),
                try
                    {{ok,C}}=ebi_slice:checked_sub_mut(P,1,2),
                    ok=ebi_slice:put(C,1,4), error(bad)
                catch error:bad -> ebi_slice:get(A,0)
                end.
        """

    accept(s, "catch_adjacent_sibling", handler(3))
    reject(s, "catch_overlapping_sibling", handler(2), site="{ok,C}")


def conflicts(s):
    # The writer remains live through the final alias. The allocation and the
    # competing operation use distinct names for the same underlying handle.
    for name, operation in (
        ("read_owner", "ebi_mem:read(B,3,1)"),
        ("write_owner", "ebi_mem:write(B,0,<<1,2>>)"),
        ("copy_source", "ebi_mem:copy(B,1,A,0,1)"),
        ("copy_destination", "ebi_mem:copy(A,0,B,2,1)"),
        ("free_owner", "ebi_mem:free(B)"),
        ("freeze_owner", "ebi_mem:freeze(B)"),
        ("transfer_owner", "relay(B)"),
        ("unknown_write", "ebi_mem:write(B,I,<<8>>)"),
        ("unknown_read", "ebi_mem:read(B,I,1)"),
        ("unknown_view", "{ok,T}=ebi_slice:checked_sub_mut(B,I,1), ebi_slice:put(T,0,1)"),
        ("two_writers", "{ok,T}=ebi_slice:checked_sub_mut(B,3,2), ebi_slice:put(T,0,8)"),
        ("new_reader", "{ok,T}=ebi_slice:checked_sub(B,3,2), ebi_slice:get(T,0)"),
    ):
        reject(s, name, f"""
            -spec relay(unique(buffer())) -> buffer().
            relay(B) -> B.
            -spec f(unique(buffer()),unique(buffer()),usize()) -> ok | {{error,bounds}}.
            f(B,A,I) ->
                Alias=B, {{ok,S}}=ebi_slice:checked_sub_mut(Alias,1,3), Last=S,
                {operation},
                ebi_slice:put(Last,2,9).
        """, site=operation, detail="view still in use")

    reject(s, "existing_reader", """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,R}=ebi_slice:checked_sub(B,0,2),
            {ok,W}=ebi_slice:checked_sub_mut(B,1,2),
            ok=ebi_slice:put(W,0,9), ebi_slice:get(R,1).
    """)
    reject(s, "empty_still_needs_owner", """
        -spec f(unique(buffer())) -> usize().
        f(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,0,0),
            ebi_mem:free(B), ebi_slice:length(S).
    """)
    for name, offset, count in (("unknown_start", "I", 1), ("unknown_length", 0, "I")):
        reject(s, name, f"""
            -spec f(unique(buffer()),usize()) -> usize().
            f(B,I) ->
                {{ok,S}}=ebi_slice:checked_sub_mut(B,{offset},{count}),
                ebi_mem:read(B,3,1), ebi_slice:length(S).
        """, site="ebi_mem:read")
    for name, child, access in (
        ("parent_write", "{ok,C}=ebi_slice:checked_sub_mut(P,1,2)", "ebi_slice:put(P,2,5)"),
        ("parent_read", "{ok,C}=ebi_slice:checked_sub_mut(P,1,2)", "ebi_slice:get(P,1)"),
        ("read_child", "C=ebi_slice:sub(P,1,2)", "ebi_slice:put(P,1,5)"),
        ("checked_reader", "{ok,C}=ebi_slice:checked_sub(P,1,2)", "ebi_slice:put(P,2,5)"),
        ("unknown_parent_index", "C=ebi_slice:sub(P,1,2)", "ebi_slice:put(P,I,5)"),
        ("absolute_child", "{ok,C}=ebi_slice:checked_sub_mut(P,1,2)", "ebi_mem:read(B,4,1)"),
    ):
        reject(s, name, f"""
            -spec f(unique(buffer()),usize()) -> u8().
            f(B,I) ->
                {{ok,P}}=ebi_slice:checked_sub_mut(B,3,4),
                {child}, Last=C,
                {access},
                ebi_slice:get(Last,0).
        """, site=access)
    for name, call in (("duplicate_writer", "editor:both(S,Alias)"),
                       ("same_call_reader", "editor:observe(S,Alias)")):
        reject(s, name, f"""
            -spec f(unique(buffer())) -> ok.
            f(B) ->
                {{ok,S}}=ebi_slice:checked_sub_mut(B,0,2), Alias=S,
                {call}, ok.
        """, site=call)
    reject(s, "pending_operand", """
        -spec last(borrow_mut(slice(u8())),ok) -> ok.
        last(S,_) -> ok=ebi_slice:put(S,0,5), ok.
        -spec f(unique(buffer())) -> ok.
        f(B) -> {ok,S}=ebi_slice:checked_sub_mut(B,1,1), last(S,ebi_mem:free(B)).
    """)
    for name, types, values in (
        ("first", "buffer(),borrow_mut(slice(4,u8()))", "B,S"),
        ("last", "borrow_mut(slice(4,u8())),buffer()", "S,B"),
    ):
        reject(s, f"owner_argument_{name}", f"""
            -spec use({types}) -> u8().
            use({values}) -> ebi_mem:read(B,1,1), ebi_slice:get(S,0).
            -spec f(unique(buffer())) -> u8().
            f(B) ->
                {{ok,S}}=ebi_slice:checked_sub_mut(B,1,4),
                use({values}).
        """, site="use(")
    reject(s, "tuple_alias", """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,1,4), Packed={payload,S},
            ebi_mem:free(B),
            {payload,T}=Packed, ebi_slice:get(T,0).
    """, site="ebi_mem:free")
    reject(s, "premature_cleanup", """
        -spec f(unique(buffer())) -> ok | {error,bounds}.
        f(B) ->
            R=try ebi_slice:checked_sub_mut(B,0,1) after ebi_mem:free(B) end,
            {ok,S}=R, ebi_slice:put(S,0,1).
    """)
    reject(s, "live_in_handler", """
        -spec f(unique(buffer())) -> ok | {error,bounds}.
        f(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,0,1),
            try ebi_mem:write(B,0,<<1>>), error(failed)
            catch error:failed -> ebi_slice:put(S,0,1) end.
    """)
    reject(s, "suspended", """
        -spec f(unique(buffer())) -> ok | {error,bounds}.
        f(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,0,1),
            erlang:yield(), ebi_slice:put(S,0,1).
    """, ("E_BORROW_CONFLICT", "E_SLICE_ESCAPE"), site="erlang:yield")
    reject(s, "suspended_indirectly", """
        -spec wait() -> boolean().
        wait() -> defer().
        -spec defer() -> boolean().
        defer() -> erlang:yield().
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,1,4),
            wait(), ebi_slice:get(S,1).
    """, site="wait()")
    reject(s, "receive_with_view", """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,1,4),
            receive msg -> ok after 0 -> ok end,
            ebi_slice:get(S,1).
    """, site="receive")
    reject(s, "suspended_read_child", """
        -spec f(unique(buffer())) -> u8().
        f(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,1,4), R=ebi_slice:sub(S,1,2),
            erlang:yield(), ebi_slice:get(R,0).
    """, site="erlang:yield")


def permissions(s):
    for name, source in (
        ("plain_parameter", "-spec f(slice(u8())) -> ok. f(S) -> ebi_slice:put(S,0,1), ok."),
        ("readonly_child", "-spec f(slice(u8())) -> ok. "
         "f(S) -> {ok,_}=ebi_slice:checked_sub_mut(S,0,1), ok."),
        ("plain_to_checked", "-spec f(slice(u8())) -> ok. f(S) -> editor:paint(S,7), ok."),
        ("wide_element", "-spec f(borrow_mut(slice(u16()))) -> ok. f(_) -> ok."),
        ("narrow_element", "-spec f(borrow_mut(slice(0..1))) -> ok. f(_) -> ok."),
        ("readonly_array", "-spec f(array(2,u8())) -> ok. "
         "f(A) -> {ok,_}=ebi_slice:checked_sub_mut(A,0,1), ok."),
    ):
        reject(s, name, source, "E_SLICE_PERMISSION")
    reject(s, "readonly_buffer", """
        -spec f(buffer()) -> ok.
        f(B) -> {ok,S}=ebi_slice:checked_sub_mut(B,0,1), ebi_slice:put(S,0,1), ok.
    """, "E_PERMISSION", detail="ebi_slice:checked_sub_mut")
    for name, op in (("write_readonly_view", "ebi_slice:put(R,1,2)"),
                     ("upgrade_readonly_view", "ebi_slice:checked_sub_mut(R,0,1)")):
        reject(s, name, f"""
            -spec f(unique(buffer())) -> ok.
            f(B) ->
                {{ok,R}}=ebi_slice:checked_sub(B,0,2),
                {op}, ok.
        """, "E_SLICE_PERMISSION", site=op)
    reject(s, "ordinary_export", """
        -export([f/1]).
        -spec f(borrow_mut(slice(u8()))) -> ok | {error,bounds}.
        f(S) -> ebi_slice:put(S,0,1).
    """, "E_EXPORT_RESOURCE")
    for name, read in (
        ("static_read", "T=ebi_slice:sub(S,0,1)"),
        ("checked_read", "{ok,T}=ebi_slice:checked_sub(S,0,1)"),
        ("readonly_identity", "T=pass(S)"),
    ):
        reject(s, name, f"""
            -spec pass(slice(u8())) -> slice(u8()).
            pass(X) -> X.
            -spec f(unique(buffer())) -> ok | {{error,bounds}}.
            f(B) ->
                {{ok,S}}=ebi_slice:checked_sub_mut(B,0,2),
                {read},
                ebi_slice:put(T,0,1).
        """, "E_SLICE_PERMISSION", site="ebi_slice:put(T")
    reject(s, "mixed_paths", """
        -spec f(unique(buffer()),boolean()) -> ok | {error,bounds}.
        f(B,Mutable) ->
            R=case Mutable of
                true -> ebi_slice:checked_sub_mut(B,0,1);
                false -> ebi_slice:checked_sub(B,0,1)
            end,
            {ok,S}=R, ebi_slice:put(S,0,2).
    """, "E_SLICE_PERMISSION")
    for name, args in (("negative_byte", "0,-1"), ("oversized_byte", "0,256"),
                       ("non_integer", "bad,7")):
        reject(s, name, f"""
            -spec f(borrow_mut(slice(u8()))) -> ok | {{error,bounds}}.
            f(S) -> ebi_slice:put(S,{args}).
        """, "type mismatch")
    reject(s, "wrong_length", """
        -spec f(unique(buffer())) -> ok.
        f(B) ->
            {ok,S}=ebi_slice:checked_sub_mut(B,0,1),
            {ok,T}=ebi_slice:checked_sub_mut(B,1,2),
            editor:both(S,T).
    """, "type mismatch", site="editor:both")


def escapes(s):
    reject(s, "return_parameter", """
        -spec f(borrow_mut(slice(u8()))) -> slice(u8()).
        f(S) -> Alias=S, Alias.
    """, "E_SLICE_ESCAPE")
    reject(s, "return_checked", """
        -export_ebi([f/1]).
        -spec f(borrow_mut(buffer())) -> {ok,slice(2,u8())} | {error,bounds}.
        f(B) -> ebi_slice:checked_sub_mut(B,1,2).
    """, "E_SLICE_ESCAPE")
    for name, result, operation in (
        ("hidden", "term()", "{ok,S}"),
        ("closure", "fun(() -> integer())", "fun() -> ebi_slice:length(S) end"),
        ("send", "ok", "self() ! {msg,S}, ok"),
        ("throw", "no_return()", "throw({error,S})"),
    ):
        reject(s, name, f"""
            -spec f(unique(buffer())) -> {result}.
            f(B) -> {{ok,S}}=ebi_slice:checked_sub_mut(B,0,1), {operation}.
        """, "E_SLICE_ESCAPE")
    reject(s, "arena_exit", """
        -ebi([arena]).
        -spec f() -> ok | {error,bounds}.
        f() ->
            R=arena 8 of A ->
                {ok,B}=arena:zalloc(A,3),
                ebi_slice:checked_sub_mut(B,0,2)
            end,
            {ok,S}=R, ebi_slice:put(S,0,1).
    """, ("E_BORROW_CONFLICT", "E_SLICE_ESCAPE"))


def initialization(s):
    accept(s, "initialized_window", """
        -spec f() -> u8().
        f() ->
            {ok,B}=heap:alloc(8), ok=ebi_mem:write(B,2,<<4,5>>),
            {ok,S}=ebi_slice:checked_sub_mut(B,2,2),
            ok=ebi_slice:put(S,0,9), ebi_slice:get(S,1).
    """)
    accept(s, "empty_uninitialized", """
        -spec f() -> usize().
        f() ->
            {ok,B}=heap:alloc(8), {ok,S}=ebi_slice:checked_sub_mut(B,8,0),
            ebi_slice:length(S).
    """)
    accept(s, "defer_unknown_initialization", """
        -spec f(usize()) -> u8().
        f(I) ->
            {ok,B}=heap:alloc(8), Alias=B,
            ok=ebi_mem:write(B,2,<<4,5>>),
            {ok,S}=ebi_slice:checked_sub_mut(Alias,I,2),
            ebi_slice:get(S,1).
    """)
    for name, start, count, gap in (("inside_gap", 1, 3, "[1, 2)"),
                                     ("trailing_gap", 2, 3, "[4, 5)")):
        reject(s, name, f"""
            -spec f() -> ok | {{error,bounds}}.
            f() ->
                {{ok,B}}=heap:alloc(8), Alias=B,
                ok=ebi_mem:write(B,2,<<4,5>>),
                {{ok,S}}=ebi_slice:checked_sub_mut(Alias,{start},{count}),
                ebi_slice:put(S,0,9).
        """, "E_UNINITIALIZED", site="ebi_slice:checked_sub_mut", detail=gap)
    reject(s, "arena_gap", """
        -ebi([arena]).
        -spec f() -> usize() | {error,atom()}.
        f() ->
            arena 4 of A ->
                {ok,B}=arena:alloc(A,4),
                {ok,S}=ebi_slice:checked_sub_mut(B,0,2),
                ebi_slice:length(S)
            end.
    """, "E_UNINITIALIZED", detail="[0, 2)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ebi", type=executable)
    args = parser.parse_args()
    args.suite = "mutable_slices"
    suite = Suite(args)
    suite.ebi = args.ebi
    for tool in ("EBI_ROCQ", "EBI_ROCQCHK"):
        suite.env[tool] = str(suite.output / "absent")
    for group in (owners, children, paths, conflicts, permissions, escapes, initialization):
        group(suite)
    return suite.save()


if __name__ == "__main__":
    raise SystemExit(main())
