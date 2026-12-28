"""Check ordinary aggregate domains at parameter, result and control-flow boundaries."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


# Each row has two legal values and a value outside the target domain.
# The optional-key rows deliberately pair an incompatible field with an
# alternative on which that key does not occur.
SHAPES = [
    ("{} | {byte()}", "{}", "{1}", "{1,2}"),
    ("{byte()}", "{1}", "{255}", "1"),
    ("{byte(),byte()}", "{0,1}", "{255,3}", "{1,2,3}"),
    ("{{byte()},byte()}", "{{0},1}", "{{3},4}", "{1,{2}}"),
    ("{ok,byte()} | {error,atom()}", "{ok,1}", "{error,bad}", "{error,1}"),
    ("[byte()]", "[]", "[3,255]", "[3,256]"),
    ("[byte()]", "[1,2]", "[3,4]", "[bad,3]"),
    ("nonempty_list(byte())", "[0]", "[1,2]", "[]"),
    ("[[byte()]]", "[[],[1]]", "[[2],[]]", "[[1],[256]]"),
    ("[byte()] | [atom()]", "[a,b]", "[0,255]", "[0,b]"),
    ("#{id := byte()}", "#{id=>0}", "#{x=>b,id=>1}", "#{}"),
    ("#{id := byte()}", "#{id=>1}", "#{id=>bad,id=>2}", "#{id=>2,id=>bad}"),
    ("#{id => byte()}", "#{}", "#{id=>1}", "#{id=>wrong}"),
    ("#{1 => byte()}", "#{k=>0}", "#{k=>0,1=>1}", "#{1=>bad,k=>0}"),
    ("#{k := ok,id => byte()}", "#{k=>ok}", "#{id=>2,k=>ok}", "#{k=>ok,id=>bad}"),
    ("{ok,#{id => byte()}}", "{ok,#{}}", "{ok,#{id=>2}}", "{ok,#{id=>bad}}"),
    ("[#{id => byte()}]", "[#{}]", "[#{id=>1}]", "[#{id=>bad}]"),
    ("#{id := [byte()]}", "#{id=>[]}", "#{id=>[1]}", "#{id=>[1,256]}"),
    ("#{tag:=a,v:=byte()} | #{tag:=b,v:=atom()}",
     "#{tag=>a,v=>1}", "#{v=>ok,tag=>b}", "#{v=>2,tag=>b}"),
    ("[{byte(),#{id=>[byte()]}}]", "[{0,#{}}]", "[{1,#{id=>[255]}}]", "[{2,#{id=>[256]}}]"),
]


def boundaries(t, a, b):
    select = f"case B of true -> {a}; false -> {b} end"
    yield t, b
    yield "ok", f"consume({b})"
    yield t, select
    yield "ok", f"consume({select})"
    yield t, f"V = {select}, V"
    yield "ok", f"V = {select}, consume(V)"
    yield "ok", f"case B of true -> V = {a}; false -> V = {b} end, consume(V)"
    yield t, f"V = if B -> {a}; true -> {b} end, V"
    yield "ok", (f"V = try case B of true -> {a}; false -> error(badarg) end "
                 f"catch error:badarg -> {b} end, consume(V)")


def program(t, result, body):
    return (f"-spec consume({t}) -> ok.\nconsume(_) -> ok.\n"
            f"-spec run(boolean()) -> {result}.\nrun(B) -> {body}.\n")


def projections():
    # Arguments to run are intentionally open except where its signature
    # supplies a precise key, numeric range or field.
    for t, expr, ok in [
        ("byte()", "T = case B of true -> {ok,1}; false -> {ok,2} end, element(2,T)", True),
        ("byte()", "T = case B of true -> {ok,1}; false -> {ok,256} end, element(2,T)", False),
        ("2", "tuple_size(case B of true -> {1,a}; false -> {2,b} end)", True),
        ("2", "tuple_size(case B of true -> {1,a}; false -> {2} end)", False),
        ("[byte()]", "tl(case B of true -> [a,1]; false -> [b,2] end)", True),
        ("[byte()]", "tl(case B of true -> [a,1]; false -> [b,bad] end)", False),
        ("byte()", "hd(case B of true -> [1,bad]; false -> [2,bad] end)", True),
        ("byte()", "hd(case B of true -> [1]; false -> [256] end)", False),
        ("byte()", "M = case B of true -> #{i=>1}; false -> #{i=>2} end, map_get(i,M)", True),
        ("byte()", "M = case B of true -> #{i=>1}; false -> #{i=>bad} end, map_get(i,M)", False),
        ("byte()", "M = case B of true -> #{i=>1}; false -> #{i=>2} end, #{i:=V} = M, V", True),
        ("#{i:=byte()}", "M = case B of true -> #{i=>1}; false -> #{i=>2} end, M#{x=>3}", True),
        ("#{i=>byte()}", "M = case B of true -> #{i=>1}; false -> #{i=>bad} end, M#{x=>3}", False),
        ("#{i:=byte()}", "M = case B of true -> #{}; false -> #{i=>bad} end, M#{i=>2}", True),
        ("#{i=>byte()}", "#{K=>bad}", False),
        ("#{1=>byte()}", "#{K=>bad}", True),
        ("#{1=>byte()}", "#{I=>bad}", False),
        ("#{i=>byte()}", "#{K=>3}", True),
        ("#{i:=byte()}", "#{K=>3}", False),
        ("#{i=>byte()}", "#{i=>3,K=>bad}", False),
        ("#{i=>byte()}", "#{K=>bad,i=>3}", True),
        ("#{i=>byte()}", "M = #{K=>bad}, M#{i=>3}", True),
        ("#{i=>byte()}", "M = #{K=>bad}, M#{x=>3}", False),
        ("#{i=>byte()}", "Open", False),
        ("#{i=>byte()}", "Open#{x=>2}", False),
        ("#{i=>byte()}", "Open#{i=>2}", True),
        ("#{i=>byte()}", "Other", False),
        ("#{i:=byte()}", "Optional", False),
        ("#{i=>byte()}", "Optional", True),
        ("#{i:=byte()}", "Optional#{i=>2}", True),
        ("#{i=>byte()}", "case B of true -> Optional; false -> #{i=>bad} end", False),
        ("#{i:=1} | #{i:=2}", "V = case B of true -> 1; false -> 2 end, #{i=>V}", True),
        ("#{i:=1,t:=a} | #{i:=2,t:=b}", "V = case B of true -> 1; false -> 2 end, #{i=>V,t=>a}", False),
        ("#{i:=f32()}", "#{i=>1.5}", True),
        ("#{i:=f32()}", "F = 1.5, #{i=>F}", False),
        ("#{i:=f32()}", "#{i=>1}", False),
        ("{ok,byte()}", "case B of true -> {fail,error(stop)}; false -> {ok,1} end", True),
        ("[byte()]", "case B of true -> [a,error(stop)]; false -> [1] end", True),
        ("#{i:=byte()}", "case B of true -> #{z=>error(stop)}; false -> #{i=>1} end", True),
    ]:
        yield (f"-spec run(boolean(),atom(),byte(),map(),#{{x:=byte()}},#{{i=>byte()}}) -> {t}.\n"
               f"run(B,K,I,Open,Other,Optional) -> {expr}.\n"), ok


def fields():
    # Keep a dynamic key distinct from a second key of the same type.
    # J can reach only the atom i or the integer 1.
    for result, body, ok in [
        ("{ok,1} | {ok,2}", "{ok,case B of true -> 1; false -> 2 end}", True),
        ("{ok,2} | {ok,1}", "{ok,case B of true -> 1; false -> 2 end}", True),
        ("{a,1} | {b,1}", "{case B of true -> a; false -> b end,1}", True),
        ("{a,1} | {b,2}", "{case B of true -> a; false -> b end,1}", False),
        ("{a,1} | {b,2}", "T = case B of true -> a; false -> b end, {T,1}", False),
        ("[1] | [2]", "[case B of true -> 1; false -> 2 end]", True),
        ("[1] | [2]", "[case B of true -> 1; false -> 2 end,1]", False),
        ("[byte()]", "[1|case B of true -> []; false -> [2] end]", True),
        ("[byte()]", "[1|case B of true -> []; false -> [256] end]", False),
        ("nonempty_list(f32())", "[1.0|case B of true -> []; false -> [1.5] end]", True),
        ("nonempty_list(f32())", "[1.0|case B of true -> []; false -> [1] end]", False),
        ("{ok,byte()}", "{case B of true -> ok; false -> wrong end,error(stop)}", True),
        ("[byte()]", "[case B of true -> 1; false -> bad end,error(stop)]", True),
        ("#{i:=byte()}", "#{i=>case B of true -> 1; false -> bad end,z=>error(stop)}", True),
        ("#{i:=byte()}", "#{i=>case B of true -> 1; false -> bad end,i=>1}", True),
        ("#{i:=byte()}", "#{i=>case B of true -> 1; false -> bad end,z=>1}", False),
        ("#{i:=f32()}", "#{i=>1.25e45,i=>1.5}", True),
        ("#{i:=f32()}", "#{i=>case B of true -> bad; false -> 2.0 end,P=>3.0}", True),
        ("#{i:=f32()}", "#{i=>case B of true -> 1.5; false -> 2.0 end}", True),
        ("#{i:=f32()}", "#{i=>case B of true -> 1.5; false -> 2 end}", False),
        ("#{atom()=>f32()}", "#{K=>case B of true -> bad; false -> 2.0 end,K=>1.0}", True),
        ("#{atom()=>f32()}", "#{K=>case B of true -> bad; false -> 2.0 end,L=>1.0}", False),
        ("#{i=>byte()}", "#{K=>bad,K=>3}", True),
        ("#{i=>byte()}", "#{K=>bad,L=>3}", False),
        ("#{i=>byte()}", "#{i=>2,K=>bad,K=>3}", True),
        ("#{i=>byte()}", "#{i=>bad,K=>2,K=>3}", False),
        ("#{i=>byte()}", "#{K=>error(stop),K=>bad}", True),
        ("#{i=>1} | #{i=>2}", "#{K=>case B of true -> 1; false -> 2 end}", True),
        ("#{i:=1} | #{i:=2}", "#{K=>case B of true -> 1; false -> 2 end}", False),
        ("#{i=>byte()}", "M = #{K=>bad}, M#{K=>3}", True),
        ("#{i=>byte()}", "M = #{K=>bad}, M#{K:=3}", True),
        ("#{i=>byte()}", "M = #{K=>bad}, M#{L=>3}", False),
        ("#{i=>byte()}", "M = #{K=>bad}, K := L, M#{K=>3}", False),
        ("#{i=>byte()}", "M = #{K=>bad}, N = M#{x=>1}, N#{K=>3}", True),
        ("#{other=>byte()}", "#{K=>2,J=>bad}", True),
        ("#{other=>byte()}", "#{J=>bad,K=>2}", True),
        ("#{i=>byte()}", "#{K=>2,J=>bad}", False),
        ("#{atom()=>byte()}", "#{K=>2,J=>bad}", False),
        ("#{atom()=>byte()}", "#{J=>bad,i=>3}", True),
        ("#{i=>byte()}", "Atoms", True),
        ("#{i=>byte()}", "Atoms#{J=>bad}", False),
        ("#{other=>byte()}", "Atoms#{J=>bad}", True),
        ("#{atom()=>byte()}", "Atoms#{J=>bad,i=>1}", True),
        ("#{atom()=>byte()}", "Open#{K=>1}", False),
        ("#{i=>byte()}", "Open#{K=>1}", False),
        ("#{i=>byte()}", "Open#{K=>1,i=>2}", True),
        ("byte()", "map_get(J,#{i=>1,1=>2})", True),
        ("byte()", "map_get(J,#{i=>1,1=>wrong})", False),
        ("byte()", "map_get(K,#{i=>1,1=>wrong})", True),
        ("byte()", "map_get(K,Open#{K=>3})", True),
        ("byte()", "map_get(K,Open#{L=>3})", False),
        ("byte()", "map_get(K,#{i=>bad,K=>3})", True),
        ("byte()", "map_get(K,#{K=>3,i=>bad})", False),
        ("byte()", "#{K:=Z} = #{i=>bad,K=>3}, Z", True),
        ("byte()", "#{K:=Z} = #{K=>3,i=>bad}, Z", False),
        ("byte()", "M = case B of true -> #{}; false -> #{i=>1} end, map_get(i,M)", True),
        ("byte()", "M = case B of true -> #{}; false -> #{i=>1} end, #{i:=Z} = M, Z", True),
        ("byte()", "M = case B of true -> #{}; false -> #{i=>bad} end, #{i:=Z} = M, Z", False),
    ]:
        yield ("-spec run(boolean(),atom(),atom(),i|1,map(),#{atom()=>byte()},i)"
               f" -> {result}.\nrun(B,K,L,J,Open,Atoms,P) -> {body}.\n"), ok


def forwarded():
    # The caller can assume only what the producer declared.
    for source, result, ok in [
        ("{ok,byte()}", "{ok,integer()}", True),
        ("{ok,integer()}", "{ok,byte()}", False),
        ("{ok,byte()} | {error,atom()}", "{ok,byte()}", False),
        ("[byte()]", "[integer()]", True),
        ("[integer()]", "[byte()]", False),
        ("[byte() | atom()]", "[byte()] | [atom()]", False),
        ("#{i:=byte()}", "#{i=>byte()}", True),
        ("#{i=>byte()}", "#{i:=byte()}", False),
        ("#{i:=byte(),x:=atom()}", "#{i:=byte()}", True),
        ("#{x:=atom()}", "#{i=>byte()}", False),
        ("map()", "#{i=>byte()}", False),
        ("map()", "#{i=>term()}", True),
        ("#{i:=1|2}", "#{i:=1} | #{i:=2}", True),
        ("#{i:=1|2,t:=a|b}", "#{i:=1,t:=a} | #{i:=2,t:=b}", False),
        ("#{i=>1|2}", "#{i=>1} | #{i=>2}", True),
        ("#{i=>1|2}", "#{i=>1} | #{i:=2}", True),
        ("#{i=>1|2}", "#{i:=1} | #{i:=2}", False),
        ("#{i=>{}|{1}}", "#{i=>{}} | #{i=>{1}}", True),
        ("#{i=>{}|{1}}", "#{i:={}} | #{i:={1}}", False),
        ("#{i=>1|2,t=>a}", "#{i=>1,t=>a} | #{i=>2,t=>a}", True),
        ("#{i=>1|2,t=>a}", "#{i=>1,t:=a} | #{i=>2,t:=a}", False),
        ("#{i=>1|2,t=>a|b}", "#{i=>1,t=>a} | #{i=>2,t=>b}", False),
        ("map()", "#{i:=term()} | #{i=>1}", True),
        ("map()", "#{i:=term()} | #{i:=1}", False),
    ]:
        for body in ("produce(X)", "Y = produce(X), Y"):
            yield (f"-spec produce({source}) -> {source}.\nproduce(V) -> V.\n"
                   f"-spec run({source}) -> {result}.\nrun(X) -> {body}.\n"), ok


def contexts():
    # Only a direct literal can acquire the unique expected float format.
    # A variable already bound to a default float retains its format.
    rows = ["none", "{f32()}", "[f32()]", "#{i:=f32()}"]
    for order in (rows, reversed(rows)):
        target = " | ".join(order)
        for value, ok in (("1.5", True), ("X", True), ("F", False), ("1", False)):
            for aggregate in ("{" + value + "}", "[" + value + "]", "#{i=>" + value + "}"):
                expr = f"case B of true -> none; false -> {aggregate} end"
                for t, body in ((target, expr), ("ok", f"consume({expr})")):
                    yield (f"-spec consume({target}) -> ok.\nconsume(_) -> ok.\n"
                           f"-spec run(boolean(),f32()) -> {t}.\n"
                           f"run(B,X) -> F = 1.5, {body}.\n"), ok


def cases():
    for t, a, b, bad in SHAPES:
        for x, y, ok in [(a, b, True), (b, a, True), (a, bad, False), (bad, a, False)]:
            for i, (result, body) in enumerate(boundaries(t, x, y)):
                if i < 2 and x == bad:
                    continue
                yield program(t, result, body), ok
    yield from projections()
    yield from fields()
    yield from forwarded()
    yield from contexts()


def main():
    compiler = Path(sys.argv[1]).resolve()
    accepted = rejected = 0
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        source = root / "boundary.ebi"
        for code, ok in cases():
            source.write_text("-module(boundary).\n" + code)
            p = subprocess.run([compiler, "check", source], text=True, capture_output=True, cwd=root)
            assert p.returncode == (0 if ok else 1), (code, ok, p.stderr, p.stdout)
            if ok:
                accepted += 1
            else:
                assert "type mismatch" in p.stderr, (code, p.stderr)
                rejected += 1
        # Rejected values must fail before proof checking or native target
        # selection. A failed build cannot overwrite the previous publication.
        out = root / "out"
        out.mkdir()
        marker = out / "previous"
        marker.write_text("unchanged")
        for t, good, other, bad in SHAPES:
            prefix = "-module(boundary).\n-export([run/1]).\n"
            good_body = f"X = case B of true -> {good}; false -> {other} end, consume(X)"
            source.write_text(prefix + program(t, "ok", good_body))
            subprocess.run([compiler, "verify", source, "-o", root / "good"], cwd=root,
                           check=True, stdout=subprocess.DEVNULL)
            bad_body = f"X = case B of true -> {good}; false -> {bad} end, consume(X)"
            source.write_text(prefix + program(t, "ok", bad_body))
            for mode in ("verify", "build"):
                p = subprocess.run([compiler, mode, source, "-o", out], text=True,
                                   capture_output=True, cwd=root)
                assert p.returncode == 1 and "type mismatch" in p.stderr, (mode, p.stderr)
                if bad == "#{}":
                    assert "required key id is not guaranteed" in p.stderr, p.stderr
                assert list(out.iterdir()) == [marker] and marker.read_text() == "unchanged"

        for tail in ("bad", "case B of true -> []; false -> bad end"):
            source.write_text("-module(boundary).\n-spec run(boolean()) -> [byte()].\n"
                              f"run(B) -> [1 | {tail}].\n")
            p = subprocess.run([compiler, "check", source], text=True, capture_output=True, cwd=root)
            assert p.returncode == 1 and "proper list tail" in p.stderr, p.stderr

        # The public ABI does not transport arbitrary list or map values.
        for t in ("[byte()]", "#{id:=byte()}"):
            source.write_text("-module(boundary).\n-export([run/1]).\n"
                              f"-spec run({t}) -> {t}.\nrun(X) -> X.\n")
            subprocess.run([compiler, "verify", source, "-o", root / "good"], cwd=root,
                           check=True, stdout=subprocess.DEVNULL)
            p = subprocess.run([compiler, "build", source, "-o", out], text=True,
                               capture_output=True, cwd=root)
            assert p.returncode == 1 and "E_LLVM_UNSUPPORTED" in p.stderr, p.stderr
            assert list(out.iterdir()) == [marker] and marker.read_text() == "unchanged"
    print(f"{accepted} valid programs, {rejected} type mismatches, 2 invalid tails, "
          f"{len(SHAPES) + 2} verified, {2 * len(SHAPES) + 2} publication checks")


if __name__ == "__main__":
    main()
