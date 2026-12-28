"""Static gaps, reachability, ownership identities and portable raw storage contracts."""

import os
from pathlib import Path
from tempfile import TemporaryDirectory
import sys

from llvm_host import check, Host


def run_check(body, *, output="ok", args="", sig="", helpers="", bad=None, why=None):
    src = root / "reads.ebi"
    src.write_text(f"""-module(reads).
-ebi([arena]).
-export([f/{int(bool(sig))}]).
-spec f({sig}) -> {output}.
f({args}) ->
    {body}.
{helpers}
""")
    if bad:
        why = "E_UNINITIALIZED:"
    result = run(ebi, "check", src, "--dump-core", error=why)
    if bad:
        check(bad in result and "buffer allocated here" in result, (src.read_text(), result))
    return result


def intervals():
    start = "{ok,B} = heap:alloc(8), "
    write = "ok = ebi_mem:write(B,0,<<1,2>>), "
    end = "{ok,_} = ebi_mem:read(B,0,8), ok"
    run_check(start + end, bad="[0, 8)")
    run_check(start + "Alias = B, " + write + end.replace("(B,", "(Alias,"), bad="[2, 8)")
    run_check(start + "D = <<1,2,3,4>>, N=byte_size(D), ok=ebi_mem:write(B, N, D), " + end,
              bad="[0, 4)")
    run_check(start + write + "ok = ebi_mem:write(B,4,<<1,2,3,4>>), "
              "ok = ebi_mem:write(B,1,<<3,4>>), ebi_mem:freeze(B)", output="binary()", bad="[3, 4)")
    run_check(start + write + "ok = ebi_mem:write(B,4,<<1,2,3,4>>), "
              "ok = ebi_mem:write(B,1,<<3,4,5>>), " + end)
    run_check(start + "ok = ebi_mem:write(B,2,<<1,2>>), "
              "{ok,S}=ebi_slice:checked_sub(B,1,3), ebi_slice:length(S)",
              output="usize()", bad="[1, 2)")
    run_check(start + "ok=ebi_mem:write(B,2,<<1,2>>), "
              "{ok,S}=ebi_slice:checked_sub(B,2,2), ebi_slice:length(S)", output="usize()")
    run_check(start + write + "{ok,S}=ebi_slice:checked_sub(B,0,2), "
              "ok=ebi_mem:write(B,2,<<3,4>>), ebi_slice:get(S,0)", output="u8()")
    run_check(start + "{ok,_} = ebi_mem:read(B,8,0), {error,bounds}=ebi_mem:read(B,9,0), "
              "{error,bounds}=ebi_mem:read(B,1,8), ok")
    run_check(start + "{error,bounds}=ebi_mem:write(B,7,<<8,9>>), "
              "{ok,_}=ebi_mem:read(B,7,1), ok", bad="[7, 8)")
    run_check(start + "ebi_mem:free(B)")
    run_check(start.replace("(8)", "(0)") + "ebi_mem:freeze(B)", output="binary()")
    run_check(start.replace("(8)", "(18446744073709551615)") + end, bad="[0, 8)")
    for zalloc in ("heap:zalloc", "ebi_mem:alloc"):
        run_check(start.replace("heap:alloc", zalloc) + end)
    for alloc in ("arena:alloc", "arena:zalloc", "ebi_mem:alloc"):
        run_check("arena 8 of A -> maybe {ok,B} ?= " + alloc +
                  "(A,8), ebi_mem:read(B,0,1) end end",
                  output="{ok,binary()} | {error,atom()}",
                  bad="[0, 1)" if alloc == "arena:alloc" else None)
    run_check("arena 9 of A -> {ok,H}=arena:zalloc(A,1), arena 1 of I -> "
              "{ok,B}=arena:alloc(A,8), {ok,C}=arena:zalloc(I,1), "
              "ok=ebi_mem:copy(H,0,B,6,1), ok=ebi_mem:copy(C,0,B,7,1), "
              "{ok,_}=ebi_mem:read(B,5,3),ok end end", output="ok | {error,atom()}", bad="[5, 6)")


