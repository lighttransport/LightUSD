#!/usr/bin/env python3
"""usd-collision-gen on real meshes (MuJoCo Menagerie OBJ / STL assets).

For each mesh: write it as a USD Mesh collider, decompose it, then check
  coverage   every sampled surface point of the input lies inside some part (tolerance 1e-3 of the bbox diagonal)
  volume     the parts do not fill more than the single convex hull they replace (overlap sum within 1.15x)
  concavity  never worse than the single hull
  MuJoCo     every part compiles as a mesh geom (when mujoco is importable)
and report how much of the single hull's volume the split removes, and the time per mesh.

usage: collision-gen-corpus.py MENAGERIE_DIR USD_COLLISION_GEN [--limit N] [--strict]   (SKIP exit 77 without inputs)
       collision-gen-corpus.py --self-test
"""
import argparse, json, os, re, struct, subprocess, sys, tempfile, time
from pathlib import Path


def load_obj(path):
    v, f = [], []
    for line in open(path, errors="replace"):
        p = line.split()
        if not p:
            continue
        if p[0] == "v":
            v.append([float(x) for x in p[1:4]])
        elif p[0] == "f":
            idx = [int(t.split("/")[0]) for t in p[1:]]
            idx = [i - 1 if i > 0 else len(v) + i for i in idx]
            for k in range(1, len(idx) - 1):
                f.append([idx[0], idx[k], idx[k + 1]])
    return v, f


def load_stl(path):
    data = open(path, "rb").read()
    if len(data) < 84:
        return [], []
    n = struct.unpack_from("<I", data, 80)[0]
    if 84 + 50 * n != len(data):
        return [], []  # ASCII STL: not handled
    v, f, seen = [], [], {}
    for t in range(n):
        tri = []
        for k in range(3):
            p = struct.unpack_from("<3f", data, 84 + 50 * t + 12 + 12 * k)
            if p not in seen:
                seen[p] = len(v)
                v.append(list(p))
            tri.append(seen[p])
        f.append(tri)
    return v, f


def write_usd(path, v, f):
    with open(path, "w") as o:
        o.write('#usda 1.0\ndef Xform "World"\n{\n    def Mesh "m" (prepend apiSchemas = ["PhysicsCollisionAPI"])\n    {\n')
        o.write("        point3f[] points = [%s]\n" % ", ".join("(%.9g, %.9g, %.9g)" % tuple(p) for p in v))
        o.write("        int[] faceVertexCounts = [%s]\n" % ", ".join("3" for _ in f))
        o.write("        int[] faceVertexIndices = [%s]\n" % ", ".join(str(i) for t in f for i in t))
        o.write("    }\n}\n")


def parse_parts(layer):
    """[(points, triangles)] of the convex_part_N meshes in the override layer."""
    parts = []
    for block in re.split(r'def Mesh "convex_part_\d+"', layer)[1:]:
        pts = re.search(r"point3f\[\] points = \[(.*?)\]\n", block, re.S).group(1)
        pts = [[float(x) for x in m.split(",")] for m in re.findall(r"\(([^()]*)\)", pts)]
        idx = [int(x) for x in re.search(r"faceVertexIndices = \[(.*?)\]", block, re.S).group(1).split(",")]
        parts.append((pts, [idx[i:i + 3] for i in range(0, len(idx), 3)]))
    return parts


def volume(np, pts, tris):
    p = np.asarray(pts)
    t = np.asarray(tris)
    a, b, c = p[t[:, 0]], p[t[:, 1]], p[t[:, 2]]
    return float(np.einsum("ij,ij->i", a, np.cross(b, c)).sum() / 6.0)


def uncovered(np, samples, parts):
    """Largest distance by which a sample point is outside every part (each part taken as the hull of its points).

    SciPy builds the hull planes: normals taken from the parts' own sliver triangles are numerically meaningless."""
    from scipy.spatial import ConvexHull
    best = np.full(len(samples), np.inf)
    for pts, _ in parts:
        eq = ConvexHull(np.asarray(pts)).equations
        best = np.minimum(best, np.max(samples @ eq[:, :3].T + eq[:, 3], axis=1))
    return float(best.max())


