#!/usr/bin/env python3
"""MuJoCo Menagerie -> USD -> MJCF round trip, compared by MuJoCo itself.

For every `scene.xml` under a MuJoCo Menagerie checkout (read-only input):
  1. convert it to USDA with `urdf-to-usd --input-format mjcf` (one run per profile),
  2. export the USD back to MJCF with `usd-to-mjcf`,
  3. compile the original and the exported MJCF with MuJoCo and compare the compiled models:
     counts, body poses/masses/inertias, joint types/ranges/axes/dynamics, geom shapes/poses/contact
     parameters, actuator gains/ranges (matched by the joint they drive), options.
Both models are compiled by the same MuJoCo, so a difference is a loss in the USD round trip,
never a unit or convention artifact of the comparison. Temporary files go to a private temp
directory; nothing is written next to the dataset.

Usage:
  python3 -I mujoco-menagerie-export.py MENAGERIE_DIR URDF_TO_USD USD_TO_MJCF
      [--jobs N] [--profiles newton,openusd] [--mujoco-path DIR] [--include REGEX] [--json OUT.json]
      [--strict] [--self-test]
Exit 0 always unless --strict (1 on any difference or failure, 77 when inputs are missing).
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
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

SUMMARY_CODE = r"""
import json, sys
import numpy as np
import mujoco
m = mujoco.MjModel.from_xml_path(sys.argv[1])
d = mujoco.MjData(m)
mujoco.mj_forward(m, d)
def v(a):
    return [float(x) for x in np.asarray(a).ravel()]
def nm(kind, i):
    return mujoco.mj_id2name(m, kind, i) or ""
out = dict(counts={k: int(getattr(m, k)) for k in ("nbody", "njnt", "ngeom", "nmesh", "nu", "ntendon", "neq",
                                                   "nsensor", "nkey", "npair", "nexclude", "ncam", "nlight", "nsite")})
bodies = []
for b in range(1, m.nbody):
    bodies.append(dict(name=nm(mujoco.mjtObj.mjOBJ_BODY, b), parent=nm(mujoco.mjtObj.mjOBJ_BODY, int(m.body_parentid[b])),
                       mass=float(m.body_mass[b]), inertia=v(m.body_inertia[b]), xpos=v(d.xpos[b]), xquat=v(d.xquat[b]),
                       xipos=v(d.xipos[b]), ximat=v(d.ximat[b]), njnt=int(m.body_jntnum[b]),
                       # inertia tensor in the world frame: independent of how the principal axes are ordered
                       iw=v(d.ximat[b].reshape(3, 3) @ np.diag(m.body_inertia[b]) @ d.ximat[b].reshape(3, 3).T)))
out["bodies"] = bodies
joints = []
for j in range(m.njnt):
    adr = int(m.jnt_dofadr[j])
    joints.append(dict(name=nm(mujoco.mjtObj.mjOBJ_JOINT, j), type=int(m.jnt_type[j]), limited=bool(m.jnt_limited[j]),
                       range=v(m.jnt_range[j]) if m.jnt_limited[j] else [0.0, 0.0], xaxis=v(d.xaxis[j]), xanchor=v(d.xanchor[j]),
                       body=nm(mujoco.mjtObj.mjOBJ_BODY, int(m.jnt_bodyid[j])),
                       damping=float(m.dof_damping[adr]), armature=float(m.dof_armature[adr]),
                       frictionloss=float(m.dof_frictionloss[adr]), stiffness=float(m.jnt_stiffness[j])))
out["joints"] = joints
def wbox(g):
    # bounding box of the mesh in the world frame: independent of which local frame the mesh is stored in
    k = int(m.geom_dataid[g])
    verts = m.mesh_vert[m.mesh_vertadr[k]:m.mesh_vertadr[k] + m.mesh_vertnum[k]]
    faces = m.mesh_face[m.mesh_faceadr[k]:m.mesh_faceadr[k] + m.mesh_facenum[k]]
    verts = verts[np.unique(faces)]   # a mesh file can hold vertices no face uses
    w = verts @ d.geom_xmat[g].reshape(3, 3).T + d.geom_xpos[g]
    return v(w.min(axis=0)) + v(w.max(axis=0))
geoms = []
for g in range(m.ngeom):
    geoms.append(dict(body=nm(mujoco.mjtObj.mjOBJ_BODY, int(m.geom_bodyid[g])), type=int(m.geom_type[g]),
                      size=v(m.geom_size[g]) if m.geom_type[g] != 0 else [], xpos=v(d.geom_xpos[g]), xmat=v(d.geom_xmat[g]),
                      contype=int(m.geom_contype[g]), conaffinity=int(m.geom_conaffinity[g]), group=int(m.geom_group[g]),
                      condim=int(m.geom_condim[g]), priority=int(m.geom_priority[g]), friction=v(m.geom_friction[g]),
                      solref=v(m.geom_solref[g]), solimp=v(m.geom_solimp[g]), solmix=float(m.geom_solmix[g]),
                      margin=float(m.geom_margin[g]), gap=float(m.geom_gap[g]),
                      mesh=int(m.geom_dataid[g]) if m.geom_type[g] == 7 else -1,
                      nface=int(m.mesh_facenum[m.geom_dataid[g]]) if m.geom_type[g] == 7 else 0,
                      bbox=wbox(g) if m.geom_type[g] == 7 else []))