def copies_and_branches():
    start = "{ok,B}=heap:alloc(8), "
    end = "{ok,_}=ebi_mem:read(B,0,2),ok"
    both = start + "{ok,S}=heap:zalloc(8), "
    run_check(both + "ok=ebi_mem:copy(B,1,S,0,2), ok", bad="[1, 3)")
    run_check(both + "{error,bounds}=ebi_mem:copy(B,1,S,7,2), ok")
    run_check(both + "{error,bounds}=ebi_mem:copy(S,7,B,0,2), " + end, bad="[0, 2)")
    run_check(both + "ok=ebi_mem:copy(S,7,B,1,1), " + end, bad="[0, 1)")
    run_check(both + "ok=ebi_mem:copy(S,6,B,0,2), " + end)
    run_check(both + "ok=ebi_mem:copy(B,8,S,8,0), ebi_mem:free(B)")
    case = start + "case Flag of true -> ok=ebi_mem:write(B,0,<<1,2>>); false -> "
    for alternative, gap in [("ok", "[0, 2)"), ("ok=ebi_mem:write(B,0,<<3>>)", "[1, 2)"),
                             ("ok=ebi_mem:write(B,0,<<3,4>>)", None),
                             ("erlang:error(stop)", None)]:
        run_check(case + alternative + " end, " + end, args="Flag", sig="boolean()", bad=gap)
    run_check(start + "maybe ok ?= ebi_mem:write(B,0,<<42>>), ebi_mem:read(B,0,2) end",
              output="{ok,binary()} | {error,atom()}", bad="[1, 2)")
    run_check(start + "maybe ok ?= ebi_mem:write(B,0,<<42>>), ebi_mem:read(B,0,1) end",
              output="{ok,binary()} | {error,atom()}")
    # A dynamic offset must not disprove every possible successful write.
    run_check(start + "ok=ebi_mem:write(B,X,<<1,2>>), " + end, args="X", sig="u32()")
    run_check(start + "ok=ebi_mem:write(B,3,X), " + end, args="X", sig="binary()", bad="[0, 2)")
    for expr in ("ebi_mem:write(B,X,<<1,2>>)", "ebi_mem:copy(S,X,B,0,2)"):
        # The command may fail bounds checks at run time. A matching
        # failure proves that the previous gap is still present.
        begin = both if "copy" in expr else start
        run_check(begin + "{error,bounds}=" + expr + ", " + end,
                  args="X", sig="u32()", bad="[0, 2)")
        run_check(begin + "R=" + expr + ", case R of ok -> ok; {error,bounds} -> " +
                  end + " end", args="X", sig="u32()", bad="[0, 2)")
        run_check(begin + "R=" + expr + ", A=B, ok=ebi_mem:write(A,0,<<7,8>>), "
                  "case R of ok -> ok; {error,bounds} -> " + end + " end", args="X", sig="u32()")
    # No such read is reached when the earlier match fails.
    run_check(start + "ok=ebi_mem:write(B,8,<<4>>), " + end)
    run_check(start + "case ebi_mem:write(B,0,<<2,3>>) of "
              "ok -> ok; {error,bounds} -> {ok,_}=ebi_mem:read(B,4,1),ok end")


def calls():
    start = "{ok,B}=heap:alloc(4), "
    read = "{ok,_}=ebi_mem:read(B,0,2),ok"
    inspect = """-spec inspect(buffer(), u32()) -> ok.
inspect(B,O) -> {ok,_}=ebi_mem:read(B,O,2), ok."""
    run_check(start + "inspect(B,1)", helpers=inspect, bad="[1, 3)")
    run_check(start + "ok=ebi_mem:write(B,1,<<4,5>>), inspect(B,1)", helpers=inspect)
    fill = """-spec fill(borrow_mut(buffer()),binary()) -> ok.
fill(B,D) -> ok=ebi_mem:write(B,0,D), ok."""
    run_check(start + "fill(B,<<1>>), " + read, helpers=fill, bad="[1, 2)")
    run_check(start + "fill(B,<<1,2>>), " + read, helpers=fill)
    move = """-spec fill(unique(buffer()),binary()) -> buffer().
fill(B,D) -> ok=ebi_mem:write(B,0,D), B."""
    run_check(start + "B := fill(B,<<1>>), " + read, helpers=move, bad="[1, 2)")
    run_check(start + "B := fill(B,<<1,2>>), " + read, helpers=move)
    run_check(start + "C=pass(B), " + read.replace("(B,", "(C,"),
              helpers="-spec pass(unique(buffer())) -> buffer().\npass(B) -> B.", bad="[0, 2)")
    run_check("B=make(8), " + read, helpers="""-spec make(u32()) -> buffer().
make(N) -> {ok,B}=heap:alloc(N), B.""", bad="[0, 2)")


