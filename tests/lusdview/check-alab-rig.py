#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Opt-in ALab skeleton parity test. Run under scripts/xctest.sh on Linux."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import threading

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/view_control"))
from comparison_utils import blender as rpc, measure

SKEL = "/root/RIG/root_jnt"
CHARACTERS = {"remi": "lab_remi01", "stoat": "stoat01"}


def times(start, end):
    return [start, start + (end - start) * 2 / 5, start + (end - start) * 4 / 5, end]


def bake(stage, output, samples):
    # Use OpenUSD's skinning query at the exact fractional sample, without
    # interpolating the baked positions of neighboring integer frames.
    from pxr import Usd, UsdGeom, UsdSkel, Gf

    root = UsdSkel.Root.Get(stage, "/root")
    cache = UsdSkel.Cache()
    cache.Populate(root, Usd.PrimDefaultPredicate)
    (binding,) = cache.ComputeSkelBindings(root, Usd.PrimDefaultPredicate)
    query = cache.GetSkelQuery(binding.GetSkeleton())
    posed = Usd.Stage.CreateNew(str(output))
    posed.GetRootLayer().subLayerPaths = [stage.GetRootLayer().realPath]
    UsdGeom.SetStageUpAxis(posed, "Y")
    UsdGeom.SetStageMetersPerUnit(posed, 0.01)
    posed.OverridePrim("/root/RIG").SetActive(False)
    for t in samples:
        transforms = query.ComputeSkinningTransforms(t)
        xc = UsdGeom.XformCache(t)
        placement = xc.GetLocalToWorldTransform(query.GetPrim())
        for skin in binding.GetSkinningTargets():
            p = skin.GetPrim()
            points = p.GetAttribute("points").Get(t)
            if not points:
                continue
            if not skin.ComputeSkinnedPoints(transforms, points, t):
                raise ValueError(str(p.GetPath()))
            to_mesh = placement * xc.GetLocalToWorldTransform(p).GetInverse()
            if to_mesh != Gf.Matrix4d(1):
                points = [Gf.Vec3f(to_mesh.Transform(Gf.Vec3d(v))) for v in points]
            mesh = UsdGeom.PointBased(posed.OverridePrim(p.GetPath()))
            mesh.CreatePointsAttr().Set(points, t)
            mesh.CreateExtentAttr().Set(UsdGeom.PointBased.ComputeExtent(points), t)
            mesh.CreateNormalsAttr().Block()
    posed.GetRootLayer().Save()


