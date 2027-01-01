#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Linux local comparison of composed USD scenes. See doc/testing-cpp.md."""

import argparse
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
WIDTH, HEIGHT = 960, 720
sys.path.insert(0, str(ROOT / "tools/view_control"))
from comparison_utils import blender, measure, over_budget


def frame(source, directory, yaw, pitch):
    # Run in the reference build's Python environment, independent of the host pxr.
    from pxr import Usd, UsdGeom, Gf

    stage = Usd.Stage.Open(str(source))
    axis = UsdGeom.GetStageUpAxis(stage)
    up = Gf.Vec3d(0, 0, 1) if axis == "Z" else Gf.Vec3d(0, 1, 0)
    cache = UsdGeom.BBoxCache(Usd.TimeCode(1), ["default", "render"])
    box = cache.ComputeWorldBound(stage.GetPseudoRoot()).ComputeAlignedBox()
    if box.IsEmpty():
        raise ValueError("empty bounds")
    target = box.GetMidpoint()
    direction = Gf.Vec3d(
        math.sin(yaw) * math.cos(pitch), math.sin(pitch), math.cos(yaw) * math.cos(pitch)
    )
    if axis == "Z":
        direction = Gf.Vec3d(direction[0], -direction[2], direction[1])
    radius = box.GetSize().GetLength() / 2
    view = Gf.Matrix4d().SetLookAt(target + direction, target, up)
    # Fit all eight corners with a ten percent margin.
    distance = 0
    for i in range(8):
        x, y, z = view.Transform(box.GetCorner(i))
        distance = max(distance, 1 + z + 1.1 * max(abs(x) * 50 / 18, abs(y) * 50 / 13.5))
    view.SetLookAt(target + distance * direction, target, up)
    if stage.GetPrimAtPath("/ReviewCamera"):
        raise ValueError("reserved camera path already exists")
    wrapper = directory / "review.usda"
    if wrapper.exists():
        raise FileExistsError(wrapper)
    shot = Usd.Stage.CreateNew(str(wrapper))
    shot.GetRootLayer().subLayerPaths = [str(source)]
    UsdGeom.SetStageUpAxis(shot, axis)
    UsdGeom.SetStageMetersPerUnit(shot, UsdGeom.GetStageMetersPerUnit(stage))
    cam = UsdGeom.Camera.Define(shot, "/ReviewCamera")
    cam.AddTransformOp().Set(view.GetInverse())
    cam.CreateFocalLengthAttr(50)
    cam.CreateHorizontalApertureAttr(36)
    cam.CreateVerticalApertureAttr(27)
    cam.CreateClippingRangeAttr(Gf.Vec2f(radius * 0.001, distance + 2 * radius))
    shot.GetRootLayer().Save()
    prims = list(Usd.PrimRange.Stage(stage, Usd.TraverseInstanceProxies()))
    meta = dict(
        version=Usd.GetVersion(),
        source=str(source),
        up_axis=axis,
        bounds=str(box),
        layers=len(stage.GetUsedLayers()),
        meshes=sum(p.IsA(UsdGeom.Mesh) for p in prims),
        instancers=sum(p.IsA(UsdGeom.PointInstancer) for p in prims),
        camera=str(view.GetInverse()),
    )
    (directory / "stage.json").write_text(json.dumps(meta, indent=2))


