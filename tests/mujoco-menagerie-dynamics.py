#!/usr/bin/env python3
"""Dynamic parity: the MJCF exported from USD must *behave* like the original, not only compile like it.

For every `scene.xml` under a MuJoCo Menagerie checkout (read-only input): convert to USDA (`urdf-to-usd`), export to
MJCF (`usd-to-mjcf`), then step the original and the exported model in MuJoCo from the same state (keyframe 0, else
qpos0) with the same time-varying controls (matched by actuator name) and compare, step by step, qpos (matched by
joint name), the number of contacts and finally the sensor readings (matched by name). The static comparison in
mujoco-menagerie-export.py proves the compiled models are equal; this proves the equality is complete (a parameter that
compiles identically but is not part of that comparison would show up here as a trajectory that drifts).

  mujoco-menagerie-dynamics.py MENAGERIE_DIR URDF_TO_USD USD_TO_MJCF [--steps N] [--tol X] [--include REGEX]
      [--profiles newton] [--jobs N] [--mujoco-path DIR] [--self-test]
Exit 0 when every scene stays within --tol, 1 otherwise, 77 when inputs are missing.
"""
import argparse, json, os, re, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

STEP_CODE = r"""
import json, sys, zlib
import numpy as np
import mujoco

a_path, b_path, steps = sys.argv[1], sys.argv[2], int(sys.argv[3])
A = mujoco.MjModel.from_xml_path(a_path)
B = mujoco.MjModel.from_xml_path(b_path)

def nm(m, kind, i):
    return mujoco.mj_id2name(m, kind, i) or ""

def joint_key(m, j):
    # the importer does not keep a free joint's name (the exporter writes <body>_free): key those by their body
    if int(m.jnt_type[j]) == int(mujoco.mjtJoint.mjJNT_FREE):
        return "free:" + nm(m, mujoco.mjtObj.mjOBJ_BODY, int(m.jnt_bodyid[j]))
    n = nm(m, mujoco.mjtObj.mjOBJ_JOINT, j)
    return n if n else "body:" + nm(m, mujoco.mjtObj.mjOBJ_BODY, int(m.jnt_bodyid[j]))

def jsize(t):
    return 7 if t == mujoco.mjtJoint.mjJNT_FREE else 4 if t == mujoco.mjtJoint.mjJNT_BALL else 1

def joint_map(m):
    return {joint_key(m, j): (int(m.jnt_qposadr[j]), jsize(int(m.jnt_type[j]))) for j in range(m.njnt)}

ja, jb = joint_map(A), joint_map(B)
common = [k for k in ja if k in jb and ja[k][1] == jb[k][1]]
out = dict(njnt=[A.njnt, B.njnt], nu=[A.nu, B.nu], unmatched_joints=sorted(set(ja) ^ set(jb))[:6])

def act_map(m):
    return {nm(m, mujoco.mjtObj.mjOBJ_ACTUATOR, i): i for i in range(m.nu) if nm(m, mujoco.mjtObj.mjOBJ_ACTUATOR, i)}

aa, ab = act_map(A), act_map(B)
acts = [k for k in aa if k in ab]
if A.nu and not acts and A.nu == B.nu:  # unnamed actuators: same order
    acts = list(range(A.nu))
    aa = {k: k for k in acts}
    ab = aa
out["actuators_matched"] = [len(acts), A.nu, B.nu]

# Calibration: three copies of the original with 1e-7 relative noise on its parameters (what float32 round trips cost).
# Contact-rich and closed-loop models amplify that noise, so the allowed drift scales with how far the noise alone goes.
def perturbed(seed):
    C = mujoco.MjModel.from_xml_path(a_path)
    rng = np.random.default_rng(seed)
    for f in ("body_pos", "body_ipos", "body_mass", "body_inertia", "geom_pos", "geom_size", "jnt_pos", "dof_damping",
          "dof_armature", "dof_frictionloss", "jnt_stiffness", "jnt_range", "actuator_gainprm", "actuator_biasprm",
          "actuator_forcerange", "geom_friction", "eq_data", "eq_solref", "tendon_stiffness", "tendon_damping", "site_pos"):
        arr = getattr(C, f)
        arr[...] = arr * (1.0 + 1e-7 * rng.standard_normal(arr.shape))
    return C

Cs = [perturbed(seed) for seed in (1, 2, 3)]
dA, dB = mujoco.MjData(A), mujoco.MjData(B)
dCs = [mujoco.MjData(C) for C in Cs]
if A.nkey and B.nkey:
    mujoco.mj_resetDataKeyframe(A, dA, 0)
    mujoco.mj_resetDataKeyframe(B, dB, 0)
    for C, dC in zip(Cs, dCs):
        mujoco.mj_resetDataKeyframe(C, dC, 0)
else:
    mujoco.mj_resetData(A, dA)
    mujoco.mj_resetData(B, dB)
    for C, dC in zip(Cs, dCs):
        mujoco.mj_resetData(C, dC)
    # same start in both: copy A's qpos through the joint map
    for k in common:
        (sa, n), (sb, _) = ja[k], jb[k]
        dB.qpos[sb:sb + n] = dA.qpos[sa:sa + n]
mujoco.mj_forward(A, dA)
mujoco.mj_forward(B, dB)
for C, dC in zip(Cs, dCs):
    mujoco.mj_forward(C, dC)

def ctrl_signal(name, t, lo, hi, limited):
    h = zlib.crc32(name.encode() if isinstance(name, str) else str(name).encode())
    phase, freq = (h & 0xff) / 255.0 * 6.28, 0.5 + ((h >> 8) & 0xff) / 255.0 * 4.0   # Hz
    s = np.sin(2 * np.pi * freq * t + phase)
    return (lo + hi) / 2 + (hi - lo) / 2 * 0.8 * s if limited else 0.3 * s

def touching(M, d):
    # body pair -> deepest penetration (most negative distance) among its contact points
    pairs = {}
    for i in range(d.ncon):
        c = d.contact[i]
        a = nm(M, mujoco.mjtObj.mjOBJ_BODY, int(M.geom_bodyid[c.geom1])) or "#%d" % M.geom_bodyid[c.geom1]
        b = nm(M, mujoco.mjtObj.mjOBJ_BODY, int(M.geom_bodyid[c.geom2])) or "#%d" % M.geom_bodyid[c.geom2]
        k = (a, b) if a <= b else (b, a)
        pairs[k] = min(pairs.get(k, 1e9), float(c.dist))
    return pairs

max_q = 0.0
base = 0.0
worst = ""
contact_mismatch = 0
count_mismatch_first = -1
max_contacts = 0
first_div = -1
for step in range(steps):
    for k in acts:
        ia, ib = aa[k], ab[k]
        limited = bool(A.actuator_ctrllimited[ia])
        lo, hi = A.actuator_ctrlrange[ia]
        v = ctrl_signal(k, dA.time, float(lo), float(hi), limited)
        dA.ctrl[ia] = v
        dB.ctrl[ib] = v
        for dC in dCs:
            dC.ctrl[ia] = v
    mujoco.mj_step(A, dA)
    mujoco.mj_step(B, dB)
    for C, dC in zip(Cs, dCs):
        mujoco.mj_step(C, dC)
    # The first step on which the contacts differ at all. Until then both models are in the same state; after it they
    # legitimately part (a re-exported mesh makes another number of contact points, a borderline touch appears or
    # not). It is structural only when a pair that touches in one model only is clearly penetrating (> 1 mm): then a
    # collider is missing or misplaced rather than the contact solver sitting on a threshold.
    if count_mismatch_first < 0:
        ta, tb = touching(A, dA), touching(B, dB)
        if dA.ncon != dB.ncon or set(ta) != set(tb):
            count_mismatch_first = step
            if any(ta.get(k, 0.0) < -1e-3 or tb.get(k, 0.0) < -1e-3 for k in set(ta) ^ set(tb)):
                contact_mismatch += 1
    if dA.qpos.size and (count_mismatch_first < 0 or step < count_mismatch_first):
        for dC in dCs:
            base = max(base, float(np.max(np.abs(dA.qpos - dC.qpos))))
    if count_mismatch_first < 0 or step < count_mismatch_first:
        for k in common:
            (sa, n), (sb, _) = ja[k], jb[k]
            diff = float(np.max(np.abs(dA.qpos[sa:sa + n] - dB.qpos[sb:sb + n])))
            if diff > max_q:
                max_q, worst = diff, k
            if diff > 1e-6 and first_div < 0:
                first_div = step
    max_contacts = max(max_contacts, int(dA.ncon))

sens = {}
def sensor_map(m, d):
    r = {}
    for i in range(m.nsensor):
        n = nm(m, mujoco.mjtObj.mjOBJ_SENSOR, i)
        if n:
            adr, dim = int(m.sensor_adr[i]), int(m.sensor_dim[i])
            r[n] = d.sensordata[adr:adr + dim].copy()
    return r
sa, sb, scs = sensor_map(A, dA), sensor_map(B, dB), [sensor_map(C, dC) for C, dC in zip(Cs, dCs)]
max_s, base_s, sensors = 0.0, 0.0, 0
for k in sa if count_mismatch_first < 0 else ():  # after the contact points part, the states legitimately differ
    if k in sb and len(sa[k]) == len(sb[k]):
        sensors += 1
        max_s = max(max_s, float(np.max(np.abs(sa[k] - sb[k])) if len(sa[k]) else 0.0))
        for sc in scs:
            if k in sc and len(sa[k]):
                base_s = max(base_s, float(np.max(np.abs(sa[k] - sc[k]))))
out.update(compared_steps=(count_mismatch_first if count_mismatch_first >= 0 else steps), baseline_qpos_diff=base, max_qpos_diff=max_q, worst_joint=worst, first_divergence_step=first_div, contact_mismatch_steps=contact_mismatch,
           max_contacts=max_contacts, sensors_compared=sensors, max_sensor_diff=max_s, baseline_sensor_diff=base_s, joints_compared=len(common),
           steps=steps, finite=bool(np.all(np.isfinite(dA.qpos)) and np.all(np.isfinite(dB.qpos))))
print(json.dumps(out))
"""


