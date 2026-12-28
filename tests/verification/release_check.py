"""Compare release data offline. This command never runs archived programs or proofs."""

import argparse
import json
import math
from pathlib import Path
import re
import sys

from check import expected_evidence, inspect_model, load_cases, require, sha
from milestone import write_json
from release import (PROFILES, SCHEMA, TOOLS, inputs, manifest, negatives, read_tree,
                     recipe, steps, tool_lock)


def decode(data):
    def unique(pairs):
        result = dict(pairs)
        require(len(result) == len(pairs), "duplicate JSON key")
        return result
    return json.loads(data, object_pairs_hook=unique)


def take(files, folder):
    prefix = folder + "/"
    return {name[len(prefix):]: files.pop(name) for name in list(files) if name.startswith(prefix)}


def timing(row):
    result = {k: row[k] for k in ("seconds", "cpu_seconds", "max_rss_kib")}
    require(all(type(v) in (float, int) and math.isfinite(v) and v >= 0 for v in result.values())
            and row["max_rss_kib"] > 0, f"invalid measurements {result}")
    return result


def release_batch(profile, sources, batch):
    modules = [file[:-4] for file in sources if file.endswith(".ebi")]
    interface = modules[0] + ".ebii"
    names = {mod + suffix for mod in modules for suffix in (".abi.json", ".o", ".before.ll", ".ll")}
    names.add(interface)
    if profile != "plain":
        names.add("Model.v")
    require(set(batch) == names, f"unexpected release files {set(batch) ^ names}")
    header, sep, definitions = batch[interface].partition(b"DEFINITIONS\n")
    version = 4 if profile == "iris" else 2
    magic, size, entry, length, body = header.split(b"\n", 4)
    require(sep and magic == f"EBI-INTERFACE {version}".encode(), "interface version")
    contract, tail = body[:int(length)], body[int(length):]
    require(entry == modules[0].encode() and int(size) == len(entry) and tail.startswith(b"\n"),
            "interface entry or size")
    compiler = re.match(rb"compiler (\S+) contract 2\nlogical ABI ebi-v1 word=64 layout=linux-x86_64\n",
                        contract)
    require(compiler is not None, "interface target")
    expected = b""
    for mod in sorted(modules):
        file = mod + ".ebi"
        expected += f"{len(file)}\n{file}\n{len(sources[file])}\n".encode() + sources[file] + b"\n"
    require(definitions == expected, "interface differs from the source closure")
    if profile == "iris":
        require(tail.startswith(b"\nPROOF-SEMANTICS 1\nMEMORY-CONTRACT 1\n1\n2\n") and
                tail.count(sources["local_size.memory"]) == 1 and
                tail.count(b"operation=8 theorem=ebi_memory_reserve word-bits=64 ") == 1,
                "missing allocation contract")
    else:
        require(tail == b"\n", "unexpected memory contract")

    compilers = set()
    for module in modules:
        abi = decode(batch[module + ".abi.json"])
        obj = batch[module + ".o"]
        require(abi["module"] == module and abi["target"] == "x86_64-unknown-linux-gnu"
                and abi["object_bytes"] == len(obj) and abi["optimization"] == 2
                and abi["stage"] == "relocatable ELF" and abi["status"]["ok"] == 0
                and obj[:6] == b"\x7fELF\x02\x01" and obj[16:20] == b"\x01\0>\0",
                f"{module}: inconsistent native target")
        compilers.add(abi["compiler"])
        key = "reserve/1" if module == "local_size" else "main/0"
        symbol = f"ebi_{len(module)}_{module}_" + key.replace("/", "_")
        public = [item for item in abi["entries"] if item["visibility"] == "external"]
        require(len(public) == 1 and public[0]["function"] == f"{module}:{key}" and
                public[0]["symbol"] == symbol and symbol.encode() in obj, f"{module}: native entry")
        payload = public[0]["payload"]
        require(len(public[0]["parameters"]) == int(module == "local_size") and
                public[0]["tagged"] == (module == "local_size") and
                payload["passing"] == "caller-owned result slot" and
                payload["bytes"] == (4 if profile == "plain" else 16), f"{module}: public ABI")
        for suffix in (".ll", ".before.ll"):
            data = batch[module + suffix]
            require(abi["companion_sha256"][suffix] == sha(data)
                    and b"@" + symbol.encode() + b"(" in data and b"plus_zero" not in data,
                    f"{module}: inconsistent LLVM companion")
        if module == "local_size":
            require([(event["action"], event["resource_id"], event["source"])
                     for event in abi["ownership"]] ==
                    [("acquire", 1, "local_size.ebi:6:10"), ("drop", 1, "local_size.ebi:7:9")],
                    "changed allocation or scope cleanup")
        else:
            word = b"i32" if profile == "plain" else b"i128"
            require(b"store " + word + b" 42, ptr %out" in batch[module + ".ll"], "native constant")
    require(len(compilers) == 1, "mixed LLVM versions")
    return {"ebi": compiler[1].decode(), "llvm": compilers.pop(), "interface": version,
            "target": "x86_64-unknown-linux-gnu"}


