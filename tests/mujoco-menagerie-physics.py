#!/usr/bin/env python3
"""MuJoCo Menagerie -> USD physics verification.

For every `scene.xml` under a MuJoCo Menagerie checkout (read-only input):
  1. load it with MuJoCo (oracle counts: bodies, joints, geoms, meshes, actuators),
  2. convert it to USDA with `urdf-to-usd --input-format mjcf` (one run per profile),
  3. validate the result with `lusdchecker --groups physics`,
  4. compare structure counts of the USD with the MuJoCo model,
  5. (with --snapshot-tool) dump the lightusd QueryPhysics snapshot (tests/core/physics_snapshot_dump.cc),
     check its group counts against MuJoCo, and compare its mass/limit/actuator values with MuJoCo
     and (with --usd-core) with the stock OpenUSD reading,
  6. (with --usd-core) run the stock OpenUSD physics validators on the USD and compare
     values with MuJoCo: body masses and diagonal inertias, hinge/slide joint limits,
     actuator gain/bias/gear/ctrl/force ranges.
Temporary outputs go to a private temp directory and are deleted after each scene;
nothing is written next to the dataset.

Usage:
  python3 -I mujoco-menagerie-physics.py MENAGERIE_DIR URDF_TO_USD LUSDCHECKER
      [--jobs N] [--profiles newton,openusd] [--mujoco-path DIR] [--timeout S]
      [--include REGEX] [--json OUT.json] [--usd-core SITE_PACKAGES] [--snapshot-tool PHYSICS_SNAPSHOT_DUMP]

Prints a markdown report on stdout. Exit 0 always (the report is the result), 2 on usage.
  --strict     exit 1 when anything is not clean: a conversion failure, a physics finding, a
               structure or value mismatch, a reference-validator finding, a snapshot
               disagreement. Exit 77 (ctest skip) when the dataset, MuJoCo or a tool is missing.
  --self-test  check the comparison functions on synthetic data (a perturbed value must be
               reported); needs no dataset.
"""
import argparse
import json
import math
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
        "version=mujoco.__version__,\n"
        "values=dict(\n"
        "  bodies=[[float(m.body_mass[b]),[float(x) for x in m.body_inertia[b]]] for b in range(1,m.nbody)],\n"
        "  joints=[[int(m.jnt_type[j]),[float(x) for x in m.jnt_range[j]],m.joint(j).name] for j in range(m.njnt)\n"
        "          if m.jnt_limited[j] and m.jnt_type[j] in (2,3)],\n"
        "  actuators=[dict(name=m.actuator(a).name,iw0=(float(m.dof_invweight0[m.jnt_dofadr[int(m.actuator_trnid[a][0])]]) if m.actuator_trntype[a] in (0,1) else 0.0),target=(m.joint(int(m.actuator_trnid[a][0])).name if m.actuator_trntype[a] in (0,1) else m.tendon(int(m.actuator_trnid[a][0])).name if m.actuator_trntype[a]==3 else ''),gain=[float(x) for x in m.actuator_gainprm[a]],bias=[float(x) for x in m.actuator_biasprm[a]],\n"
        "    gear=[float(x) for x in m.actuator_gear[a]],\n"
        "    ctrl=[float(x) for x in m.actuator_ctrlrange[a]] if m.actuator_ctrllimited[a] else None,\n"
        "    force=[float(x) for x in m.actuator_forcerange[a]] if m.actuator_forcelimited[a] else None)\n"
        "    for a in range(m.nu)]))))\n")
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
            if args.usd_core:
                probe = Path(__file__).with_name("menagerie-usd-probe.py")
                try:
                    q = subprocess.run([sys.executable, "-I", str(probe), str(usda), args.usd_core],
                                       capture_output=True, text=True, timeout=args.timeout,
                                       stdin=subprocess.DEVNULL)
                    rec["probe"] = json.loads(q.stdout) if q.returncode == 0 and q.stdout.strip() else {
                        "error": (q.stderr.strip().splitlines() or ["probe failed"])[-1][:200]}
                except subprocess.TimeoutExpired:
                    rec["probe"] = {"error": "timeout"}
                except json.JSONDecodeError:
                    rec["probe"] = {"error": "bad probe output"}
            if args.snapshot_tool:
                try:
                    q = subprocess.run([args.snapshot_tool, str(usda)], capture_output=True, text=True,
                                       timeout=args.timeout, stdin=subprocess.DEVNULL)
                    rec["snap"] = snapshot_summary(json.loads(q.stdout)) if q.returncode == 0 and q.stdout.strip() \
                        else {"error": (q.stderr.strip().splitlines() or [f"rc={q.returncode}"])[-1][:200]}
                except subprocess.TimeoutExpired:
                    rec["snap"] = {"error": "timeout"}
                except json.JSONDecodeError:
                    rec["snap"] = {"error": "bad snapshot output"}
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


