"""B15 and PR4. Execute the actual derived map/ap with local callbacks."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from law_fixtures import FIXTURES, instance
from llvm_host import Host, check
from monad_fixtures import MONAD


def inventory(path):
    return {item.name: item.read_bytes() for item in path.iterdir()}


def inspect(out, levels):
    raw = (out / "closures.abi.json").read_bytes()
    abi = json.loads(raw)
    public = {e["function"]: e for e in abi["entries"] if e["visibility"] == "external"}
    widths = {"map_option/3": 4, "map_result/3": 1, "ap_option/3": 4, "ap_result/3": 1,
              "nested/2": 1, "twice/2": 16}
    check(public.keys() == {"closures:" + k for k in widths}, public)
    for key, width in widths.items():
        e = public["closures:" + key]
        check(e["payload"]["bytes"] == width and e["tagged"] == ("result" in key)
              and len(e["parameters"]) == int(key[-1])
              and all(x["bytes"] == 4 and x["passing"] == "scalar" for x in e["parameters"]), e)
    for e in abi["entries"]:
        check("fun(" not in json.dumps(e), e)
    for suffix in ("before.ll", "ll"):
        ir = (out / f"closures.{suffix}").read_text()
        check(not re.search(r"\b(?:call|invoke)\b[^@\n]*%\S+\(", ir)
              and "el_bind" not in ir and "Lawful" not in ir, (suffix, levels))
    return [str(abi["atoms"][key]) for key in ("denied", "missing")]


def run(work):
    lawful = sys.argv[-1] == "--laws"
    args = sys.argv[1:-1] if lawful else sys.argv[1:]
    host = Host([str(Path(args[0]).resolve()), *args[1:4], work, *args[4:]])
    host.compile(FIXTURES / "closures.cpp", work / "host.o")
    (work / "monad.ebi").write_text(MONAD)
    for name in ("result", "option"):
        filename = "bind_" + name + ".ebi"
        source = instance(name) if lawful else (FIXTURES / filename).read_text()
        (work / filename).write_text(source)
    source = (FIXTURES / "closures.ebi").read_text()
    main = work / "closures.ebi"
    main.write_text(source)
    out = work / "release"
    env = os.environ.copy()
    if not lawful:
        env.update(EBI_ROCQ=str(work / "absent"), EBI_ROCQCHK=str(work / "missing"))

    def build(*flags, reject=None):
        command = [host.ebi, "build", main.name, *flags, "--emit-llvm", "--dump-core",
                   "--dump-runtime", "-o", "release"]
        if lawful:
            command += ["--emit-rocq", "release/Laws.v"]
        p = subprocess.run(command, capture_output=True, text=True, timeout=600, cwd=work, env=env)
        check(p.returncode == int(bool(reject)) and (reject in p.stderr if reject else not p.stderr)
              and not any(t in p.stderr for t in ("internal error", "Sanitizer", "runtime error:")),
              (flags, reject, p.returncode, p.stderr[-1200:]))
        return p.stdout

    levels = [(), ("--no-inline",), ("--no-monad-normalization",),
              ("--no-inline", "--no-monad-normalization")]
    model = None
    for level in range(4):
        for flags in ([levels[level]] if lawful else levels):
            core, runtime = build(f"-O{level}", *flags).split("runtime-core entry=")
            check(runtime.count(" lambda ") >= 5 and "captures=[" in runtime
                  and "el_bind" not in runtime and "Lawful" not in runtime, runtime[-300:])
            check(core.count("  rocq verified law ") == (24 if lawful else 0), core[-400:])
            if lawful:
                data = (out / "Laws.v").read_bytes()
                check(data.count(b"Polymorphic Definition el_") == 34 and
                      (model is None or data == model), "changed law model")
                model = data
            atoms = inspect(out, (level, flags))
            host.link(work / "probe", out / "closures.o", work / "host.o",
                      flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
            result = host.run(work / "probe", *atoms)
            check(result == "444 observations\n", result)
            print("PASS", "lawful" if lawful else "ordinary", f"O{level}", *flags, result.strip())
    if lawful:
        return

    # This closure owns a fresh buffer on each invocation. The additional
    # allocation and free must occur between the two existing events.
    main.write_text(source.replace(
        "G = fun(V) -> F(V) end,",
        "G = fun(V) -> {ok,B} = heap:zalloc(1), ebi_mem:free(B), F(V) end,"))
    build("-O3")
    atoms = inspect(out, ("-O3",))
    host.link(work / "probe", out / "closures.o", work / "host.o",
              flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
    result = host.run(work / "probe", *atoms, "nested-alloc")
    check(result == "450 observations\n", result)
    # A closed selection stores an SSA discriminator and the selected
    # captures. Only that target can run, even through derived ap. Test
    # both a local owner and a named alternative with the same events.
    for arm, body in [
        ("bind_option:pure(below(0))", """
-spec below(i32()) -> fun((i32()) -> boolean()).
below(T) -> mark(1), fun(V) -> {ok,B} = heap:zalloc(3), ebi_mem:free(B), V < T end.
"""),
        ("mark(1), bind_option:pure(fun below/1)", """
-spec below(i32()) -> boolean().
below(V) -> mark(3), V < 0.
"""),
    ]:
        main.write_text(source.replace("4 -> bind_option:pure(above(0));", f"4 -> {arm};") + body)
        build("-O3", "--no-inline")
        atoms = inspect(out, ("-O3", "--no-inline"))
        host.link(work / "probe", out / "closures.o", work / "host.o",
                  flags=["-Wl,--wrap=ebi_rt_v1_alloc"])
        result = host.run(work / "probe", *atoms, "reverse")
        check(result == "444 observations\n", result)
    main.write_text(source)
    saved = inventory(out)
    # This switch also turns off the private layout for option_input/2.
    build("--no-variant-layout", reject="E_LLVM_UNSUPPORTED")
    check(inventory(out) == saved, "partial publication without variant layouts")
    invalid = [
        ("wrap_option(Flag, T), option_input(Flag, I)",
         "bind_option:pure(fun twice/2), option_input(Flag, I)", "type mismatch"),
        ("wrap_result(Flag, T), result_input(Flag, I)",
         "bind_result:pure(fun above/1), result_input(Flag, I)", "type mismatch"),
        ("4 -> bind_option:pure(above(0));", "4 -> bind_option:pure(fun below/1);",
         "cannot preserve a selected callback across suspension"),
    ]
    for old, new, reason in invalid:
        check(source.count(old) == 1, old)
        main.write_text(source.replace(old, new) +
                        "\n-spec below(i32()) -> boolean().\nbelow(V) -> receive _ -> V < 0 end.\n")
        build("-O3", reject=reason)
        check(inventory(out) == saved, ("lost previous batch", reason))
    print("PASS callback type, storage, target and publication boundaries")


with TemporaryDirectory(prefix="ebi-closures-") as tmp:
    run(Path(tmp))
