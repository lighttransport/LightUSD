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
        "  bodies=[[float(m.body_mass[b]),[float(x) for x in m.body_inertia[b]],[float(x) for x in m.body_ipos[b]]] for b in range(1,m.nbody)],\n"
        "  geoms=[dict(friction=[float(x) for x in m.geom_friction[g]],solref=[float(x) for x in m.geom_solref[g]],\n"
        "    solimp=[float(x) for x in m.geom_solimp[g]],solmix=float(m.geom_solmix[g]),margin=float(m.geom_margin[g]),\n"
        "    gap=float(m.geom_gap[g]),condim=int(m.geom_condim[g]),priority=int(m.geom_priority[g]))\n"
        "    for g in range(m.ngeom) if m.geom_contype[g] or m.geom_conaffinity[g]],\n"
        "  dynamics=[dict(name=m.joint(j).name,type=int(m.jnt_type[j]),damping=float(m.dof_damping[m.jnt_dofadr[j]]),\n"
        "    armature=float(m.dof_armature[m.jnt_dofadr[j]]),friction=float(m.dof_frictionloss[m.jnt_dofadr[j]]),\n"
        "    stiffness=float(m.jnt_stiffness[j]),iw0=float(m.dof_invweight0[m.jnt_dofadr[j]]))\n"
        "    for j in range(m.njnt) if m.jnt_type[j]!=0],\n"
        "  equalities=[dict(type=int(m.eq_type[e]),solref=[float(x) for x in m.eq_solref[e]],\n"
        "    solimp=[float(x) for x in m.eq_solimp[e]],active=bool(m.eq_active0[e]),\n"
        "    anchor=[float(x) for x in (m.site_pos[m.eq_obj1id[e]] if m.eq_objtype[e]==6 else m.eq_data[e][:3])])\n"
        "    for e in range(m.neq)],\n"
        "  tendons=[dict(kind='fixed' if m.wrap_type[m.tendon_adr[t]]==1 else 'spatial',limited=bool(m.tendon_limited[t]),\n"
        "    range=[float(x) for x in m.tendon_range[t]],width=float(m.tendon_width[t]),wraps=int(m.tendon_num[t]))\n"
        "    for t in range(m.ntendon)],\n"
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


EXTRAS_CODE = r"""
import json, sys
import mujoco
m = mujoco.MjModel.from_xml_path(sys.argv[1])
d = mujoco.MjModel.from_xml_string('<mujoco/>')
def enum(cls, v, prefix):
    n = cls(int(v)).name.lower()
    return n[len(prefix):] if n.startswith(prefix) else n
def vec(a):
    return [float(x) for x in a]
def objname(t, i):
    return mujoco.mj_id2name(m, mujoco.mjtObj(int(t)), int(i)) or ""
sensors = []
for i in range(m.nsensor):
    adr, dim = int(m.sensor_adr[i]), int(m.sensor_dim[i])
    user = vec(m.sensor_user[i]) if m.nuser_sensor else []
    sensors.append(dict(
        name=m.sensor(i).name, type=enum(mujoco.mjtSensor, m.sensor_type[i], "mjsens_"),
        objtype=enum(mujoco.mjtObj, m.sensor_objtype[i], "mjobj_"), objname=objname(m.sensor_objtype[i], m.sensor_objid[i]),
        reftype=enum(mujoco.mjtObj, m.sensor_reftype[i], "mjobj_") if m.sensor_reftype[i] else "",
        refname=objname(m.sensor_reftype[i], m.sensor_refid[i]) if m.sensor_reftype[i] else "",
        dim=dim, cutoff=float(m.sensor_cutoff[i]), noise=float(m.sensor_noise[i]), user=user))
keys = []
for k in range(m.nkey):
    keys.append(dict(name=m.key(k).name, qpos0=vec(m.qpos0), qpos=vec(m.key_qpos[k]), qvel=vec(m.key_qvel[k]), act=vec(m.key_act[k]),
                     ctrl=vec(m.key_ctrl[k]), mpos=vec(m.key_mpos[k].ravel()) if m.nmocap else [], mquat=vec(m.key_mquat[k].ravel()) if m.nmocap else [],
                     time=float(m.key_time[k])))
pairs = []
for q in range(m.npair):
    pairs.append(dict(geom1=m.geom(int(m.pair_geom1[q])).name, geom2=m.geom(int(m.pair_geom2[q])).name,
                      condim=int(m.pair_dim[q]), margin=float(m.pair_margin[q]), gap=float(m.pair_gap[q]),
                      friction=vec(m.pair_friction[q]), solref=vec(m.pair_solref[q]), solimp=vec(m.pair_solimp[q])))
excl = []
for e in range(m.nexclude):
    sig = int(m.exclude_signature[e])
    excl.append(sorted([m.body(sig >> 16).name, m.body(sig & 0xFFFF).name]))
cams = [dict(name=m.camera(c).name, fovy=float(m.cam_fovy[c]), mode=int(m.cam_mode[c]), intrinsic=vec(m.cam_intrinsic[c]),
             sensorsize=vec(m.cam_sensorsize[c])) for c in range(m.ncam)]
lights = [dict(name=m.light(l).name, type=int(m.light_type[l]), cutoff=float(m.light_cutoff[l]), castshadow=bool(m.light_castshadow[l]),
               active=bool(m.light_active[l])) for l in range(m.nlight)]
opt = {}
for k in ("timestep", "tolerance", "ls_tolerance", "impratio", "density", "viscosity", "o_margin", "ccd_tolerance"):
    opt[k] = [float(getattr(m.opt, k)), float(getattr(d.opt, k))]
for k in ("integrator", "solver", "cone", "iterations", "ls_iterations", "noslip_iterations", "ccd_iterations", "jacobian", "disableflags", "enableflags"):
    opt[k] = [int(getattr(m.opt, k)), int(getattr(d.opt, k))]
for k in ("gravity", "wind", "magnetic"):
    opt[k] = [vec(getattr(m.opt, k)), vec(getattr(d.opt, k))]
flags = {}
for e in mujoco.mjtDisableBit.__members__.values():
    if e.name != "mjNDISABLE":
        flags[e.name[len("mjDSBL_"):].lower()] = [not (m.opt.disableflags & int(e)), not (d.opt.disableflags & int(e))]
for e in mujoco.mjtEnableBit.__members__.values():
    if e.name != "mjNENABLE":
        flags[e.name[len("mjENBL_"):].lower()] = [bool(m.opt.enableflags & int(e)), bool(d.opt.enableflags & int(e))]
stat = dict(meaninertia=float(m.stat.meaninertia), meanmass=float(m.stat.meanmass), meansize=float(m.stat.meansize),
            extent=float(m.stat.extent), center=vec(m.stat.center))
other = dict(nmocap=int(m.nmocap), nplugin=int(m.nplugin), nhfield=int(m.nhfield), nflex=int(m.nflex), nskin=int(m.nskin),
             nnumeric=int(m.nnumeric), ntuple=int(m.ntuple), ntext=int(m.ntext), ntexture=int(m.ntex), nmaterial=int(m.nmat),
             nsite=int(m.nsite), nmesh=int(m.nmesh))
print(json.dumps(dict(sensors=sensors, keys=keys, pairs=pairs, excludes=excl, cameras=cams, lights=lights, opt=opt, other=other, flags=flags, stat=stat)))
"""


