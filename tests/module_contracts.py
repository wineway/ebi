"""A06/A07. Compare local calls, source dependencies and replayed checked interfaces."""
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


EBI = Path(sys.argv[1]).resolve()
CONTRACT = "E_INTERFACE_CONTRACT"


def invoke(root, *args, error=None):
    p = subprocess.run([EBI, *args], cwd=root, text=True, capture_output=True, timeout=60)
    msg = p.stdout + p.stderr
    assert p.returncode == int(error is not None), (args, error, msg)
    assert not re.search(r"internal error|Sanitizer|runtime error:|terminate called", msg), msg
    if error:
        assert error in p.stderr, (args, error, msg)
    return msg


def source(root, folder, module, text):
    path = root / folder / (module + ".ebi")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(f"-module({module}).\n{text}\n")
    return path


def package(root, src, folder, *dependencies):
    dest = root / folder
    invoke(root, "check", src, *dependencies, "--emit-interface", "-o", dest)
    return dest / (src.stem + ".ebii")


def inventory(folder):
    return {p.name: p.read_bytes() for p in folder.iterdir()}


# The provider's private alias has a different definition in the client.
# Imports of a specific arity must leave the client's other arities alone.
PROVIDER = """\
-export_ebi([take/1, optional/1, row/1, read/1, write/1, own/1, pick/2, peek/1,
             signal/0, later/0, quiet/0, divide/2, narrow/1, rounded/1]).
-export([plain/1]).
-export_type([item/0]).
-type payload() :: byte().
-type item() :: {ok, [#{id := payload()}]}.
-spec take(item()) -> ok.
take(_) -> ok.
-spec optional(#{id => payload()}) -> ok.
optional(_) -> ok.
-spec row(boolean()) -> #{id => payload()}.
row(true) -> #{id=>1};
row(false) -> #{}.
-spec read(buffer()) -> ok.
read(B) -> ebi_mem:read(B,0,0), ok.
-spec write(borrow_mut(buffer())) -> ok.
write(B) -> ebi_mem:write(B,0,<<>>), ok.
-spec own(unique(buffer())) -> buffer().
own(B) -> B.
-spec pick(unique(buffer()),buffer()) -> buffer().
pick(B,_) -> B.
-spec peek(buffer()) -> local(buffer()).
peek(B) -> B.
-spec signal() -> ok.
signal() -> io:format("ran").
-spec later() -> fun(() -> ok).
later() -> fun signal/0.
-spec quiet() -> ok.
quiet() -> ok.
-spec divide(i32(),i32()) -> integer().
divide(X,Y) -> X div Y.
-spec narrow(u8()) -> u8().
narrow(X) -> X.
-spec rounded(f32()) -> f32().
rounded(X) -> X.
-spec plain(payload()) -> payload().
plain(X) -> X.
-spec hidden() -> ok.
hidden() -> ok.
"""

IMPORTS = """-import(provider,[take/1, optional/1, row/1, read/1, write/1, own/1, pick/2,
                  peek/1, signal/0, later/0, quiet/0, divide/2, narrow/1, rounded/1, plain/1])."""
CLIENT = """-type payload() :: atom().
-spec take() -> payload().
take() -> local."""
MISMATCH = "type mismatch"
PERMISSION = "E_PERMISSION"
MOVED = "E_USE_AFTER_MOVE"
CONFLICT = "E_BORROW_CONFLICT"