BLENDER = """
import bpy
def compare():
    window = bpy.context.window
    old = window.scene
    existing = set(bpy.data.user_map())
    scene = bpy.data.scenes.new('USD comparison')
    try:
        window.scene = scene
        result = bpy.ops.wm.usd_import(filepath=source, import_subdivision=False,
            import_proxy=False, import_render=True, import_guide=False,
            import_visible_only=True, mtl_name_collision_mode='MAKE_UNIQUE',
            import_textures_mode='IMPORT_NONE',
            apply_unit_conversion_scale=False, import_lights=False)
        if 'FINISHED' not in result:
            raise RuntimeError(result)
        scene.camera = next(o for o in scene.objects if o.type == 'CAMERA'
                            and o.name.startswith('ReviewCamera'))
        scene.frame_set(1)
        r = scene.render
        r.engine = 'BLENDER_WORKBENCH'
        r.resolution_x, r.resolution_y, r.resolution_percentage = 960, 720, 100
        r.image_settings.file_format = 'PNG'
        r.image_settings.color_mode = 'RGBA'
        r.film_transparent = True
        r.filepath = output
        scene.display.shading.color_type = 'TEXTURE'
        scene.display.shading.light = 'STUDIO'
        scene.view_settings.view_transform = 'Standard'
        bpy.ops.render.render(write_still=True, scene=scene.name)
        print(bpy.app.version_string, sum(o.type == 'MESH' for o in scene.objects), 'mesh objects')
    finally:
        window.scene = old
        bpy.data.scenes.remove(scene)
        # Only clean up imported objects and their newly created dependencies.
        added = set(bpy.data.user_map()) - existing
        for kind in ('Object','Collection','Mesh','Camera','Curve','Material','Image'):
            items = [o for o in added if o.bl_rna.identifier == kind and
                     (o.users == 0 or kind in ('Object','Collection')) and
                     not (kind == 'Image' and o.type == 'RENDER_RESULT')]
            if items:
                added.difference_update(items)
                bpy.data.batch_remove(ids=items)
compare()
"""


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("scene", type=Path)
    p.add_argument("out", type=Path)
    p.add_argument("--usd", type=Path, default=ROOT.parent / "OpenUSD/dist")
    p.add_argument("--viewer", type=Path, default=ROOT / "build_ninja/lusdview")
    p.add_argument("--port", type=int, default=9876)
    p.add_argument("--yaw", type=float, default=28)
    p.add_argument("--pitch", type=float, default=17)
    p.add_argument("--blender", action="store_true")
    p.add_argument("--usdview", action="store_true")
    p.add_argument(
        "--with-render-session",
        action="store_true",
        help="Also prepare the interactive reload cache during capture",
    )
    p.add_argument("--min-iou", type=float, default=0.95)
    args = p.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    source = args.scene.resolve(strict=True)
    stage = str(out / "review.usda")
    timings = {}

    def save(name, result):
        timings[name] = result
        (out / "resources.json").write_text(json.dumps(timings, indent=2))
        print(name, result, flush=True)

    def run(name, cmd, usd=False):
        if usd:
            cmd = [
                "bash",
                "-c",
                'source "$1/setup.sh" >/dev/null || exit 1; shift; exec python3 "$@"',
                "usd",
                str(args.usd.resolve()),
                *cmd,
            ]
        env = os.environ.copy()
        if name == "lusdview" and not args.with_render_session:
            # Static comparisons do not need a second conversion for live reload.
            env["LUSDVIEW_RENDER_SESSION_MAX_MB"] = "0"
        with (out / (name + ".log")).open("w") as log:
            with subprocess.Popen(cmd, env=env, stdout=log, stderr=subprocess.STDOUT) as proc:
                deadline = time.monotonic() + 300

                def done(delay):
                    if time.monotonic() > deadline:
                        proc.kill()
                        raise TimeoutError(name)
                    try:
                        proc.wait(timeout=delay)
                        return True
                    except subprocess.TimeoutExpired:
                        return False

                stats = measure(proc.pid, done, child=proc)
                save(name, stats)
                if over_budget(stats["rss_MiB"], stats["vram_MiB"]):
                    sys.exit(f"{name} exceeded the comparison budget. See resources.json")
                if proc.returncode:
                    raise RuntimeError(f"{name} failed ({proc.returncode}), see {log.name}")

    run(
        "compose",
        [
            str(Path(__file__).resolve()),
            "_frame",
            str(source),
            str(out),
            str(math.radians(args.yaw)),
            str(math.radians(args.pitch)),
        ],
        True,
    )
    tools = args.usd.resolve() / "bin"
    camera = ["--camera", "/ReviewCamera", "--renderer", "Storm"]
    if args.usdview:
        run(
            "usdview",
            [str(tools / "usdview"), "--defaultsettings", "--quitAfterStartup", *camera, stage],
            True,
        )
    run(
        "storm",
        [
            str(tools / "usdrecord"),
            *camera,
            "--frames",
            "1",
            "--purposes",
            "render",
            "--imageWidth",
            str(WIDTH),
            "--complexity",
            "low",
            stage,
            str(out / "storm.#.png"),
        ],
        True,
    )
    (out / "storm.1.png").rename(out / "storm.png")
    (out / "config.json").write_text("{}")
    run(
        "lusdview",
        [
            str(args.viewer.resolve()),
            "--headless",
            "--backend",
            "vk",
            "--core",
            "--config",
            str(out / "config.json"),
            "--load-payloads",
            "--camera",
            "ReviewCamera",
            "--size",
            f"{WIDTH}x{HEIGHT}",
            "--no-grid",
            "--no-axes",
            "--no-skeleton",
            "--time",
            "1",
            "--no-subdivision-auto",
            "--subdivision-level",
            "0",
            "--frames",
            "3",
            "--mode-sweep",
            "shaded,normals",
            "--screenshot",
            str(out / "{mode}.ppm"),
            stage,
        ],
    )
    if args.blender:
        from concurrent.futures import ThreadPoolExecutor

        pid = int(blender("import os; print(os.getpid())", args.port))
        code = f"source={stage!r}\noutput={str(out / 'blender.png')!r}\n" + BLENDER
        with ThreadPoolExecutor(1) as pool:
            task = pool.submit(blender, code, args.port)
            event = threading.Event()
            task.add_done_callback(lambda _: event.set())
            save("blender", measure(pid, event.wait))
            (out / "blender.log").write_text(task.result())
    overlap = compare(out, args.blender)
    for name, stats in timings.items():
        if over_budget(stats["rss_MiB"], stats["vram_MiB"]):
            sys.exit(f"{name} exceeded the per-process comparison budget")
    if overlap < args.min_iou:
        sys.exit("Silhouette overlap below threshold. Inspect comparison.png")