out["geoms"] = geoms
acts = []
for a in range(m.nu):
    trn = int(m.actuator_trntype[a])
    target = nm(mujoco.mjtObj.mjOBJ_JOINT, int(m.actuator_trnid[a][0])) if trn in (0, 1) else \
        nm(mujoco.mjtObj.mjOBJ_TENDON, int(m.actuator_trnid[a][0])) if trn == 2 else ""
    acts.append(dict(target=target, trntype=trn, gaintype=int(m.actuator_gaintype[a]), biastype=int(m.actuator_biastype[a]),
                     dyntype=int(m.actuator_dyntype[a]), gain=v(m.actuator_gainprm[a]), bias=v(m.actuator_biasprm[a]),
                     dyn=v(m.actuator_dynprm[a]), gear=v(m.actuator_gear[a]),
                     ctrl=v(m.actuator_ctrlrange[a]) if m.actuator_ctrllimited[a] else None,
                     force=v(m.actuator_forcerange[a]) if m.actuator_forcelimited[a] else None))
out["actuators"] = acts
out["opt"] = dict(timestep=float(m.opt.timestep), gravity=v(m.opt.gravity), integrator=int(m.opt.integrator),
                  iterations=int(m.opt.iterations), ls_iterations=int(m.opt.ls_iterations), cone=int(m.opt.cone),
                  solver=int(m.opt.solver), impratio=float(m.opt.impratio), tolerance=float(m.opt.tolerance),
                  noslip_iterations=int(m.opt.noslip_iterations), disableflags=int(m.opt.disableflags),
                  enableflags=int(m.opt.enableflags))
sites = [dict(body=nm(mujoco.mjtObj.mjOBJ_BODY, int(m.site_bodyid[i])), type=int(m.site_type[i]), size=v(m.site_size[i]),
              xpos=v(d.site_xpos[i])) for i in range(m.nsite)]
out["sites"] = sites
tendons = []
for t in range(m.ntendon):
    adr, num = int(m.tendon_adr[t]), int(m.tendon_num[t])
    wraps = [(int(m.wrap_type[adr + k]), int(m.wrap_objid[adr + k]), float(m.wrap_prm[adr + k])) for k in range(num)]
    tendons.append(dict(name=nm(mujoco.mjtObj.mjOBJ_TENDON, t), limited=bool(m.tendon_limited[t]),
                        range=v(m.tendon_range[t]) if m.tendon_limited[t] else [0.0, 0.0], width=float(m.tendon_width[t]),
                        stiffness=float(m.tendon_stiffness[t]), damping=float(m.tendon_damping[t]),
                        frictionloss=float(m.tendon_frictionloss[t]), margin=float(m.tendon_margin[t]),
                        springlength=v(m.tendon_lengthspring[t]), wraptypes=[w[0] for w in wraps],
                        wrapprm=[w[2] for w in wraps], length0=float(m.tendon_length0[t])))
out["tendons"] = tendons
def eq_body(e, which):
    oid = int(m.eq_obj1id[e] if which == 1 else m.eq_obj2id[e])
    kind = int(m.eq_objtype[e])
    if oid < 0:
        return 0
    return int(m.site_bodyid[oid]) if kind == int(mujoco.mjtObj.mjOBJ_SITE) else oid
eqs = []
for e in range(m.neq):
    rec = dict(type=int(m.eq_type[e]), data=v(m.eq_data[e]), solref=v(m.eq_solref[e]), solimp=v(m.eq_solimp[e]),
               active=bool(m.eq_active0[e]))
    if m.eq_type[e] == 0:
        # a connect is a site pair or a body pair with an anchor; compare the constrained bodies and the world anchor
        b1, b2 = eq_body(e, 1), eq_body(e, 2)
        if int(m.eq_objtype[e]) == int(mujoco.mjtObj.mjOBJ_SITE):
            anchor = d.site_xpos[int(m.eq_obj1id[e])]
        else:
            anchor = d.xpos[b1] + d.xmat[b1].reshape(3, 3) @ m.eq_data[e][:3]
        rec["data"] = []
        rec["bodies"] = sorted([nm(mujoco.mjtObj.mjOBJ_BODY, b1), nm(mujoco.mjtObj.mjOBJ_BODY, b2)])
        rec["anchor"] = v(anchor)
    eqs.append(rec)
out["equalities"] = eqs
sens = [dict(type=int(m.sensor_type[i]), objtype=int(m.sensor_objtype[i]), dim=int(m.sensor_dim[i]), noise=float(m.sensor_noise[i]),
             cutoff=float(m.sensor_cutoff[i]), user=v(m.sensor_user[i]) if m.nuser_sensor else [],
             obj=nm(mujoco.mjtObj(int(m.sensor_objtype[i])), int(m.sensor_objid[i])) if m.sensor_objtype[i] else "")
        for i in range(m.nsensor)]
