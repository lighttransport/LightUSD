# SPDX-License-Identifier: Apache-2.0
"""Prepare a read-only reference wrapper in the fork's Python environment."""

import json
from pathlib import Path
import sys

from pxr import Gf, Sdf, Usd, UsdGeom, UsdShade, UsdSkel


def materials(stage, edits):
    changed = {}
    for path, edit in edits.items():
        material = UsdShade.Material.Get(stage, path)
        if not material:
            raise ValueError("Material unavailable in reference stage: " + path)
        applied = []
        seen = set()
        for context in ("", "mtlx"):
            shader, _, _ = material.ComputeSurfaceSource(context)
            if not shader or shader.GetPath() in seen:
                continue
            seen.add(shader.GetPath())
            shader_id = str(shader.GetIdAttr().Get())
            if shader_id == "UsdPreviewSurface":
                fields = {
                    "diffuseColor": "base_color",
                    "metallic": "base_metalness",
                    "roughness": "specular_roughness",
                }
            elif "open_pbr_surface" in shader_id or "openpbr_surface" in shader_id:
                fields = {k: k for k in edit if k not in ("preview", "constant")}
                if edit["preview"]:
                    fields = {k: k for k in ("base_color", "base_metalness", "specular_roughness")}
            else:
                continue
            for name, key in fields.items():
                value = edit[key]
                typ = Sdf.ValueTypeNames.Float
                if isinstance(value, list):
                    typ = Sdf.ValueTypeNames.Color3f
                    value = Gf.Vec3f(*value)
                attr = shader.GetInput(name)
                if not attr:
                    attr = shader.CreateInput(name, typ)
                if attr.HasConnectedSource():
                    if not edit["constant"]:
                        continue
                    attr.DisconnectSource()
                if attr.GetTypeName() == Sdf.ValueTypeNames.Color3f and not isinstance(
                    value, Gf.Vec3f
                ):
                    value = Gf.Vec3f(value)
                if not attr.Set(value):
                    raise ValueError("Could not author shader input " + name)
                applied.append(str(attr.GetAttr().GetPath()))
        if not applied:
            raise ValueError("No editable Preview Surface or OpenPBR inputs: " + path)
        changed[path] = sorted(set(applied))
    return changed


def skinned_points(stage, time):
    # Blender cannot convert reflected bind matrices to armature axis/roll.
    # Evaluate skinning at the actual fractional time, before USD import.
    cache = UsdSkel.Cache()
    xc = UsdGeom.XformCache(time)
    for root in [UsdSkel.Root(p) for p in stage.Traverse() if p.IsA(UsdSkel.Root)]:
        cache.Populate(root, Usd.PrimDefaultPredicate)
        for binding in cache.ComputeSkelBindings(root, Usd.PrimDefaultPredicate):
            query = cache.GetSkelQuery(binding.GetSkeleton())
            transforms = query.ComputeSkinningTransforms(time)
            placement = xc.GetLocalToWorldTransform(query.GetPrim())
            for target in binding.GetSkinningTargets():
                prim = target.GetPrim()
                points = prim.GetAttribute("points").Get(time)
                if not points:
                    continue
                if target.HasBlendShapes():
                    raise ValueError(
                        "Skinned blend shapes require native evaluation: " + str(prim.GetPath())
                    )
                if not target.ComputeSkinnedPoints(transforms, points, time):
                    raise ValueError("Skinning failed: " + str(prim.GetPath()))
                to_mesh = placement * xc.GetLocalToWorldTransform(prim).GetInverse()
                if to_mesh != Gf.Matrix4d(1):
                    points = [Gf.Vec3f(to_mesh.Transform(Gf.Vec3d(v))) for v in points]
                yield prim, points


def pose(stage, time, *, bounds_only=False, tag_meshes=False):
    count = 0
    for prim, points in skinned_points(stage, time):
        geo = UsdGeom.PointBased(prim)
        if bounds_only:
            if not prim.IsA(UsdGeom.Mesh):
                continue
            # A stronger time sample replaces the stale bind-pose extent.
            # Leave points, skinning and the original layers untouched.
            geo.CreateExtentAttr().Set(geo.ComputeExtent(points), time)
        else:
            geo.CreatePointsAttr().Set(points)
            geo.CreateExtentAttr().Set(geo.ComputeExtent(points))
            geo.CreateNormalsAttr().Block()
            if tag_meshes and prim.IsA(UsdGeom.Mesh):
                prim.CreateAttribute(
                    "userProperties:lusd_source", Sdf.ValueTypeNames.String, custom=True
                ).Set(str(prim.GetPath()))
        count += 1
    return count


def prepare(directory):
    state = json.loads((directory / "state.json").read_text())
    c = state["camera"]
    time = state["timeline"]["time"]
    source = Sdf.Layer.FindOrOpen(state["scene"]["filepath"])
    stage = Usd.Stage.CreateNew(str(directory / "scene.usda"))
    stage.GetRootLayer().subLayerPaths = [source.realPath]
    resolved = Gf.Camera()
    if c["projection"] == "orthographic":
        resolved.SetOrthographicFromAspectRatioAndSize(
            c["aspect"], c["ortho_height"], Gf.Camera.FOVVertical
        )
    else:
        resolved.SetPerspectiveFromAspectRatioAndFieldOfView(
            c["aspect"], c["fov_y"], Gf.Camera.FOVVertical
        )
    resolved.transform = Gf.Matrix4d(*c["transform"])
    resolved.horizontalApertureOffset = c["shift"][0] * resolved.horizontalAperture * 0.5
    resolved.verticalApertureOffset = c["shift"][1] * resolved.verticalAperture * 0.5
    resolved.clippingRange = Gf.Range1f(c["near"], c["far"])
    resolved.focusDistance = c["distance"]
    path = "/LusdReferenceCamera"
    while stage.GetPrimAtPath(path):
        path += "X"
    UsdGeom.Camera.Define(stage, path).SetFromCamera(resolved, Usd.TimeCode.Default())
    info = dict(
        camera=path,
        up=str(UsdGeom.GetStageUpAxis(stage)),
        materials=materials(stage, state.get("material_edits", {})),
    )
    if state.get("animated_extents") and state["reference"] in ("usdview", "usdrecord"):
        info["corrected_extents"] = pose(stage, time, bounds_only=True)
    stage.GetRootLayer().Save()
    if state["reference"].startswith("Blender"):
        layer = Sdf.Layer.CreateNew(str(directory / "posed.usdc"))
        layer.subLayerPaths = [stage.GetRootLayer().realPath]
        posed = Usd.Stage.Open(layer)
        info["posed"] = pose(posed, time, tag_meshes=state.get("live_blender", False))
        layer.Save()
    (directory / "prepared.json").write_text(json.dumps(info, indent=2))


if __name__ == "__main__":
    prepare(Path(sys.argv[1]))