def reference(dataset, out, name):
    from pxr import Usd, UsdGeom, UsdSkel, Gf, Sdf

    entry = Sdf.Layer.FindOrOpen(str(dataset / "entry.usda"))
    start, end = entry.startTimeCode, entry.endTimeCode
    cache = (
        dataset / "fragment/geocache/animbase" / name / f"mk020_0281_geocache_animbase_{name}.usda"
    )
    asset = dataset / "entity" / CHARACTERS[name] / (CHARACTERS[name] + ".usda")
    for rest in (False, True):
        stage = Usd.Stage.CreateNew(str(out / ("rest.usda" if rest else "shot.usda")))
        stage.SetStartTimeCode(start)
        stage.SetEndTimeCode(end)
        stage.SetTimeCodesPerSecond(entry.timeCodesPerSecond)
        UsdGeom.SetStageMetersPerUnit(stage, 0.01)
        UsdGeom.SetStageUpAxis(stage, "Y")
        root = UsdSkel.Root.Define(stage, "/root")
        prim = root.GetPrim()
        stage.SetDefaultPrim(prim)
        prim.GetReferences().SetReferences([Sdf.Reference(str(cache)), Sdf.Reference(str(asset))])
        prim.GetVariantSets().SetSelection("geocache", "animbase_skeleton")
        prim.GetVariantSets().SetSelection("skeleton", "on")
        skeleton = UsdSkel.Skeleton.Get(stage, SKEL)
        if rest:
            # The authored animation default is the first shot pose, not rest.
            stage.OverridePrim("/root/RIG/Animation").SetActive(False)
            UsdSkel.BindingAPI(skeleton).GetAnimationSourceRel().SetTargets([])
        sk = UsdSkel.Cache()
        sk.Populate(root, Usd.PrimDefaultPredicate)
        q = sk.GetSkelQuery(skeleton)
        if not rest:
            keys = q.GetAnimQuery().GetJointTransformTimeSamples()
            shot = times(start, end)
            samples = list(dict.fromkeys(shot + times(keys[0], keys[-1])))
            joints = [str(j) for j in q.GetJointOrder()]
            parents = list(q.GetTopology().GetParentIndices())
            data = dict(shot=shot, samples=samples, joints=joints, parents=parents, poses={})
            for t in ["rest", "default", *samples]:
                tc = Usd.TimeCode.Default() if isinstance(t, str) else t
                matrices = q.ComputeJointWorldTransforms(UsdGeom.XformCache(tc), t == "rest")
                data["poses"][str(t)] = [[v for row in m for v in row] for m in matrices]
            # Blender's armature importer rejects negative determinants.
            # Export original channels, not composed joint matrices, for its
            # separate object hierarchy evaluation.
            anim = stage.GetPrimAtPath("/root/RIG/Animation")
            order = list(anim.GetAttribute("joints").Get())
            channels = {}
            for t in samples:
                tr, rot, scale = [
                    anim.GetAttribute(attr).Get(t)
                    for attr in ("translations", "rotations", "scales")
                ]
                channels[str(t)] = [
                    [list(tr[i]), [rot[i].GetReal(), *rot[i].GetImaginary()], list(scale[i])]
                    for i in map(order.index, joints)
                ]
            rest_local = [
                [[x for x in row] for row in m] for m in skeleton.GetRestTransformsAttr().Get()
            ]
            (out / "channels.json").write_text(
                json.dumps(dict(parents=parents, rest=rest_local, channels=channels))
            )
            (out / "reference.json").write_text(json.dumps(data))
        # The same camera for all four shot poses. Fit rest independently.
        bounds = Gf.Range3d()
        bindings = sk.ComputeSkelBindings(root, Usd.PrimDefaultPredicate)
        for t in [start] if rest else shot:
            matrices = q.ComputeSkinningTransforms(t)
            for target in bindings[0].GetSkinningTargets():
                pts = target.GetPrim().GetAttribute("points").Get(t)
                if not pts:
                    continue
                if not target.ComputeSkinnedPoints(matrices, pts, t):
                    raise ValueError(str(target.GetPrim().GetPath()))
                for point in UsdGeom.PointBased.ComputeExtent(pts):
                    bounds.UnionWith(Gf.Vec3d(point))
        if bounds.IsEmpty():
            raise ValueError("no posed bounds")
        center = bounds.GetMidpoint()
        radius = bounds.GetSize().GetLength() / 2
        direction = Gf.Vec3d(0.55 if rest else -0.36, 0.21, 1).GetNormalized()
        view = Gf.Matrix4d().SetLookAt(center + direction, center, Gf.Vec3d(0, 1, 0))
        dist = max(
            1 + z + 1.12 * max(abs(x) * 50 / 18, abs(y) * 50 / 13.5)
            for x, y, z in (view.Transform(bounds.GetCorner(i)) for i in range(8))
        )
        view.SetLookAt(center + direction * dist, center, Gf.Vec3d(0, 1, 0))
        cam = UsdGeom.Camera.Define(stage, "/ReviewCamera")
        cam.AddTransformOp().Set(view.GetInverse())
        cam.CreateFocalLengthAttr(50)
        cam.CreateHorizontalApertureAttr(36)
        cam.CreateVerticalApertureAttr(27)
        cam.CreateClippingRangeAttr(Gf.Vec2f(radius * 0.001, dist + 2 * radius))
        stage.GetRootLayer().Save()
        bake(
            stage,
            out / ("rest-sampled.usdc" if rest else "shot-sampled.usdc"),
            [Usd.TimeCode.Default()] if rest else shot,
        )