out["sensors"] = sens
out["pairs"] = [dict(g1=nm(mujoco.mjtObj.mjOBJ_GEOM, int(m.pair_geom1[i])), g2=nm(mujoco.mjtObj.mjOBJ_GEOM, int(m.pair_geom2[i])),
                     dim=int(m.pair_dim[i]), margin=float(m.pair_margin[i]), gap=float(m.pair_gap[i]),
                     friction=v(m.pair_friction[i]), solref=v(m.pair_solref[i]), solimp=v(m.pair_solimp[i]))
                for i in range(m.npair)]
out["excludes"] = sorted(sorted([nm(mujoco.mjtObj.mjOBJ_BODY, int(s) >> 16), nm(mujoco.mjtObj.mjOBJ_BODY, int(s) & 0xFFFF)])
                         for s in m.exclude_signature)
out["cameras"] = [dict(fovy=float(m.cam_fovy[c]), mode=int(m.cam_mode[c]), intrinsic=v(m.cam_intrinsic[c]),
                       sensorsize=v(m.cam_sensorsize[c])) for c in range(m.ncam)]
out["lights"] = [dict(type=int(m.light_type[l]), cutoff=float(m.light_cutoff[l]), castshadow=bool(m.light_castshadow[l]))
                 for l in range(m.nlight)]