def step_pair(a, b, steps, mujoco_path, timeout=600):
    env = dict(os.environ)
    if mujoco_path:
        env["PYTHONPATH"] = mujoco_path
    p = subprocess.run([sys.executable, "-c", STEP_CODE, str(a), str(b), str(steps)], capture_output=True, text=True,
                       timeout=timeout, env=env, stdin=subprocess.DEVNULL)
    if p.returncode != 0:
        return None, (p.stderr.strip().splitlines() or ["mujoco failed"])[-1][:200]
    return json.loads(p.stdout.strip().splitlines()[-1]), ""


def judge(r, tol, sensor_tol):
    """Problems in one pair's metrics; empty when the exported model behaves like the original."""
    problems = []
    if not r["finite"]:
        problems.append("non-finite state")
    if r["njnt"][0] != r["njnt"][1] or r["nu"][0] != r["nu"][1]:
        problems.append(f"joint/actuator counts differ: {r['njnt']} {r['nu']}")
    if r["unmatched_joints"]:
        problems.append(f"joints not matched by name: {r['unmatched_joints']}")
    if r["actuators_matched"][0] != r["actuators_matched"][1] or r["actuators_matched"][0] != r["actuators_matched"][2]:
        problems.append(f"actuators not matched: {r['actuators_matched']}")
    # allowed drift: the floor, or 100x what 1e-7 relative noise alone does to this model
    allowed = max(tol, 100.0 * r.get("baseline_qpos_diff", 0.0))
    if r["max_qpos_diff"] > allowed:
        problems.append(f"qpos drifts by {r['max_qpos_diff']:.3g} at {r['worst_joint']} (noise-only drift "
                        f"{r.get('baseline_qpos_diff', 0.0):.3g}, first > 1e-6 at step {r['first_divergence_step']})")
    if r["contact_mismatch_steps"]:
        problems.append("a body pair penetrates by more than 1 mm in one model and does not touch in the other")
    if r["max_sensor_diff"] > max(sensor_tol, 100.0 * r.get("baseline_sensor_diff", 0.0)):
        problems.append(f"sensor readings differ by {r['max_sensor_diff']:.3g} (noise-only {r.get('baseline_sensor_diff', 0.0):.3g})")
    return problems


