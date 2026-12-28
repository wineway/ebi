"""A07. Distinguish rechecking embedded definitions from comparing a saved summary."""
from pathlib import Path
from tempfile import TemporaryDirectory

from module_contracts import CONTRACT, inventory, invoke, package, source


ENCODING = b"type-origin-format 1\n"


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

    # Only import actually rechecks the original definitions. It still
    # compares their entire contract and rejects an unknown encoding.
    unchanged = current == original and not replacement
    invoke(root, "check", client, lib, error=None if unchanged else CONTRACT)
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
    (numeric, numeric, b"type-origin-format 77\n"),
]:
    with TemporaryDirectory() as tmp:
        check(Path(tmp), a, b, header)