def surface_samples(np, v, f, count=1500):
    p, t = np.asarray(v), np.asarray(f)
    rng = np.random.default_rng(0)
    area = np.linalg.norm(np.cross(p[t[:, 1]] - p[t[:, 0]], p[t[:, 2]] - p[t[:, 0]]), axis=1)
    pick = rng.choice(len(t), size=count, p=area / area.sum())
    u, w = rng.random(count), rng.random(count)
    flip = u + w > 1
    u[flip], w[flip] = 1 - u[flip], 1 - w[flip]
    a, b, c = p[t[pick, 0]], p[t[pick, 1]], p[t[pick, 2]]
    return a + (b - a) * u[:, None] + (c - a) * w[:, None]


def mujoco_compiles(parts):
    try:
        import mujoco
    except Exception:
        return None
    assets, geoms = [], []
    for i, (pts, tris) in enumerate(parts):
        assets.append('<mesh name="p%d" vertex="%s"/>' % (i, " ".join("%.9g" % x for q in pts for x in q)))
        geoms.append('<geom type="mesh" mesh="p%d"/>' % i)
    xml = "<mujoco><asset>%s</asset><worldbody>%s</worldbody></mujoco>" % ("".join(assets), "".join(geoms))
    try:
        mujoco.MjModel.from_xml_string(xml)
        return True
    except Exception as e:
        return str(e).splitlines()[0]


def check_mesh(np, tool, path, tmp):
    v, f = load_obj(path) if path.suffix.lower() == ".obj" else load_stl(path)
    if len(f) < 4:
        return None
    usd, layer = Path(tmp) / "in.usda", Path(tmp) / "out.usda"
    write_usd(usd, v, f)
    start = time.time()
    r = subprocess.run([tool, str(usd), "-o", str(layer), "--json"], capture_output=True, text=True, timeout=600)
    rec = {"mesh": str(path), "triangles": len(f), "seconds": time.time() - start, "problems": []}
    if r.returncode:
        rec["problems"].append("tool failed: " + r.stderr.strip()[:200])
        return rec
    meshes = json.loads(r.stdout)["meshes"]
    if not meshes:
        return None  # flat or degenerate input, reported by the tool as a warning
    m = meshes[0]
    rec.update(parts=m["parts"], hull=m["hullConcavity"], final=m["finalConcavity"])
    if m["finalConcavity"] > m["hullConcavity"] + 1e-6:
        rec["problems"].append("concavity got worse: %.3g -> %.3g" % (m["hullConcavity"], m["finalConcavity"]))
    if m["parts"] < 2:
        return rec
    parts = parse_parts(layer.read_text())
    p = np.asarray(v)
    diag = float(np.linalg.norm(p.max(0) - p.min(0)))
    miss = uncovered(np, surface_samples(np, v, f), parts) / diag
    rec["uncovered"] = miss
    if miss > 1e-3:
        rec["problems"].append("surface point %.3g of the diagonal outside every part" % miss)
    from scipy.spatial import ConvexHull
    total = sum(ConvexHull(np.asarray(part[0])).volume for part in parts)
    one = subprocess.run([tool, str(usd), "-o", str(layer), "--max-parts", "1", "--json"], capture_output=True, text=True)
    hv = hull_volume(np, v) if one.returncode == 0 else None
    if hv:
        rec["volume_ratio"] = total / hv
        if total > 1.15 * hv:
            rec["problems"].append("parts hold %.2fx the single hull's volume" % (total / hv))
    ok = mujoco_compiles(parts)
    rec["mujoco"] = ok
    if ok is not None and ok is not True:
        rec["problems"].append("MuJoCo rejects a part: " + ok)
    return rec


