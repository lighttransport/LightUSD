#!/usr/bin/env python3
"""Probe one converted USD file with the stock OpenUSD (usd-core) python bindings.

Prints one JSON object on stdout:
  validators: [[identifier, severity, prim path, message], ...]  (usdPhysicsValidators:* only)
  bodies:     [{path, mass, inertia[3], com[3], rigid}]   prims with PhysicsMassAPI
  joints:     [{path, type, lower, upper, body0, body1}]
  actuators:  [{path, gain, bias, ctrl, force, gear, inherit, target}]    MjcActuator prims
  colliders:  [{path, condim, priority, solimp, margin, gap, solmix, material:{friction.., stiffness, damping}}]
              prims with PhysicsCollisionAPI and the physics-purpose material they bind
  equalities: [{path, kind, solref, solimp, active, anchor}]   MjcEquality{Connect,Weld,Joint,Tendon}API prims
  tendons:    [{path, type, limited, range, width, paths}]       MjcTendon prims
  sensors:    [{path, type, objtype, objname, reftype, refname, noise, cutoff, user}]   MjcSensor prims, in order
  keyframes:  [{path, qpos, qvel, act, ctrl, mpos, mquat}]    MjcKeyframe prims
  pairs:      [{path, geom1, geom2, condim, margin, gap, friction, solref, solimp}]   prims under a Contacts scope
  filtered:   [[owner prim path, target path], ...]            physics:filteredPairs of every prim
  cameras:    [{path, focal, vaperture}], lights: [{path, type}]
  scene:      {mjc:option:*, mjc:compiler:*, gravity direction/magnitude} of the PhysicsScene
  joints also carry dynamics: damping/armature/friction (newton:*) and the joint type
Usage: python -I menagerie-usd-probe.py FILE.usda USD_CORE_SITE_PACKAGES
"""
import json
import sys

sys.path.insert(0, sys.argv[2])  # -I ignores PYTHONPATH; the path is passed explicitly
from pxr import Usd, UsdPhysics, UsdValidation


def attr(prim, name):
    a = prim.GetAttribute(name)
    return a.Get() if a and a.HasAuthoredValue() else None


def vec(v):
    return None if v is None else [float(x) for x in v]