def mujoco_extras(scene, mujoco_path):
    """Sensors, keyframes, contact pairs/excludes, cameras, lights and options from MuJoCo."""
    env = dict(os.environ)
    if mujoco_path:
        env["PYTHONPATH"] = mujoco_path
    try:
        p = subprocess.run([sys.executable, "-c", EXTRAS_CODE, str(scene)], capture_output=True, text=True,
                           timeout=120, env=env, stdin=subprocess.DEVNULL)
    except subprocess.TimeoutExpired:
        return None
    if p.returncode != 0:
        return None
    return json.loads(p.stdout.strip().splitlines()[-1])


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
    if counts:
        counts["extras"] = mujoco_extras(scene, args.mujoco_path)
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
    got_b = [(b["mass"], sorted(b["inertia"] or [0.0] * 3), b["com"] or [0.0] * 3) for b in probe["bodies"]
             if b.get("rigid") and b["mass"] and b["mass"] > 0]
    want_b = [(m, sorted(i), c) for m, i, c in v["bodies"] if m > 0]
    if len(got_b) != len(want_b):
        issues.append(f"mass bodies {len(got_b)} != MuJoCo {len(want_b)}")
    else:
        # assignment by tolerance (mirrored bodies share masses to ~5 digits, so sorting is unstable)
        free, bad_m, bad_i, bad_c = list(got_b), 0, 0, 0
        for wm, wi, wc in sorted(want_b, key=lambda b: (float(f"{b[0]:.4g}"), b[1])):
            hit = next((g for g in free if close(g[0], wm) and vec_close(g[1], wi, rtol=1e-3, atol=1e-9)
                        and vec_close(g[2], wc, rtol=1e-3, atol=1e-7)), None)
            if hit:
                free.remove(hit)
                continue
            near = next((g for g in free if close(g[0], wm) and vec_close(g[1], wi, rtol=1e-3, atol=1e-9)), None)
            if near:
                free.remove(near)
                bad_c += 1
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
        if bad_c:
            issues.append(f"{bad_c}/{len(want_b)} centers of mass differ")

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


SOLIMP_DEFAULT = [0.9, 0.95, 0.001, 0.5, 2.0]


def contact_key(mj_geom):
    """What the USD must carry for one MuJoCo geom, derived from the geom's compiled values."""
    tc, dr = mj_geom["solref"][0], mj_geom["solref"][1]
    if tc < 0 and dr < 0:
        ke, kd = -tc, -dr
    elif tc > 0 and dr > 0:
        ke, kd = 1.0 / (tc * tc * dr * dr), 2.0 / tc
    else:
        ke = kd = None  # the converter has no stiffness/damping for other solref forms
    return {"friction": mj_geom["friction"], "ke": ke, "kd": kd, "margin": mj_geom["margin"], "gap": mj_geom["gap"],
            "condim": mj_geom["condim"], "priority": mj_geom["priority"], "solimp": mj_geom["solimp"]}


def usd_contact(c):
    m = c["material"] or {}
    solimp = c["solimp"] if c["solimp"] else SOLIMP_DEFAULT
    first = lambda *xs: next((x for x in xs if x is not None), None)
    return {"static": m.get("static"), "dynamic": m.get("dynamic"), "torsional": m.get("torsional"),
            "rolling": m.get("rolling"), "ke": m.get("stiffness"), "kd": m.get("damping"),
            "margin": first(c["margin"], c["mjc_margin"], 0.0), "gap": first(c["gap"], c["mjc_gap"], 0.0),
            "condim": int(first(c["condim"], 3)), "priority": int(first(c["priority"], 0)), "solimp": solimp}