def path_and_command_results():
    alloc = "{ok,B}=heap:alloc(4), "
    read = "{ok,_}=ebi_mem:read(B,0,1),ok"
    bad = "[0, 1)"
    # A successful bounds check, a failed one, and an unselected catch-all.
    for expr in ("ebi_mem:read(B,4,1)", "ebi_slice:checked_sub(B,4,1)"):
        run_check(alloc + "{ok,_}=" + expr + ", " + read)
        run_check(alloc + "case " + expr + " of {ok,_}->" + read + "; {error,bounds}->ok end")
    run_check(alloc + "{error,bounds}=ebi_mem:read(B,0,0), " + read)
    run_check(alloc + "case ebi_mem:write(B,0,<<1>>) of ok->ok; "
              "_->{ok,_}=ebi_mem:read(B,1,1),ok end")
    write = "ebi_mem:write(B,O,<<1>>)"
    option = dict(args="O", sig="u32()")
    for result in (write, "begin " + write + " end",
                   "case O of 0->" + write + "; _->" + write + " end"):
        run_check(alloc + "R=" + result + ", case R of ok->ok; _->" + read + " end",
                  bad=bad, **option)
    run_check(alloc + "R=" + write + ", ok=ebi_mem:write(B,3,<<2>>), "
              "case R of ok->ok; {error,_}->" + read + " end", bad=bad, **option)
    run_check(alloc + "R=" + write + ", W=" + write + ", case R of ok->ok; "
              "{error,bounds}->case W of ok->ok; {error,bounds}->" + read + " end end",
              bad=bad, **option)
    run_check(alloc + "try " + write + " of ok->ok; {error,bounds}->" + read +
              " after ok end", bad=bad, **option)
    run_check(alloc + "case fill(B,O) of ok->ok; {error,bounds}->" + read + " end",
              helpers="""-spec fill(borrow_mut(buffer()),u32()) -> ok | {error,bounds}.
fill(B,O) -> ebi_mem:write(B,O,<<1>>).""", bad=bad, **option)
    run_check(alloc + "ok=" + write + ", ebi_mem:freeze(B)", output="binary()",
              bad="short of at least 3", **option)
    run_check(alloc + "ok=" + write + ", " + read, args="O", sig="1..3", bad=bad)
    run_check(alloc + "ok=" + write + ", " + read, args="O", sig="5..8")
    run_check(alloc + "ok=" + write + ", " + read, **option)
    run_check(alloc + "ok=" + write + ", ok=ebi_mem:write(B,1,<<1,2,3>>), "
              "ebi_mem:freeze(B)", output="binary()", **option)
    run_check(alloc + "D= <<0:8/integer-unit:1>>, ok=ebi_mem:write(B,0,D), "
              "{ok,_}=ebi_mem:read(B,1,1),ok", bad="[1, 2)")


def exceptional_exits():
    alloc = "{ok,B}=heap:alloc(4), "
    read = "{ok,_}=ebi_mem:read(B,0,1),ok"
    bad = "[0, 1)"
    for op in ("erlang:error(stop)", "ok=ebi_mem:write(B,4,<<2>>),ok"):
        run_check(alloc + "try " + op + " after " + read + " end", bad=bad)
        run_check(alloc + "try " + op + " catch error:_ -> " + read + " end", bad=bad)
        run_check(alloc + "try ok=ebi_mem:write(B,0,<<1>>), " + op + " after " + read + " end")
        run_check(alloc + "try ok=ebi_mem:write(B,0,<<1>>), " + op + " catch error:_ -> " +
                  read + " end")
    run_check(alloc + "try case F of true->ok=ebi_mem:write(B,0,<<1>>),ok; "
              "false->erlang:error(stop) end after " + read + " end",
              args="F", sig="boolean()", bad=bad)
    run_check(alloc + "try try erlang:error(stop) after ok=ebi_mem:write(B,0,<<1>>) "
              "end catch error:stop->" + read + " end")
    run_check(alloc + "try fail(B) catch error:stop->" + read + " end", helpers="""
-spec fail(borrow_mut(buffer())) -> ok.
fail(B) -> ok=ebi_mem:write(B,0,<<1>>), erlang:error(stop).""")


def match_failures():
    alloc = "{ok,B}=heap:alloc(2), "
    read = "{ok,_}=ebi_mem:read(B,0,1),ok"
    gap = "[0, 1)"
    helper = "-spec only(boolean())->ok.\nonly(true)->ok."
    for expr, reason in (("only(F)", "function_clause"),
                         ("if F -> ok end", "if_clause"),
                         ("true=F, ok", "{badmatch,false}"),
                         ("case F of true->ok end", "{case_clause,false}"),
                         ("case {F,42} of {true,_}->ok end", "{case_clause,{_,42}}"),
                         ("try F of true->ok catch error:{try_clause,_}->ok end",
                          "{try_clause,_}")):
        options = dict(args="F", sig="boolean()", helpers=helper if expr == "only(F)" else "")
        start = alloc + f"try {expr} catch error:{reason}->"
        run_check(start + f"{read}; _:_ -> ok end", bad=gap, **options)
        run_check(start + f"ok; _:_ -> {read} end", **options)
    # Only the unmatched value, including its unexamined fields, escapes.
    run_check(alloc + f"try case {{F,42}} of {{true,_}}->ok end "
              f"catch error:{{case_clause,{{_,43}}}}->{read}; _:_->ok end",
              args="F", sig="boolean()")
    run_check(alloc + f"try try only(F) after ok=ebi_mem:write(B,0,<<1>>) end "
              f"catch error:function_clause->{read} end", helpers=helper, args="F", sig="boolean()")