def calls():
    # Parameter and result types, expression, diagnostic or immediate effect.
    for t, result, body, want in [
        ("boolean()", "ok", "@take({ok,[#{id=>255}]})", "∅"),
        ("boolean()", "ok", "local=take(), @take({ok,[]})", "∅"),
        ("boolean()", "ok", "@take({ok,[#{id=>256}]})", MISMATCH),
        ("boolean()", "ok", "@take({ok,[#{}]})", MISMATCH),
        ("boolean()", "ok", "@optional(#{})", "∅"),
        ("boolean()", "ok", "M=case B of true -> #{}; false -> #{id=>wrong} end, @optional(M)", MISMATCH),
        ("boolean()", "ok", "@optional(@row(B))", "∅"),
        ("boolean()", "#{id:=byte()}", "@row(B)", MISMATCH),
        ("boolean()", "#{id=>byte()}", "@row(B)", "∅"),
        ("boolean()", "byte()", "@plain(255)", "∅"),
        ("boolean()", "byte()", "@plain(256)", MISMATCH),
        ("boolean()", "ok", "@take({ok,[#{id=>@plain(255)}]})", "∅"),
        ("boolean()", "ok", "@take({ok,[#{id=>@plain(256)}]})", MISMATCH),
        ("boolean()", "boolean()", "@narrow(1) == 255", "∅"),
        ("u32()", "boolean()", "@narrow(1) == B", "E_NUMERIC_COMPARISON"),
        ("boolean()", "f32()", "@rounded(1.5)", "∅"),
        ("f64()", "f32()", "@rounded(B)", MISMATCH),
        ("boolean()", "ok", "@signal()", "{io}"),
        ("boolean()", "ok", "@take({@signal(),[]})", "{io}"),
        ("boolean()", "ok", "F = @later(), F()", "{io}"),
        ("boolean()", "ok", "@later(), @quiet()", "∅"),
        ("boolean()", "ok", "case B of true -> @signal(); false -> @quiet() end", "{io}"),
        ("boolean()", "integer()", "try @divide(7,0) catch error:badarith -> 41 end", "∅"),
        ("buffer()", "ok", "@read(B)", "{resource}"),
        ("buffer()", "ok", "@write(B)", PERMISSION),
        ("borrow_mut(buffer())", "ok", "@write(B), @read(B)", "{resource}"),
        ("borrow_mut(buffer())", "ok", "@own(B), ok", PERMISSION),
        ("unique(buffer())", "ok", "@read(B), @write(B), ebi_mem:free(B)", "{drop,resource}"),
        ("unique(buffer())", "ok", "A=B, C=@own(B), ebi_mem:free(C), @read(A)", MOVED),
        ("unique(buffer())", "ok", "C=@own(B), ebi_mem:free(C)", "{drop,resource}"),
        ("unique(buffer())", "ok", "C=@pick(B,B), ebi_mem:free(C)", CONFLICT),
        ("unique(buffer())", "ok", "L=@peek(B), @read(L), ebi_mem:free(B)", "E_LOCAL_ESCAPE"),
        ("unique(buffer())", "ok", "L=@peek(B), ebi_mem:read(L,0,0), ebi_mem:free(B)", "{drop,resource}"),
        ("unique(buffer())", "ok", "L=@peek(B), ebi_mem:free(B), ebi_mem:read(L,0,0), ok", MOVED),
    ]:
        yield t, "B", result, body, want, False
    for body, want in [("@quiet()", "∅"), ("@signal()", "E_PURE"),
                       ("@take({@signal(),[]})", "E_PURE"),
                       ("F = @later(), F()", "E_PURE_CALLBACK"), ("@later(), ok", "∅")]:
        yield "", "", "ok", body, want, True


def routes(client, src, lib):
    yield client, src
    yield src, client
    yield client, "-I", src.parent
    yield client, lib
    yield client, "-I", lib.parent


def clients(root, lib, src, caller):
    local_arity = "-spec take() -> atom().\ntake() -> local.\n"
    local = source(root, "one", "client", PROVIDER + local_arity + caller.replace("@", ""))
    yield local,
    for qualified in (True, False):
        prefix = "" if qualified else IMPORTS + "\n"
        client = source(root, "front", "client",
                        prefix + CLIENT + "\n" + caller.replace("@", "provider:" if qualified else ""))
        yield from routes(client, src, lib)


def call_matrix(root):
    src = source(root, "lib", "provider", PROVIDER)
    lib = package(root, src, "dist")
    passed = failed = 0
    for t, names, result, body, want, pure in calls():
        arity = int(bool(names))
        attr = "-check({run/0,[pure]}).\n" if pure else ""
        caller = f"{attr}-spec run({t}) -> {result}.\nrun({names}) -> {body}.\n"
        error = want if want == MISMATCH or want.startswith("E_") else None
        for route in clients(root, lib, src, caller):
            text = invoke(root, "check", *route, "--dump-core", error=error)
            if error:
                if body == "@row(B)":
                    assert "expected #{id := 0..255}, got #{id => 0..255}" in text, text
                failed += 1
                continue
            section = re.search(rf"^runtime client:run/{arity} .*?(?=^\S|\Z)", text, re.M | re.S)
            assert section and f"  effect now={want} " in section[0], (caller, route, want, text)
            explicit = lib in route or lib.parent in route
            assert ("interface provider rechecked" in text) == explicit
            passed += 1
    print("call matrix", passed, "accepted,", failed, "rejected")
    for prefix, result, body, want in [
        ("", "provider:item()", "{ok,[]}", None),
        ("", "provider:payload()", "1", "E_TYPE_VISIBILITY"),
        ("", "ok", "provider:hidden()", "function is private: provider:hidden/0"),
        ("", "ok", "provider:take()", "unknown function provider:take/0"),
        ("-import(provider,[hidden/0]).", "ok", "hidden()", "function is private: provider:hidden/0"),
        ("-import(provider,[take/0]).", "ok", "take()", "unknown function provider:take/0"),
    ]:
        client = source(root, "front", "client",
                        f"{prefix}\n-spec run() -> {result}.\nrun() -> {body}.")
        for route in routes(client, src, lib):
            invoke(root, "check", *route, error=want)