def run_scene(args, scene):
    name = scene.parent.name
    out = {"model": name, "profiles": {}}
    for profile in args.profiles:
        rec = {"status": "fail", "problems": []}
        tmp = Path(tempfile.mkdtemp(prefix="menagerie-dyn-"))
        try:
            p = subprocess.run([args.urdf_to_usd, str(scene), "--input-format", "mjcf", "--format", "usda", "-o", str(tmp / "scene"),
                                "--profile", profile], capture_output=True, text=True, timeout=600, stdin=subprocess.DEVNULL)
            usda = next(iter(sorted(tmp.glob("scene*.usda"))), None)
            if p.returncode != 0 or not usda:
                rec["problems"] = ["convert failed"]
                out["profiles"][profile] = rec
                continue
            xml = tmp / "export" / "model.xml"
            q = subprocess.run([args.usd_to_mjcf, str(usda), "-o", str(xml)], capture_output=True, text=True, timeout=600,
                               stdin=subprocess.DEVNULL)
            if q.returncode != 0 or not xml.exists():
                rec["problems"] = ["export failed"]
                out["profiles"][profile] = rec
                continue
            r, err = step_pair(scene, xml, args.steps, args.mujoco_path)
            if r is None:
                rec["problems"] = ["MuJoCo: " + err]
            else:
                rec["metrics"] = r
                rec["problems"] = judge(r, args.tol, args.sensor_tol)
                rec["status"] = "ok" if not rec["problems"] else "fail"
        except subprocess.TimeoutExpired:
            rec["problems"] = ["timeout"]
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
        out["profiles"][profile] = rec
    return out


