"""Preserve v3 source bindings across publication, including private copies."""

import fcntl
import os
from pathlib import Path
import select
import subprocess
import sys
from tempfile import TemporaryDirectory

from frontend_cases import executable

EBI, = map(executable, sys.argv[1:])
CASES = Path(__file__).resolve().parent / "heap_updates"


def invoke(*args, error=None):
    p = subprocess.run([EBI, *args], cwd=root, text=True, capture_output=True, timeout=60,
                       env=dict(os.environ, EBI_ROCQ=str(root / "missing")))
    if p.returncode != int(error is not None) or error and error not in p.stderr:
        raise AssertionError((args, p.returncode, p.stdout[-300:], p.stderr[-700:]))
    return p.stderr if error else p.stdout


def files(directory):
    return {p.relative_to(directory): p.read_bytes() for p in directory.rglob("*") if p.is_file()}


def restore_before_publish(args, path, original):
    # Hold the same parent lock as publication. The first byte of --dump-core
    # marks a completed frontend read, before emission and before that lock.
    fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        with subprocess.Popen([EBI, *args, "--dump-core"], cwd=root, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE) as child:
            try:
                assert select.select([child.stdout], [], [], 45)[0] and child.stdout.read(1)
                path.write_bytes(original)
                fcntl.flock(fd, fcntl.LOCK_UN)
                _, err = child.communicate(timeout=60)
                assert child.returncode == 1, err
                return err.decode()
            finally:
                if child.poll() is None:
                    child.kill()
    finally:
        os.close(fd)


def rejected(directory, retained, module, *args, restore=None, action="build"):
    previous = files(directory)
    request = (action, *args, "-o", directory)
    if restore is None:
        message = invoke(*request, error="E_INTERFACE_BINDING:")
    else:
        message = restore_before_publish(request, *restore)
        assert "E_INTERFACE_BINDING:" in message, message
    assert retained in message and module in message and "rebuild" in message, message
    assert files(directory) == previous
    return message


def retained():
    producer = root / "source/move_set.ebi"
    original = (CASES / producer.name).read_bytes()
    changed = original.replace(b"<<42>>", b"<<43>>")
    assert changed != original
    producer.write_bytes(original)
    dest = root / "retained"
    package = dest / "move_set.ebii"
    options = ["--allocation-report", "--layout-report", "--opt-report", "--emit-llvm"]
    invoke("build", producer, *options, "--emit-interface", "-o", dest)
    assert package.read_bytes().startswith(b"EBI-INTERFACE 3\n")
    (dest / "notes.txt").write_text("unrelated")
    invoke("build", producer, *options, "-o", dest)
    producer.write_bytes(changed)
    # Contract compatibility remains useful independently of publication.
    invoke("check", producer, "--require-interface", package)
    rejected(dest, package.name, "move_set", producer, *options)
    invoke("build", producer, *options, "--emit-interface", "-o", dest)
    assert changed in package.read_bytes()
    assert (dest / "notes.txt").read_text() == "unrelated"


def dependencies():
    # An embedded dependency gets its own source identity in the consumer.
    owner = root / "source/cell_owner.ebi"
    original = (CASES / owner.name).read_bytes()
    owner.write_bytes(original)
    client = root / "client/client.ebi"
    client.write_bytes((CASES / client.name).read_bytes())
    dest = root / "shared"
    invoke("build", owner, "--emit-interface", "-o", dest)
    invoke("build", client, "-I", dest, "--emit-interface", "-o", dest)
    assert original in (dest / "client.ebii").read_bytes()
    # Rebuild from the retained producer, with no loose owner source nearby.
    invoke("build", client, "-I", dest, "-o", dest)
    checked = root / "interfaces"
    invoke("check", owner, "--emit-interface", "-o", checked)
    invoke("check", client, "-I", checked, "--emit-interface", "-o", checked)
    assert set(files(checked)) == {Path("client.ebii"), Path("cell_owner.ebii")}
    changed = original.replace(b"alloc(41)", b"alloc(40)")
    assert original != changed
    owner.write_bytes(changed)
    # Replacing the producer and its own package still leaves the private copy.
    rejected(dest, "client.ebii", "cell_owner", owner, "--emit-interface")
    rejected(checked, "client.ebii", "cell_owner", owner, "--emit-interface", action="check")
    # Do not leave a previous native object beside a new interface.
    before = files(dest)
    invoke("check", owner, "--emit-interface", "-o", dest, error="E_OUTPUT_COLLISION:")
    assert before == files(dest)


def parsed_bytes():
    producer = root / "source/typed_counter.ebi"
    original = (CASES / producer.name).read_bytes()
    producer.write_bytes(original)
    dest = root / "parsed"
    invoke("build", producer, "--emit-interface", "-o", dest)
    # Editing a source after the frontend read must not make incompatible
    # staged code look compatible at the publication lock.
    changed = original.replace(b"41, 42", b"41, 43")
    assert original != changed
    producer.write_bytes(changed)
    rejected(dest, "typed_counter.ebii", "typed_counter", producer,
             restore=(producer, original))
    assert producer.read_bytes() == original