def contact_mismatch(want, got):
    """Names of the properties of one collider that differ from MuJoCo's geom (empty when equal)."""
    bad = []
    f = want["friction"]
    if got["static"] is None or not (close(got["static"], f[0], 1e-3, 1e-6)
                                     and close(got["dynamic"] if got["dynamic"] is not None else got["static"], f[0], 1e-3, 1e-6)):
        bad.append("sliding friction")
    # torsional / rolling live in the Newton namespace; unauthored reads as MuJoCo's defaults only in that profile
    for name, mj_value, key in (("torsional friction", f[1], "torsional"), ("rolling friction", f[2], "rolling")):
        if got[key] is None:
            bad.append(name + " not authored")
        elif not close(got[key], mj_value, 1e-3, 1e-7):
            bad.append(name)
    if want["ke"] is not None:
        if got["ke"] is None or got["kd"] is None:
            bad.append("contact stiffness/damping not authored")
        elif not (close(got["ke"], want["ke"], 1e-3, 1e-6) and close(got["kd"], want["kd"], 1e-3, 1e-6)):
            bad.append("contact stiffness/damping")
    if not close(got["margin"], want["margin"], 1e-3, 1e-7):
        bad.append("margin")
    if not close(got["gap"], want["gap"], 1e-3, 1e-7):
        bad.append("gap")
    if got["condim"] != want["condim"]:
        bad.append("condim")
    if got["priority"] != want["priority"]:
        bad.append("priority")
    if not vec_close(got["solimp"], want["solimp"], rtol=1e-3, atol=1e-6):
        bad.append("solimp")
    return bad


def compare_contacts(mj, probe):
    """Friction and contact parameters of every collider against MuJoCo's geoms (multiset assignment).

    Returns (hard mismatches, notes). A property that exists only in the Newton namespace is a note
    in profiles that author no Newton data at all (`openusd`), a mismatch otherwise.
    """
    if not mj or not probe or "error" in probe or "colliders" not in probe:
        return [], []
    want = [contact_key(g) for g in mj["values"]["geoms"]]
    got = [usd_contact(c) for c in probe["colliders"]]
    if len(want) != len(got):
        return [f"colliders {len(got)} != MuJoCo {len(want)}"], []
    newton = any(c["material"] and (c["material"].get("torsional") is not None or c["material"].get("stiffness") is not None)
                 for c in probe["colliders"])
    counts, free = Counter(), list(got)
    for w in sorted(want, key=lambda x: (x["friction"], x["margin"], x["condim"])):
        best = min(free, key=lambda g: len(contact_mismatch(w, g)))
        free.remove(best)
        for b in contact_mismatch(w, best):
            counts[b] += 1
    issues, notes = [], []
    for name, n in sorted(counts.items()):
        text = f"{name} x{n}/{len(want)}"
        (notes if (not newton and ("not authored" in name or "contact stiffness" in name)) else issues).append(text)
    return issues, notes