def evidence(profile, batch, core):
    typed, runtime = core.split("runtime-core entry=")
    require("body[0] int 42 " in runtime and "plus_zero" not in runtime, "unexpected erasure")
    goals = re.findall(r"^  goal .*", typed, re.M)
    observed = re.findall(r"^  (?:rocq |memory ).*", typed, re.M)
    if profile == "plain":
        require(not goals and not observed and runtime.startswith("plain wordBits=64\n"),
                "ordinary build acquired proof obligations")
        return []
    model = batch["Model.v"].decode()
    row = load_cases()["plus_auto"]
    names, claims = expected_evidence(row)
    inspect_model("plus_auto", row, model.partition("Definition ebi_goal_2 ")[0])
    expected = [f"  goal #1 {row['goals'][0]}"]
    scope = []
    if profile == "iris":
        expected.append("  goal #2 local_size.ebi:7:24 local_size:reserve/1 (N : non_neg_integer()) "
                        "ebi:add(N, 1) = ebi:add(N, 1) value=15 binding=2")
        names.update(ebi_goal_2="local_size.ebi:7:24", ebi_memory_reserve="local_size.ebi:6:10")
        claims.extend(["goal #2 by ebi_goal_2", "memory reserve-v1 local_size:reserve/1 by "
                       "ebi_memory_reserve allocation=local_size.ebi:6:10 value=8 resource=1 "
                       "success=10 failure=16 drop=1"])
        statement = "forall n : nat, let v2 := (ebi_add n 1) in EbiReserve.valid n v2 v2 1 8 true 1"
        require(model.count("Theorem ebi_memory_reserve : " + statement + ".") == 1 and
                "Definition ebi_goal_2 (k_N : nat) : ((ebi_add k_N 1) = (ebi_add k_N 1))" in model,
                "changed source contract")
        scope = ["  memory obligation local_size:reserve/1 " + statement,
                 "  memory scope single-local-allocation quota=logical failures=enomem,system_limit "
                 "release=scope-exit target=linux-x86_64 word-bits=64"]
    require(goals == expected, f"source goals differ {goals}")
    kernel = []
    for name, loc in sorted(names.items()):
        line, = [i for i, s in enumerate(model.splitlines(), 1)
                 if re.match(rf"^(Definition|Theorem) {name}\b", s)]
        kernel.append(f"  rocq kernel {name} line={line} source={loc} axioms=[]")
    require(observed == kernel + ["  rocq verified " + c for c in claims] + scope,
            f"changed verification evidence {observed}")
    return sorted(names)


def rejection(profile, canonical, sources, batch, stdout, model):
    """Check the failed request against the obligations from the successful run."""
    goals = re.findall(r"^  goal .*", canonical, re.M)
    require(stdout.splitlines() == ["unverified obligations", *goals], "wrong rejected goals")
    if profile == "pure":
        row = load_cases()["plus_auto"]
        row["source"] = sources["plus_auto.ebi"].decode()
        inspect_model("plus_auto", row, model.decode())
    else:
        changed = batch["Model.v"].replace(b"EbiReserve.valid n v2 v2", b"EbiReserve.valid n n v2")
        require(changed == model != batch["Model.v"], "wrong rejected allocation")


CONTEXT = [
    "CONTEXT SUMMARY", "===============", "* Theory: Set is predicative",
    "* Theory: Rewrite rules are not allowed", "* Axioms: <none>",
    "* Constants/Inductives relying on type-in-type: <none>",
    "* Constants/Inductives relying on unsafe (co)fixpoints: <none>",
    "* Inductives whose positivity is assumed: <none>",
]


