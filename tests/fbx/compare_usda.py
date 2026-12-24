#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare two flattened USDA dumps of an FBX import (old vs new reader).

  compare_usda.py OLD.usda NEW.usda [TOL]

Every numeric attribute (and time sample) of every prim in OLD must exist in
NEW with the same element count and values within TOL (default 1e-4):
points, topology, normals, UVs, joint indices/weights, bind/rest
transforms, joint animation, blend shape offsets and weights. Quaternions
compare up to sign. A mesh that NEW authors with an xformOp:transform (an
animated, unskinned mesh) is compared in world space at its first sample.
Attributes only in NEW (materials, extra primvars) are listed, not failed.
Exits 1 on any mismatch.
"""
import math
import re
import sys

NUM = re.compile(r"[-+]?(?:\d+\.?\d*(?:[eE][-+]?\d+)?|\.\d+(?:[eE][-+]?\d+)?|inf|nan)")
DEF = re.compile(r'^\s*(?:def|over|class)\s+(?:\w+\s+)?"([^"]+)"')
ATTR = re.compile(r'^\s*(?:uniform\s+|custom\s+)*([\w:\[\]]+)\s+([\w:]+(?:\.timeSamples)?)\s*=\s*(.*)$')


def parse(path):
    """{prim path: {attr: [numbers] or {time: [numbers]}}}"""
    prims = {}
    stack = []  # (name, depth)
    depth = 0
    pending = None
    lines = open(path).read().split("\n")
    i = 0
    while i < len(lines):
        line = lines[i]
        m = DEF.match(line)
        if m:
            pending = m.group(1)
        if pending is not None and "{" in line and not ATTR.match(line):
            depth += line.count("{") - line.count("}")
            stack.append((pending, depth))
            pending = None
            i += 1
            continue
        a = ATTR.match(line)
        if a and stack:
            prim = "/" + "/".join(s[0] for s in stack)
            name, value = a.group(2), a.group(3)
            if name.endswith(".timeSamples"):
                samples = {}
                i += 1
                while i < len(lines) and lines[i].strip() != "}":
                    t, _, v = lines[i].partition(":")
                    try:
                        samples[float(t.strip())] = [float(x) for x in NUM.findall(v)]
                    except ValueError:
                        pass
                    i += 1
                prims.setdefault(prim, {})[name[: -len(".timeSamples")]] = samples
            elif not value.startswith('"') and not value.startswith("<") and not value.startswith("@"):
                # values may continue on following lines until brackets balance
                text = value
                while text.count("[") > text.count("]") and i + 1 < len(lines):
                    i += 1
                    text += lines[i]
                text = text.split("(\n")[0]
                if text.strip().startswith("[") or re.match(r"^[-\d.(]", text.strip()):
                    body = text
                    if body.strip().startswith("["):
                        body = body[: body.rfind("]") + 1]
                    prims.setdefault(prim, {})[name] = [float(x) for x in NUM.findall(body)]
                else:
                    prims.setdefault(prim, {})[name] = text.strip()
            else:
                prims.setdefault(prim, {})[name] = value.strip()
        depth += line.count("{") - line.count("}")
        while stack and depth < stack[-1][1]:
            stack.pop()
        i += 1
    return prims


def apply(points, m):
    out = []
    for k in range(0, len(points), 3):
        x, y, z = points[k : k + 3]
        out += [x * m[c] + y * m[4 + c] + z * m[8 + c] + m[12 + c] for c in range(3)]
    return out


def close(a, b, tol, quat=False):
    if len(a) != len(b):
        return False, "count %d vs %d" % (len(a), len(b))
    worst = 0.0
    step = 4 if quat else 1
    for k in range(0, len(a), step):
        if quat:
            d1 = max(abs(a[k + j] - b[k + j]) for j in range(4))
            d2 = max(abs(a[k + j] + b[k + j]) for j in range(4))
            worst = max(worst, min(d1, d2))
        else:
            worst = max(worst, abs(a[k] - b[k]))
    return worst <= tol, "max diff %.3g" % worst


def main():
    old, new = parse(sys.argv[1]), parse(sys.argv[2])
    tol = float(sys.argv[3]) if len(sys.argv) > 3 else 1e-4
    fails, checked, extra = [], 0, []
    for prim, attrs in old.items():
        if prim not in new:
            fails.append("%s: prim missing" % prim)
            continue
        nattrs = new[prim]
        xf = nattrs.get("xformOp:transform")
        for name, va in attrs.items():
            if name not in nattrs:
                fails.append("%s.%s: missing" % (prim, name))
                continue
            vb = nattrs[name]
            if isinstance(va, str) or isinstance(vb, str):
                if va != vb and name not in ("xformOpOrder",):
                    fails.append("%s.%s: %r vs %r" % (prim, name, va, vb))
                continue
            if name == "points" and xf is not None and "xformOp:transform" not in attrs:
                m = xf[min(xf)] if isinstance(xf, dict) else xf
                vb = apply(vb, m)
            if name == "primvars:normals" and xf is not None and "xformOp:transform" not in attrs:
                continue  # geometry-space normals; compared through points only
            quat = name in ("rotations",)
            if isinstance(va, dict):
                if not isinstance(vb, dict) or sorted(va) != sorted(vb):
                    fails.append("%s.%s: sample times differ" % (prim, name))
                    continue
                for t in va:
                    ok, why = close(va[t], vb[t], tol, quat)
                    checked += 1
                    if not ok:
                        fails.append("%s.%s@%g: %s" % (prim, name, t, why))
            else:
                ok, why = close(va, vb, tol, quat)
                checked += 1
                if not ok:
                    fails.append("%s.%s: %s" % (prim, name, why))
        for name in nattrs:
            if name not in attrs:
                extra.append("%s.%s" % (prim, name))
    for prim in new:
        if prim not in old:
            extra.append(prim)
    print("%s: %d attributes/samples compared, %d mismatches, %d new-only" %
          (sys.argv[2], checked, len(fails), len(extra)))
    for f in fails[:40]:
        print("  FAIL", f)
    if "-v" in sys.argv:
        for e in extra:
            print("  new:", e)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