def hull_volume(np, v):
    try:
        import mujoco
    except Exception:
        return None
    # MuJoCo's own hull of the vertices is an independent oracle for the single-hull volume
    xml = ('<mujoco><asset><mesh name="m" inertia="convex" vertex="%s"/></asset><worldbody><body><freejoint/>'
           '<geom type="mesh" mesh="m" density="1"/></body></worldbody></mujoco>') % " ".join("%.9g" % x for q in v for x in q)
    try:
        model = mujoco.MjModel.from_xml_string(xml)
    except Exception:
        return None
    return float(model.body_mass[1])


def self_test():
    import numpy as np
    cube = [[x, y, z] for x in (0, 1) for y in (0, 1) for z in (0, 1)]
    q = [(0, 1, 3, 2), (4, 6, 7, 5), (0, 4, 5, 1), (2, 3, 7, 6), (0, 2, 6, 4), (1, 5, 7, 3)]
    tris = [t for a, b, c, d in q for t in ([a, b, c], [a, c, d])]
    assert abs(volume(np, cube, tris) - 1) < 1e-9
    assert uncovered(np, np.array([[0.5, 0.5, 0.5]]), [(cube, tris)]) < 0
    assert uncovered(np, np.array([[2.0, 0.5, 0.5]]), [(cube, tris)]) > 0.9
    layer = 'def Mesh "convex_part_0" (\n)\n{\n point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]\n int[] faceVertexIndices = [0, 1, 2]\n}\n'
    assert parse_parts(layer)[0][1] == [[0, 1, 2]]
    print("collision-gen-corpus self-test passed")
    return 0


def main():
    if sys.argv[1:] == ["--self-test"]:
        try:
            return self_test()
        except ImportError:
            print("SKIP: numpy / scipy not available")
            return 77
    ap = argparse.ArgumentParser()
    ap.add_argument("menagerie", type=Path)
    ap.add_argument("tool")
    ap.add_argument("--limit", type=int, default=120)
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--json", default="")
    args = ap.parse_args()
    try:
        import numpy as np
        import scipy.spatial  # noqa: F401
    except ImportError:
        print("SKIP: numpy / scipy not available")
        return 77
    if not args.menagerie.is_dir():
        print("SKIP: no menagerie directory")
        return 77
    files = sorted(p for p in args.menagerie.rglob("*") if p.suffix.lower() in (".obj", ".stl") and p.stat().st_size < 600_000)
    step = max(1, len(files) // args.limit)
    files = files[::step][:args.limit]
    results = []
    with tempfile.TemporaryDirectory() as tmp:
        for p in files:
            rec = check_mesh(np, args.tool, p, tmp)
            if rec:
                results.append(rec)
    split = [r for r in results if r.get("parts", 1) > 1]
    bad = [r for r in results if r["problems"]]
    for r in bad[:15]:
        print("FAIL %s: %s" % (Path(r["mesh"]).relative_to(args.menagerie), "; ".join(r["problems"])))
    med = lambda xs: sorted(xs)[len(xs) // 2] if xs else float("nan")
    print("%d meshes: %d split, %d already convex, %d with problems" % (len(results), len(split), len(results) - len(split), len(bad)))
    print("split meshes: median parts %s, median hull concavity %.3f -> %.3f, median part volume / single hull %.2f" % (
        med([r["parts"] for r in split]), med([r["hull"] for r in split]), med([r["final"] for r in split]),
        med([r["volume_ratio"] for r in split if "volume_ratio" in r])))
    print("time per mesh: median %.2fs, max %.2fs" % (med([r["seconds"] for r in results]), max((r["seconds"] for r in results), default=0)))
    print("MuJoCo compiled the parts of %d of %d split meshes" % (sum(r.get("mujoco") is True for r in split), len(split)))
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=1))
    return 1 if args.strict and bad else 0


if __name__ == "__main__":
    sys.exit(main())