out["keys"] = [dict(name=nm(mujoco.mjtObj.mjOBJ_KEY, k), qpos=v(m.key_qpos[k]), qvel=v(m.key_qvel[k]), ctrl=v(m.key_ctrl[k])) for k in range(m.nkey)]
print(json.dumps(out))
"""


def summarize(xml, mujoco_path, timeout=300):
    env = dict(os.environ)
    if mujoco_path:
        env["PYTHONPATH"] = mujoco_path
    p = subprocess.run([sys.executable, "-c", SUMMARY_CODE, str(xml)], capture_output=True, text=True,
                       timeout=timeout, env=env, stdin=subprocess.DEVNULL)
    if p.returncode != 0:
        return None, (p.stderr.strip().splitlines() or ["mujoco failed"])[-1][:200]
    return json.loads(p.stdout.strip().splitlines()[-1]), ""


def sanitize(name):
    return re.sub(r"\W", "_", name)


def close(a, b, rtol=1e-4, atol=1e-6):
    return abs(a - b) <= atol + rtol * max(abs(a), abs(b))


def vclose(a, b, **kw):
    return len(a) == len(b) and all(close(x, y, **kw) for x, y in zip(a, b))


def qclose(a, b, **kw):
    """Quaternions equal up to sign."""
    return vclose(a, b, **kw) or vclose(a, [-x for x in b], **kw)


def match_unordered(want, got, same):
    """Greedy one-to-one matching; returns the count of `want` entries with no partner."""
    free = list(got)
    missing = 0
    for w in want:
        hit = next((g for g in free if same(w, g)), None)
        if hit is None:
            missing += 1
        else:
            free.remove(hit)
    return missing


GEOM_PLANE = 0


def ellipsoid_box(x):
    """World bounding box of an ellipsoid geom (min xyz + max xyz)."""
    r, s = x["xmat"], x["size"]
    half = [math.sqrt(sum((r[3 * i + j] * s[j]) ** 2 for j in range(3))) for i in range(3)]
    return [x["xpos"][i] - half[i] for i in range(3)] + [x["xpos"][i] + half[i] for i in range(3)]


def same_body(a, b):
    """Body names match; an unnamed body in the original has no name to compare."""
    return not a or sanitize(a) == sanitize(b)


def same_geom(x, y):
    if not same_body(x["body"], y["body"]):
        return False
    if x["type"] == 4 and y["type"] == 7:
        # the importer tessellates an ellipsoid into a collision mesh; the export is that mesh. Accept it when the mesh
        # fills the ellipsoid's bounding box (an inscribed tessellation is up to a few percent smaller).
        e = ellipsoid_box(x)
        return all(abs(e[i] - y["bbox"][i]) <= 0.05 * (e[i % 3 + 3] - e[i % 3]) + 1e-5 for i in range(6))
    if x["type"] != y["type"]:
        return False
    if x["type"] == 7:
        # a mesh is stored in a frame of its own (centered, possibly mirrored): compare it in the world frame
        return x["nface"] == y["nface"] and vclose(x["bbox"], y["bbox"], rtol=1e-3, atol=1e-5)
    used = {2: 1, 3: 2, 5: 2, 4: 3, 6: 3}.get(x["type"], 3)   # size entries the shape uses; the rest is padding
    if x["type"] != GEOM_PLANE and not vclose(x["size"][:used], y["size"][:used], rtol=1e-3, atol=1e-6):
        return False
    if not vclose(x["xpos"], y["xpos"], rtol=1e-3, atol=1e-5):
        return False
    # a sphere has no orientation; planes, capsules and cylinders are symmetric about their local Z axis
    # (either direction); boxes and ellipsoids are symmetric under a flip of any axis. A mesh is not.
    def col(m, j):
        return [m[j], m[3 + j], m[6 + j]]
    def col_close(j):
        return vclose(col(x["xmat"], j), col(y["xmat"], j), rtol=1e-3, atol=1e-4) or \
            vclose(col(x["xmat"], j), [-t for t in col(y["xmat"], j)], rtol=1e-3, atol=1e-4)
    if x["type"] in (0, 3, 5):
        if not col_close(2):
            return False
    elif x["type"] in (4, 6):
        if not all(col_close(j) for j in range(3)):
            return False
    elif x["type"] != 2 and not vclose(x["xmat"], y["xmat"], rtol=1e-3, atol=1e-4):
        return False
    return True

def same_contact(x, y):
    return (same_geom(x, y) and (x["contype"], x["conaffinity"], x["group"]) == (y["contype"], y["conaffinity"], y["group"]))


def same_params(x, y, nfriction=3):
    """Contact parameters of two geoms; `nfriction` is how many of (sliding, torsional, rolling) the export keeps."""
    if not (x["contype"] or x["conaffinity"]):   # a visual geom takes no part in contact: its defaults are not kept
        return same_contact(x, y)
    return (same_contact(x, y) and x["condim"] == y["condim"] and x["priority"] == y["priority"] and
            vclose(x["friction"][:nfriction], y["friction"][:nfriction], rtol=1e-3, atol=1e-7) and vclose(x["solref"], y["solref"], rtol=1e-3, atol=1e-7) and
            vclose(x["solimp"], y["solimp"], rtol=1e-3, atol=1e-6) and close(x["solmix"], y["solmix"], 1e-3, 1e-9) and
            close(x["margin"], y["margin"], 1e-3, 1e-9) and close(x["gap"], y["gap"], 1e-3, 1e-9))


def compare_models(a, b, profile="newton"):
    """Differences between the original (a) and the exported (b) compiled models."""
    issues = []
    for k, n in sorted(a["counts"].items()):
        if k not in ("nmesh", "nkey") and b["counts"][k] != n:   # identical mesh files are shared; `<size nkey>` only reserves frames
            issues.append(f"{k} {b['counts'][k]} != original {n}")
    # bodies, matched by sanitized name
    bb = {sanitize(x["name"]): x for x in b["bodies"]}
    bad = Counter()
    for x in a["bodies"]:
        if not x["name"]:
            continue
        y = bb.get(sanitize(x["name"]))
        if y is None:
            bad["body missing"] += 1
            continue
        if x["parent"] not in ("", "world") and sanitize(x["parent"]) != sanitize(y["parent"]):
            bad["parent"] += 1
        if not vclose(x["xpos"], y["xpos"], rtol=1e-4, atol=1e-6) or not qclose(x["xquat"], y["xquat"], rtol=1e-4, atol=1e-5):
            bad["pose"] += 1
        if not close(x["mass"], y["mass"], 1e-4, 1e-9):
            bad["mass"] += 1
        # tolerance relative to the tensor's scale: its off-diagonal entries can be orders of magnitude smaller
        if max(abs(t) for t in x["iw"]) > 1e-12 and not vclose(x["iw"], y["iw"], rtol=2e-3, atol=1e-3 * max(abs(t) for t in x["iw"]) + 1e-12):
            bad["inertia"] += 1
        if not vclose(x["xipos"], y["xipos"], rtol=1e-4, atol=1e-6):
            bad["center of mass"] += 1
    issues += [f"body {k} x{n}" for k, n in sorted(bad.items())]
    # joints
    jb = {sanitize(x["name"]): x for x in b["joints"] if x["name"]}
    bad = Counter()
    for x in a["joints"]:
        if not x["name"] or x["type"] == 0:   # a free joint is implicit in USD: its name is not kept
            continue
        y = jb.get(sanitize(x["name"]))
        if y is None:
            bad["joint missing"] += 1
            continue
        if x["type"] != y["type"]:
            bad["type"] += 1
        if x["limited"] != y["limited"] or not vclose(x["range"], y["range"], rtol=1e-4, atol=1e-6):
            bad["range"] += 1
        if x["type"] != 0 and (not vclose(x["xaxis"], y["xaxis"], rtol=1e-4, atol=1e-5) or
                               not vclose(x["xanchor"], y["xanchor"], rtol=1e-4, atol=1e-6)):
            bad["axis/anchor"] += 1
        for k in ("damping", "armature", "frictionloss", "stiffness"):
            if not close(x[k], y[k], 2e-3, 1e-9):
                bad[k] += 1
    issues += [f"joint {k} x{n}" for k, n in sorted(bad.items())]
    # geoms: matched within a body by shape, pose and contact parameters
    # Report the first tier that fails: shape and pose, then contact bits and group, then contact parameters.
    # The openusd profile has no schema for torsional or rolling friction: only sliding friction survives.
    params = (lambda x, y: same_params(x, y, 1)) if profile == "openusd" else same_params
    for check, what in ((same_geom, "without a matching shape/pose"), (same_contact, "differ in contype/conaffinity/group"),
                        (params, "differ in condim/priority/friction/solref/solimp/solmix/margin/gap")):
        miss = match_unordered(a["geoms"], b["geoms"], check)
        if miss:
            issues.append(f"geoms {miss}/{len(a['geoms'])} {what}")
            break
    # actuators, matched by the joint they drive
    def same_act(x, y):
        return (sanitize(x["target"]) == sanitize(y["target"]) and x["trntype"] == y["trntype"] and
                (x["gaintype"], x["biastype"], x["dyntype"]) == (y["gaintype"], y["biastype"], y["dyntype"]) and
                vclose(x["gain"], y["gain"], rtol=1e-3, atol=1e-6) and vclose(x["bias"], y["bias"], rtol=1e-3, atol=1e-6) and
                vclose(x["dyn"], y["dyn"], rtol=1e-3, atol=1e-6) and vclose(x["gear"], y["gear"], rtol=1e-4, atol=1e-8) and
                ((x["ctrl"] is None) == (y["ctrl"] is None)) and (x["ctrl"] is None or vclose(x["ctrl"], y["ctrl"], rtol=1e-4, atol=1e-6)) and
                ((x["force"] is None) == (y["force"] is None)) and (x["force"] is None or vclose(x["force"], y["force"], rtol=1e-4, atol=1e-6)))
    miss = match_unordered(a["actuators"], b["actuators"], same_act)
    if miss:
        issues.append(f"actuators {miss}/{len(a['actuators'])} differ in transmission/gain/bias/range/gear")
    # sites
    used = {2: 1, 3: 2, 5: 2, 4: 3, 6: 3}   # size entries a site type uses; MuJoCo pads the others with defaults
    miss = match_unordered(a["sites"], b["sites"], lambda x, y: same_body(x["body"], y["body"]) and x["type"] == y["type"] and
                           vclose(x["size"][:used.get(x["type"], 3)], y["size"][:used.get(y["type"], 3)], rtol=1e-3, atol=1e-6) and
                           vclose(x["xpos"], y["xpos"], rtol=1e-3, atol=1e-5))
    if miss:
        issues.append(f"sites {miss}/{len(a['sites'])} without a matching shape/pose")
    # tendons, matched by name
    tb = {sanitize(x["name"]): x for x in b["tendons"] if x["name"]}
    bad = Counter()
    for x in a["tendons"]:
        if not x["name"]:   # unnamed: only the count (compared above) can be checked
            continue
        y = tb.get(sanitize(x["name"]))
        if y is None:
            bad["tendon missing"] += 1
            continue
        if x["wraptypes"] != y["wraptypes"] or not vclose(x["wrapprm"], y["wrapprm"], rtol=1e-4, atol=1e-6):
            bad["path"] += 1
        if x["limited"] != y["limited"] or not vclose(x["range"], y["range"], rtol=1e-4, atol=1e-6):
            bad["range"] += 1
        for k in ("width", "stiffness", "damping", "frictionloss", "margin", "length0"):
            if not close(x[k], y[k], 1e-3, 1e-7):
                bad[k] += 1
        if not vclose(x["springlength"], y["springlength"], rtol=1e-4, atol=1e-6):
            bad["springlength"] += 1
    issues += [f"tendon {k} x{n}" for k, n in sorted(bad.items())]
    # equality constraints: type, solver parameters, active flag and the compiled data (anchors, relpose, polycoef)
    miss = match_unordered(a["equalities"], b["equalities"], lambda x, y: x["type"] == y["type"] and x["active"] == y["active"] and
                           vclose(x["solref"], y["solref"], rtol=1e-3, atol=1e-7) and vclose(x["solimp"], y["solimp"], rtol=1e-3, atol=1e-6) and
                           vclose(x["data"], y["data"], rtol=1e-3, atol=1e-5) and
                           ("bodies" not in x or ([sanitize(n) for n in x["bodies"]] == [sanitize(n) for n in y["bodies"]] and
                                                  vclose(x["anchor"], y["anchor"], rtol=1e-3, atol=1e-5))))
    if miss:
        issues.append(f"equalities {miss}/{len(a['equalities'])} differ in type/solver/active/data")
    # sensors in order: type, measured object, dimension, noise, cutoff, user data
    for i, (x, y) in enumerate(zip(a["sensors"], b["sensors"])):
        if (x["type"], x["objtype"], x["dim"]) != (y["type"], y["objtype"], y["dim"]) or sanitize(x["obj"]) != sanitize(y["obj"]) or \
                not close(x["noise"], y["noise"], 1e-6, 1e-12) or not close(x["cutoff"], y["cutoff"], 1e-6, 1e-12) or \
                not vclose(x["user"], y["user"], rtol=1e-6, atol=1e-12):
            issues.append(f"sensor {i} differs")
            break
    # contact pairs (geom order is not significant) and excludes
    miss = match_unordered(a["pairs"], b["pairs"], lambda x, y: {sanitize(x["g1"]), sanitize(x["g2"])} == {sanitize(y["g1"]), sanitize(y["g2"])} and
                           x["dim"] == y["dim"] and close(x["margin"], y["margin"], 1e-3, 1e-9) and close(x["gap"], y["gap"], 1e-3, 1e-9) and
                           vclose(x["friction"], y["friction"], rtol=1e-3, atol=1e-7) and vclose(x["solref"], y["solref"], rtol=1e-3, atol=1e-7) and
                           vclose(x["solimp"], y["solimp"], rtol=1e-3, atol=1e-6))
    if miss:
        issues.append(f"contact pairs {miss}/{len(a['pairs'])} differ")
    if [[sanitize(n) for n in e] for e in a["excludes"]] != [[sanitize(n) for n in e] for e in b["excludes"]]:
        if sorted(sorted(sanitize(n) for n in e) for e in a["excludes"]) != sorted(sorted(sanitize(n) for n in e) for e in b["excludes"]):
            issues.append("contact excludes differ")
    # cameras: vertical field of view, and for pinhole cameras the horizontal one and the principal point (ratios)
    def same_cam(x, y):
        if not close(x["fovy"], y["fovy"], 1e-3, 1e-3):
            return False
        if x["sensorsize"][0] > 0 or y["sensorsize"][0] > 0:
            if x["sensorsize"][0] <= 0 or y["sensorsize"][0] <= 0:
                return False
            fx = [x["intrinsic"][0] / x["sensorsize"][0], x["intrinsic"][2] / x["sensorsize"][0], x["intrinsic"][3] / x["sensorsize"][1]]
            fy = [y["intrinsic"][0] / y["sensorsize"][0], y["intrinsic"][2] / y["sensorsize"][0], y["intrinsic"][3] / y["sensorsize"][1]]
            return vclose(fx, fy, rtol=1e-3, atol=1e-5)
        return True
    miss = match_unordered(a["cameras"], b["cameras"], same_cam)
    if miss:
        issues.append(f"cameras {miss}/{len(a['cameras'])} differ in fov/principal point")
    miss = match_unordered(a["lights"], b["lights"], lambda x, y: x["type"] == y["type"] and x["castshadow"] == y["castshadow"] and
                           close(x["cutoff"], y["cutoff"], 1e-3, 1e-6))
    if miss:
        issues.append(f"lights {miss}/{len(a['lights'])} differ")
    # options
    for k, x in sorted(a["opt"].items()):
        y = b["opt"][k]
        same = vclose(x, y, rtol=1e-4, atol=1e-7) if isinstance(x, list) else (close(x, y, 1e-6, 1e-12) if isinstance(x, float) else x == y)
        if not same:
            issues.append(f"option {k} {y} != original {x}")
    # keyframes
    # keyframes are matched by name; a frame without a name is a placeholder reserved by `<size nkey>`
    kb = {x["name"]: x for x in b["keys"] if x["name"]}
    for x in a["keys"]:
        if not x["name"]:
            continue
        y = kb.get(x["name"])
        if y is None or not (vclose(x["qpos"], y["qpos"], rtol=1e-5, atol=1e-7) and vclose(x["qvel"], y["qvel"], rtol=1e-5, atol=1e-7) and
                             vclose(x["ctrl"], y["ctrl"], rtol=1e-5, atol=1e-7)):
            issues.append(f"keyframe {x['name']} {'missing' if y is None else 'differs'}")
    return issues


def run_scene(args, scene):
    name = scene.parent.relative_to(args.menagerie).as_posix()
    out = {"model": name, "profiles": {}}
    orig, err = summarize(scene, args.mujoco_path)
    out["original_error"] = err
    for profile in args.profiles:
        rec = {"status": "fail", "issues": [], "warnings": []}
        tmp = Path(tempfile.mkdtemp(prefix="menagerie-export-"))
        try:
            usd = tmp / "scene"
            p = subprocess.run([args.urdf_to_usd, str(scene), "--input-format", "mjcf", "--format", "usda", "-o", str(usd),
                                "--profile", profile], capture_output=True, text=True, timeout=args.timeout, stdin=subprocess.DEVNULL)
            usda = next(iter(sorted(tmp.glob("scene*.usda"))), None)
            if p.returncode != 0 or not usda:
                rec["error"] = "convert: " + ((p.stderr.strip().splitlines() or [f"rc={p.returncode}"])[-1][:160])
                out["profiles"][profile] = rec
                continue
            xml = tmp / "export" / "model.xml"
            q = subprocess.run([args.usd_to_mjcf, str(usda), "-o", str(xml)], capture_output=True, text=True,
                               timeout=args.timeout, stdin=subprocess.DEVNULL)
            rec["warnings"] = [l[9:][:140] for l in q.stderr.splitlines() if l.startswith("warning: ")]
            if q.returncode != 0 or not xml.exists():
                rec["error"] = "export: " + ((q.stderr.strip().splitlines() or [f"rc={q.returncode}"])[-1][:160])
                out["profiles"][profile] = rec
                continue
            exported, err = summarize(xml, args.mujoco_path)
            if exported is None:
                rec["error"] = "MuJoCo rejects the export: " + err
                out["profiles"][profile] = rec
                continue
            if orig is None:
                rec["error"] = "MuJoCo rejects the original: " + out["original_error"]
                out["profiles"][profile] = rec
                continue
            rec["issues"] = compare_models(orig, exported, profile)
            rec["status"] = "ok"
        except subprocess.TimeoutExpired:
            rec["error"] = "timeout"
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
        out["profiles"][profile] = rec
    return out


def self_test():
    import copy
    body = dict(name="b", parent="a", mass=2.0, inertia=[0.1, 0.2, 0.3], iw=[0.1, 0, 0, 0, 0.2, 0, 0, 0, 0.3], xpos=[0, 0, 1], xquat=[1, 0, 0, 0],
                xipos=[0, 0, 1], ximat=[1, 0, 0, 0, 1, 0, 0, 0, 1], njnt=1)
    joint = dict(name="j", type=3, limited=True, range=[-1.0, 1.0], xaxis=[0, 0, 1], xanchor=[0, 0, 1], body="b",
                 damping=0.5, armature=0.1, frictionloss=0.2, stiffness=0.0)
    geom = dict(body="b", type=2, size=[0.1], xpos=[0, 0, 1], xmat=[1, 0, 0, 0, 1, 0, 0, 0, 1], contype=1, conaffinity=1,
                group=0, condim=3, priority=0, friction=[1, 0.005, 0.0001], solref=[0.02, 1], solimp=[0.9, 0.95, 0.001, 0.5, 2],
                solmix=1.0, margin=0.0, gap=0.0, mesh=-1, nface=0, bbox=[])
    act = dict(target="j", trntype=0, gaintype=0, biastype=1, dyntype=0, gain=[100.0] + [0.0] * 9, bias=[0, -100.0, -10.0] + [0.0] * 7,
               dyn=[1.0] + [0.0] * 9, gear=[1.0] + [0.0] * 5, ctrl=[-1.0, 1.0], force=None)
    base = dict(counts={"nbody": 2, "njnt": 1, "ngeom": 1}, bodies=[body], joints=[joint], geoms=[geom], actuators=[act],
                opt=dict(timestep=0.002, gravity=[0, 0, -9.81], integrator=0), keys=[dict(name="k", qpos=[0.0], qvel=[0.0], ctrl=[0.0])],
                sites=[dict(body="b", type=2, size=[0.01], xpos=[0, 0, 1])],
                tendons=[dict(name="t", limited=True, range=[0.0, 0.1], width=0.003, stiffness=1.0, damping=0.1, frictionloss=0.0,
                              margin=0.0, springlength=[0.0, 0.0], wraptypes=[1, 1], wrapprm=[1.0, -1.0], length0=0.0)],
                equalities=[dict(type=0, data=[0, 0, 0.1] + [0.0] * 8, solref=[0.02, 1], solimp=[0.9, 0.95, 0.001, 0.5, 2], active=True)],
                sensors=[dict(type=1, objtype=6, dim=3, noise=0.01, cutoff=0.0, user=[], obj="s")],
                pairs=[dict(g1="a", g2="b", dim=3, margin=0.0, gap=0.0, friction=[1, 1, 0.005, 0.0001, 0.0001], solref=[0.02, 1],
                            solimp=[0.9, 0.95, 0.001, 0.5, 2])],
                excludes=[["a", "b"]], cameras=[dict(fovy=45.0, mode=0, intrinsic=[0.01, 0.01, 0, 0], sensorsize=[0.0, 0.0])],
                lights=[dict(type=0, cutoff=45.0, castshadow=True)])
    failures = []
    if compare_models(base, copy.deepcopy(base)):
        failures.append("identical models reported different")
    mutations = [
        ("count", lambda m: m["counts"].__setitem__("ngeom", 2)),
        ("mass", lambda m: m["bodies"][0].__setitem__("mass", 2.5)),
        ("inertia", lambda m: m["bodies"][0].__setitem__("iw", [0.1, 0, 0, 0, 0.2, 0, 0, 0, 0.4])),
        ("pose", lambda m: m["bodies"][0].__setitem__("xpos", [0, 0, 1.1])),
        ("parent", lambda m: m["bodies"][0].__setitem__("parent", "other")),
        ("joint range", lambda m: m["joints"][0].__setitem__("range", [-1.0, 2.0])),
        ("joint axis", lambda m: m["joints"][0].__setitem__("xaxis", [1, 0, 0])),
        ("joint damping", lambda m: m["joints"][0].__setitem__("damping", 1.0)),
        ("geom size", lambda m: m["geoms"][0].__setitem__("size", [0.2])),
        ("geom friction", lambda m: m["geoms"][0].__setitem__("friction", [0.5, 0.005, 0.0001])),
        ("geom group", lambda m: m["geoms"][0].__setitem__("group", 2)),
        ("actuator gain", lambda m: m["actuators"][0].__setitem__("gain", [200.0] + [0.0] * 9)),
        ("actuator ctrl", lambda m: m["actuators"][0].__setitem__("ctrl", None)),
        ("option", lambda m: m["opt"].__setitem__("timestep", 0.01)),
        ("keyframe", lambda m: m["keys"][0].__setitem__("qpos", [0.5])),
        ("site", lambda m: m["sites"][0].__setitem__("xpos", [0, 0, 2])),
        ("tendon range", lambda m: m["tendons"][0].__setitem__("range", [0.0, 0.2])),
        ("tendon path", lambda m: m["tendons"][0].__setitem__("wrapprm", [1.0, 1.0])),
        ("tendon missing", lambda m: m["tendons"][0].__setitem__("name", "u")),
        ("equality data", lambda m: m["equalities"][0].__setitem__("data", [0, 0, 0.2] + [0.0] * 8)),
        ("equality active", lambda m: m["equalities"][0].__setitem__("active", False)),
        ("sensor type", lambda m: m["sensors"][0].__setitem__("type", 2)),
        ("sensor target", lambda m: m["sensors"][0].__setitem__("obj", "q")),
        ("pair condim", lambda m: m["pairs"][0].__setitem__("dim", 6)),
        ("exclude", lambda m: m["excludes"].clear()),
        ("camera fovy", lambda m: m["cameras"][0].__setitem__("fovy", 60.0)),
        ("light", lambda m: m["lights"][0].__setitem__("castshadow", False)),
    ]
    for name, mutate in mutations:
        m = copy.deepcopy(base)
        mutate(m)
        if not compare_models(base, m):
            failures.append(f"mutated {name} not reported")
    for f in failures:
        print("SELF-TEST FAIL: " + f)
    print(f"self-test: {'FAIL' if failures else 'ok'}")
    return 1 if failures else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("menagerie", type=Path, nargs="?")
    ap.add_argument("urdf_to_usd", nargs="?")
    ap.add_argument("usd_to_mjcf", nargs="?")
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--profiles", default="newton,openusd")
    ap.add_argument("--mujoco-path", default="")
    ap.add_argument("--timeout", type=float, default=600)
    ap.add_argument("--include", default="")
    ap.add_argument("--json", default="")
    args = ap.parse_args()
    if args.self_test:
        sys.exit(self_test())
    if not (args.menagerie and args.urdf_to_usd and args.usd_to_mjcf):
        ap.error("MENAGERIE_DIR URDF_TO_USD USD_TO_MJCF are required")
    args.profiles = [p for p in args.profiles.split(",") if p]
    if args.strict:
        missing = [str(x) for x in (args.menagerie, args.urdf_to_usd, args.usd_to_mjcf, args.mujoco_path or None)
                   if x and not Path(x).exists()]
        if missing:
            print("SKIP: missing " + ", ".join(missing))
            sys.exit(77)
    scenes = sorted(args.menagerie.glob("**/scene.xml"))
    if args.include:
        rx = re.compile(args.include)
        scenes = [s for s in scenes if rx.search(s.as_posix())]
    if not scenes:
        print("SKIP: no scene.xml found")
        sys.exit(77 if args.strict else 0)
    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        results = list(pool.map(lambda s: run_scene(args, s), scenes))
    if args.json:
        Path(args.json).write_text(json.dumps(results))
    print("# MuJoCo Menagerie -> USD -> MJCF round trip\n")
    print(f"- scenes: {len(results)}; profiles: {', '.join(args.profiles)}\n")
    bad = []
    for profile in args.profiles:
        rows = [(r["model"], r["profiles"].get(profile)) for r in results]
        ok = [(m, p) for m, p in rows if p and p["status"] == "ok"]
        clean = [(m, p) for m, p in ok if not p["issues"]]
        print(f"## Profile `{profile}`\n")
        print(f"- exported and compiled by MuJoCo: {len(ok)}/{len(rows)}; identical to the original: {len(clean)}/{len(ok)}")
        for m, p in rows:
            if not p or p["status"] != "ok":
                print(f"  - `{m}`: {(p or {}).get('error', 'not run')}")
                bad.append(f"{m}/{profile}: {(p or {}).get('error', 'not run')}")
        for m, p in ok:
            if p["issues"]:
                print(f"  - `{m}`: " + "; ".join(p["issues"]))
                bad += [f"{m}/{profile}: {i}" for i in p["issues"]]
        warn = Counter(w.split(":")[0].split(" ")[0] if False else re.sub(r"[\w/\.\-]+ (has|closes|is|:)", r"<name> \1", w)[:80]
                       for m, p in ok for w in p["warnings"])
        if warn:
            print("\nExporter warnings:")
            for w, n in warn.most_common(8):
                print(f"  - {n}x {w}")
        print()
    if args.strict:
        for line in bad:
            print("STRICT FAIL: " + line)
        print(f"strict: {'FAIL' if bad else 'ok'} ({len(bad)} problem(s))")
        sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