def identities_and_constants():
    alloc = "{ok,B}=heap:alloc(4), "
    both = alloc + "{ok,A}=heap:zalloc(4), "
    read = "{ok,_}=ebi_mem:read(B,0,1),ok"
    bad = "[0, 1)"
    # Reading the selected buffer and reading another live alias have
    # different answers, even though the two paths have joined.
    branch = both + "C=case F of true->B; false->A end, ok=ebi_mem:write(C,0,<<9>>), "
    run_check(branch + read, args="F", sig="boolean()", bad=bad)
    run_check(branch + read.replace("(B,", "(C,"), args="F", sig="boolean()")
    # Each version of the flag has one value on a path. Remember that
    # value through a repeated case (including the catch-all) or guard.
    fill = "ok=ebi_mem:write(B,0,<<1>>),ok"
    for fallback in ("false", "_"):
        prefix = alloc + f"case F of true->{fill}; {fallback}->ok end, "
        run_check(prefix + f"case F of true->{read}; _->ok end", args="F", sig="boolean()")
        run_check(prefix + f"case F of true->ok; _->{read} end", args="F", sig="boolean()", bad=bad)
    run_check(alloc + f"if F->{fill}; true->ok end, if F->{read}; true->ok end",
              args="F", sig="boolean()")
    run_check(alloc + f"if F->{fill}; true->ok end, if not F->ok; true->{read} end",
              args="F", sig="boolean()")
    run_check(alloc + f"case I of 1->{fill}; _->ok end, case I of 1->{read}; _->ok end",
              args="I", sig="u32()")
    run_check(alloc + f"F=fun(Borrow)->{read.replace('(B,', '(Borrow,')} end, F(B)", bad=bad)
    # Unrelated recursive scalar calls with identical inputs can share
    # their results. Owners from independent factories must never do so.
    run_check(alloc + "repeat(12), ebi_mem:free(B)", helpers="""
-spec repeat(u32()) -> ok.
repeat(0) -> ok; repeat(N) -> repeat(N-1),repeat(N-1),repeat(N-1).""")
    run_check("A=make(4), B=make(4), ok=ebi_mem:write(A,0,<<1>>), " + read,
              helpers="""-spec make(u32()) -> buffer().
make(N) -> {ok,B}=heap:alloc(N), B.""", bad=bad)
    for var in ("A", "B"):
        inspect = read.replace("(B,", f"({var},")
        gap = bad if var == "B" else None
        run_check("{A,B}=make(), " + inspect, bad=gap, helpers="""
-spec make() -> {buffer(),buffer()}.
make() -> {ok,A}=heap:zalloc(4), {ok,B}=heap:alloc(4), {A,B}.""")
        run_check(both + "inspect({A,B})", bad=gap, helpers="""
-spec inspect({buffer(),buffer()}) -> ok.
inspect({A,B}) -> """ + inspect + ".")
    run_check("B=make(F), ebi_mem:read(B,0,4)", args="F", sig="boolean()",
              output="{ok,binary()} | {error,bounds}", helpers="""
-spec make(boolean()) -> buffer().
make(true) -> {ok,A}=heap:alloc(1),A; make(false) -> {ok,B}=heap:zalloc(4),B.""")
    run_check(alloc + "inspect(B,0)", helpers="""
-spec inspect(buffer(),u32()) -> ok.
inspect(B,0) -> ok; inspect(B,_) -> """ + read + ".")
    run_check("wrapper(4)", bad=bad, helpers="""
-spec wrapper(u32()) -> ok.
wrapper(N) -> inspect(N).
-spec inspect(u32()) -> ok.
inspect(N) -> {ok,B}=heap:alloc(N), """ + read + ".")
    run_check(alloc + "N=identity(1), {ok,_}=ebi_mem:read(B,0,N),ok", bad=bad, helpers="""
-spec identity(u32()) -> u32().
identity(N) -> N.""")
    run_check(alloc + "{I,N}={0,1}, {ok,_}=ebi_mem:read(B,I,N),ok", bad=bad)
    run_check(alloc + "F=fun inspect/1, F(B)", bad=bad, helpers="""
-spec inspect(buffer()) -> ok.
inspect(B) -> """ + read + ".")
    run_check(alloc + "F=fun fill/1, F(B), " + read, helpers="""
-spec fill(borrow_mut(buffer())) -> ok.
fill(B) -> ok=ebi_mem:write(B,0,<<1>>),ok.""")


