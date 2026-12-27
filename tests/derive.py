"""B12. Inspect EBI/1 field order, canonical framing and generated rejection paths."""
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

EBI = Path(sys.argv[1]).resolve()

SCHEMA = """-module(users).
-export([encode_user/1, decode_user/1, compare_user/2,
         compare_score/2, encode_color/1, decode_color/1]).
-type user() :: #{id := integer(), name := binary()}.
-derive(user, [encode, decode, compare]).
-type score() :: #{z := integer(), a := binary()}.
-derive(score, [compare]).
-type channel() :: 0..255.
-type color() :: #{red := channel(), active := boolean(), tag := up | down}.
-derive(color, [encode, decode]).
"""


def invoke(*args, code=None):
    env = dict(os.environ, EBI_ROCQ=str(root / "ordinary-code-has-no-rocq-dependency"))
    run = subprocess.run(args, cwd=root, text=True, timeout=45, env=env, capture_output=True)
    output = (run.stdout + run.stderr).strip()
    if run.returncode != int(bool(code)) or (code and not re.search(
            rf"\w+\.(ebi|hrl):\d+:\d+: error: {code}\b", output)):
        raise AssertionError(f"{args} expected {code or 'success'}, got {run.returncode}\n{output}")
    return output


def lowering():
    (root / "users.ebi").write_text(SCHEMA)
    dump = invoke(EBI, "check", "users.ebi", "--dump-core", "--dump-runtime")
    for op in ["encode", "decode", "compare"]:
        assert f"derived {op} for user/0 format EBI/1" in dump
    ir = {row.split("/", 1)[0]: row for row in dump.split("  function users:")[1:]}

    # Length fields are 16-bit for counts and keys, 64-bit for payloads.
    for name, fields in (("user", [(b"id", 1), (b"name", 2)]),
                         ("color", [(b"red", 1), (b"active", 3), (b"tag", 3)])):
        header = [*b"EBI\x01", len(fields), 16]
        for key, tag in fields:
            header += [len(key), 16, *key, tag, 64]
        for operation in ("encode", "decode"):
            body = ir[operation + "_" + name]
            values = [int(n) for n in re.findall(r"arg\[\d+\] int (\d+) ", body)]
            assert any(values[i:i+len(header)] == header for i in range(len(values))), values
            if operation == "encode":
                assert "atom extra_field" in body and "call erlang:map_size" in body
                assert body.count("call erlang:byte_size") == len(fields)
            else:
                for mark in ("bad_format", "bad_value"):
                    assert "atom " + mark in body, body
                assert "call erlang:binary_to_integer" in body
                assert "call erlang:integer_to_binary" in body

    for name, names in (("compare_user", ["id", "name"]), ("compare_score", ["z", "a"])):
        atoms = re.findall(r"atom (\w+) ::", ir[name])
        assert [a for a in dict.fromkeys(atoms) if a in names] == names, atoms
        assert {"lt", "gt", "eq"} <= set(atoms), atoms
    assert "atom bad_atom" in ir["decode_color"]
    # A derived map entry has no sound native ABI yet.
    invoke(EBI, "build", "users.ebi", "-o", "out", code="E_LLVM_UNSUPPORTED")
    assert not (root / "out/users.o").exists()
    print("PASS EBI/1 frame, field ordering and generated rejection paths")


def reject(label, body, code):
    (root / "bad.ebi").write_text("-module(bad).\n" + body + "\n")
    invoke(EBI, "build", "bad.ebi", "-o", "rejected", code=code)
    assert not (root / "rejected/bad.o").exists()
    print("PASS", label)


with TemporaryDirectory(prefix="ebi-derive-") as directory:
    root = Path(directory)
    lowering()

    source = "-type user() :: #{id := integer(), name := binary()}.\n"
    request = "-derive(user,[encode]).\n"
    reject("unknown operation", source + "-derive(user,[pack]).", "E_DERIVE")
    reject("empty request", source + "-derive(user,[]).", "E_DERIVE")
    reject("unknown type", request, "E_DERIVE_TYPE")
    reject("wrong subject", "-type user() :: {id,integer()}.\n" + request, "E_DERIVE_TYPE")
    reject("duplicate request", source + request + request, "E_DERIVE_CONFLICT")
    reject("function conflict", source + request + "encode_user(_) -> ok.", "E_DERIVE_CONFLICT")
    reject("spec conflict", source + "-spec encode_user(user()) -> binary().\n" + request,
           "E_DERIVE_CONFLICT")
    reject("optional field", "-type user() :: #{name => binary()}.\n" + request, "E_DERIVE_FIELD")
    reject("unbounded atom", "-type user() :: #{name := atom()}.\n" + request, "E_DERIVE_FIELD")
    reject("repeated key", "-type user() :: #{id := integer(),id := integer()}.\n" + request,
           "E_DERIVE_FIELD")
    for field in ("{ok,unique(buffer())}", "#{key := borrow(buffer())}",
                  "none | {some,local(integer())}", "[borrow_mut(buffer())]"):
        reject(field, f"-type nested() :: {field}.\n-type user() :: #{{payload := nested()}}.\n"
               + request, "E_DERIVE_RESOURCE")

    (root / "helper.ebi").write_text("""-module(helper).
-export_ebi([encode_user/1, decode_user/1]).
-type user() :: #{id := integer(), name := binary()}.
-derive(user,[encode,decode]).
""")
    (root / "client.ebi").write_text("""-module(client).
-export([main/0]).
-spec main() -> ok.
main() ->
    U = #{id => 42, name => <<69,98,105>>},
    {ok,B} = helper:encode_user(U),
    {ok,U} = helper:decode_user(B),
    ok.
""")
    dump = invoke(EBI, "check", "client.ebi", "--dump-runtime")
    assert dump.count("call helper:encode_user -> helper:encode_user/1") == 1, dump
    assert dump.count("call helper:decode_user -> helper:decode_user/1") == 1, dump
    print("PASS checked entry and caller")
