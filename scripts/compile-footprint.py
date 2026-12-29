#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Attribute Ninja object sizes, include fan-out and distribution bytes."""
import argparse
import collections
import gzip
import functools
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess


def footprint(build, targets, size_tool):
    root = Path(__file__).resolve().parents[1]
    graph = subprocess.check_output(
        ["ninja", "-C", build, "-t", "graph", *targets], text=True)
    objects = set(re.findall(r'label="([^"]+\.(?:o|obj))"', graph))
    sources = collections.defaultdict(list)
    for entry in json.loads((build / "compile_commands.json").read_text()):
        command = entry.get("arguments") or shlex.split(entry["command"])
        if "-o" not in command:
            continue
        output = command[command.index("-o") + 1]
        if output in objects:
            sources[Path(entry["file"]).resolve()].append(output)

    def local(path):
        return str(path.relative_to(root)) if root in path.parents else str(path)

    @functools.lru_cache(None)
    def resolve(name):
        return (build / name).resolve()

    fanout = collections.Counter()
    deps = subprocess.check_output(["ninja", "-C", build, "-t", "deps"], text=True)
    active = False
    for line in deps.splitlines():
        if ": #deps " in line:
            active = line.split(": #deps ")[0] in objects
        elif active and line.startswith("    "):
            path = resolve(line.strip())
            if root in path.parents and path.suffix in {".h", ".hh", ".hpp", ".inc"}:
                fanout[local(path)] += 1

    rows = {}
    names = sorted(objects)
    for pos in range(0, len(names), 100):
        result = subprocess.check_output(
            [size_tool, "--format=berkeley", *names[pos:pos+100]], cwd=build, text=True)
        for line in result.splitlines():
            columns = line.split(None, 5)
            if len(columns) == 6 and columns[0].isdigit():
                rows[columns[-1]] = int(columns[0]) + int(columns[1])
    if not objects or set(rows) != objects:
        raise RuntimeError(f"Expected {len(objects)} objects, measured {len(rows)}. "
                           "Use a non-LTO build and matching llvm-size.")
    return dict(objects=len(objects), text_data=sum(rows.values()),
                by_object=dict(sorted(rows.items(), key=lambda pair: -pair[1])),
                repeated={local(k): v for k, v in sources.items() if len(v) > 1},
                direct_header_fanout=dict(fanout.most_common()))


def distribution(directory):
    sizes = {}
    for path in sorted(directory.glob("lightusd*")):
        if path.suffix not in {".wasm", ".js"}:
            continue
        data = path.read_bytes()
        sizes[path.name] = dict(raw=len(data), gzip=len(gzip.compress(data, mtime=0)))
    if not sizes:
        raise RuntimeError("No distribution artifacts")
    return dict(files=sizes, totals={k: sum(s[k] for s in sizes.values()) for k in ("raw", "gzip")})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("targets", nargs="*", help="Omit for an artifacts-only LTO report")
    parser.add_argument("--artifacts", type=Path, help="Dedicated JS/WASM output directory")
    parser.add_argument("--size-tool", default=shutil.which("llvm-size") or "size")
    args = parser.parse_args()
    if not args.targets and not args.artifacts:
        parser.error("Supply a Ninja target or --artifacts")
    report = footprint(args.build.resolve(), args.targets, args.size_tool) if args.targets else {}
    if args.artifacts:
        report["distribution"] = distribution(args.artifacts)
    print(json.dumps(report, indent=2))