def correlated_paths():
    alloc = "{ok,B}=heap:alloc(2), "
    read = "{ok,_}=ebi_mem:read(B,0,1),ok"
    gap = "[0, 1)"
    write = "ok=ebi_mem:write(B,0,<<7>>),ok"
    for select in ("element(2,{A,B})", "begin T={A,B},element(2,T) end"):
        run_check(alloc + "{ok,A}=heap:zalloc(2), C=" + select + ", " +
                  read.replace("(B,", "(C,"), bad=gap)
    run_check(alloc + "R=ebi_mem:write(B,2,<<0>>), case element(1,{R,no}) of "
              "{error,bounds}->ok; _->" + read + " end")
    run_check(alloc + "R=catch begin ok=ebi_mem:write(B,2,<<0>>),ok end, "
              "case R of ok->" + read + "; _->ok end")
    run_check(alloc + "R=catch erlang:throw(safe), case R of safe->ok; _->" + read + " end")
    for condition in ("<<1>> =:= <<1>>", "1.0 == 1.0", "<<1>> =/= <<2>>",
                      "0.0 == -0.0", "-0.0 =/= 0.0", "1 =/= 1.0"):
        run_check(alloc + f"case {condition} of true->ok; false->{read} end")
    for condition in ("<<1>> =:= <<2>>", "1 =:= 1.0", "0.0 =:= -0.0", "0.0 /= -0.0"):
        run_check(alloc + f"case {condition} of true->ok; false->{read} end", bad=gap)

    whole = "{ok,_}=ebi_mem:read(B,0,2),ok"
    write_i = "ok=ebi_mem:write(B,I,<<1>>), "
    write_j = "ok=ebi_mem:write(B,J,<<2>>), "
    for setup in ("J=I, ", "J=identity(I), "):
        run_check(alloc + setup + write_i + write_j + whole, args="I", sig="u32()",
                  helpers="-spec identity(u32()) -> u32().\nidentity(X) -> X.",
                  bad="short of at least 1")
    run_check(alloc + write_i + write_j + whole, args="{I,J}", sig="{u32(),u32()}")
    run_check(alloc + "{ok,A}=heap:zalloc(2), ok=ebi_mem:copy(A,0,B,I,1), "
              "ok=ebi_mem:copy(A,1,B,I,1), " + whole, args="I", sig="u32()",
              bad="short of at least 1")
    for size, bad in [(2, None), (1, gap)]:
        run_check(alloc + f"{{ok,A}}=heap:alloc({size}), "
                  "R=ebi_mem:write(B,I,<<1>>), T=ebi_mem:write(A,I,<<2>>), "
                  "case {R,T} of {ok,{error,bounds}}->" + read.replace("(B,", "(A,") +
                  "; _->ok end", args="I", sig="u32()", bad=bad)
    run_check(alloc + "case ebi_mem:write(B,I,<<1>>) of ok->ok; {error,bounds}->"
              f"if I =:= 0->{read}; true->ok end end", args="I", sig="u32()")
    run_check(alloc + f"if I < 1->{write}; true->ok end, if I >= 1->ok; true->{read} end",
              args="I", sig="u32()")
    run_check(alloc + f"if I =/= 0-> try 1 div I,ok catch error:badarith->{read} end; "
              "true->ok end", args="I", sig="u32()")

    fill = "-spec fill(borrow_mut(buffer()),boolean()) -> ok.\n" + (
        f"fill(B,true) -> {write}; fill(_,false) -> ok.")
    for flag in ("true", "false"):
        bad = gap if flag == "false" else None
        run_check(alloc + f"fill(B,F),case F of {flag}->{read}; _->ok end", helpers=fill,
                  args="F", sig="boolean()", bad=bad)
        run_check(alloc + f"G=F, Read=fun(X)->case G of {flag}->{read.replace('(B,', '(X,')}; "
                  f"_->ok end end, case F of true->{write}; false->ok end, Read(B)",
                  args="F", sig="boolean()", bad=bad)
    for op, flag in (("andalso", "true"), ("orelse", "false")):
        run_check(alloc + f"F {op} begin {write},true end, case F of {flag}->{read}; _->ok end",
                  args="F", sig="boolean()")