NUM = re.compile(r"[-+]?(?:inf|nan|\d+\.?\d*(?:[eE][-+]?\d+)?|\.\d+(?:[eE][-+]?\d+)?)")


def nums(text):
    """Floats in a USDA value text such as `4`, `(1, 2, 3)` or `[0, -2000]`; None for a blocked value."""
    if text is None or text == "None":
        return None
    return [float(x) for x in NUM.findall(text)]


def snapshot_summary(dump):
    """Reduce a physics_snapshot_dump document to the probe shape plus group counts."""
    groups = Counter()
    out = {"bodies": [], "joints": [], "actuators": [], "records": len(dump["records"])}
    for r in dump["records"]:
        for g in r["groups"]:
            groups[g] += 1
        if "PhysicsRigidBodyAPI" in r["apis"]:
            groups["rigid_api"] += 1  # the `rigid_bodies` group also holds mass-only prims
        elif "rigid_bodies" in r["groups"]:
            groups["mass_only"] += 1
        pr = r["props"]
        def one(name):
            v = nums(pr.get(name))
            return v[0] if v else None
        if "PhysicsMassAPI" in r["apis"]:
            out["bodies"].append({"path": r["path"], "mass": one("physics:mass"),
                                  "inertia": nums(pr.get("physics:diagonalInertia")),
                                  "com": nums(pr.get("physics:centerOfMass")),
                                  "rigid": "PhysicsRigidBodyAPI" in r["apis"]})
        if "joints" in r["groups"]:
            out["joints"].append({"path": r["path"], "type": r["type"], "lower": one("physics:lowerLimit"),
                                  "upper": one("physics:upperLimit"),
                                  "body0": r["rels"].get("physics:body0", []),
                                  "body1": r["rels"].get("physics:body1", [])})
        if r["type"] == "MjcActuator":
            def rng(a):
                lo, hi = one(f"mjc:{a}:min"), one(f"mjc:{a}:max")
                return [lo, hi]
            out["actuators"].append({"path": r["path"], "gain": nums(pr.get("mjc:gainPrm")),
                                     "bias": nums(pr.get("mjc:biasPrm")), "ctrl": rng("ctrlRange"),
                                     "force": rng("forceRange"), "gear": nums(pr.get("mjc:gear")),
                                     "inherit": one("mjc:inheritRange"),
                                     "target": r["rels"].get("mjc:target", [])})
    out["groups"] = dict(groups)
    return out


