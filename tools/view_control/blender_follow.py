# SPDX-License-Identifier: Apache-2.0
"""Executed on Blender's main thread by its local MCP add-on."""

import json
from pathlib import Path
import runpy

import bpy
from pxr import Usd

HERE = Path(__file__).resolve().parent
KEY = "lusdview.reference.follow"


def stop(link):
    window = link["window"]
    scene = link["scene"]
    if window.scene == scene:
        window.scene = link["previous"]
        for space, perspective, camera in link["views"]:
            try:
                space.camera = camera
                space.region_3d.view_perspective = perspective
            except ReferenceError:
                pass
    # Keep any user-created objects or other scenes untouched. Remove only
    # resources created by this import that are no longer used elsewhere.
    bpy.data.scenes.remove(scene)
    for kind in ("Collection", "Object", "Mesh", "Camera", "Curve", "Material", "Image"):
        for item in link["created"]:
            try:
                if item.bl_rna.identifier == kind and item.users == 0:
                    bpy.data.batch_remove(ids=[item])
            except ReferenceError:
                pass


def start(directory, owner, state):
    window = bpy.context.window
    if not window or bpy.context.mode != "OBJECT":
        raise RuntimeError("Blender needs a window in Object mode")
    helper = runpy.run_path(str(HERE / "reference_blender.py"))
    pose = runpy.run_path(str(HERE / "reference_stage.py"))["skinned_points"]
    previous = window.scene
    views = [
        (a.spaces.active, a.spaces.active.region_3d.view_perspective, a.spaces.active.camera)
        for a in window.screen.areas
        if a.type == "VIEW_3D"
    ]
    before = set(bpy.data.user_map())
    scene = bpy.data.scenes.new("lusdview · live review")
    link = dict(
        owner=owner,
        scene=scene,
        previous=previous,
        window=window,
        views=views,
        info=json.loads((directory / "prepared.json").read_text()),
        stage=Usd.Stage.Open(str(directory / "scene.usda")),
        pose=pose,
        camera=helper["set_camera"],
        created=[],
        time=state["timeline"]["time"],
    )
    try:
        window.scene = scene
        helper["import_reference"](directory, state)
        link["camera"](scene, state, link["info"])
        scene.frame_start = int(state["timeline"]["start"])
        scene.frame_end = int(state["timeline"]["end"])
        link["meshes"] = {
            o.data["lusd_source"]: o.data
            for o in scene.objects
            if o.type == "MESH" and "lusd_source" in o.data
        }
        if link["info"]["posed"] and not link["meshes"]:
            raise RuntimeError("Blender did not import skinned mesh path tags")
        for space, _, _ in views:
            space.camera = scene.camera
            space.region_3d.view_perspective = "CAMERA"
        link["created"] = list(set(bpy.data.user_map()) - before - {scene})
        return link
    except Exception:
        link["created"] = list(set(bpy.data.user_map()) - before - {scene})
        stop(link)
        raise


def dispatch(owner, action, state=None, directory=None):
    namespace = bpy.app.driver_namespace
    link = namespace.get(KEY)
    if link and link["owner"] != owner:
        raise RuntimeError("Another controller owns the Blender review scene")
    if action == "stop":
        if link:
            stop(link)
            del namespace[KEY]
        return {"following": False}
    if action == "start":
        if link:
            raise RuntimeError("Blender follow already active")
        link = start(Path(directory), owner, state)
        namespace[KEY] = link
    if not link or link["window"].scene != link["scene"]:
        raise RuntimeError("Blender review scene is no longer active")
    scene = link["scene"]
    t = state["timeline"]["time"]
    updated = 0
    if action == "update":
        link["camera"](scene, state, link["info"])
        if link["time"] != t and link["meshes"]:
            for prim, points in link["pose"](link["stage"], t):
                mesh = link["meshes"].get(str(prim.GetPath()))
                if mesh is None:
                    continue
                if len(points) != len(mesh.vertices):
                    raise RuntimeError("Topology changed: " + str(prim.GetPath()))
                mesh.vertices.foreach_set("co", memoryview(points).cast("B").cast("f"))
                mesh.update()
                updated += 1
            link["time"] = t
    bpy.context.view_layer.update()
    for area in link["window"].screen.areas:
        if area.type == "VIEW_3D":
            area.tag_redraw()
    return dict(
        following=True,
        scene=scene.name,
        time=scene.frame_current_final,
        meshes=len(link["meshes"]),
        updated=updated,
        camera=[list(row) for row in scene.camera.matrix_world],
    )