def transitive_owners(root):
    provider = source(root, "lib", "p", """-export_ebi([choose/2]).
-spec choose(unique(buffer()),unique(buffer())) -> buffer().
choose(A,B) -> select(A,B).
-spec select(unique(buffer()),unique(buffer())) -> buffer().
select(_,B) -> ebi_mem:read(B,0,0), B.""")
    middle = source(root, "wrapper", "mid", """-export_ebi([relay/1]).
-spec relay(unique({buffer(),buffer()})) -> {chosen,buffer()}.
relay({A,B}) -> {chosen,p:choose(B,A)}.""")
    client = source(root, "front", "leaf", """-import(mid,[relay/1]).
-export_ebi([run/2]).
-spec run(unique(buffer()), unique(buffer())) -> buffer().
run(A,B) -> {chosen,R}=relay({A,B}), R.""")
    lib = package(root, provider, "lib-dist")
    relay = package(root, middle, "mid-dist", lib)
    for i, route in enumerate([(provider, middle), (middle, lib), (relay,), ("-I", relay.parent)]):
        batch = package(root, client, f"out{i}", *route)
        summary = batch.read_text().split("\nDEFINITIONS\n")[0]
        assert [s.strip() for s in summary.splitlines() if s.startswith("  owner ")] == [
            'owner "leaf:run/2" result from argument 1',
            'owner "mid:relay/1" result.2/2[chosen] from argument 1.1/2',
            'owner "p:choose/2" result from argument 2',
        ], summary


def build_errors(root):
    provider = source(root, "lib", "table", """-export_ebi([take/1]).
-spec take({ok,[#{id:=byte()}]}) -> ok.
take(_) -> ok.""")
    lib = package(root, provider, "dist")
    dest = root / "out"
    for value, error in [("#{id=>3}", "E_LLVM_UNSUPPORTED"),
                         ("#{id=>256}", MISMATCH), ("#{}", MISMATCH)]:
        client = source(root, "front", "client", "-export([run/0]).\n-spec run() -> ok.\n"
                        "run() -> table:take({ok,[" + value + "]}).")
        for route in routes(client, provider, lib):
            msg = invoke(root, "build", *route, "--emit-interface", "-o", dest, error=error)
            if error == MISMATCH:
                assert "id := 0..255" in msg and "E_LLVM_UNSUPPORTED" not in msg, msg
            assert not dest.exists() or not inventory(dest)