def compare_constraints(mj, probe):
    """Joint dynamics, equality constraints and tendons against MuJoCo. Returns (issues, notes)."""
    if not mj or not probe or "error" in probe or "equalities" not in probe:
        return [], []
    v, issues, notes = mj["values"], [], []
    # ---- joint dynamics: damping / armature / friction loss, matched by joint name
    usd = {sanitize(j["path"].rsplit("/", 1)[-1]): j for j in probe["joints"]}
    conventions, counts = Counter(), Counter()
    named = [d for d in v["dynamics"] if d["name"]]
    for d in named:
        j = usd.get(sanitize(d["name"]))
        if j is None:
            counts["joint prim missing"] += 1
            continue
        # Newton data (newton:*) when the profile authors it, MuJoCo's own units (mjc:*) otherwise.
        j = dict(j, damping=j["damping"] if j["damping"] is not None else j.get("mjc_damping"),
                 armature=j["armature"] if j["armature"] is not None else j.get("mjc_armature"),
                 friction=j["friction"] if j["friction"] is not None else j.get("mjc_friction"))
        if d["type"] in (1, 3) and d["damping"] > 0:   # hinge/ball: per-radian in MuJoCo, per-degree or per-radian in USD
            got = j["damping"]
            sd = j.get("springdamper")
            if got is None and sd and len(sd) >= 2 and sd[0] > 0 and sd[1] > 0 and d["iw0"] > 0:
                # deferred like dampratio: MuJoCo resolves damping = 2 m / timeconst, stiffness = m / (timeconst dampratio)^2
                # with m = 1 / invweight0
                m_eff = 1.0 / d["iw0"]
                ok = close(2.0 * m_eff / sd[0], d["damping"], 2e-3, 1e-12) and \
                    close(m_eff / (sd[0] * sd[1]) ** 2, d["stiffness"], 2e-3, 1e-12)
                notes.append("springdamper resolves to MuJoCo damping/stiffness" if ok else "springdamper does NOT resolve")
                if not ok:
                    counts["springdamper"] += 1
            elif got is None:
                counts["damping not authored"] += 1
            elif close(got, d["damping"], 1e-3, 1e-9):
                conventions["damping per radian"] += 1
            elif close(got, d["damping"] * math.pi / 180.0, 1e-3, 1e-9):
                conventions["damping per degree"] += 1
            else:
                counts["damping"] += 1
        elif d["damping"] > 0:
            if j["damping"] is None:
                counts["damping not authored"] += 1
            elif not close(j["damping"], d["damping"], 1e-3, 1e-9):
                counts["damping"] += 1
        for key, name in (("armature", "armature"), ("friction", "friction loss")):
            if d[key] > 0:
                if j[key] is None:
                    counts[f"{name} not authored"] += 1
                elif not close(j[key], d[key], 1e-3, 1e-9):
                    counts[name] += 1
    if len(conventions) > 1:
        counts["damping unit convention mixed"] += 1
    for k, n in sorted(counts.items()):
        issues.append(f"joint {k} x{n}")
    if conventions:
        notes.append("angular damping " + conventions.most_common(1)[0][0].replace("damping ", ""))
    # ---- equality constraints
    kinds = {0: "connect", 1: "weld", 2: "joint", 3: "tendon"}
    want = [dict(e, kind=kinds.get(e["type"], "other")) for e in v["equalities"]]
    got = probe["equalities"]
    for kind in sorted({e["kind"] for e in want} | {e["kind"] for e in got}):
        w = [e for e in want if e["kind"] == kind]
        g = [e for e in got if e["kind"] == kind]
        if len(w) != len(g):
            issues.append(f"equality {kind} {len(g)} != MuJoCo {len(w)}")
            continue
        free, bad = list(g), 0
        for e in w:
            hit = next((x for x in free
                        if vec_close(x["solref"] or [0.02, 1.0], e["solref"][:2], rtol=1e-3, atol=1e-7)
                        and vec_close(x["solimp"] or SOLIMP_DEFAULT, e["solimp"], rtol=1e-3, atol=1e-6)
                        and (x["active"] is None or x["active"] == e["active"])
                        and (kind != "connect" or vec_close(x["anchor"] or [0, 0, 0], e["anchor"], rtol=1e-3, atol=1e-6))),
                       None)
            if hit:
                free.remove(hit)
            else:
                bad += 1
        if bad:
            issues.append(f"equality {kind}: {bad}/{len(w)} differ in solref/solimp/active/anchor")
    # ---- tendons
    want_t, got_t = v["tendons"], probe["tendons"]
    if len(want_t) != len(got_t):
        issues.append(f"tendons {len(got_t)} != MuJoCo {len(want_t)}")
    else:
        def usd_key(t):
            lo, hi = t["range"]
            limited = t["limited"] == "true" or (t["limited"] in (None, "auto") and lo is not None and hi is not None
                                                 and (lo, hi) != (0.0, 0.0))
            return (t["type"] or "spatial", limited, (lo or 0.0, hi or 0.0) if limited else (0.0, 0.0),
                    0.003 if t["width"] is None else t["width"], t["paths"])

        def mj_key(t):
            return (t["kind"], t["limited"], tuple(t["range"]) if t["limited"] else (0.0, 0.0), t["width"], t["wraps"])
        free, bad = [usd_key(t) for t in got_t], 0
        for t in sorted(want_t, key=lambda t: (t["kind"], t["wraps"], t["width"])):
            k = mj_key(t)
            # a spatial tendon path lists sites/geoms; its wrap count is not 1:1 with `paths` (sidesites, pulleys)
            hit = next((x for x in free if x[0] == k[0] and x[1] == k[1] and vec_close(list(x[2]), list(k[2]), rtol=1e-3, atol=1e-7)
                        and close(x[3], k[3], 1e-3, 1e-7) and (k[0] != "fixed" or x[4] == k[4])), None)
            if hit:
                free.remove(hit)
            else:
                bad += 1
        if bad:
            issues.append(f"tendons {bad}/{len(want_t)} differ in type/limited/range/width/fixed-wraps")
    return issues, sorted(set(notes))


SENSOR_ALIASES = {"jointactuatorfrc": "jointactfrc", "tendonactuatorfrc": "tendonactfrc"}
PAIR_DEFAULTS = {"friction": [1.0, 1.0, 0.005, 0.0001, 0.0001], "solref": [0.02, 1.0], "solimp": SOLIMP_DEFAULT}
ENUM_TOKENS = {"integrator": ["euler", "rk4", "implicit", "implicitfast"], "cone": ["pyramidal", "elliptic"],
               "solver": ["pgs", "cg", "newton"], "jacobian": ["dense", "sparse", "auto"]}