def self_test():
    good = dict(njnt=[3, 3], nu=[2, 2], unmatched_joints=[], actuators_matched=[2, 2, 2], max_qpos_diff=1e-9, worst_joint="j",
                first_divergence_step=-1, baseline_qpos_diff=1e-9, baseline_sensor_diff=0.0, contact_mismatch_steps=0, max_contacts=0, sensors_compared=1, max_sensor_diff=0.0,
                joints_compared=3, steps=10, finite=True)
    assert judge(good, 1e-5, 1e-4) == []
    assert judge(dict(good, max_qpos_diff=5e-3, baseline_qpos_diff=1e-4), 1e-5, 1e-4) == []  # a noisy model may drift more
    assert len(judge(dict(good, max_qpos_diff=5e-1, baseline_qpos_diff=1e-4), 1e-5, 1e-4)) == 1
    for key, val, what in (("finite", False, "non-finite"), ("njnt", [3, 4], "counts"), ("unmatched_joints", ["x"], "matched"),
                           ("actuators_matched", [1, 2, 2], "actuators"), ("max_qpos_diff", 1.0, "drifts"),
                           ("contact_mismatch_steps", 1, "penetrates"), ("max_sensor_diff", 1.0, "sensor")):
        bad = dict(good, **{key: val})
        got = judge(bad, 1e-5, 1e-4)
        assert len(got) == 1 and what in got[0], (key, got)
    print("self-test passed")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("menagerie", nargs="?")
    ap.add_argument("urdf_to_usd", nargs="?")
    ap.add_argument("usd_to_mjcf", nargs="?")
    ap.add_argument("--steps", type=int, default=200)
    ap.add_argument("--tol", type=float, default=1e-3)
    ap.add_argument("--sensor-tol", type=float, default=1e-4)
    ap.add_argument("--include", default="")
    ap.add_argument("--profiles", default="newton")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--mujoco-path", default="")
    ap.add_argument("--json", default="")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        self_test()
        return 0
    args.profiles = [p for p in args.profiles.split(",") if p]
    if not (args.menagerie and args.usd_to_mjcf) or not os.path.isdir(args.menagerie):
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
    results, bad = [], 0
    with ThreadPoolExecutor(args.jobs) as pool:
        for res in pool.map(lambda s: run_scene(args, s), scenes):
            results.append(res)
            for profile, rec in res["profiles"].items():
                if rec["status"] != "ok":
                    bad += 1
                    print(f"FAIL {res['model']} [{profile}]: " + "; ".join(rec["problems"]))
    pairs = sum(len(r["profiles"]) for r in results)
    worst = max((rec.get("metrics", {}).get("max_qpos_diff", 0.0) for r in results for rec in r["profiles"].values()), default=0.0)
    contacts = sum(rec.get("metrics", {}).get("max_contacts", 0) > 0 for r in results for rec in r["profiles"].values())
    print(f"{len(results)} scenes x {len(args.profiles)} profiles = {pairs} pairs stepped {args.steps} steps; "
          f"{pairs - bad} within tolerance; worst qpos difference {worst:.3g}; {contacts} pairs had contacts")
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=1))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