def trace(files, lock, declarations, model, evaluate, diagnostic):
    """Reconcile the actual invocation sequence, source, .vo files and assumption reports."""
    failed = bool(diagnostic)
    version = [("rocq", ["--version"]), ("rocqchk", ["--version"])]
    mod, = [key[:-2] for key in files if re.fullmatch(r"EbiModel_[A-Za-z0-9]+\.v", key)]
    audit = mod.replace("EbiModel_", "EbiAudit_")
    commands = version + [("rocq", ["compile", "-q", "-color", "no", mod + ".v"])]
    if not failed:
        commands += [("rocq", ["compile", "-q", "-color", "no", audit + ".v"]),
                     ("rocqchk", ["-silent", "-o", audit])]
    order = files.pop("order.txt").decode().splitlines()
    require(order == [" ".join([tool, *args]) for tool, args in commands], "checker order")
    samples = []
    for tool, args in commands:
        tag = tool + "-version" if args == ["--version"] else (
            args[-1][:-2] if tool == "rocq" else tool)
        record = decode(files.pop(tag + ".json"))
        report = files.pop(tag + ".log").decode()
        require(record["tool"] == tool and record["args"] == args and
                record["exit"] == int(failed and tag == mod), f"invalid {tag} result")
        samples.append(dict(tool=tool, action=args[0], **timing(record)))
        if args == ["--version"]:
            require(report.strip() == lock["banners"][tool], f"{tool} version")
        elif tag == "rocqchk":
            require([s.strip() for s in report.splitlines() if s.strip()] == CONTEXT,
                    "incomplete dependency check")
        else:
            code = files.pop(tag + ".v")
            require(sha(code) == record["source_sha256"], f"{tag} source digest")
            if not failed:
                obj = files.pop(tag + ".vo")
                require(obj.startswith(b"Coq!") and sha(obj) == record["object_sha256"],
                        "proof object digest mismatch")
            if tag == mod:
                require((model is None or code == model) and bool(report) == failed,
                        f"{tag} source or diagnostic mismatch")
                if failed:
                    require(report.strip() and report.strip() in diagnostic, "missing Rocq diagnostic")
            else:
                expected = []
                for name in declarations:
                    require(f"@{mod}.{name}.".encode() in code and
                            f"Print Assumptions checked_{name}.".encode() in code,
                            f"wrong audit declaration {name}")
                    expected.extend(["EBI_AUDIT " + name, "Closed under the global context"])
                expected.append("EBI_AUDIT_DONE")
                if evaluate:
                    expected.append("EBI_MODEL 42")
                require(report.splitlines() == expected, "incomplete assumptions or value")
    require(not files, f"extra tool records {list(files)}")
    return mod, samples


def archive_negatives(profile):
    checks = {"missing-object": "incomplete archive or file digest mismatch",
              "source": "changed source closure",
              "interface": "interface differs from the source closure",
              "command": "cold-build: command"}
    if profile != "plain":
        checks.update({"proof-object": "proof object digest mismatch",
                       "downgrade": "wrong proof profile"})
    return checks


def summarize(files, profile, deps):
    require(profile in PROFILES and deps["tools"] == tool_lock(profile), "wrong proof profile")
    require(deps["host"] == ["Linux", "x86_64"] and deps["compiler"]["bytes"] > 0 and
            re.fullmatch(r"[0-9a-f]{64}", deps["compiler"]["sha256"]), "invalid compiler metadata")
    remaining = files.copy()
    # The build recipe defines the entry module. Directory enumeration can
    # change after extraction even when all source bytes are identical.
    sources = inputs(profile)
    require(take(remaining, "inputs") == sources, "changed source closure")
    if profile != "plain":
        require(remaining.pop("toolchain.lock.json") == (TOOLS / "toolchain.lock.json").read_bytes(),
                "different tool lock")
    batch = take(remaining, "batch")
    target = release_batch(profile, sources, batch)
    hashes = manifest(batch)
    interfaces = {k: v for k, v in hashes.items() if k.endswith((".ebii", ".v"))}
    measurements, seen = {}, set()
    canonical = failed = compiler = None
    for name in steps(profile):
        step = take(remaining, "steps/" + name)
        mode, _, action = name.partition("-")
        negative = negatives(profile).get(name)
        data, args = recipe(profile, name, batch)
        record = decode(step.pop("command.json"))
        command = record["command"]
        compiler = compiler or command[0]
        require(Path(compiler).is_absolute() and command == [compiler, *args], f"{name}: command")
        require(record["cache"] == ("retained" if mode == "warm" else "fresh"), f"{name}: cache")
        after = hashes if negative or action == "build" else interfaces if action == "check" else {}
        before = after if negative or mode == "warm" else {}
        require(record["before"] == before and record["after"] == after, f"{name}: batch mismatch")
        stdout, stderr = (step.pop(f"{s}.txt").decode() for s in ("stdout", "stderr"))
        require(record["exit"] == int(bool(negative)) and
                not re.search(r"internal (?:compiler )?error|Sanitizer|runtime error:|terminate called",
                              stdout + stderr, re.I), f"{name}: unexpected compiler failure")
        declarations = []
        model = batch.get("Model.v")
        if negative:
            require(take(step, "inputs") == data and negative in stderr and
                    "rocq verified " not in stdout, f"{name}: wrong negative result")
            if mode == "bad":
                model = step.pop("Rejected.v") if profile != "plain" else None
                if model is not None:
                    rejection(profile, canonical, data, batch, stdout, model)
                result = (stdout, model, re.sub(r"EbiModel_\w+\.v", "EbiModel.v", stderr))
                require(failed is None or failed == result, "different rejection evidence")
                failed = result
            elif name == "no-iris":
                model = None
        else:
            require(not stderr, f"{name}: unexpected diagnostics")
            if action == "verify":
                if profile == "plain":
                    banner = "checked (no dependent obligations)\n"
                    require(stdout.endswith(banner), "missing ordinary verification status")
                    stdout = stdout.removesuffix(banner)
                else:
                    require(stdout.startswith("42\n") and step.pop("Model.v") == model,
                            f"{name}: incorrect model value or source")
                    stdout = stdout.removeprefix("42\n")
            declarations = evidence(profile, batch, stdout)
            # Requiring the previous package can add normalization queries.
            core = re.sub(r"^normalization-cache on hits=\d+ misses=\d+$", "", stdout, flags=re.M)
            require(canonical is None or core == canonical, f"{name}: changed core or runtime")
            canonical = core
        tools = take(step, "tools")
        samples = []
        if profile != "plain" and (not negative or mode == "bad" or name == "no-iris"):
            mod, samples = trace(tools, deps["tools"], declarations, model, action == "verify", stderr)
            require(mod not in seen, f"{name}: reused proof compilation")
            seen.add(mod)
        require(not tools and not step, f"{name}: unexpected files or tool calls")
        measurements[name] = dict(**timing(record), exit=record["exit"], tools=samples,
                                  output_bytes=sum(f["bytes"] for f in after.values()))
    require(not remaining, f"unexpected archive members {list(remaining)[:5]}")
    return dict(schema=SCHEMA, profile=profile, dependencies=deps, target=target,
                model=None if profile == "plain" else "42", batch=hashes,
                core_sha256=sha(canonical.encode()),
                diagnostics=negatives(profile), archive_rejections=archive_negatives(profile),
                runs=measurements, files=manifest(files),
                scope=["The harness reuses application cache directories "
                       "without clearing the OS page cache.",
                       "Supply the matching compiler and locked libraries separately.",
                       "Object and ABI comparison. No execution of archived code."])