def compare_extras(mj, probe):
    """Sensors, keyframes, contact pairs/excludes, cameras, lights and scene options. Returns (issues, notes)."""
    if not mj or not probe or "error" in probe or "sensors" not in probe:
        return [], []
    ex = mj.get("extras")
    if not ex:   # the oracle failed: say so instead of passing on nothing
        return ["MuJoCo oracle for sensors/keyframes/pairs/cameras/options failed"], []
    issues, notes = [], []

    def alias(t):
        return SENSOR_ALIASES.get(t or "", t or "")
    # ---- sensors: MJCF order is preserved in the USD scope
    want, got = ex["sensors"], probe["sensors"]
    if len(want) != len(got):
        issues.append(f"sensors {len(got)} != MuJoCo {len(want)}")
    else:
        bad = Counter()
        for w, g in zip(want, got):
            if alias(g["type"]) != w["type"]:
                bad["type"] += 1
            if (g["objtype"] or "") != w["objtype"] or (g["objname"] or "") != w["objname"]:
                bad["target"] += 1
            if (g["reftype"] or "") != w["reftype"] or (g["refname"] or "") != w["refname"]:
                bad["reference"] += 1
            if not close(g["noise"] or 0.0, w["noise"], 1e-6, 1e-12):
                bad["noise"] += 1
            if not close(g["cutoff"] or 0.0, w["cutoff"], 1e-6, 1e-12):
                bad["cutoff"] += 1
            wu = w["user"] if any(w["user"]) else []
            gu = g["user"] if g["user"] and any(g["user"]) else []
            if not vec_close(gu, wu, rtol=1e-6, atol=1e-12) or len(gu) != len(wu):
                bad["user"] += 1
        for k, n in sorted(bad.items()):
            issues.append(f"sensor {k} differs x{n}/{len(want)}")
    # ---- keyframes
    want, got = list(ex["keys"]), probe["keyframes"]
    while len(want) > len(got) and want and not want[-1]["name"] and vec_close(want[-1]["qpos"], want[-1]["qpos0"], rtol=0, atol=0) \
            and not any(want[-1]["qvel"]) and not any(want[-1]["act"]) and not any(want[-1]["ctrl"]):
        want.pop()   # `<size nkey>` allocates default frames that are not authored keyframes
    if len(want) != len(got):
        issues.append(f"keyframes {len(got)} != MuJoCo {len(want)}")
    else:
        bad = Counter()
        for w, g in zip(want, got):
            for k in ("qpos", "qvel", "act", "ctrl", "mpos", "mquat"):
                mjv = w.get(k) or []
                usd = g.get(k)
                if usd is None:
                    default = w["qpos0"] if k == "qpos" else [0.0] * len(mjv)
                    if k in ("mpos", "mquat") and mjv:
                        bad[k + " not authored"] += 1
                    elif k not in ("mpos", "mquat") and not vec_close(mjv, default, rtol=1e-6, atol=1e-9):
                        bad[k + " not authored"] += 1
                elif len(usd) != len(mjv) or not vec_close(usd, mjv, rtol=1e-6, atol=1e-9):
                    bad[k] += 1
        for k, n in sorted(bad.items()):
            issues.append(f"keyframe {k} differs x{n}/{len(want)}")
    # ---- contact pairs: geom order inside a pair is not significant
    want, got = ex["pairs"], probe["pairs"]
    if len(want) != len(got):
        issues.append(f"contact pairs {len(got)} != MuJoCo {len(want)}")
    else:
        free, bad = list(got), 0
        for w in want:
            hit = None
            for g in free:
                if {sanitize(g["geom1"]), sanitize(g["geom2"])} != {sanitize(w["geom1"]), sanitize(w["geom2"])}:
                    continue
                if int(g["condim"] if g["condim"] is not None else 3) != w["condim"]:
                    continue
                if not close(g["margin"] or 0.0, w["margin"], 1e-6, 1e-12) or not close(g["gap"] or 0.0, w["gap"], 1e-6, 1e-12):
                    continue
                if all(vec_close(g[k] or PAIR_DEFAULTS[k], w[k], rtol=1e-6, atol=1e-9) for k in PAIR_DEFAULTS):
                    hit = g
                    break
            if hit:
                free.remove(hit)
            else:
                bad += 1
        if bad:
            issues.append(f"contact pairs {bad}/{len(want)} differ in geoms/condim/margin/gap/friction/solref/solimp")
    # ---- excludes -> physics:filteredPairs between bodies
    def name_of(path):
        return sanitize(path.rsplit("/", 1)[-1])
    want = Counter(tuple(sorted(sanitize(n) for n in e)) for e in ex["excludes"])
    got = Counter(tuple(sorted((name_of(a), name_of(b)))) for a, b in probe["filtered"])
    if want != got:
        issues.append(f"contact excludes: {sum((want - got).values())} missing, {sum((got - want).values())} unexpected "
                      f"(MuJoCo {sum(want.values())}, USD {sum(got.values())})")
    # ---- cameras: vertical field of view for all; pinhole cameras also horizontal field of view and principal point
    want = ex["cameras"]
    if len(want) != len(probe["cameras"]):
        issues.append(f"cameras {len(probe['cameras'])} != MuJoCo {len(want)}")
    else:
        def fov(c):
            return math.degrees(2.0 * math.atan(c["vaperture"] / (2.0 * c["focal"]))) if c["focal"] and c["vaperture"] else None
        got_fov = sorted(x for x in (fov(c) for c in probe["cameras"]) if x is not None)
        if not vec_close(got_fov, sorted(c["fovy"] for c in want), rtol=1e-3, atol=1e-3) or \
                len(got_fov) != len(want):
            issues.append(f"camera fovy {[round(x, 2) for x in got_fov]} != MuJoCo {[round(c['fovy'], 2) for c in want]}")
        free = [c for c in probe["cameras"] if fov(c) is not None]
        for w in (c for c in want if c["sensorsize"][0] > 0):
            fx, fy, cx, cy = w["intrinsic"]
            sw, sh = w["sensorsize"]
            g = next((c for c in free if close(fov(c), w["fovy"], 1e-3, 1e-3) and c["haperture"]), None)
            if g is None:
                issues.append("pinhole camera has no USD camera with its vertical fov")
                continue
            free.remove(g)
            fovx = math.degrees(2.0 * math.atan(g["haperture"] / (2.0 * g["focal"])))
            want_x = math.degrees(2.0 * math.atan(sw / (2.0 * fx)))
            if not close(fovx, want_x, 1e-3, 1e-3):
                issues.append(f"camera horizontal fov {fovx:.2f} != MuJoCo {want_x:.2f}")
            # MuJoCo shifts the frustum right by cx and down by cy; USD offsets are right/up in aperture units
            if not close((g.get("hoffset") or 0.0) / g["haperture"], cx / sw, 1e-3, 1e-6) or \
                    not close((g.get("voffset") or 0.0) / g["vaperture"], -cy / sh, 1e-3, 1e-6):
                issues.append("camera principal point differs")
    # ---- lights: skybox textures become DomeLights, MuJoCo lights become the other light types
    dome = sum(1 for l in probe["lights"] if l["type"] == "DomeLight")
    if len(ex["lights"]) != len(probe["lights"]) - dome:
        issues.append(f"lights {len(probe['lights']) - dome} != MuJoCo {len(ex['lights'])}")
    # ---- scene options: an option that differs from the MuJoCo default must be authored with the compiled value
    sc = probe["scene"]
    for k, (val, default) in sorted(ex["opt"].items()):
        if k in ("gravity",):
            d = sc.get("physics:gravityDirection")
            mag = sc.get("physics:gravityMagnitude")
            got_g = [x * mag for x in d] if d is not None and mag is not None else default
            if not vec_close(got_g, val, rtol=1e-4, atol=1e-5):
                issues.append(f"option gravity {got_g} != MuJoCo {val}")
            continue
        key = f"mjc:option:{k}"
        # Newton data replaces the deprecated mjc names: timestep = 1 / timeStepsPerSecond, iterations = maxSolverIterations
        if key not in sc and k == "timestep" and sc.get("newton:timeStepsPerSecond"):
            sc = dict(sc, **{key: 1.0 / sc["newton:timeStepsPerSecond"]})
        if key not in sc and k == "iterations" and sc.get("newton:maxSolverIterations", -1) >= 0:   # -1 = schema default
            sc = dict(sc, **{key: sc["newton:maxSolverIterations"]})
        if key not in sc:
            if val != default and not (k in ("disableflags", "enableflags")):
                issues.append(f"option {k}={val} (default {default}) not authored")
            continue
        raw = sc[key]
        if k in ENUM_TOKENS:
            want_tok = ENUM_TOKENS[k][val]
            if str(raw).lower() != want_tok:
                issues.append(f"option {k} {raw} != MuJoCo {want_tok}")
        elif isinstance(val, list):
            if not vec_close(raw, val, rtol=1e-4, atol=1e-6):
                issues.append(f"option {k} {raw} != MuJoCo {val}")
        elif not close(float(raw), float(val), 1e-4, 1e-9):
            issues.append(f"option {k} {raw} != MuJoCo {val}")
    # ---- solver/contact flags: a flag that differs from the MuJoCo default must be authored with the compiled value
    for k, (val, default) in sorted(ex["flags"].items()):
        key = f"mjc:flag:{k}"
        if key not in sc:
            if val != default and k != "gravity":   # gravity is carried by newton:gravityEnabled / physics:gravityMagnitude
                issues.append(f"flag {k}={val} (default {default}) not authored")
        elif bool(sc[key]) != val:
            issues.append(f"flag {k} {sc[key]} != MuJoCo {val}")
    # ---- <statistic> overrides: an authored value is what MuJoCo uses
    for k, val in sorted(ex["stat"].items()):
        key = f"mjc:statistic:{k}"
        if key in sc and not vec_close(sc[key] if isinstance(val, list) else [sc[key]],
                                       val if isinstance(val, list) else [val], rtol=1e-4, atol=1e-6):
            issues.append(f"statistic {k} {sc[key]} != MuJoCo {val}")
    # ---- plugin instances
    if ex["other"]["nplugin"] != probe.get("plugins", 0):
        issues.append(f"plugin instances {probe.get('plugins', 0)} != MuJoCo {ex['other']['nplugin']}")
    # ---- features this check cannot see in USD
    for k, label in (("nmocap", "mocap bodies"), ("nhfield", "height fields"),
                     ("nflex", "flex bodies"), ("nskin", "skins"), ("nnumeric", "custom numerics"),
                     ("ntuple", "tuples"), ("ntext", "custom texts")):
        if ex["other"].get(k):
            notes.append(f"MuJoCo model has {ex['other'][k]} {label}")
    return issues, sorted(set(notes))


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
            kc = [(r, compare_constraints(r["mujoco"], p["probe"])) for r, p in probed]
            km = [(r, m) for r, (m, _) in kc if m]
            print(f"\nJoint dynamics, equality constraints and tendons vs MuJoCo: "
                  f"{len(probed) - len(km)}/{len(probed)} scenes match")
            for r, m in km:
                print(f"  - `{r['model']}`: " + "; ".join(m))
            conv = Counter(n for r, (_, ns) in kc for n in ns)
            if conv:
                print("  units: " + "; ".join(f"{n} in {c} scenes" for n, c in conv.items()))
            xc = [(r, compare_extras(r["mujoco"], p["probe"])) for r, p in probed]
            xm = [(r, m) for r, (m, _) in xc if m]
            print(f"\nSensors, keyframes, contact pairs/excludes, cameras, lights and scene options vs MuJoCo: "
                  f"{len(probed) - len(xm)}/{len(probed)} scenes match")
            for r, m in xm:
                print(f"  - `{r['model']}`: " + "; ".join(m))
            xn = Counter(n for r, (_, ns) in xc for n in ns)
            if xn:
                print("  present in MuJoCo, not compared: " + "; ".join(f"{n} ({c} scene-profiles)" for n, c in sorted(xn.items())))
            cc = [(r, compare_contacts(r["mujoco"], p["probe"])) for r, p in probed]
            cm = [(r, m) for r, (m, _) in cc if m]
            cn = [(r, n) for r, (_, n) in cc if n]
            print(f"\nCollider contact parameters vs MuJoCo geoms (friction, solref, solimp, margin, gap, condim, "
                  f"priority): {len(probed) - len(cm)}/{len(probed)} scenes match")
            for r, m in cm:
                print(f"  - `{r['model']}`: " + "; ".join(m))
            if cn:
                print(f"Noted, not counted ({len(cn)} scenes, Newton-namespace data this profile does not author):")
                for r, n in cn[:5]:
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
                    issues, _ = compare_contacts(r["mujoco"], probe)
                    bad += [f"{where}: contact {m}" for m in issues]
                    issues, _ = compare_constraints(r["mujoco"], probe)
                    bad += [f"{where}: constraint {m}" for m in issues]
                    issues, _ = compare_extras(r["mujoco"], probe)
                    bad += [f"{where}: extras {m}" for m in issues]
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
          "values": {"bodies": [[2.0, [0.1, 0.2, 0.3], [0.0, 0.0, 0.1]]],
                     "joints": [[3, [-1.0, 1.0], "j"]],
                     "actuators": [{"name": "a", "target": "j", "iw0": 0.0, "gain": [10.0] + [0.0] * 9,
                                    "bias": [0.0, -10.0, -1.0] + [0.0] * 7, "gear": [1.0] + [0.0] * 5,
                                    "ctrl": [-1.0, 1.0], "force": None}]}}
    deg = 180.0 / math.pi
    probe = {"bodies": [{"path": "/b", "mass": 2.0, "inertia": [0.3, 0.1, 0.2], "com": [0, 0, 0.1], "rigid": True}],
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
        ("center of mass", lambda m, p: p["bodies"][0].__setitem__("com", [0.0, 0.0, 0.2])),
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
    # contact parameters
    geom = {"friction": [0.6, 0.005, 0.0001], "solref": [0.02, 1.0], "solimp": [0.9, 0.95, 0.001, 0.5, 2.0],
            "solmix": 1.0, "margin": 0.001, "gap": 0.0, "condim": 3, "priority": 0}
    cmj = {"values": {"geoms": [geom]}}
    cprobe = {"colliders": [{"path": "/c", "condim": None, "priority": None, "solimp": None, "solmix": None,
                             "margin": 0.001, "gap": None, "mjc_margin": None, "mjc_gap": None,
                             "material": {"static": 0.6, "dynamic": 0.6, "torsional": 0.005, "rolling": 0.0001,
                                          "stiffness": 2500.0, "damping": 100.0}}]}
    expect("contacts consistent", compare_contacts(cmj, cprobe)[0], False)
    for name, mutate in [
        ("friction", lambda c: c["material"].__setitem__("static", 0.7)),
        ("rolling", lambda c: c["material"].__setitem__("rolling", 0.1)),
        ("stiffness", lambda c: c["material"].__setitem__("stiffness", 1000.0)),
        ("margin", lambda c: c.__setitem__("margin", 0.01)),
        ("condim", lambda c: c.__setitem__("condim", 6)),
        ("solimp", lambda c: c.__setitem__("solimp", [0.5, 0.5, 0.001, 0.5, 2.0])),
    ]:
        c = copy.deepcopy(cprobe)
        mutate(c["colliders"][0])
        expect(f"mutated contact {name}", compare_contacts(cmj, c)[0], True)
    # joint dynamics, equalities, tendons
    kmj = {"values": {
        "dynamics": [{"name": "j", "type": 3, "damping": 2.0, "armature": 0.1, "friction": 0.2}],
        "equalities": [{"type": 0, "solref": [0.005, 1.0], "solimp": SOLIMP_DEFAULT, "active": True, "anchor": [0.0, 0.0, 0.1]}],
        "tendons": [{"kind": "spatial", "limited": True, "range": [0.0, 0.02], "width": 0.001, "wraps": 2}]}}
    kprobe = {"joints": [{"path": "/j", "damping": 2.0 * math.pi / 180.0, "armature": 0.1, "friction": 0.2}],
              "equalities": [{"path": "/e", "kind": "connect", "solref": [0.005, 1.0], "solimp": None, "active": None,
                              "anchor": [0.0, 0.0, 0.1]}],
              "tendons": [{"path": "/t", "type": "spatial", "limited": "true", "range": [0.0, 0.02], "width": 0.001,
                           "paths": 2}]}
    expect("constraints consistent", compare_constraints(kmj, kprobe)[0], False)
    for name, mutate in [
        ("damping", lambda p: p["joints"][0].__setitem__("damping", 5.0)),
        ("armature", lambda p: p["joints"][0].__setitem__("armature", 0.2)),
        ("friction loss", lambda p: p["joints"][0].__setitem__("friction", None)),
        ("equality solref", lambda p: p["equalities"][0].__setitem__("solref", [0.01, 1.0])),
        ("equality anchor", lambda p: p["equalities"][0].__setitem__("anchor", [0.0, 0.0, 0.5])),
        ("missing equality", lambda p: p["equalities"].clear()),
        ("tendon range", lambda p: p["tendons"][0].__setitem__("range", [0.0, 0.5])),
        ("tendon width", lambda p: p["tendons"][0].__setitem__("width", 0.01)),
        ("missing tendon", lambda p: p["tendons"].clear()),
    ]:
        k = copy.deepcopy(kprobe)
        mutate(k)
        expect(f"mutated constraint {name}", compare_constraints(kmj, k)[0], True)
    # sensors, keyframes, pairs, excludes, cameras, options
    emj = {"extras": {
        "sensors": [{"name": "s", "type": "jointactfrc", "objtype": "joint", "objname": "j", "reftype": "", "refname": "",
                     "dim": 1, "cutoff": 0.0, "noise": 0.01, "user": []}],
        "keys": [{"name": "k", "qpos0": [0.0, 0.0], "qpos": [0.5, 0.0], "qvel": [0.0, 0.0], "act": [], "ctrl": [0.1],
                  "mpos": [], "mquat": [], "time": 0.0}],
        "pairs": [{"geom1": "a", "geom2": "b", "condim": 6, "margin": 0.0, "gap": 0.0,
                   "friction": [2.0, 2.0, 0.01, 0.0001, 0.0001], "solref": [0.005, 1.0], "solimp": SOLIMP_DEFAULT}],
        "excludes": [["x", "y"]],
        "cameras": [{"name": "c", "fovy": 45.0, "mode": 0, "intrinsic": [0.01, 0.01, 0.0, 0.0], "sensorsize": [0.0, 0.0]},
                    {"name": "d", "fovy": 33.4, "mode": 0, "intrinsic": [0.005, 0.005, 0.0004, 0.0003],
                     "sensorsize": [0.004, 0.003]}],
        "lights": [{"name": "", "type": 0, "cutoff": 45.0, "castshadow": True, "active": True}],
        "opt": {"timestep": [0.005, 0.002], "integrator": [3, 0], "gravity": [[0, 0, -9.81], [0, 0, -9.81]]},
        "flags": {"contact": [False, True], "gravity": [True, True]}, "stat": {"extent": 2.0},
        "other": {"nplugin": 1}}}
    sfov = 2.0 * math.atan(0.5 * 0.003 / 0.005)
    xprobe = {
        "sensors": [{"path": "/s", "type": "jointactuatorfrc", "objtype": "joint", "objname": "j", "reftype": None,
                     "refname": None, "noise": 0.01, "cutoff": None, "user": None}],
        "keyframes": [{"path": "/k", "qpos": [0.5, 0.0], "qvel": None, "act": None, "ctrl": [0.1], "mpos": None, "mquat": None}],
        "pairs": [{"path": "/p", "geom1": "b", "geom2": "a", "condim": 6.0, "margin": None, "gap": None,
                   "friction": [2.0, 2.0, 0.01, 0.0001, 0.0001], "solref": [0.005, 1.0], "solimp": None}],
        "filtered": [["/Links/y", "/Links/x"]],
        "cameras": [{"path": "/c1", "focal": 50.0, "vaperture": 2 * 50.0 * math.tan(math.radians(22.5)),
                     "haperture": 41.42, "hoffset": None, "voffset": None},
                    {"path": "/c2", "focal": 50.0, "vaperture": 0.003 * 50.0 / 0.005, "haperture": 0.004 * 50.0 / 0.005,
                     "hoffset": 0.0004 * 50.0 / 0.005, "voffset": -0.0003 * 50.0 / 0.005}],
        "lights": [{"path": "/l", "type": "SphereLight"}, {"path": "/d", "type": "DomeLight"}],
        "scene": {"mjc:option:timestep": 0.005, "mjc:option:integrator": "implicitfast", "mjc:flag:contact": False,
                  "mjc:statistic:extent": 2.0, "physics:gravityDirection": [0.0, 0.0, -1.0],
                  "physics:gravityMagnitude": 9.81},
        "plugins": 1}
    expect("extras consistent", compare_extras(emj, xprobe)[0], False)
    for name, mutate in [
        ("sensor type", lambda p: p["sensors"][0].__setitem__("type", "jointpos")),
        ("sensor target", lambda p: p["sensors"][0].__setitem__("objname", "k")),
        ("sensor noise", lambda p: p["sensors"][0].__setitem__("noise", 0.5)),
        ("missing sensor", lambda p: p["sensors"].clear()),
        ("keyframe qpos", lambda p: p["keyframes"][0].__setitem__("qpos", [0.6, 0.0])),
        ("keyframe ctrl", lambda p: p["keyframes"][0].__setitem__("ctrl", None)),
        ("pair condim", lambda p: p["pairs"][0].__setitem__("condim", 3.0)),
        ("pair geom", lambda p: p["pairs"][0].__setitem__("geom2", "z")),
        ("pair friction", lambda p: p["pairs"][0].__setitem__("friction", [1.0, 1.0, 0.01, 0.0001, 0.0001])),
        ("exclude", lambda p: p["filtered"].clear()),
        ("camera fovy", lambda p: p["cameras"][0].__setitem__("focal", 25.0)),
        ("camera principal", lambda p: p["cameras"][1].__setitem__("voffset", 0.06)),
        ("camera horizontal fov", lambda p: p["cameras"][1].__setitem__("haperture", 0.9)),
        ("light count", lambda p: p["lights"].pop(0)),
        ("option timestep", lambda p: p["scene"].__setitem__("mjc:option:timestep", 0.01)),
        ("option not authored", lambda p: p["scene"].pop("mjc:option:integrator")),
        ("flag", lambda p: p["scene"].__setitem__("mjc:flag:contact", True)),
        ("statistic", lambda p: p["scene"].__setitem__("mjc:statistic:extent", 3.0)),
        ("gravity", lambda p: p["scene"].__setitem__("physics:gravityMagnitude", 1.0)),
        ("plugin", lambda p: p.__setitem__("plugins", 0)),
    ]:
        x = copy.deepcopy(xprobe)
        mutate(x)
        expect(f"mutated extras {name}", compare_extras(emj, x)[0], True)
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