def late_constraints():
    alloc = "{ok,B}=heap:alloc(2), "
    read = "{ok,_}=ebi_mem:read(B,0,1),ok"
    other = read.replace("(B,0,", "(B,1,")
    # The condition follows the write. Aliasing, parameter handoff and
    # argument evaluation must retain the same original offset identity.
    put = "-spec put(borrow_mut(buffer()),u32())->ok.\nput(B,I)->ok=ebi_mem:write(B,I,<<5>>),ok."
    for action in ("ok=ebi_mem:write(B,I,<<5>>)", "J=I, put(B,J)",
                   "{ok,A}=heap:zalloc(1), ok=ebi_mem:copy(A,0,B,I,1)"):
        for first, second, bad in ((read, other, None), (other, read, "[1, 2)")):
            run_check(alloc + f"{action},case I of 0->{first}; 1->{second} end",
                      args="I", sig="0..1", helpers=put, bad=bad)
    for offset, bad in ((0, None), (1, "[1, 2)")):
        result = (read, other)[offset]
        run_check("{ok,B}=heap:alloc(N), ok=ebi_mem:write(B,0,<<1>>), "
                  f"case N of 2->{result}; _->ok end", args="N", sig="u32()", bad=bad)
        run_check(alloc + "N=byte_size(D), ok=ebi_mem:write(B,0,D), "
                  f"case N of 1->{result}; _->ok end", args="D", sig="binary()", bad=bad)
    for clause in ("fill(B,true)", "fill(B,F) when F"):
        helper = ("-spec fill(borrow_mut(buffer()),boolean())->ok.\n"
                  f"{clause}->ok=ebi_mem:write(B,0,<<9>>),ok; fill(_,_)->ok.")
        for flag, bad in (("true", None), ("false", "[0, 1)")):
            run_check(alloc + f"fill(B,F),case F of {flag}->{read}; _->ok end",
                      args="F", sig="boolean()", helpers=helper, bad=bad)
    for flag, bad in (("true", None), ("false", "[0, 1)")):
        run_check(alloc + f"true=F, case F of {flag}->ok;_->{read} end",
                  args="F", sig="boolean()", bad=bad)
        run_check(alloc + f"try true=F,ok catch error:{{badmatch,{flag}}}->ok;_:_->{read} end",
                  args="F", sig="boolean()", bad=None if bad else "[0, 1)")
    # A repeated parameter or field always denotes the same evaluated flag.
    inspect = ("-spec inspect(buffer(),boolean(),boolean())->ok.\n"
               f"inspect(B,true,false)->{read};inspect(_,_,_)->ok.")
    for arg, bad in (("F", None), ("G", "[0, 1)")):
        inputs = {"args": "{F,G}", "sig": "{boolean(),boolean()}", "bad": bad}
        run_check(alloc + f"inspect(B,F,{arg})", helpers=inspect, **inputs)
        run_check(alloc + f"case {{F,{arg}}} of {{true,false}}->{read};_->ok end", **inputs)
        run_check(alloc + f"case F =:= {arg} of true->ok;_->{read} end", **inputs)
        run_check(alloc + "case {F} of {true}->ok=ebi_mem:write(B,0,<<1>>),ok;_->ok end, "
                  f"case {arg} of true->{read};_->ok end", **inputs)


def integer_paths():
    alloc = "{ok,B}=heap:alloc(2), "
    read = "{ok,_}=ebi_mem:read(B,0,1),ok"
    gap = "[0, 1)"
    for expression, bad in (("N div 2", gap), ("N rem 2", None), ("N band 1", None)):
        helpers = ("-spec put(borrow_mut(buffer()),u32())->ok.\n"
                   f"put(B,N)->ok=ebi_mem:write(B,{expression},<<1>>),ok.")
        run_check(alloc + "put(B,2),put(B,3),{ok,_}=ebi_mem:read(B,0,2),ok",
                  helpers=helpers, bad=bad)
    inspect = "-spec inspect(buffer(),u32())->ok.\n"
    for test in (f"inspect(B,N)->if N rem 2 =:= 0->ok; true->{read} end.",
                 f"inspect(B,N)->case N rem 2 of 0->ok;_->{read} end.",
                 f"inspect(_,N) when N rem 2 =:= 0->ok;inspect(B,_)->{read}."):
        for n in (2, 3):
            run_check(alloc + f"inspect(B,{n})", helpers=inspect + test, bad=gap if n == 3 else None)
    divide = "-spec divide(u32())->ok.\ndivide(X)->4 div (X rem 2),ok."
    for n in (4, 5):
        run_check(alloc + f"try divide({n}), {read} catch error:badarith->ok end",
                  helpers=divide, bad=gap if n == 5 else None)
        run_check(alloc + f"try divide({n}), ok catch error:badarith->{read} end",
                  helpers=divide, bad=gap if n == 4 else None)
    for guard in ("1 div 0 =:= 0", "not (1 rem 0 =:= 0)"):
        run_check(alloc + f"if {guard}->{read}; true->ok end")
        run_check(alloc + f"if {guard}->ok; true->{read} end")
        run_check(alloc + f"try if {guard}->ok; true->ok end catch error:badarith->{read} end",
                  bad=gap)
        run_check(alloc + f"if true orelse ({guard})->ok; true->{read} end",
                  why="unreachable clause")
        run_check(alloc + f"try if true orelse ({guard})->ok end "
                  f"catch error:badarith->{read} end")
    for n, bad in ((1, None), (2, gap)):
        run_check(alloc + f"if byte_size(<<1>>) =:= {n}->ok; true->{read} end", bad=bad)
        run_check(alloc + f"case <<1>> of <<{n}>>->ok; _->{read} end", bad=bad)
        run_check(alloc + f"try erlang:throw(<<1>>) catch throw:<<{n}>>->ok; _:_->{read} end",
                  bad=bad)