def pair(out):
    """Reference both rigs without changing the shot's authored placements."""
    from pxr import Usd, UsdGeom, UsdSkel, Gf

    data = json.loads((out.parent / "stoat/reference.json").read_text())
    data.update(joints=[], parents=[], paths=[], poses={t: [] for t in data["poses"]})
    for mode in ("shot", "rest"):
        for baked in (False, True):
            filename = mode + ("-sampled.usdc" if baked else ".usda")
            stage = Usd.Stage.CreateNew(str(out / filename))
            stage.SetStartTimeCode(data["shot"][0])
            stage.SetEndTimeCode(data["shot"][-1])
            UsdGeom.SetStageUpAxis(stage, "Y")
            UsdGeom.SetStageMetersPerUnit(stage, 0.01)
            for name in CHARACTERS:
                root = UsdSkel.Root.Define(stage, "/" + name)
                root.GetPrim().GetReferences().AddReference(
                    str(out.parent / name / filename), "/root"
                )
                if mode == "rest":
                    # Separate the two rest poses, which share an origin.
                    root.AddTranslateOp(opSuffix="review").Set(
                        Gf.Vec3d(-20 if name == "remi" else 20, 0, 0)
                    )
                if baked:
                    continue
                path = SKEL.replace("/root/", "/" + name + "/")
                q = UsdSkel.Cache().GetSkelQuery(UsdSkel.Skeleton.Get(stage, path))
                if mode == "shot":
                    data["paths"].append(path)
                    data["joints"].extend(q.GetJointOrder())
                    data["parents"].extend(q.GetTopology().GetParentIndices())
                for t, pose in data["poses"].items():
                    if (t == "rest") != (mode == "rest"):
                        continue
                    tc = Usd.TimeCode.Default() if t in ("default", "rest") else float(t)
                    pose.extend(
                        [x for row in m for x in row]
                        for m in q.ComputeJointWorldTransforms(UsdGeom.XformCache(tc), t == "rest")
                    )
            camera = UsdGeom.Camera.Define(stage, "/ReviewCamera")
            camera.GetPrim().GetReferences().AddReference(
                str(out.parent / "stoat" / (mode + ".usda")), "/ReviewCamera"
            )
            camera.CreateFocalLengthAttr().Set(20 if mode == "rest" else 36)
            camera.CreateClippingRangeAttr().Set(Gf.Vec2f(0.01, 1000))
            stage.GetRootLayer().Save()
    (out / "reference.json").write_text(json.dumps(data))


if __name__ == "__main__" and sys.argv[1:2] == ["_reference"]:
    if sys.argv[4] == "pair":
        pair(Path(sys.argv[3]))
    else:
        reference(Path(sys.argv[2]), Path(sys.argv[3]), sys.argv[4])
    sys.exit()


def viewer(binary, out, data):
    from mcp_render_batch import McpClient
    import numpy as np

    actual = {}
    usage = {}
    (out / "config.json").write_text("{}")
    for mode in ["shot", "rest"]:
        start = data["shot"][0]
        client = McpClient(
            [
                str(binary),
                "--core",
                "--headless",
                "--backend",
                "vk",
                "--config",
                str(out / "config.json"),
                "--frames",
                "1000000",
                "--mcp-stdio",
                "--size",
                "640x480",
                "--camera",
                "ReviewCamera",
                "--load-payloads",
                "--no-subdivision-auto",
                "--subdivision-level",
                "0",
                "--time",
                str(start),
                "--no-grid",
                "--no-axes",
                "--no-skeleton",
                str(out / (mode + ".usda")),
            ]
        )
        stop = threading.Event()
        monitor = threading.Thread(
            target=lambda: usage.update({mode: measure(client.proc.pid, stop.wait, client.proc)})
        )
        monitor.start()
        try:
            initial = client.call("timeline", {"op": "get"}, timeout=120)
            print(mode, initial, client.call("skinning"), flush=True)
            if mode == "shot" or "paths" in data:
                samples = data["samples"] if "paths" in data else ["rest", *data["samples"]]
                for t in samples if mode == "shot" else ["rest"]:
                    args = dict(
                        op="pose", path=SKEL, time=start if t == "rest" else t, rest=t == "rest"
                    )
                    joints = []
                    for path in data.get("paths", [SKEL]):
                        args["path"] = path
                        joints.extend(client.call("timeline", args)["joints"])
                    if [j["name"] for j in joints] != data["joints"] or [
                        j["parent"] for j in joints
                    ] != data["parents"]:
                        raise RuntimeError(f"joint topology mismatch at {t}")
                    actual[str(t)] = [j["world"] for j in joints]
                if initial != client.call("timeline", {"op": "get"}):
                    raise RuntimeError("pose query changed playback")
                (out / "viewer.json").write_text(json.dumps(actual))
            for t in data["shot"] if mode == "shot" else ["rest"]:
                if mode == "shot":
                    state = client.call("timeline", dict(op="seek", time=t))
                    if not np.isclose(state["time"], t, rtol=0, atol=1e-4):
                        raise RuntimeError(f"seek to {t} returned {state}")
                time.sleep(0.2)
                client.call("screenshot", dict(path=str(out / f"viewer.{t}.png")))
        finally:
            stop.set()
            monitor.join()
            (out / "memory.json").write_text(json.dumps(usage, indent=2))
            client.close()
            (out / f"viewer-{mode}.log").write_text(client.stderr_text())
    return actual