def signatures():
    # The normalized type must distinguish values that have the same unquoted
    # spelling, and must retain the modes on fields nested inside a callback.
    def input_type(t):
        return f"-export_ebi([f/1]).\n-spec f({t}) -> ok.\nf(_) -> ok."

    for a, b in [
        ("#{id=>byte()}", "#{id:=byte()}"),
        ("{ok,[#{i:=u8(),x=>ok}]}", "{ok,[#{x:=ok,i:=u8()}]}"),
        ("fun((#{i=>atom()}) -> ok)", "fun((#{i:=atom()}) -> ok)"),
        ("fun(() -> #{i=>atom()})", "fun(() -> #{i:=atom()})"),
        ("#{id=>u8()}", "#{id=>byte()}"),
        ("{1,2}", "{'1',2}"),
        ("'integer()'", "integer()"),
        (r"'a\nb'", r"'a\\nb'"),
        ("'a | b'", "a|b"),
        ("{'a, b'}", "{a,b}"),
        ("[a|[a]]", "nonempty_list(a)"),
        ("#{'1'=>ok}", "#{1=>ok}"),
        ("f32()", "f64()"),
        ("fun((buffer())->buffer())", "fun((unique(buffer()))->buffer())"),
        ("borrow_mut(buffer())", "buffer()"),
    ]:
        yield input_type(a), input_type(b), False
    for a, b in [
        ("0..255", "byte()"),
        ("#{id:=byte(),tag=>ok}", "#{tag=>ok,id:=0..255}"),
        ("{ok,buffer()}", "{ok,ebi:borrow(ebi_mem:buffer())}"),
        ("fun((buffer())->buffer())", "fun((borrow(buffer()))->unique(buffer()))"),
        ("#{'id'=>ok}", "#{id=>ok}"),
    ]:
        yield input_type(a), input_type(b), True
    for before in [
        "-export([f/0]).\n-spec f() -> #{id=>byte()}.\nf() -> #{id=>2}.",
        "-export_type([item/0]).\n-type item() :: [#{id=>byte()}].\nf() -> ok.",
        "-type inner() :: #{id=>byte()}.\n" + input_type("{ok,inner()}"),
        "-callback consume(#{id=>byte()}) -> ok.\nf() -> ok.",
    ]:
        yield before, before.replace("id=>byte()", "id:=byte()"), False
    for sig, before, after in [
        ("f/0", "-spec f() -> ok.\nf() -> ok.", '-spec f() -> ok.\nf() -> io:format("hi").'),
        ("f/0", "-spec f() -> fun(() -> ok).\nf() -> fun() -> ok end.",
         '-spec f() -> fun(() -> ok).\nf() -> fun() -> io:format("hi") end.'),
        ("f/1", "-spec f(unique(buffer())) -> ok.\nf(_) -> ok.",
         "-spec f(unique(buffer())) -> ok.\nf(B) -> ebi_mem:free(B)."),
    ]:
        pre = f"-export_ebi([{sig}]).\n"
        yield pre + before, pre + after, False


def layouts():
    # Keep both declarations in both sources. Only the use site changes.
    record = """-record(item, {k :: u8(), v :: u16()}).
-layout(item, native).
-type rec() :: #item{}.
-type plain() :: {item,u8(),u16()}.
"""
    for sig in [
        "-export_ebi([f/1]).\n-spec f(rec()) -> ok.\nf(_) -> ok.",
        "-export_ebi([f/0]).\n-spec f() -> rec().\nf() -> #item{k=0,v=0}.",
        "-export_type([value/0]).\n-type value() :: rec().\nf() -> ok.",
        "-export_ebi([f/1]).\n-spec f(fun((#{i:=rec()}) -> ok)) -> ok.\nf(_) -> ok.",
    ]:
        yield record + sig, record + sig.replace("rec()", "plain()"), False
    refined = record + "-export_ebi([f/1]).\n-spec f(#item{k :: 1}) -> ok.\nf(_) -> ok."
    yield refined, refined.replace("k :: u8()", "k :: u16()"), False
    use = "-export_ebi([f/1]).\n-spec f(rec()) -> ok.\nf(_) -> ok."
    same_width = record.replace("v :: u16()", "v :: u8()") + use
    yield same_width, same_width.replace("k :: u8(), v :: u8()", "v :: u8(), k :: u8()"), False
    yield same_width, same_width.replace("f(rec())", "f(#item{})"), True


