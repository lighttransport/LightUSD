#!/usr/bin/env python3
"""Import a USD stage in Blender and save a reproducible Cycles setup.

Run with blender --background --factory-startup --python this_file --
    INPUT.usd OUTPUT.blend [SAMPLES]
The setup preserves imported cameras and lights; it adds a camera or light
only when none were imported. The generated blend is a local artifact.
"""
import json
import math
import os
from pathlib import Path
import sys

import bpy
from mathutils import Vector


def main():
    args = sys.argv[sys.argv.index("--") + 1:]
    if len(args) not in (2, 3):
        raise ValueError("expected INPUT.usd OUTPUT.blend [SAMPLES]")
    source, output = (Path(item).resolve() for item in args[:2])
    parts = source.parts
    if ("McUsd" in parts or "BrainStem" in parts or
            ("ColorSpaceTests" in parts and
             ("MaterialX" in parts or "UsdPreviewSurface" in parts))):
        raise ValueError("scene is excluded: McUsd, unclear permissions, or a no-derivatives license")
    samples = int(args[2]) if len(args) == 3 else 64
    if samples <= 0:
        raise ValueError("samples must be positive")
    bpy.ops.wm.read_factory_settings(use_empty=True)
    result = bpy.ops.wm.usd_import(filepath=str(source), import_cameras=True,
                                   import_lights=True, import_materials=True,
                                   import_usd_preview=True, import_render=True,
                                   import_proxy=False, create_world_material=True)
    if "FINISHED" not in result:
        raise RuntimeError(f"USD import failed: {result}")
    scene = bpy.context.scene
    meshes = [obj for obj in scene.objects if obj.type == "MESH"]
    cameras = [obj for obj in scene.objects if obj.type == "CAMERA"]
    lights = [obj for obj in scene.objects if obj.type == "LIGHT"]
    if not meshes:
        raise RuntimeError("USD import produced no meshes; this may be a component layer")
    points = [obj.matrix_world @ Vector(corner) for obj in meshes for corner in obj.bound_box]
    lo = Vector(tuple(min(p[i] for p in points) for i in range(3)))
    hi = Vector(tuple(max(p[i] for p in points) for i in range(3)))
    center = (lo + hi) * 0.5
    radius = max((hi - lo).length * 0.5, 0.01)
    notes = ["Imported USD Preview Surface; MaterialX and unsupported USD features may differ"]
    if cameras:
        scene.camera = cameras[0]
    else:
        data = bpy.data.cameras.new("LightUSD comparison camera")
        camera = bpy.data.objects.new(data.name, data)
        scene.collection.objects.link(camera)
        camera.location = center + Vector((1.3, -2.2, 1.2)).normalized() * radius * 3.2
        camera.rotation_euler = (center - camera.location).to_track_quat('-Z', 'Y').to_euler()
        data.clip_start = max(radius * 0.001, 0.00001)
        data.clip_end = max(radius * 100, 100)
        scene.camera = camera
        notes.append("Added an automatically framed camera")
    if not lights:
        data = bpy.data.lights.new("LightUSD comparison light", "SUN")
        data.energy = 2
        light = bpy.data.objects.new(data.name, data)
        scene.collection.objects.link(light)
        light.rotation_euler = (math.radians(25), math.radians(-35), math.radians(-25))
        notes.append("Added a comparison sun")
    scene.render.engine = "CYCLES"
    scene.cycles.samples = samples
    scene.render.resolution_x = scene.render.resolution_y = 640
    scene.render.resolution_percentage = 100
    output.parent.mkdir(parents=True, exist_ok=True)
    if os.environ.get("LIGHTUSD_BLENDER_PROBE") != "1":
        bpy.ops.wm.save_as_mainfile(filepath=str(output))
    report = {"source": str(source), "blender": bpy.app.version_string,
              "mesh_count": len(meshes), "imported_camera_count": len(cameras),
              "imported_light_count": len(lights), "notes": notes}
    output.with_suffix(".json").write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
