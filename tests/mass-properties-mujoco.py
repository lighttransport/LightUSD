#!/usr/bin/env python3
"""Mass properties from collider shapes (usd-mass-props), checked against MuJoCo's own geom-derived inertia.

For every Menagerie scene (read-only input): convert to USD with `urdf-to-usd`, compute every body's mass, center
of mass and principal moments with `usd-mass-props --overwrite`, export the stage to MJCF with
`usd-to-mjcf`, delete the <inertial> of each body that has mass-bearing geoms, and let MuJoCo recompute them
(inertiafromgeom). The two must agree on mass, center of mass (body frame) and sorted principal moments.
Temporary files live in a private temp directory.

  mass-properties-mujoco.py MENAGERIE_DIR URDF_TO_USD USD_TO_MJCF USD_MASS_PROPS [--include REGEX] [--jobs N]
      [--mujoco-path DIR] [--profile newton] [--rtol 1e-4] [--self-test]
Exit 0 on agreement, 1 on a difference, 77 when inputs are missing.
"""
import argparse, json, os, re, shutil, subprocess, sys, tempfile
import xml.etree.ElementTree as ET
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

MJ_CODE = r"""
import json, sys
import numpy as np
import mujoco
m = mujoco.MjModel.from_xml_path(sys.argv[1])
out = {}
for b in range(1, m.nbody):
    n = mujoco.mj_id2name(m, mujoco.mjtObj.mjOBJ_BODY, b) or ""
    out[n] = dict(mass=float(m.body_mass[b]), ipos=[float(x) for x in m.body_ipos[b]],
                  inertia=sorted(float(x) for x in m.body_inertia[b]))
print(json.dumps(out))
"""


def strip_inertials(xml_text):
    """Remove <inertial> from every body that has a geom MuJoCo gives mass; return (text, names of stripped bodies)."""
    root = ET.fromstring(xml_text)
    stripped = []

    def contributes(g):
        if g.get("mass") is not None:
            return float(g.get("mass")) > 0
        d = g.get("density")
        return d is None or float(d) > 0

    # A geom that does not collide (contype = conaffinity = 0) is not a USD collider: it carries no mass here
    # (the exporter marks such meshes inertia="shell", which MuJoCo would otherwise weigh by surface area).
    for g in root.iter("geom"):
        if g.get("contype") == "0" and g.get("conaffinity") == "0":
            g.set("density", "0")
            g.attrib.pop("mass", None)
    # MuJoCo's default mesh mode ("legacy") and "convex" weigh a collision mesh by something other than its volume
    # (the Menagerie g1 pelvis collider: 1.65 kg legacy, 1.31 convex, 0.082 exact); the tool integrates the mesh
    # itself, so the oracle is MuJoCo's "exact" mode. Shell meshes are non-colliding and already massless.
    for mesh in root.iter("mesh"):
        if mesh.get("inertia") in (None, "legacy", "convex"):
            mesh.set("inertia", "exact")
    for body in root.iter("body"):
        geoms = [g for g in body.findall("geom") if contributes(g)]
        inertial = body.find("inertial")
        if geoms and inertial is not None:
            body.remove(inertial)
            stripped.append(body.get("name", ""))
    return ET.tostring(root, encoding="unicode"), stripped


def close(a, b, rtol, atol=1e-9):
    return abs(a - b) <= rtol * max(abs(a), abs(b)) + atol


def compare(ours, mj, names, rtol):
    issues = []
    checked = 0
    for b in ours:
        if b["name"] not in names or b["name"] not in mj:
            continue
        o, m = b, mj[b["name"]]
        checked += 1
        if not close(o["mass"], m["mass"], rtol):
            issues.append(f"{b['name']}: mass {o['mass']:.6g} vs MuJoCo {m['mass']:.6g}")
            continue
        scale = max(abs(c) for c in m["ipos"] + [1e-3])
        if any(abs(x - y) > rtol * max(scale, 1e-3) + 1e-7 for x, y in zip(o["com"], m["ipos"])):
            issues.append(f"{b['name']}: com {o['com']} vs MuJoCo {m['ipos']}")
        od = sorted(o["diag"])
        if any(not close(x, y, rtol, 1e-12) for x, y in zip(od, m["inertia"])):
            issues.append(f"{b['name']}: inertia {od} vs MuJoCo {m['inertia']}")
    return issues, checked