def division_paths():
    alloc = "{ok,B}=heap:alloc(2), "
    read = "{ok,_}=ebi_mem:read(B,0,1),ok"
    gap = "[0, 1)"
    for expr in ("1.0 / 0.0", "1.0 / -0.0", "1.0e308 / 0.1", "0.0 / 0.0"):
        run_check(alloc + f"try {expr}, {read} catch error:badarith->ok end")
        run_check(alloc + f"try {expr}, ok catch error:badarith->{read} end", bad=gap)
        run_check(alloc + f"if not ({expr} == 0.0)->{read}; true->ok end")
        run_check(alloc + f"if true orelse ({expr} == 0.0)->ok; true->{read} end",
                  why="unreachable clause")
        run_check(alloc + f"try if true orelse ({expr} == 0.0)->ok end "
                  f"catch error:badarith->{read} end")
    run_check(alloc + f"case 0.0 / -2.0 =:= -0.0 of true->ok; false->{read} end")
    run_check(alloc + f"try 7.0 / 2.0, ok catch error:badarith->{read} end")
    run_check(alloc + f"try X / 2.0, ok catch error:badarith->{read} end",
              args="X", sig="float()")
    run_check(alloc + f"try X / 0.5, ok catch error:badarith->{read} end",
              args="X", sig="float()", bad=gap)
    for kind, bad in (("f32", gap), ("f64", None)):
        run_check(alloc + f"try large(), ok catch error:badarith->{read} end",
                  helpers=f"-spec large() -> {kind}().\nlarge() -> 3.0e38 / 0.25.", bad=bad)
    # Only normal failure reaches the next clause. A zero divisor throws.
    run_check(alloc + f"if (1.0 / X == 0.0) orelse true->ok; true->{read} end",
              args="X", sig="float()")
    run_check(alloc + "if (1.0 / X == 0.0) orelse F->ok; "
              f"true->case F of true->{read}; false->ok end end",
              args="{X,F}", sig="{float(),boolean()}")


def guard_paths():
    alloc = "{ok,B}=heap:alloc(2), "
    read = "{ok,_}=ebi_mem:read(B,0,1),ok"
    gap = "[0, 1)"

    def probe(expr, bad=None, sig="i32()"):
        run_check(alloc + expr, args="X", sig=sig, bad=bad)

    # A skipped test cannot throw. A later true test cannot mask an exception.
    for safe in ("X /= 0 andalso 10 div X > 0", "X == 0 orelse 10 div X > 0",
                 "X /= 0, 10 div X > 0; X == 0", "X == 0; 10 rem X /= 0"):
        probe(f"try if {safe}->ok; true->ok end catch error:badarith->{read} end")
    for risky in ("10 div X > 0; X == 0", "not (1 rem X =:= 0)",
                  "10 div X > 0 orelse true", "10 div X > 0, X /= 0"):
        probe(f"try if {risky}->ok; true->ok end catch error:badarith->{read} end", gap)
    for op in ("div", "rem"):
        protected = f"try if 10 {op} X > 0 -> ok; true -> ok end catch error:badarith -> "
        probe(protected + f"if X == 0 -> ok; true -> {read} end end")
        probe(protected + f"if X /= 0 -> ok; true -> {read} end end", gap)
        probe(f"try 10 {op} X, 1 div X, ok catch error:badarith when X == 0 -> ok; "
              f"error:badarith -> {read} end")
    for test in ("X + X", "X * X", "1.0e308 - -1.0e308", "1.0e308 / X"):
        probe(f"try if {test} > 0.0->ok; true->ok end catch error:badarith->{read} end",
              gap, "float()")
    probe(f"try if 1.0e308 / X > 0.0 -> ok; true -> ok end "
          f"catch error:badarith when X == 0.0 -> ok; error:badarith -> {read} end",
          gap, "float()")
    probe(f"try if X + 1.0 > 0.0 -> ok; true -> ok end catch error:badarith->{read} end",
          sig="float()")

    # A failed pattern skips its guard. Matching and then raising skips the fallback.
    probe(f"try case X of 0 when 10 div X > 0 -> ok; _ -> ok end "
          f"catch error:badarith->{read} end", gap)
    probe(f"try case X of 0 -> ok; N when 10 div N > 0 -> ok; _ -> ok end "
          f"catch error:badarith->{read} end")
    for local, outer, bad in ((read, "ok", None), ("ok", read, gap)):
        probe(f"try try X of K when 1 div K > 0 -> ok; _ -> ok catch error:badarith -> {local} "
              f"end catch error:badarith -> {outer} end", bad)
        probe(f"try try erlang:error(first) catch error:first when 10 div X > 0 -> ok; "
              f"error:badarith -> {local}; error:first -> ok end "
              f"catch error:badarith -> {outer} end", bad)
    probe(f"try try erlang:error(first) catch error:first when 1 div X > 0 -> ok end "
          f"catch error:first -> {read}; error:badarith -> ok end", gap)
    probe(f"try try if 1 div 0 > 0 -> ok; true -> ok end after erlang:error(second) end "
          f"catch error:badarith -> {read}; error:second -> ok end")
    probe(f"try if 1 div 0 > 0 -> ok; true -> ok end after {read} end", gap)