def headers():
    owner = root / "headers/cell_owner.ebi"
    outer = owner.parent / "api/outer.hrl"
    leaf = outer.parent / "leaf.hrl"
    outer.parent.mkdir(parents=True)
    owner.write_bytes(b'-include("api/outer.hrl").\n' + (CASES / owner.name).read_bytes())
    head = b'-include("leaf.hrl").\n'
    inner = b'-include("outer.hrl").\n-spec hints:get() -> integer().\n'
    changed = inner.replace(b"integer()", b"binary()")
    outer.write_bytes(head)
    leaf.write_bytes(inner)
    dest, clients = root / "header-package", root / "header-client"
    package = dest / "cell_owner.ebii"
    invoke("build", owner, "--emit-interface", "-o", dest)
    client = root / "client/client.ebi"
    client.write_bytes((CASES / client.name).read_bytes())
    invoke("build", client, "-I", dest, "--emit-interface", "-o", clients)
    invoke("build", client, "-I", dest, "-o", clients)
    # Same basename, different directory and unrelated source. Load this
    # one first so a global filename table would select the wrong header.
    other = root / "other/other.ebi"
    other.parent.mkdir()
    other.write_text('-module(other). -include("leaf.hrl"). -export([f/0]). -spec f() -> u32(). f() -> 17.\n')
    (other.parent / "leaf.hrl").write_text("-spec separate:get() -> atom().\n")
    invoke("build", other, owner, "-o", dest)
    outer.write_bytes(head + b"% revised\n")
    assert outer.name in rejected(dest, package.name, "cell_owner", owner)
    outer.write_bytes(head)
    leaf.write_bytes(changed)
    invoke("check", owner, "--require-interface", package)
    assert leaf.name in rejected(dest, package.name, "cell_owner", owner,
                                 restore=(leaf, inner))
    assert leaf.read_bytes() == inner
    # An archive must supply exactly one copy of the expected header.
    data = package.read_bytes()
    entry = b"8\nleaf.hrl\n" + str(len(inner)).encode() + b"\n" + inner + b"\n"
    assert data.count(entry) == 1
    for replacement in (b"", entry + entry):
        package.write_bytes(data.replace(entry, replacement))
        assert leaf.name in rejected(dest, package.name, "cell_owner", owner)
    package.write_bytes(data)
    # Definition deduplication must not let a second imported library
    # silently borrow a missing transitive header from the first one.
    duplicate = root / "second.ebii"
    duplicate.write_bytes(data)
    invoke("build", client, package, duplicate, "-o", clients)
    duplicate.write_bytes(data.replace(entry, b""))
    assert leaf.name in rejected(clients, "client.ebii", "cell_owner", client, package, duplicate)
    # Both the loose owner and a reimported owner carry their own header
    # bindings when checked against the consumer's embedded copy.
    leaf.write_bytes(changed)
    assert leaf.name in rejected(clients, "client.ebii", "cell_owner", owner, "--emit-interface")
    invoke("build", owner, "--emit-interface", "-o", dest)
    assert leaf.name in rejected(clients, "client.ebii", "cell_owner", client, "-I", dest)


def ambiguous_headers():
    # Both modules originally resolve the same header through -I. A local
    # override now gives a single packaged filename two distinct bindings.
    shared = root / "common"
    shared.mkdir()
    header = shared / "shared.hrl"
    header.write_bytes(b"% shared\n")
    owner = root / "headers/move_set.ebi"
    other = root / "other/standalone.ebi"
    owner.write_bytes(b'-include("shared.hrl").\n' + (CASES / owner.name).read_bytes())
    other.write_text('-module(standalone). -include("shared.hrl"). -export([f/0]). -spec f() -> u32(). f() -> 17.\n')
    dest = root / "shared-headers"
    args = [owner, other, "-I", shared]
    invoke("build", *args, "--emit-interface", "-o", dest)
    invoke("build", *args, "-o", dest)
    (other.parent / header.name).write_bytes(header.read_bytes())
    assert header.name in rejected(dest, "move_set.ebii", "standalone", *args)


def legacy():
    path = root / "source/plain.ebi"
    header = path.parent / "note.hrl"
    header.write_bytes(b"% original\n")
    original = (b'-include("note.hrl").\n'
                b"-module(plain). -export([f/0]). -spec f() -> u32(). f() -> 42.\n")
    path.write_bytes(original)
    dest = root / "legacy"
    invoke("build", path, "--emit-interface", "-o", dest)
    old = (dest / "plain.ebii").read_bytes()
    assert old.startswith(b"EBI-INTERFACE 2\n")
    # A module with no storage operations can also be a dependency of v3.
    owner = root / "source/typed_counter.ebi"
    owner.write_bytes((CASES / owner.name).read_bytes())
    shared = root / "with-plain"
    invoke("build", owner, path, "--emit-interface", "-o", shared)
    assert original in (shared / "typed_counter.ebii").read_bytes()
    old_obj = (dest / "plain.o").read_bytes()
    path.write_bytes(original.replace(b"42", b"43"))
    header.write_bytes(b"% revised\n")
    invoke("build", path, "-o", dest)
    assert old == (dest / "plain.ebii").read_bytes()
    assert old_obj != (dest / "plain.o").read_bytes()
    rejected(shared, "typed_counter.ebii", "plain", path)
    # Downgrading the envelope cannot hide another module's extension. A
    # v3 header on an entirely v2 package is equally inconsistent.
    for directory, name, version in ((shared, "typed_counter.ebii", 2), (dest, "plain.ebii", 3)):
        package = directory / name
        _, contents = package.read_bytes().split(b"\n", 1)
        package.write_bytes(f"EBI-INTERFACE {version}\n".encode() + contents)
        previous = files(directory)
        invoke("build", path, "-o", directory, error="E_INTERFACE: resource summary version")
        assert files(directory) == previous


with TemporaryDirectory(prefix="ebi-retained-cells-") as tmp:
    root = Path(tmp)
    (root / "source").mkdir()
    (root / "client").mkdir()
    retained()
    dependencies()
    parsed_bytes()
    headers()
    ambiguous_headers()
    legacy()
    print("PASS retained v3 definitions, transitive headers, embedded sources, rollback and v2 compatibility")