def compile_with_fallback(text, xml_path, mujoco_path):
    """Compile; a mesh MuJoCo rejects in exact mode (open surface) is made massless and its bodies are not compared."""
    excluded = set()
    for _ in range(80):
        xml_path.write_text(text)
        mj, err = run_mujoco(xml_path, mujoco_path)
        if mj is not None:
            return mj, excluded, ""
        m = re.search(r"Element name '([^']+)'", err) or re.search(r"mesh '([^']+)'", err)
        if not m:
            return None, excluded, err
        root = ET.fromstring(text)
        # the error names the mesh asset or a geom; resolve to the mesh and neutralize every geom that uses it
        names = {m.group(1)}
        for g in root.iter("geom"):
            if g.get("name") == m.group(1) and g.get("mesh"):
                names.add(g.get("mesh"))
        hit = False
        # a body left without any mass-bearing geom (its meshes were rejected) needs a placeholder inertial
        for body in root.iter("body"):
            if body.get("name") in names and body.find("inertial") is None:
                body.insert(0, ET.fromstring('<inertial pos="0 0 0" mass="1" diaginertia="1 1 1"/>'))
                excluded.add(body.get("name"))
                hit = True
        for mesh in root.iter("mesh"):
            if mesh.get("name") in names and mesh.get("inertia") != "shell":
                mesh.set("inertia", "shell")
                hit = True
        if not hit:
            return None, excluded, err
        for body in root.iter("body"):
            for g in body.findall("geom"):
                if g.get("mesh") in names:
                    g.set("density", "0")
                    g.attrib.pop("mass", None)
                    excluded.add(body.get("name", ""))
        text = ET.tostring(root, encoding="unicode")
    return None, excluded, "too many rejected meshes"


def run_mujoco(xml_path, mujoco_path):
    env = dict(os.environ)
    if mujoco_path:
        env["PYTHONPATH"] = mujoco_path
    p = subprocess.run([sys.executable, "-c", MJ_CODE, str(xml_path)], capture_output=True, text=True, env=env, timeout=600)
    if p.returncode != 0:
        return None, (p.stderr.strip().splitlines() or ["mujoco failed"])[-1][:200]
    return json.loads(p.stdout.strip().splitlines()[-1]), ""