def validate(files):
    report = decode(files["report.json"])
    require(report["schema"] == SCHEMA, "unknown archive version")
    content = {k: v for k, v in files.items() if k != "report.json"}
    require(manifest(content) == report["files"], "incomplete archive or file digest mismatch")
    expected = summarize(content, report["profile"], report["dependencies"])
    require(report == expected, "archive measurements or evidence differ")
    return report


def compare(report, baseline):
    # Times, temporary module names, absolute paths and .vo files may differ.
    for key in ("profile", "dependencies", "target", "model", "batch", "core_sha256", "diagnostics"):
        require(report[key] == baseline[key], f"changed {key}")


def finish(out, profile, deps, baseline=None):
    files = read_tree(out)
    report = summarize(files, profile, deps)
    if baseline is not None:
        compare(report, baseline)
    # Exercise both missing data and altered files whose digests were
    # recomputed. Commands in the record are never executed.
    source = next(iter(inputs(profile)))
    for operation, expected in report["archive_rejections"].items():
        altered = files.copy()
        modified = report.copy()
        if operation == "missing-object":
            del altered["batch/" + source[:-4] + ".o"]
        elif operation == "source":
            altered["inputs/" + source] += b"!"
        elif operation == "interface":
            altered["batch/" + source + "i"] += b"!"
        elif operation == "proof-object":
            obj = next(k for k in files if k.startswith("steps/cold-check/tools/") and k.endswith(".vo"))
            altered[obj] += b"!"
        elif operation == "downgrade":
            modified["profile"] = "pure" if profile == "iris" else "plain"
        elif operation == "command":
            name = "steps/cold-build/command.json"
            command = decode(altered[name])
            command["command"][1] = "invalid"
            altered[name] = json.dumps(command).encode()
        if operation != "missing-object":
            modified["files"] = manifest(altered)
        altered["report.json"] = json.dumps(modified).encode()
        try:
            validate(altered)
        except AssertionError as e:
            require(str(e) == expected, f"{operation}: unexpected rejection {e}")
            continue
        raise AssertionError(f"accepted altered archive ({operation})")
    write_json(out / "report.json", report)
    stored = read_tree(out)
    validate(stored)
    # A sorted Iris archive lists local_size before the entry plus_auto.
    validate(dict(sorted(stored.items())))
    count = len(report["archive_rejections"])
    print(f"PASS {profile} publication, recovery and {count} archive rejections")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--baseline", type=Path)
    args = parser.parse_args()
    report = validate(read_tree(args.capture))
    if args.baseline:
        compare(report, validate(read_tree(args.baseline)))
    print(f"PASS offline {report['profile']} data comparison. No new verification evidence issued.")


if __name__ == "__main__":
    try:
        main()
    except (AssertionError, OSError, ValueError, KeyError, TypeError, IndexError, AttributeError,
            OverflowError, RecursionError) as e:
        sys.exit(f"archive check failed: {e}")