# Use a temporary hierarchy of empties. Preserve mirrored scales that the
# Blender 5.3 armature importer cannot represent. All axes remain in USD space.
BLENDER_CHECK = """
def check_hierarchy(src, dst):
    import bpy, json
    from mathutils import Matrix
    with open(src) as f:
        data = json.load(f)
    collection = bpy.data.collections.new('Rig transform check')
    objects = []
    try:
        bpy.context.scene.collection.children.link(collection)
        for parent in data['parents']:
            obj = bpy.data.objects.new('Joint check', None)
            collection.objects.link(obj)
            obj.rotation_mode = 'QUATERNION'
            if parent >= 0:
                obj.parent = objects[parent]
            objects.append(obj)
        results = {}
        for t in ['rest', *data['channels']]:
            for i, obj in enumerate(objects):
                if t == 'rest':
                    obj.matrix_basis = Matrix(data['rest'][i]).transposed()
                else:
                    obj.location, obj.rotation_quaternion, obj.scale = data['channels'][t][i]
            bpy.context.view_layer.update()
            results[t] = [[v for row in obj.matrix_world.transposed() for v in row]
                          for obj in objects]
        with open(dst, 'w') as f:
            json.dump(results, f)
    finally:
        for obj in objects:
            bpy.data.objects.remove(obj, do_unlink=True)
        bpy.data.collections.remove(collection)
check_hierarchy(src, dst)
"""


def blender(out, port):
    code = f"src={str(out / 'channels.json')!r}\ndst={str(out / 'blender.json')!r}\n"
    rpc(code + BLENDER_CHECK, port)


