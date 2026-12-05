#!/usr/bin/env python3
"""Deeply nested input must not overflow the stack.

    check_stack_depth.py LUSDCAT LUSDRENDER OUTDIR

Generated scenes, each near or past a nesting limit:
  * prims nested in variants nested in prims: the parser counts both against
    one limit, so a file past it fails cleanly and one under it loads;
  * a ~980-level composed namespace (four 245-level layers chained by
    references), flattened and rendered;
  * 250 nested Xforms, rendered.
On POSIX the tools run with a 512 KB main-thread stack (glibc also sizes
default worker threads from it); Windows keeps its 1 MB default.
"""
import os
import subprocess
import sys
from pathlib import Path

STACK_BYTES = 512 * 1024


def limit_stack():
    import resource
    resource.setrlimit(resource.RLIMIT_STACK, (STACK_BYTES, STACK_BYTES))


def run(args, expect_ok):
    kw = {}
    if os.name == "posix":
        kw["preexec_fn"] = limit_stack
    proc = subprocess.run([str(a) for a in args], stdout=subprocess.DEVNULL,
                          stderr=subprocess.PIPE, text=True, timeout=600, **kw)
    crashed = proc.returncode < 0 or proc.returncode > 255
    if crashed or (proc.returncode == 0) != expect_ok:
        raise RuntimeError(
            f"{' '.join(str(a) for a in args)}: exit {proc.returncode} "
            f"(expected {'success' if expect_ok else 'a clean failure'})\n"
            f"{proc.stderr[-2000:]}")
    return proc.stderr


def prim_variant_nest(prims, variants):
    head, tail = "", ""
    for p in range(prims):
        head += (f'def Xform "P{p}" (variants = {{string v = "a"}}\n'
                 f' prepend variantSets = "v") {{\n')
        head += ' variantSet "v" = { "a" {\n' * variants
        tail = "}\n }\n" * variants + "}\n" + tail
    return "#usda 1.0\n" + head + tail


def nested_xforms(depth, leaf):
    return ("".join(f'def Xform "a{i}" {{\n' for i in range(depth)) + leaf +
            "}\n" * depth)


def main():
    lusdcat, lusdrender, outdir = sys.argv[1], sys.argv[2], Path(sys.argv[3])
    outdir = outdir / "stack-depth"
    outdir.mkdir(parents=True, exist_ok=True)

    # Past the parser's combined prim/variantSet limit (256): clean error.
    deep_pv = outdir / "prim_variant_deep.usda"
    deep_pv.write_text(prim_variant_nest(250, 60))
    err = run([lusdcat, deep_pv], expect_ok=False)
    if "nesting" not in err:
        raise RuntimeError(f"no nesting-limit error for {deep_pv}:\n{err}")
    # Under it: loads and flattens.
    ok_pv = outdir / "prim_variant_ok.usda"
    ok_pv.write_text(prim_variant_nest(4, 60))
    run([lusdcat, "-f", ok_pv], expect_ok=True)

    # ~980-level composed namespace.
    depth = 245
    for k in range(4):
        leaf = (f'def Xform "leaf" ( prepend references = @L{k + 1}.usda@ ) {{}}\n'
                if k < 3 else 'def Sphere "s" {}\n')
        hdr = "#usda 1.0\n" + ('( defaultPrim = "a0" )\n' if k else "")
        (outdir / f"L{k}.usda").write_text(hdr + nested_xforms(depth, leaf))
    run([lusdcat, "-f", outdir / "L0.usda"], expect_ok=True)
    run([lusdrender, outdir / "L0.usda", outdir / "L0.png", "-w", "16",
         "-height", "16", "-threads", "2"], expect_ok=True)

    # 250 nested Xforms through every scene walker of the CPU renderer.
    deep = outdir / "deep_xforms.usda"
    deep.write_text("#usda 1.0\n" + nested_xforms(250, 'def Sphere "s" {}\n'))
    run([lusdrender, deep, outdir / "deep_xforms.png", "-w", "16", "-height",
         "16", "-threads", "2"], expect_ok=True)
    print("stack depth: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
