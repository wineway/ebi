"""A07. Distinguish rechecking embedded definitions from comparing a saved summary."""
from pathlib import Path
from tempfile import TemporaryDirectory

from module_contracts import CONTRACT, inventory, invoke, package, source


ENCODING = b"type-origin-format 2\n"


def change_encoding(data, replacement):
    magic, size, entry, length, body = data.split(b"\n", 4)
    summary, rest = body[:int(length)], body[int(length):]
    assert summary.splitlines(keepends=True)[2] == ENCODING
    summary = summary.replace(ENCODING, replacement, 1)
    return b"\n".join([magic, size, entry, str(len(summary)).encode(), summary + rest])


def check(root, current, original, replacement):
    def provider(directory, body):
        return source(root, directory, "p", "-export_ebi([f/1]).\n" + body + "\nf(_) -> ok.")

    client = source(root, "user", "client", "-spec run() -> ok.\nrun() -> ok.")
    candidate = provider("new", current)
    old = provider("original", original)
    batch = root / "release"
    lib = package(root, candidate, batch)
    retained = package(root, client, batch, lib)
    # Reproduce an ambiguous old summary. Each package retains its own
    # well-formed, byte-counted source closure.
    old_lib = package(root, old, "old")
    old_client = package(root, client, "old", old_lib)
    for path, embedded in ((lib, old_lib), (retained, old_client)):
        separator = b"\nDEFINITIONS\n"
        header = path.read_bytes().split(separator, 1)[0]
        definitions = embedded.read_bytes().split(separator, 1)[1]
        path.write_bytes(change_encoding(header + separator + definitions, replacement))
    saved = inventory(batch)

    # All consumers require the same current encoding, including when
    # the embedded definitions would happen to produce the same spelling.
    invoke(root, "check", client, lib, error=CONTRACT)
    invoke(root, "check", candidate, "--require-interface", lib, error=CONTRACT)
    msg = invoke(root, "check", candidate, "--emit-interface", "-o", batch, error=CONTRACT)
    assert "retained" in msg and inventory(batch) == saved, msg

    # Rebuild both modules from source and verify the replacement contract.
    result = package(root, client, "rebuilt", candidate)
    assert ENCODING in result.read_bytes()
    invoke(root, "check", client, candidate, "--require-interface", result)


record = """-record(item, {k :: u8()}).
-layout(item, native).
-type rec() :: #item{}.
-type plain() :: {item,u8()}.
"""
numeric = "-spec f(1) -> ok."
for a, b, header in [
    (numeric, numeric, b""),
    (numeric, "-spec f('1') -> ok.", b""),
    (record + "-spec f(plain()) -> ok.", record + "-spec f(rec()) -> ok.", b""),
    (numeric, numeric, b"type-origin-format 1\n"),
    (numeric, numeric, b"type-origin-format 77\n"),
]:
    with TemporaryDirectory() as tmp:
        check(Path(tmp), a, b, header)


def named_receiver(root, before, after):
    # Keep the entire module closure fixed. Losing the constructor can
    # otherwise be hidden by a separate missing-dependency diagnostic.
    from monad_fixtures import MONAD
    from shutil import copyfile

    def provider(directory, body):
        path = source(root, directory, "api", """-export_ebi([f/1]).
-spec pin(bind_result:result(i32())) -> bind_redirect:result(i32()).
pin(X) -> X.
""" + body)
        (path.parent / "monad.ebi").write_text(MONAD)
        for module in ("bind_result.ebi", "bind_redirect.ebi"):
            copyfile(Path(__file__).parent / "variants" / module, path.parent / module)
        return path

    client = source(root, "client", "consumer", "-spec run() -> ok.\nrun() -> ok.")
    original = provider("before", before)
    changed = provider("after", after)
    old = package(root, original, "batch")
    package(root, client, "batch", old)
    batch = inventory(old.parent)
    invoke(root, "check", original, "--require-interface", old)
    error = invoke(root, "check", changed, "--require-interface", old, error=CONTRACT)
    assert "bind_result:result" in error and "bind_redirect:result" in error, error
    invoke(root, "check", changed, "--emit-interface", "-o", old.parent, error=CONTRACT)
    assert inventory(old.parent) == batch
    new = package(root, changed, "rebuilt")
    invoke(root, "check", changed, "--require-interface", new)
    split = b"\nDEFINITIONS\n"
    old.write_bytes(old.read_bytes().split(split, 1)[0] + split + new.read_bytes().split(split, 1)[1])
    invoke(root, "check", client, old, error=CONTRACT)


for template in (
    "-spec f(i32()) -> M:result(i32()).\nf(_) -> {error, original}.",
    "-spec f({tag, M:result(i32())}) -> ok.\nf(_) -> ok.",
    "-spec f(fun((i32()) -> M:result(i32()))) -> ok.\nf(_) -> ok.",
    "-type box(A) :: {boxed, A}.\n-spec f(box(M:result(i32()))) -> ok.\nf(_) -> ok.",
    "-type phantom(_A) :: value.\n-spec f(phantom(M:result(i32()))) -> ok.\nf(_) -> ok.",
):
    with TemporaryDirectory() as tmp:
        named_receiver(Path(tmp), template.replace("M:", "bind_result:"),
                       template.replace("M:", "bind_redirect:"))