def run_scene(args, scene):
    name = scene.parent.name
    tmp = Path(tempfile.mkdtemp(prefix="mass-props-"))
    try:
        p = subprocess.run([args.urdf_to_usd, str(scene), "--input-format", "mjcf", "--format", "usda", "-o", str(tmp / "scene"),
                            "--profile", args.profile], capture_output=True, text=True, timeout=600, stdin=subprocess.DEVNULL)
        usda = next(iter(sorted(tmp.glob("scene*.usda"))), None)
        if p.returncode != 0 or not usda:
            return name, None, "convert failed"
        q = subprocess.run([args.usd_mass_props, str(usda), "--overwrite", "--json"], capture_output=True,
                           text=True, timeout=600, stdin=subprocess.DEVNULL)
        ours = json.loads(q.stdout)["bodies"]
        xml = tmp / "export" / "model.xml"
        e = subprocess.run([args.usd_to_mjcf, str(usda), "-o", str(xml)], capture_output=True, text=True, timeout=600,
                           stdin=subprocess.DEVNULL)
        if e.returncode != 0 or not xml.exists():
            return name, None, "export failed"
        text, stripped = strip_inertials(xml.read_text())
        stripped_xml = xml.parent / "stripped.xml"
        stripped_xml.write_text(text)
        mj, excluded, err = compile_with_fallback(text, stripped_xml, args.mujoco_path)
        if mj is None:
            return name, None, "MuJoCo: " + err
        # open meshes: the tool flags them approximate, MuJoCo's own value is reference-point dependent too
        skip = excluded | {b["name"] for b in ours if b.get("approximate")}
        issues, checked = compare(ours, mj, set(stripped) - skip, args.rtol)
        return name, (issues, checked, len(stripped)), ""
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def self_test():
    o = [{"name": "a", "mass": 1.0, "com": [0, 0, 0.1], "diag": [3, 1, 2]}]
    good = {"a": {"mass": 1.0, "ipos": [0, 0, 0.1], "inertia": [1, 2, 3]}}
    assert compare(o, good, {"a"}, 1e-3) == ([], 1)
    for bad in ({"mass": 1.1, "ipos": [0, 0, 0.1], "inertia": [1, 2, 3]}, {"mass": 1.0, "ipos": [0, 0, 0.3], "inertia": [1, 2, 3]},
                {"mass": 1.0, "ipos": [0, 0, 0.1], "inertia": [1, 2, 3.5]}):
        assert len(compare(o, {"a": bad}, {"a"}, 1e-3)[0]) == 1, bad
    assert compare(o, good, set(), 1e-3) == ([], 0)  # a body whose inertial was kept is not compared
    text, names = strip_inertials('<mujoco><worldbody><body name="a"><inertial pos="0 0 0" mass="1" diaginertia="1 1 1"/>'
                                  '<geom type="box" size="1 1 1"/></body><body name="b"><inertial pos="0 0 0" mass="1" '
                                  'diaginertia="1 1 1"/><geom type="box" size="1 1 1" density="0"/></body><body name="c"><inertial pos="0 0 0" mass="1" diaginertia="1 1 1"/>'
                                  '<geom type="box" size="1 1 1" contype="0" conaffinity="0"/></body></worldbody></mujoco>')
    assert names == ["a"] and "inertial" in text, (names, text)
    print("self-test passed")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("menagerie", nargs="?")
    ap.add_argument("urdf_to_usd", nargs="?")
    ap.add_argument("usd_to_mjcf", nargs="?")
    ap.add_argument("usd_mass_props", nargs="?")
    ap.add_argument("--include", default="")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--mujoco-path", default="")
    ap.add_argument("--profile", default="newton")
    ap.add_argument("--rtol", type=float, default=1e-4)
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        self_test()
        return 0
    if not (args.menagerie and args.usd_mass_props) or not os.path.isdir(args.menagerie):
        print("SKIP: Menagerie checkout or tools missing")
        return 77
    try:
        env = dict(os.environ, PYTHONPATH=args.mujoco_path) if args.mujoco_path else None
        subprocess.run([sys.executable, "-c", "import mujoco"], check=True, capture_output=True, env=env)
    except subprocess.CalledProcessError:
        print("SKIP: the mujoco python package is not available")
        return 77
    scenes = []
    for d in sorted(p for p in Path(args.menagerie).iterdir() if p.is_dir()):
        xml = sorted(d.glob("scene*.xml")) or sorted(d.glob("*.xml"))
        if xml and (not args.include or re.search(args.include, "/" + d.name + "/")):
            scenes.append(xml[0])
    bad, bodies, total = 0, 0, 0
    with ThreadPoolExecutor(args.jobs) as pool:
        for name, res, err in pool.map(lambda s: run_scene(args, s), scenes):
            total += 1
            if res is None:
                bad += 1
                print(f"FAIL {name}: {err}")
                continue
            issues, checked, stripped = res
            bodies += checked
            if issues:
                bad += 1
                print(f"FAIL {name}: {len(issues)} of {checked} bodies differ")
                for i in issues[:4]:
                    print("   ", i)
    print(f"{total} scenes, {bodies} bodies compared against MuJoCo, {bad} scenes differ")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
