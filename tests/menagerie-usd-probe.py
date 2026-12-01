#!/usr/bin/env python3
"""Probe one converted USD file with the stock OpenUSD (usd-core) python bindings.

Prints one JSON object on stdout:
  validators: [[identifier, severity, prim path, message], ...]  (usdPhysicsValidators:* only)
  bodies:     [{path, mass, inertia[3], com[3], rigid}]   prims with PhysicsMassAPI
  joints:     [{path, type, lower, upper, body0, body1}]
  actuators:  [{path, gain, bias, ctrl, force, gear, inherit, target}]    MjcActuator prims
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
    out = {"validators": [], "bodies": [], "joints": [], "actuators": []}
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
        if prim.IsA(UsdPhysics.Joint):
            def tgt(n):
                r = prim.GetRelationship(n)
                return [str(p) for p in r.GetTargets()] if r else []
            lo, up = attr(prim, "physics:lowerLimit"), attr(prim, "physics:upperLimit")
            out["joints"].append({"path": str(prim.GetPath()), "type": str(t),
                                  "lower": None if lo is None else float(lo),
                                  "upper": None if up is None else float(up),
                                  "body0": tgt("physics:body0"), "body1": tgt("physics:body1")})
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
