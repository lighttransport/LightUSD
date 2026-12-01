#!/usr/bin/env python3
"""MuJoCo Menagerie -> USD physics verification.

For every `scene.xml` under a MuJoCo Menagerie checkout (read-only input):
  1. load it with MuJoCo (oracle counts: bodies, joints, geoms, meshes, actuators),
  2. convert it to USDA with `urdf-to-usd --input-format mjcf` (one run per profile),
  3. validate the result with `lusdchecker --groups physics`,
  4. compare structure counts of the USD with the MuJoCo model.
Temporary outputs go to a private temp directory and are deleted after each scene;
nothing is written next to the dataset.

Usage:
  python3 -I mujoco-menagerie-physics.py MENAGERIE_DIR URDF_TO_USD LUSDCHECKER
      [--jobs N] [--profiles newton,openusd] [--mujoco-path DIR] [--timeout S]
      [--include REGEX] [--json OUT.json]

Prints a markdown report on stdout. Exit 0 always (the report is the result), 2 on usage.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

JOINT_TYPES = ("PhysicsRevoluteJoint", "PhysicsPrismaticJoint", "PhysicsSphericalJoint",
               "PhysicsFixedJoint", "PhysicsDistanceJoint", "PhysicsJoint")
LINE = re.compile(r"^(ERROR|WARNING|WARN)\s+\[([^\]]+)\] (\S+)")


def mujoco_counts(scene, mujoco_path):
    """Oracle counts from MuJoCo, computed in a subprocess (MuJoCo may abort on bad XML)."""
    code = (
        "import json,sys\n"
        "import mujoco\n"
        "m=mujoco.MjModel.from_xml_path(sys.argv[1])\n"
        "free=sum(1 for t in m.jnt_type if t==0)\n"
        "print(json.dumps(dict(bodies=int(m.nbody)-1,joints=int(m.njnt),free=free,geoms=int(m.ngeom),"
        "meshes=int(m.nmesh),actuators=int(m.nu),tendons=int(m.ntendon),"
        "collide=int(sum(1 for i in range(m.ngeom) if m.geom_contype[i] or m.geom_conaffinity[i])),"
        "jointless=int(sum(1 for b in range(1,m.nbody) if m.body_jntnum[b]==0 and m.body_mocapid[b]<0)),"
        "connect=int(sum(1 for t in m.eq_type if t==0)),weld=int(sum(1 for t in m.eq_type if t==1)),"
        "version=mujoco.__version__)))\n")
    env = dict(os.environ)
    if mujoco_path:
        env["PYTHONPATH"] = mujoco_path
    try:
        p = subprocess.run([sys.executable, "-c", code, str(scene)], capture_output=True, text=True,
                           timeout=120, env=env, stdin=subprocess.DEVNULL)
    except subprocess.TimeoutExpired:
        return None, "mujoco timeout"
    if p.returncode != 0:
        return None, (p.stderr.strip().splitlines() or ["mujoco failed"])[-1][:200]
    return json.loads(p.stdout.strip().splitlines()[-1]), ""


def usd_counts(path):
    """Structure counts from the USDA text (streamed; prim headers only)."""
    c = Counter()
    head = re.compile(r'^\s*(?:def|over|class)\s+(\w+)?\s*"[^"]*"')
    with open(path, errors="replace") as f:
        pending = None
        for line in f:
            m = head.match(line)
            if m:
                pending = m.group(1) or ""
                c["prims"] += 1
                if pending in JOINT_TYPES:
                    c["joints"] += 1
                    c[pending] += 1
                elif pending == "Mesh":
                    c["usd_meshes"] += 1
            if "PhysicsRigidBodyAPI" in line and "apiSchemas" in line:
                c["bodies"] += 1
            if "PhysicsCollisionAPI" in line and "apiSchemas" in line:
                c["colliders"] += 1
            if "PhysicsMassAPI" in line and "apiSchemas" in line:
                c["mass_api"] += 1
            if re.search(r"\bMjcActuator\b", line) or re.search(r"\bNewtonActuator\b", line):
                c["actuators"] += 1
    return c


def run_scene(args, scene):
    rel = scene.relative_to(args.menagerie).as_posix()
    name = scene.parent.relative_to(args.menagerie).as_posix()
    out = {"scene": rel, "model": name, "profiles": {}}
    counts, err = mujoco_counts(scene, args.mujoco_path)
    out["mujoco"] = counts
    out["mujoco_error"] = err
    for profile in args.profiles:
        tmp = Path(tempfile.mkdtemp(prefix="menagerie-"))
        rec = {"convert": "fail", "findings": [], "usd": {}}
        try:
            base = tmp / "out"
            cmd = [args.urdf_to_usd, str(scene), "--input-format", "mjcf", "--format", "usda",
                   "-o", str(base), "--profile", profile]
            try:
                p = subprocess.run(cmd, capture_output=True, text=True, timeout=args.timeout,
                                   stdin=subprocess.DEVNULL)
            except subprocess.TimeoutExpired:
                rec["convert"] = "timeout"
                out["profiles"][profile] = rec
                continue
            usda = next(iter(sorted(tmp.glob("out*.usda"))), None)
            rec["warnings"] = sum(1 for l in p.stderr.splitlines() if "warn" in l.lower())
            if p.returncode != 0 or not usda:
                rec["error"] = (p.stderr.strip().splitlines() or [f"rc={p.returncode}"])[-1][:200]
                out["profiles"][profile] = rec
                continue
            rec["convert"] = "ok"
            rec["bytes"] = usda.stat().st_size
            rec["usd"] = dict(usd_counts(usda))
            try:
                c = subprocess.run([args.lusdchecker, "--groups", "physics", "-s", str(usda)],
                                   capture_output=True, text=True, timeout=args.timeout,
                                   stdin=subprocess.DEVNULL)
                for l in c.stdout.splitlines():
                    m = LINE.match(l)
                    if m:
                        rec["findings"].append([m.group(1), m.group(2), m.group(3),
                                                l.split("] ", 2)[-1][-140:]])
                rec["checker_rc"] = c.returncode
            except subprocess.TimeoutExpired:
                rec["checker_rc"] = "timeout"
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
        out["profiles"][profile] = rec
    return out


def compare(mj, usd):
    """Exact structural expectations of the converter, from the MuJoCo model.

    bodies      = MuJoCo bodies (world excluded)           -> PhysicsRigidBodyAPI prims
    colliders   = geoms with contype or conaffinity != 0   -> PhysicsCollisionAPI prims
    actuators   = MuJoCo actuators                         -> Mjc/Newton actuator prims
    joint prims = non-free joints                          (one per MJCF joint)
                + jointless bodies                         (fixed joint to the parent)
                + connect equality constraints             (spherical joint)
    Weld equality constraints are reported as unmodelled when present.
    """
    if not mj or not usd:
        return []
    issues = []
    want = {"bodies": mj["bodies"], "colliders": mj["collide"], "actuators": mj["actuators"],
            "joints": mj["joints"] - mj["free"] + mj["jointless"] + mj["connect"]}
    for key, expected in want.items():
        if usd.get(key, 0) != expected:
            issues.append(f"{key} {usd.get(key, 0)} != expected {expected}")
    if mj["weld"]:
        issues.append(f"{mj['weld']} weld equality constraint(s) not modelled in the joint count")
    return issues


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("menagerie", type=Path)
    ap.add_argument("urdf_to_usd")
    ap.add_argument("lusdchecker")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--profiles", default="newton,openusd")
    ap.add_argument("--mujoco-path", default="")
    ap.add_argument("--timeout", type=float, default=600)
    ap.add_argument("--include", default="")
    ap.add_argument("--json", default="")
    args = ap.parse_args()
    args.profiles = [p for p in args.profiles.split(",") if p]
    scenes = sorted(args.menagerie.glob("**/scene.xml"))
    if args.include:
        scenes = [s for s in scenes if re.search(args.include, s.as_posix())]
    if not scenes:
        sys.exit("no scene.xml found")

    with ThreadPoolExecutor(args.jobs) as ex:
        results = list(ex.map(lambda s: run_scene(args, s), scenes))
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=1))

    mjv = next((r["mujoco"]["version"] for r in results if r["mujoco"]), "unavailable")
    print(f"# MuJoCo Menagerie physics verification\n")
    print(f"- scenes: {len(results)}; MuJoCo oracle: {mjv}; profiles: {', '.join(args.profiles)}")
    print(f"- MuJoCo could not load: {sum(1 for r in results if not r['mujoco'])}\n")
    for profile in args.profiles:
        recs = [(r, r["profiles"].get(profile)) for r in results]
        ok = [(r, p) for r, p in recs if p and p["convert"] == "ok"]
        clean = [(r, p) for r, p in ok if not p["findings"]]
        print(f"## Profile `{profile}`\n")
        print(f"- converted: {len(ok)}/{len(results)}; physics-clean: {len(clean)}/{len(ok)}")
        fails = [(r, p) for r, p in recs if p and p["convert"] != "ok"]
        for r, p in fails:
            print(f"  - convert {p['convert']}: `{r['scene']}` {p.get('error', '')}")
        by_rule = defaultdict(list)
        for r, p in ok:
            for sev, rule, loc, msg in p["findings"]:
                by_rule[(sev, rule)].append((r["model"], loc, msg))
        if by_rule:
            print("\n| severity | rule | findings | scenes | example |\n| --- | --- | --- | --- | --- |")
            for (sev, rule), items in sorted(by_rule.items(), key=lambda kv: -len(kv[1])):
                ex = items[0]
                print(f"| {sev} | `{rule}` | {len(items)} | {len({i[0] for i in items})} | "
                      f"{ex[0]}: {ex[2][:90].replace('|', '/')} |")
        mism = [(r, compare(r["mujoco"], p["usd"])) for r, p in ok]
        mism = [(r, m) for r, m in mism if m]
        print(f"\nStructure comparison vs MuJoCo: {len(mism)} scenes with mismatches")
        for r, m in mism:
            print(f"  - `{r['model']}`: " + "; ".join(m))
        print()


if __name__ == "__main__":
    main()