def portable_contract():
    raw = root / "newmem.ebi"
    raw.write_text("""-module(newmem).
-ebi([arena]).
-export_ebi([make/1]).
-spec make(u32()) -> buffer().
make(N) -> {ok,B}=heap:alloc(N), B.
-spec regional() -> ok | {error,atom()}.
regional() -> arena 4 of A -> {ok,_}=arena:alloc(A,4), ok end.
""")
    out = root / "bundle"
    run(ebi, "check", raw, "--emit-interface", "-o", out)
    package = out / "newmem.ebii"
    data = package.read_bytes()
    check(data.startswith(b"EBI-INTERFACE 3\n")
          and b'initialization-v1 "newmem:make/1" operation=1 region=heap' in data
          and b'initialization-v1 "newmem:regional/0" operation=1 region=arena' in data, data)
    app = root / "app"
    app.mkdir()
    client = app / "client.ebi"
    client.write_text("""-module(client).
-export([run/0]).
-spec run() -> binary().
run() -> B=newmem:make(2), ok=ebi_mem:write(B,0,<<1,2>>), ebi_mem:freeze(B).
""")
    cmd = (ebi, "check", client, "-I", out)
    run(*cmd)
    for before, after in [(b"region=heap", b"region=oops"), (b"operation=1", b"operation=2"),
                          (b"initialization-v1", b"initialization-v2"),
                          (b"EBI-INTERFACE 3", b"EBI-INTERFACE 2")]:
        changed = data.replace(before, after, 1)
        check(changed != data, before)
        package.write_bytes(changed)
        run(*cmd, error="E_INTERFACE")
    package.write_bytes(data)
    client.write_text(client.read_text().replace("<<1,2>>", "<<1>>"))
    run(*cmd, error="E_UNINITIALIZED")


def runtime_off():
    if os.environ.get("EBI_TEST_RUNTIME") != "0":
        return
    src = root / "explicit.ebi"
    for expr in ("heap:new(X)", "heap:alloc(X)", "heap:zalloc(X)", "arena:zalloc(A,X)",
                 "arena:alloc(A,X)"):
        body = f"{{ok,_}}={expr}, ok"
        if expr.startswith("arena:"):
            body = f"arena 4 of A -> {body} end"
        src.write_text("""-module(explicit).
-ebi([arena]).
-export([f/1]).
-spec f(u32()) -> ok | {error,atom()}.
f(X) -> """ + body + ".\n")
        run(ebi, "check", src)
        message = run(ebi, "build", src, "-o", root / "off", error="E_TARGET_CAPABILITY")
        check("EBI_ENABLE_RUNTIME=ON" in message and "explicit.ebi:5:" in message, message)


with TemporaryDirectory(prefix="ebi-initialization-") as tmp:
    root = Path(tmp)
    ebi = Path(sys.argv[1]).resolve()
    run = Host([ebi, os.getenv("EBI_CXX", "c++"), "", "OFF", root]).run
    intervals()
    copies_and_branches()
    calls()
    path_and_command_results()
    exceptional_exits()
    match_failures()
    identities_and_constants()
    correlated_paths()
    late_constraints()
    integer_paths()
    division_paths()
    guard_paths()
    portable_contract()
    runtime_off()
    print("Static initialization, transfers, joins, bounds, portable contracts passed.")