def snapshot_checks(mj, snap, stock):
    """Group counts against MuJoCo and agreement with the stock OpenUSD reading."""
    if not snap or "error" in snap:
        return []
    issues = []
    if mj:
        g = snap["groups"]
        if g.get("rigid_bodies", 0) != g.get("rigid_api", 0) + g.get("mass_only", 0):
            issues.append("rigid_bodies group != PhysicsRigidBodyAPI prims + mass-only prims")
        want = {"rigid_api": mj["bodies"], "colliders": mj["collide"], "actuators": mj["actuators"],
                "joints": mj["joints"] - mj["free"] + mj["jointless"] + mj["connect"]}
        for k, w in want.items():
            if g.get(k, 0) != w:
                issues.append(f"group {k} {g.get(k, 0)} != expected {w}")
    if stock and "error" not in stock:
        def by_path(items):
            return {i["path"]: i for i in items}
        sb, tb = by_path(snap["bodies"]), by_path(stock["bodies"])
        if set(sb) != set(tb):
            issues.append(f"mass-API prims {len(sb)} vs stock {len(tb)}")
        else:
            bad = sum(1 for k in sb if not (
                (sb[k]["mass"] is None) == (tb[k]["mass"] is None)
                and (sb[k]["mass"] is None or close(sb[k]["mass"], tb[k]["mass"], 1e-6))
                and vec_close(sb[k]["inertia"] or [], tb[k]["inertia"] or [], rtol=1e-6)
                and vec_close(sb[k]["com"] or [], tb[k]["com"] or [], rtol=1e-6, atol=1e-9)))
            if bad:
                issues.append(f"{bad}/{len(sb)} body mass/inertia/com differ from stock")
        sj, tj = by_path(snap["joints"]), by_path(stock["joints"])
        if set(sj) != set(tj):
            issues.append(f"joint prims {len(sj)} vs stock {len(tj)}")
        else:
            def same(a, b):
                return (a is None and b is None) or (a is not None and b is not None and close(a, b, 1e-6))
            bad = sum(1 for k in sj if not (same(sj[k]["lower"], tj[k]["lower"]) and same(sj[k]["upper"], tj[k]["upper"])
                                           and sj[k]["body0"] == tj[k]["body0"] and sj[k]["body1"] == tj[k]["body1"]))
            if bad:
                issues.append(f"{bad}/{len(sj)} joint limits/bodies differ from stock")
        sa, ta = by_path(snap["actuators"]), by_path(stock["actuators"])
        if set(sa) != set(ta):
            issues.append(f"actuators {len(sa)} vs stock {len(ta)}")
        else:
            def avec(a, b):
                return (a or []) and vec_close(a, b or [], rtol=1e-6) or (not a and not b)
            bad = sum(1 for k in sa if not (
                avec(sa[k]["gain"], ta[k]["gain"]) and avec(sa[k]["bias"], ta[k]["bias"]) and avec(sa[k]["gear"], ta[k]["gear"])
                and sa[k]["target"] == ta[k]["target"]
                and all((x is None) == (y is None) and (x is None or close(x, y, 1e-6))
                        for x, y in zip(sa[k]["ctrl"] + sa[k]["force"], ta[k]["ctrl"] + ta[k]["force"]))))
            if bad:
                issues.append(f"{bad}/{len(sa)} actuator parameters differ from stock")
    return issues


def close(a, b, rtol=2e-4, atol=1e-9):
    return abs(a - b) <= atol + rtol * max(abs(a), abs(b))


def vec_close(a, b, **kw):
    return len(a) == len(b) and all(close(x, y, **kw) for x, y in zip(a, b))


def sanitize(name):
    return re.sub(r"\W", "_", name)