def check(out, data, use_blender):
    import numpy as np
    from PIL import Image, ImageDraw

    report = {}
    results = {"viewer": json.loads((out / "viewer.json").read_text())}
    if use_blender:
        results["blender"] = json.loads((out / "blender.json").read_text())
    if data["poses"]["default"] != data["poses"][str(data["shot"][0])]:
        raise RuntimeError("authored animation default differs from shot start")
    passed = True
    for t in ["rest", *data["samples"]]:
        expected = np.array(data["poses"][str(t)]).reshape(-1, 4, 4)
        row = report[str(t)] = {}
        for engine, samples in results.items():
            actual = np.array(samples[str(t)]).reshape(expected.shape)
            delta = np.abs(actual - expected)
            if not np.isfinite(delta).all():
                raise RuntimeError(f"non-finite matrix at {t}")
            row[engine] = dict(
                max_abs=float(delta.max()),
                max_position_cm=float(np.linalg.norm(delta[:, 3, :3], axis=1).max()),
                worst_joint=data["joints"][int(delta.max((1, 2)).argmax())],
            )
            passed &= bool(delta.max() < 1e-4)
    sheet = Image.new("RGB", (1600, 532), (31, 31, 33))
    draw = ImageDraw.Draw(sheet)
    for i, t in enumerate(["rest", *data["shot"]]):
        a = Image.open(out / f"viewer.{t}.png").convert("RGB")
        b = Image.open(out / f"posed.{t}.png")
        va = np.array(a)
        ma = (va != va[0, 0]).any(2)
        mb = np.array(b.getchannel("A")) >= 128
        if ma.sum() < 100 or mb.sum() < 100 or ma.shape != mb.shape:
            raise RuntimeError(f"bad capture at {t}")
        iou = float((ma & mb).sum() / (ma | mb).sum())
        report[str(t)]["iou"] = iou
        passed &= iou >= 0.95
        draw.text((320 * i + 6, 6), f"{out.name}   {t}   IoU {iou:.2%}", fill="white")
        for y, im, label in [(24, a, "lusdview"), (288, b, "OpenUSD skinning / Storm")]:
            thumb = im.resize((320, 240), Image.Resampling.LANCZOS)
            sheet.paste(thumb, (320 * i, y), thumb if y == 288 else None)
            draw.text((320 * i + 6, y + 5), label, fill="white")
    sheet.save(out / "comparison.png")
    (out / "metrics.json").write_text(json.dumps(report, indent=2))
    print(
        out.name,
        len(data["joints"]),
        "joints, max matrix error",
        max(v["viewer"]["max_abs"] for v in report.values()),
        "min IoU",
        min(v.get("iou", 1) for v in report.values()),
    )
    return passed


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("dataset", type=Path)
    cli.add_argument("out", type=Path)
    cli.add_argument("--usd", type=Path, default=ROOT.parent / "OpenUSD/dist")
    cli.add_argument("--viewer", type=Path, default=ROOT / "build_ninja/lusdview")
    cli.add_argument("--blender", action="store_true")
    cli.add_argument("--port", type=int, default=9876)
    args = cli.parse_args()
    os.environ["LUSDVIEW_RENDER_SESSION_MAX_MB"] = "0"
    success = True
    caches = {p.parent.name for p in args.dataset.glob("fragment/geocache/animbase/*/skeleton")}
    if caches != set(CHARACTERS):
        sys.exit(f"Unexpected ALab skeleton inventory: {sorted(caches)}")
    for name in [*CHARACTERS, "pair"]:
        out = args.out.resolve() / name
        out.mkdir(parents=True, exist_ok=False)

        def usd(log, *cmd):
            with (out / log).open("w") as stream:
                subprocess.run(
                    [
                        "bash",
                        "-c",
                        'source "$1/setup.sh" >/dev/null || exit 1; shift; exec python3 "$@"',
                        "usd",
                        str(args.usd.resolve()),
                        *cmd,
                    ],
                    check=True,
                    timeout=300,
                    stdout=stream,
                    stderr=subprocess.STDOUT,
                )

        usd(
            "reference.log",
            str(Path(__file__).resolve()),
            "_reference",
            str(args.dataset.resolve()),
            str(out),
            name,
        )
        data = json.loads((out / "reference.json").read_text())
        viewer(args.viewer.resolve(), out, data)
        use_blender = args.blender and name != "pair"
        if use_blender:
            blender(out, args.port)
        common = [
            str(args.usd.resolve() / "bin/usdrecord"),
            "--camera",
            "/ReviewCamera",
            "--renderer",
            "Storm",
            "--purposes",
            "render",
            "--imageWidth",
            "640",
            "--complexity",
            "low",
        ]
        usd(
            "shot.log",
            *common,
            "--frames",
            ",".join(map(str, data["shot"])),
            str(out / "shot-sampled.usdc"),
            str(out / "posed.####.#.png"),
        )
        usd(
            "rest.log",
            *common,
            "--defaultTime",
            str(out / "rest-sampled.usdc"),
            str(out / "posed.rest.png"),
        )
        success &= check(out, data, use_blender)
    if not success:
        sys.exit("ALab rig parity failed. Inspect metrics.json and comparison.png.")


if __name__ == "__main__":
    main()