def main():
    stage = Usd.Stage.Open(sys.argv[1])
    out = {"validators": [], "bodies": [], "joints": [], "actuators": [], "colliders": [], "equalities": [], "tendons": [],
           "sensors": [], "keyframes": [], "pairs": [], "filtered": [], "cameras": [], "lights": [], "scene": {}, "plugins": 0}
    validators = [v for v in UsdValidation.ValidationRegistry().GetOrLoadAllValidators()
                  if v.GetMetadata().name.startswith("usdPhysicsValidators:")]
    for e in UsdValidation.ValidationContext(validators).Validate(stage):
        ident = e.GetIdentifier()
        ident = str(ident.GetText() if hasattr(ident, "GetText") else ident)
        sites = e.GetSites()
        path = str(sites[0].GetPrim().GetPath()) if sites and sites[0].IsValid() and sites[0].IsPrim() else ""
        out["validators"].append([ident, str(e.GetType()).rsplit(".", 1)[-1], path, e.GetMessage()[-140:]])
    for prim in stage.Traverse():
        t = prim.GetTypeName()
        if prim.HasAPI(UsdPhysics.MassAPI):
            m = attr(prim, "physics:mass")
            out["bodies"].append({"path": str(prim.GetPath()), "mass": None if m is None else float(m),
                                  "inertia": vec(attr(prim, "physics:diagonalInertia")),
                                  "com": vec(attr(prim, "physics:centerOfMass")),
                                  "rigid": prim.HasAPI(UsdPhysics.RigidBodyAPI)})
        if prim.HasAPI(UsdPhysics.CollisionAPI):
            rel = prim.GetRelationship("material:binding:physics")
            targets = rel.GetTargets() if rel else []
            mat = stage.GetPrimAtPath(targets[0]) if targets else None
            material = None
            if mat:
                material = {"static": attr(mat, "physics:staticFriction"), "dynamic": attr(mat, "physics:dynamicFriction"),
                            "torsional": attr(mat, "newton:torsionalFriction"),
                            "rolling": attr(mat, "newton:rollingFriction"),
                            "stiffness": attr(mat, "newton:contactStiffness"),
                            "damping": attr(mat, "newton:contactDamping")}
                material = {k: None if v is None else float(v) for k, v in material.items()}
            def num(name):
                v = attr(prim, name)
                return None if v is None else float(v)
            out["colliders"].append({
                "path": str(prim.GetPath()), "condim": num("mjc:condim"), "priority": num("mjc:priority"),
                "solimp": vec(attr(prim, "mjc:solimp")), "solmix": num("mjc:solmix"),
                "margin": num("newton:contactMargin"), "gap": num("newton:contactGap"),
                "mjc_margin": num("mjc:margin"), "mjc_gap": num("mjc:gap"), "material": material})
        if prim.IsA(UsdPhysics.Joint):
            def tgt(n):
                r = prim.GetRelationship(n)
                return [str(p) for p in r.GetTargets()] if r else []
            def dyn(name):
                v = attr(prim, name)
                return None if v is None else float(v)
            lo, up = attr(prim, "physics:lowerLimit"), attr(prim, "physics:upperLimit")
            out["joints"].append({"path": str(prim.GetPath()), "type": str(t),
                                  "lower": None if lo is None else float(lo),
                                  "upper": None if up is None else float(up),
                                  "body0": tgt("physics:body0"), "body1": tgt("physics:body1"),
                                  "damping": dyn("newton:damping"), "armature": dyn("newton:armature"),
                                  "friction": dyn("newton:friction"),
                                  "mjc_damping": dyn("mjc:damping"), "mjc_armature": dyn("mjc:armature"),
                                  "mjc_friction": dyn("mjc:frictionloss"),
                                  "springdamper": vec(attr(prim, "mjc:springdamper")),
                                  "local_pos0": vec(attr(prim, "physics:localPos0"))})
        listop = prim.GetMetadata("apiSchemas")
        authored_apis = set(listop.GetAddedOrExplicitItems()) if listop else set()
        for kind in ("Connect", "Weld", "Joint", "Tendon"):
            if f"MjcEquality{kind}API" in authored_apis:  # not registered in stock usd-core
                act = attr(prim, "mjc:active")
                out["equalities"].append({
                    "path": str(prim.GetPath()), "kind": kind.lower(), "solref": vec(attr(prim, "mjc:solref")),
                    "solimp": vec(attr(prim, "mjc:solimp")), "active": None if act is None else bool(act),
                    "anchor": vec(attr(prim, "physics:localPos0"))})
        if str(t) == "MjcTendon":
            rng = [attr(prim, "mjc:range:min"), attr(prim, "mjc:range:max")]
            wid = attr(prim, "mjc:width")
            rel = prim.GetRelationship("mjc:path")
            out["tendons"].append({
                "path": str(prim.GetPath()), "type": None if attr(prim, "mjc:type") is None else str(attr(prim, "mjc:type")),
                "limited": None if attr(prim, "mjc:limited") is None else str(attr(prim, "mjc:limited")),
                "range": [None if x is None else float(x) for x in rng], "width": None if wid is None else float(wid),
                "paths": len(rel.GetTargets()) if rel else 0})
        if str(t) == "MjcSensor":
            def tok(n):
                v = attr(prim, n)
                return None if v is None else str(v)
            def flt(n):
                v = attr(prim, n)
                return None if v is None else float(v)
            out["sensors"].append({"path": str(prim.GetPath()), "type": tok("mjc:type"), "objtype": tok("mjc:objtype"),
                                   "objname": tok("mjc:objname"), "reftype": tok("mjc:reftype"),
                                   "refname": tok("mjc:refname"), "noise": flt("mjc:noise"),
                                   "cutoff": flt("mjc:cutoff"), "user": vec(attr(prim, "mjc:user"))})
        if str(t) == "MjcKeyframe":
            out["keyframes"].append({"path": str(prim.GetPath()), **{k: vec(attr(prim, "mjc:" + k))
                                     for k in ("qpos", "qvel", "act", "ctrl", "mpos", "mquat")}})
        if prim.GetParent() and prim.GetParent().GetName() == "Contacts" and attr(prim, "mjc:geom1") is not None:
            def ival(n):
                v = attr(prim, n)
                return None if v is None else float(v)
            out["pairs"].append({"path": str(prim.GetPath()), "geom1": str(attr(prim, "mjc:geom1")),
                                 "geom2": str(attr(prim, "mjc:geom2")), "condim": ival("mjc:condim"),
                                 "margin": ival("mjc:margin"), "gap": ival("mjc:gap"),
                                 "friction": vec(attr(prim, "mjc:friction")), "solref": vec(attr(prim, "mjc:solref")),
                                 "solimp": vec(attr(prim, "mjc:solimp"))})
        fp = prim.GetRelationship("physics:filteredPairs")
        if fp:
            for target in fp.GetTargets():
                out["filtered"].append([str(prim.GetPath()), str(target)])
        if str(t) == "Camera":
            fl, va = attr(prim, "focalLength"), attr(prim, "verticalAperture")
            def cf(n):
                v = attr(prim, n)
                return None if v is None else float(v)
            out["cameras"].append({"path": str(prim.GetPath()), "focal": None if fl is None else float(fl),
                                   "vaperture": None if va is None else float(va), "haperture": cf("horizontalAperture"),
                                   "hoffset": cf("horizontalApertureOffset"), "voffset": cf("verticalApertureOffset")})
        if str(t).endswith("Light"):
            out["lights"].append({"path": str(prim.GetPath()), "type": str(t)})
        for a in prim.GetAuthoredAttributes():
            if a.GetName().startswith("mjc:plugin:") and a.GetName().endswith(":plugin"):
                out["plugins"] += 1
        if str(t) == "PhysicsScene":
            for a in prim.GetAuthoredAttributes():
                n = a.GetName()
                if n.startswith(("mjc:option:", "mjc:compiler:", "physics:gravity", "newton:timeStepsPerSecond", "newton:maxSolverIterations",
                                  "mjc:flag:", "mjc:statistic:")):
                    v = a.Get()
                    out["scene"][n] = [float(x) for x in v] if hasattr(v, "__len__") and not isinstance(v, str) else v
        if str(t) == "MjcActuator":
            tr = prim.GetRelationship("mjc:target")
            out["actuators"].append({
                "path": str(prim.GetPath()),
                "gain": vec(attr(prim, "mjc:gainPrm")), "bias": vec(attr(prim, "mjc:biasPrm")),
                "ctrl": [attr(prim, "mjc:ctrlRange:min"), attr(prim, "mjc:ctrlRange:max")],
                "force": [attr(prim, "mjc:forceRange:min"), attr(prim, "mjc:forceRange:max")],
                "gear": vec(attr(prim, "mjc:gear")),
                "inherit": attr(prim, "mjc:inheritRange"),
                "target": [str(p) for p in tr.GetTargets()] if tr else []})
    print(json.dumps(out))


main()