def compare_values(mj, probe):
    """Value comparison of the USD (read through stock OpenUSD) with the MuJoCo model.

    Bodies are compared as sorted multisets (MJCF names are rewritten by the converter);
    joints and actuators are matched by sanitized name, falling back to the sorted multiset.
    Only positive-mass bodies and limited hinge/slide joints are compared; revolute limits
    are degrees in USD and radians in MuJoCo. Unauthored actuator gain/gear read as MuJoCo's
    defaults. Returns (hard mismatches, known-by-design notes) as lists of strings.
    """
    if not mj or not probe or "error" in probe:
        return [], []
    v, issues, notes = mj["values"], [], []
    got_b = [(b["mass"], sorted(b["inertia"] or [0.0] * 3)) for b in probe["bodies"]
             if b.get("rigid") and b["mass"] and b["mass"] > 0]
    want_b = [(m, sorted(i)) for m, i in v["bodies"] if m > 0]
    if len(got_b) != len(want_b):
        issues.append(f"mass bodies {len(got_b)} != MuJoCo {len(want_b)}")
    else:
        # assignment by tolerance (mirrored bodies share masses to ~5 digits, so sorting is unstable)
        free, bad_m, bad_i = list(got_b), 0, 0
        for wm, wi in sorted(want_b):
            hit = next((g for g in free if close(g[0], wm) and vec_close(g[1], wi, rtol=1e-3, atol=1e-9)), None)
            if hit:
                free.remove(hit)
                continue
            near = next((g for g in free if close(g[0], wm)), None)
            if near:
                free.remove(near)
                bad_i += 1
            else:
                bad_m += 1
        if bad_m:
            issues.append(f"{bad_m}/{len(want_b)} body masses differ")
        if bad_i:
            issues.append(f"{bad_i}/{len(want_b)} diagonal inertias differ")

    def lim(j):
        lo, up = j["lower"], j["upper"]
        if lo is None or up is None or abs(lo) > 1e30 or abs(up) > 1e30:
            return None
        rev = j["type"] == "PhysicsRevoluteJoint"
        k = math.pi / 180.0 if rev else 1.0
        return (rev, lo * k, up * k)

    usd_j_full = {sanitize(j["path"].rsplit("/", 1)[-1]): j for j in probe["joints"]}
    usd_j = {k: lim(j) for k, j in usd_j_full.items()}
    want_j = [(sanitize(n), t == 3, r) for t, r, n in v["joints"]]
    if all(n in usd_j for n, _, _ in want_j) and len({n for n, _, _ in want_j}) == len(want_j):
        miss = sum(1 for n, _, _ in want_j if usd_j[n] is None)
        bad = sum(1 for n, rev, r in want_j if usd_j[n] is not None and
                  (usd_j[n][0] != rev or not close(usd_j[n][1], r[0], rtol=1e-3) or
                   not close(usd_j[n][2], r[1], rtol=1e-3)))
        if miss:
            issues.append(f"{miss}/{len(want_j)} limited joints have no finite limit in USD")
        if bad:
            issues.append(f"{bad}/{len(want_j)} joint limits differ")
    else:
        got = sorted(l for l in (lim(j) for j in probe["joints"]) if l)
        wl = sorted((rev, r[0], r[1]) for _, rev, r in want_j)
        if len(got) != len(wl):
            issues.append(f"limited joints {len(got)} != MuJoCo {len(wl)}")
        elif sum(1 for a, b in zip(got, wl) if a[0] != b[0] or not close(a[1], b[1], rtol=1e-3)
                 or not close(a[2], b[2], rtol=1e-3)):
            issues.append("joint limits differ (multiset)")

    def akey(name, target):
        return sanitize(name) if name else "@" + sanitize(target)

    groups = defaultdict(list)
    for a in probe["actuators"]:
        tgt = a["target"][0].rsplit("/", 1)[-1] if a["target"] else ""
        groups[akey(a["path"].rsplit("/", 1)[-1], tgt)].append(a)
    pairs, unmatched = [], 0
    mj_groups = defaultdict(list)
    for w in v["actuators"]:
        mj_groups[akey(w["name"], w["target"])].append(w)
    # an unnamed MuJoCo actuator is paired through its target joint/tendon: the converter
    # names it `<type>_<target>`, so retry the USD side keyed by target.
    usd_by_target = defaultdict(list)
    for a in probe["actuators"]:
        usd_by_target["@" + sanitize(a["target"][0].rsplit("/", 1)[-1] if a["target"] else "")].append(a)
    for k, ws in mj_groups.items():
        us = groups.get(k) or usd_by_target.get(k) or []
        if len(us) != len(ws):
            unmatched += len(ws)
            continue
        order = lambda x: (x["gain"][0], x["bias"][1], x["gear"][0])
        us = sorted(us, key=lambda u: ((u["gain"] or [1.0])[0], (u["bias"] or [0, 0])[1], (u["gear"] or [1.0])[0]))
        pairs += list(zip(sorted(ws, key=order), us))
    if len(probe["actuators"]) != len(v["actuators"]):
        issues.append(f"actuators {len(probe['actuators'])} != MuJoCo {len(v['actuators'])}")
    elif unmatched:
        issues.append(f"{unmatched}/{len(v['actuators'])} actuators could not be paired with a USD actuator")
    else:
        c = Counter()
        for w, u in pairs:
            g, b, ge = (u["gain"] or [1.0] + [0.0] * 9), (u["bias"] or [0.0] * 10), (u["gear"] or [1.0] + [0.0] * 5)
            if not close(g[0], w["gain"][0], 1e-3, 1e-6):
                c["gain"] += 1
            if not close(b[1], w["bias"][1], 1e-3, 1e-6):
                c["bias kp"] += 1
            if not close(b[2], w["bias"][2], 1e-3, 1e-6) and not (b[2] > 0 and w["bias"][2] < 0):
                c["bias kv"] += 1  # a positive value is the deferred dampratio, checked below
            if not close(ge[0], w["gear"][0], 1e-3, 1e-6):
                c["gear"] += 1
            # Deferred attributes: mjc:inheritRange and a positive biasPrm[2] (dampratio) are
            # resolved by the consumer. Resolve them here and compare with MuJoCo's values.
            if b[2] > 0 and w["bias"][2] < 0 and w["iw0"] > 0 and w["bias"][1] < 0:
                # MuJoCo: kv = dampratio * 2 * sqrt(kp * m), m = reflected joint inertia 1/invweight0
                # seen through the transmission (divided by gear^2)
                expect = 2.0 * b[2] * math.sqrt(-w["bias"][1] / (w["iw0"] * w["gear"][0] ** 2))
                c["dampratio resolves to MuJoCo kv" if close(-expect, w["bias"][2], 2e-3, 1e-6)
                  else "dampratio does NOT resolve to MuJoCo kv"] += 1
            if u.get("inherit") and w["ctrl"] and not (u["ctrl"] and u["ctrl"][0] is not None):
                j = usd_j_full.get(sanitize(u["target"][0].rsplit("/", 1)[-1]) if u["target"] else "")
                lo, up = (lim(j) or (0, 0, 0))[1:] if j else (0, 0)
                mid, half = 0.5 * (lo + up), 0.5 * (up - lo) * u["inherit"]
                if close(mid - half, w["ctrl"][0], 1e-3, 1e-5) and close(mid + half, w["ctrl"][1], 1e-3, 1e-5):
                    c["inheritRange resolves to MuJoCo ctrlrange"] += 1
                else:
                    c["inheritRange does NOT resolve to MuJoCo ctrlrange"] += 1
                skip_ctrl = True
            else:
                skip_ctrl = False
            for key in ("ctrl", "force"):
                if key == "ctrl" and skip_ctrl:
                    continue
                uv = u[key] if u[key] and u[key][0] is not None else None
                if w[key] and not uv:
                    c[f"{key}range not authored"] += 1
                elif w[key] and not vec_close(uv, w[key], rtol=1e-3, atol=1e-6):
                    c[f"{key}range value"] += 1
                elif uv and not w[key] and any(x != 0 for x in uv):
                    c[f"{key}range unexpected"] += 1
        for k, n in sorted(c.items()):
            (notes if " resolves " in k else issues).append(f"{k} x{n}/{len(v['actuators'])}")
    return issues, notes


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("menagerie", type=Path, nargs="?")
    ap.add_argument("urdf_to_usd", nargs="?")
    ap.add_argument("lusdchecker", nargs="?")
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--profiles", default="newton,openusd")
    ap.add_argument("--mujoco-path", default="")
    ap.add_argument("--timeout", type=float, default=600)
    ap.add_argument("--include", default="")
    ap.add_argument("--json", default="")
    ap.add_argument("--snapshot-tool", default="", help="physics_snapshot_dump binary")
    ap.add_argument("--usd-core", default="", help="site-packages dir of the stock usd-core wheel")
    args = ap.parse_args()
    if args.self_test:
        sys.exit(self_test())
    if not (args.menagerie and args.urdf_to_usd and args.lusdchecker):
        ap.error("MENAGERIE_DIR URDF_TO_USD LUSDCHECKER are required")
    args.profiles = [p for p in args.profiles.split(",") if p]
    if args.strict:
        missing = [str(x) for x in (args.menagerie, args.urdf_to_usd, args.lusdchecker, args.mujoco_path or None,
                                    args.usd_core or None, args.snapshot_tool or None)
                   if x and not Path(x).exists()]
        if missing:
            print("SKIP: missing " + ", ".join(missing))
            sys.exit(77)
    scenes = sorted(args.menagerie.glob("**/scene.xml"))
    if args.include:
        scenes = [s for s in scenes if re.search(args.include, s.as_posix())]
    if not scenes:
        if args.strict:
            print("SKIP: no scene.xml selected")
            sys.exit(77)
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
        if args.usd_core:
            probed = [(r, p) for r, p in ok if p.get("probe") and "error" not in p["probe"]]
            print(f"\nStock OpenUSD read: {len(probed)}/{len(ok)} scenes probed")
            for r, p in ok:
                if p.get("probe", {}).get("error"):
                    print(f"  - probe error `{r['model']}`: {p['probe']['error']}")
            vrule = defaultdict(list)
            for r, p in probed:
                for ident, sev, path, msg in p["probe"]["validators"]:
                    vrule[ident].append((r["model"], path, msg))
            print(f"Reference physics validators: {sum(1 for r, p in probed if not p['probe']['validators'])}"
                  f"/{len(probed)} scenes clean")
            if vrule:
                print("\n| validator | findings | scenes | example |\n| --- | --- | --- | --- |")
                for ident, items in sorted(vrule.items(), key=lambda kv: -len(kv[1])):
                    print(f"| `{ident}` | {len(items)} | {len({i[0] for i in items})} | "
                          f"{items[0][0]}: {items[0][2][:90].replace('|', '/')} |")
            cv = [(r, compare_values(r["mujoco"], p["probe"])) for r, p in probed]
            vm = [(r, m) for r, (m, _) in cv if m]
            nt = [(r, n) for r, (_, n) in cv if n]
            print(f"\nValue comparison vs MuJoCo (mass, inertia, limits, actuator gains): "
                  f"{len(probed) - len(vm)}/{len(probed)} scenes match; {len(vm)} differ")
            for r, m in vm:
                print(f"  - `{r['model']}`: " + "; ".join(m))
            if nt:
                print(f"\nNoted, not counted as mismatches ({len(nt)} scenes):")
                for r, n in nt:
                    print(f"  - `{r['model']}`: " + "; ".join(n))
        if args.snapshot_tool:
            snapped = [(r, p) for r, p in ok if p.get("snap") and "error" not in p["snap"]]
            print(f"\nQueryPhysics snapshot: {len(snapped)}/{len(ok)} scenes queried; "
                  f"{sum(p['snap']['records'] for r, p in snapped)} records")
            for r, p in ok:
                if p.get("snap", {}).get("error"):
                    print(f"  - snapshot error `{r['model']}`: {p['snap']['error']}")
            sc = [(r, snapshot_checks(r["mujoco"], p["snap"], p.get("probe"))) for r, p in snapped]
            sc = [(r, m) for r, m in sc if m]
            print(f"Group counts vs MuJoCo and values vs stock OpenUSD: "
                  f"{len(snapped) - len(sc)}/{len(snapped)} scenes agree")
            for r, m in sc:
                print(f"  - `{r['model']}`: " + "; ".join(m))
            sv = [(r, compare_values(r["mujoco"], p["snap"])) for r, p in snapped]
            svm = [(r, m) for r, (m, _) in sv if m]
            print(f"Snapshot values vs MuJoCo (mass, inertia, limits, actuators): "
                  f"{len(snapped) - len(svm)}/{len(snapped)} scenes match")
            for r, m in svm:
                print(f"  - `{r['model']}`: " + "; ".join(m))
        print()
    if args.strict:
        bad = strict_failures(args, results)
        if all(not r["mujoco"] for r in results):
            print("SKIP: MuJoCo is not importable")
            sys.exit(77)
        for line in bad:
            print("STRICT FAIL: " + line)
        print(f"strict: {'FAIL' if bad else 'ok'} ({len(bad)} problem(s))")
        sys.exit(1 if bad else 0)