def owners():
    # Both implementations have identical signatures, effects and owners as
    # a set. The correspondence between each result and its source changes.
    for domain, result, before, after in [
        ("unique(buffer()),unique(buffer())", "{buffer(),buffer()}",
         "f(A,B) -> {A,B}.", "f(A,B) -> {B,A}."),
        ("unique({buffer(),buffer()})", "buffer()", "f({A,_}) -> A.", "f({_,B}) -> B."),
        ("unique({buffer(),buffer()})", "{buffer(),buffer()}",
         "f({A,B}) -> {A,B}.", "f({A,B}) -> {B,A}."),
        ("unique(buffer()),unique(buffer())", "{ok,{buffer(),buffer()}}",
         "f(A,B) -> {ok,{A,B}}.", "f(A,B) -> {ok,{B,A}}."),
        ("boolean(),unique(buffer()),unique(buffer())", "{a,buffer()}|{b,buffer()}",
         "f(true,A,_) -> {a,A}; f(false,_,B) -> {b,B}.",
         "f(true,_,B) -> {a,B}; f(false,A,_) -> {b,A}."),
        ("boolean(),unique(buffer()),unique(buffer())", "{a,buffer()}|{b,buffer()}",
         "f(K,A,B) -> case K of true -> {a,A}; false -> {b,B} end.",
         "f(K,A,B) -> case K of true -> {a,B}; false -> {b,A} end."),
    ]:
        n = 1 if domain.startswith("unique({") else domain.count(",") + 1
        sig = f"-export_ebi([f/{n}]).\n-spec f({domain}) -> {result}.\n"
        yield sig + before, sig + after, False
    link = """-export_ebi([f/2]).
-spec f(unique(buffer()),unique(buffer())) -> buffer().
f(A,B) -> choose(A,B).
-spec choose(unique(buffer()),unique(buffer())) -> buffer().
"""
    left = link + "choose(A,_) -> ebi_mem:read(A,0,0), A."
    yield left, link + "choose(_,B) -> ebi_mem:read(B,0,0), B.", False
    yield left, left.replace("choose(A,B).", "choose(B,A)."), False
    yield left, left.replace("A", "Renamed"), True
    pair = """-export_ebi([f/2]).
-spec f(unique(buffer()),unique(buffer())) -> {buffer(),buffer()}.
f(A,B) -> pair({A,B}).
-spec pair(unique({buffer(),buffer()})) -> {buffer(),buffer()}.
pair({A,B}) -> {A,B}."""
    yield pair, pair.replace("-> {A,B}.", "-> {B,A}."), False
    yield pair, pair.replace("pair({A,B}).", "pair({B,A})."), False
    extract = """-export_ebi([f/2]).
-spec f(unique(buffer()),unique(buffer())) -> buffer().
f(A,B) -> {_,X}=pair({A,B}), X.
-spec pair(unique({buffer(),buffer()})) -> {buffer(),buffer()}.
pair({X,Y}) -> {X,Y}."""
    yield extract, extract.replace("pair({A,B}),", "pair({B,A}),"), False
    recursive = """-export_ebi([f/3]).
-spec f(boolean(),unique(buffer()),unique(buffer())) -> buffer().
f(K,A,B) -> g(K,A,B).
-spec g(boolean(),unique(buffer()),unique(buffer())) -> buffer().
g(true,A,_) -> A;
g(false,A,B) -> f(true,B,A)."""
    yield recursive, recursive.replace("true,B,A", "true,A,B"), False


def compare_contracts(root, before, after, same):
    first = source(root, "old", "p", before)
    second = source(root, "new", "p", after)
    old = package(root, first, "old/out")
    new = package(root, second, "new/out")
    client = source(root, "front", "client", "-spec run() -> ok.\nrun() -> ok.")
    expected = None if same else CONTRACT
    for prior, src, lib, updated in ((first, second, old, new), (second, first, new, old)):
        msg = invoke(root, "check", src, "--require-interface", lib, error=expected)
        if expected:
            assert "expected " in msg and "actual " in msg, msg
        partition = b"\nDEFINITIONS\n"
        header, _ = lib.read_bytes().split(partition, 1)
        _, body = updated.read_bytes().split(partition, 1)
        stale = root / "p.ebii"
        stale.write_bytes(header + partition + body)
        invoke(root, "check", client, stale, error=expected)
        # A retained v3 package also binds exact source bytes. Check contract
        # drift first, then that independent constraint for equivalent changes.
        release = prior.parent / "release"
        package(root, prior, release)
        retained = package(root, client, release, lib)
        saved = inventory(release)
        publish_error = expected
        if same and retained.read_bytes().startswith(b"EBI-INTERFACE 3\n"):
            publish_error = "E_INTERFACE_BINDING"
        msg = invoke(root, "check", src, "--emit-interface", "-o", release, error=publish_error)
        if publish_error:
            assert "retained" in msg and inventory(release) == saved, msg
        else:
            assert (release / "p.ebii").read_bytes() == updated.read_bytes()


def main():
    with TemporaryDirectory() as tmp:
        call_matrix(Path(tmp))
    with TemporaryDirectory() as tmp:
        build_errors(Path(tmp))
    with TemporaryDirectory() as tmp:
        transitive_owners(Path(tmp))
    cases = [*signatures(), *layouts(), *owners()]
    for before, after, same in cases:
        with TemporaryDirectory() as tmp:
            compare_contracts(Path(tmp), before, after, same)
    print(len(cases), "contract pairs checked in both directions")


if __name__ == "__main__":
    main()