if __name__ == "__main__" and sys.argv[1:2] == ["_frame"]:
    frame(Path(sys.argv[2]), Path(sys.argv[3]), *map(float, sys.argv[4:]))
    sys.exit()


def compare(out, use_blender):
    import numpy as np
    from PIL import Image, ImageDraw

    names = ["lusdview", "storm"] + (["blender"] if use_blender else [])
    images, masks = {}, {}
    for name in names:
        path = out / ("shaded.ppm" if name == "lusdview" else name + ".png")
        im = Image.open(path)
        if im.size != (WIDTH, HEIGHT):
            raise ValueError(f"unexpected dimensions: {path} {im.size}")
        if name == "lusdview":
            normals = np.array(Image.open(out / "normals.ppm"))
            # The normal pass writes the viewer's clear color outside the scene.
            # Require an empty corner so a cropped camera cannot silently pass.
            if not np.array_equal(normals[0, 0], [31, 31, 33]):
                raise ValueError("unexpected clear color or cropped camera")
            mask = (normals != normals[0, 0]).any(axis=2)
        else:
            mask = np.array(im.getchannel("A")) >= 128
        if mask.sum() < 100 or mask.all():
            raise ValueError(f"missing foreground or background: {path}")
        images[name] = np.array(im.convert("RGB"))
        masks[name] = mask
        Image.fromarray(mask).save(out / (name + "-mask.png"))

    # Expanding by a 3x3 neighborhood is diagnostic only. Keep exact IoU
    # for the regression gate, even for highly detailed silhouettes.
    def expand(mask):
        padded = np.pad(mask, 1)
        return np.logical_or.reduce(
            [padded[y : y + HEIGHT, x : x + WIDTH] for y in range(3) for x in range(3)]
        )

    expanded = {name: expand(mask) for name, mask in masks.items()}
    panel = Image.new("RGB", (480 * len(names), 2 * 390), (28, 30, 35))
    draw = ImageDraw.Draw(panel)

    def cell(col, row, title, pixels):
        x, y = 480 * col, 390 * row
        draw.text((x + 10, y + 7), title, fill="white")
        panel.paste(
            Image.fromarray(pixels).resize((480, 360), Image.Resampling.LANCZOS), (x, y + 27)
        )

    report = {}
    for i, name in enumerate(names):
        rgb = images[name].copy()
        rgb[~masks[name]] = (31, 31, 33)
        cell(i, 0, name, rgb)
        if i == 0:
            cell(0, 1, "Vulkan normals", normals)
            continue
        a, b = masks["lusdview"], masks[name]
        both = a & b
        if not both.any():
            raise ValueError("no common foreground")
        delta = np.abs(images["lusdview"].astype(int) - images[name])
        iou = float(both.sum() / (a | b).sum())
        report[name] = dict(
            iou=iou,
            viewer_only=int((a & ~b).sum()),
            reference_only=int((b & ~a).sum()),
            viewer_only_beyond_1px=int((a & ~expanded[name]).sum()),
            reference_only_beyond_1px=int((b & ~expanded["lusdview"]).sum()),
            common_rgb_mae_255=round(float(delta[both].mean()), 3),
        )
        diff = np.zeros_like(rgb)
        diff[both] = (77, 81, 89)
        diff[a & ~b] = (255, 81, 53)
        diff[b & ~a] = (25, 231, 255)
        Image.fromarray(diff).save(out / (name + "-diff.png"))
        delta[~both] = 0
        Image.fromarray(delta.astype("uint8")).save(out / (name + "-rgb-diff.png"))
        cell(i, 1, f"{name} IoU {iou:.2%}   red = viewer only, cyan = reference only", diff)
    if use_blender:
        a, b, c = (masks[n] for n in names)
        consensus = np.zeros_like(images["lusdview"])
        consensus[a & b & c] = (80, 88, 101)
        consensus[b ^ c] = (229, 180, 65)
        consensus[a & ~b & ~c] = (255, 81, 53)
        consensus[~a & b & c] = (25, 231, 255)
        Image.fromarray(consensus).save(out / "consensus.png")
        agreement = dict(
            missing=int((b & c & ~a).sum()),
            extra=int((a & ~b & ~c).sum()),
            missing_beyond_1px=int((b & c & ~expanded["lusdview"]).sum()),
            extra_beyond_1px=int((a & ~expanded["storm"] & ~expanded["blender"]).sum()),
        )
        (out / "consensus.json").write_text(json.dumps(agreement, indent=2))
    panel.save(out / "comparison.png")
    (out / "metrics.json").write_text(json.dumps(report, indent=2))
    print(report)
    return min(r["iou"] for r in report.values())


if __name__ == "__main__":
    main()