def strict_failures(args, results):
    bad = []
    for r in results:
        if not r["mujoco"]:
            bad.append(f"{r['model']}: MuJoCo could not load ({r.get('mujoco_error', '')})")
        for profile, p in r["profiles"].items():
            where = f"{r['model']}/{profile}"
            if p["convert"] != "ok":
                bad.append(f"{where}: convert {p['convert']} {p.get('error', '')}")
                continue
            for sev, rule, loc, msg in p["findings"]:
                bad.append(f"{where}: {sev} {rule} {loc}")
            if p.get("checker_rc") not in (0, None):
                bad.append(f"{where}: lusdchecker exit {p['checker_rc']}")
            for m in compare(r["mujoco"], p["usd"]):
                bad.append(f"{where}: structure {m}")
            probe = p.get("probe")
            if args.usd_core:
                if not probe or "error" in probe:
                    bad.append(f"{where}: stock OpenUSD probe failed {(probe or {}).get('error', '')}")
                else:
                    for ident, sev, path, msg in probe["validators"]:
                        bad.append(f"{where}: reference validator {ident} {path}")
                    issues, _ = compare_values(r["mujoco"], probe)
                    bad += [f"{where}: value {m}" for m in issues]
            snap = p.get("snap")
            if args.snapshot_tool:
                if not snap or "error" in snap:
                    bad.append(f"{where}: snapshot failed {(snap or {}).get('error', '')}")
                else:
                    bad += [f"{where}: snapshot {m}" for m in snapshot_checks(r["mujoco"], snap, probe)]
                    issues, _ = compare_values(r["mujoco"], snap)
                    bad += [f"{where}: snapshot value {m}" for m in issues]
    return bad


def self_test():
    """The comparisons must accept consistent data and reject a perturbation of each kind."""
    import copy
    mj = {"bodies": 1, "joints": 1, "free": 0, "geoms": 1, "collide": 1, "actuators": 1, "jointless": 0,
          "connect": 0, "weld": 0,
          "values": {"bodies": [[2.0, [0.1, 0.2, 0.3]]],
                     "joints": [[3, [-1.0, 1.0], "j"]],
                     "actuators": [{"name": "a", "target": "j", "iw0": 0.0, "gain": [10.0] + [0.0] * 9,
                                    "bias": [0.0, -10.0, -1.0] + [0.0] * 7, "gear": [1.0] + [0.0] * 5,
                                    "ctrl": [-1.0, 1.0], "force": None}]}}
    deg = 180.0 / math.pi
    probe = {"bodies": [{"path": "/b", "mass": 2.0, "inertia": [0.3, 0.1, 0.2], "com": [0, 0, 0], "rigid": True}],
             "joints": [{"path": "/j", "type": "PhysicsRevoluteJoint", "lower": -deg, "upper": deg,
                         "body0": [], "body1": []}],
             "actuators": [{"path": "/a", "gain": [10.0] + [0.0] * 9, "bias": [0.0, -10.0, -1.0] + [0.0] * 7,
                            "gear": [1.0] + [0.0] * 5, "ctrl": [-1.0, 1.0], "force": [None, None],
                            "inherit": None, "target": ["/j"]}], "validators": []}
    failures = []

    def expect(name, issues, want):
        if bool(issues) != want:
            failures.append(f"{name}: expected {'a finding' if want else 'no finding'}, got {issues}")

    expect("consistent", compare_values(mj, probe)[0], False)
    for name, mutate in [
        ("mass", lambda m, p: p["bodies"][0].__setitem__("mass", 2.1)),
        ("inertia", lambda m, p: p["bodies"][0].__setitem__("inertia", [0.1, 0.2, 0.4])),
        ("joint limit", lambda m, p: p["joints"][0].__setitem__("upper", 2 * deg)),
        ("actuator gain", lambda m, p: p["actuators"][0].__setitem__("gain", [11.0] + [0.0] * 9)),
        ("actuator ctrlrange", lambda m, p: p["actuators"][0].__setitem__("ctrl", [-2.0, 1.0])),
        ("missing actuator", lambda m, p: p["actuators"].clear()),
    ]:
        m, p = copy.deepcopy(mj), copy.deepcopy(probe)
        mutate(m, p)
        expect(f"mutated {name}", compare_values(m, p)[0], True)
    # deferred attributes: inheritRange must resolve to MuJoCo's ctrlrange, a wrong one must be reported
    m, p = copy.deepcopy(mj), copy.deepcopy(probe)
    p["actuators"][0].update(ctrl=[None, None], inherit=1.0)
    expect("inheritRange resolves", compare_values(m, p)[0], False)
    p["actuators"][0]["inherit"] = 0.5
    expect("inheritRange wrong", compare_values(m, p)[0], True)
    # snapshot group counts
    snap = {"groups": {"rigid_bodies": 1, "rigid_api": 1, "mass_only": 0, "colliders": 1, "actuators": 1, "joints": 1},
            "bodies": probe["bodies"], "joints": probe["joints"], "actuators": probe["actuators"]}
    expect("snapshot consistent", snapshot_checks(mj, snap, probe), False)
    bad = copy.deepcopy(snap)
    bad["groups"]["colliders"] = 2
    expect("snapshot group count", snapshot_checks(mj, bad, probe), True)
    bad = copy.deepcopy(snap)
    bad["bodies"][0]["mass"] = 3.0
    expect("snapshot vs stock", snapshot_checks(mj, bad, probe), True)
    for f in failures:
        print("SELF-TEST FAIL: " + f)
    print(f"self-test: {'FAIL' if failures else 'ok'}")
    return 1 if failures else 0


if __name__ == "__main__":
    main()
