# SPDX-License-Identifier: Apache-2.0
"""Run inside a disposable Blender process with factory preferences."""

import json
import math
from pathlib import Path
import sys

import bpy
from mathutils import Matrix


def import_reference(directory, state):
    display = state["display"]
    result = bpy.ops.wm.usd_import(
        filepath=str(directory / "posed.usdc"),
        property_import_mode="USER",
        mtl_name_collision_mode="MAKE_UNIQUE",
        import_subdivision=False,
        import_proxy=display["proxy"],
        import_render=display["render"],
        import_guide=display["guide"],
        import_visible_only=True,
        import_skeletons=False,
        import_cameras=False,
        import_textures_mode="IMPORT_NONE",
        apply_unit_conversion_scale=False,
    )
    if "FINISHED" not in result:
        raise RuntimeError("Blender USD import failed")


def set_camera(scene, state, info):
    t = state["timeline"]["time"]
    scene.frame_set(math.floor(t), subframe=t - math.floor(t))
    c = state["camera"]
    if not scene.camera:
        camera = bpy.data.cameras.new("Reference")
        obj = bpy.data.objects.new(camera.name, camera)
        scene.collection.objects.link(obj)
        scene.camera = obj
    obj = scene.camera
    camera = obj.data
    matrix = Matrix([c["transform"][i : i + 4] for i in range(0, 16, 4)]).transposed()
    if info["up"] == "Y":
        matrix = Matrix.Rotation(math.pi / 2, 4, "X") @ matrix
    obj.matrix_world = matrix
    camera.sensor_fit = "VERTICAL"
    camera.sensor_height = 36
    camera.type = "ORTHO" if c["projection"] == "orthographic" else "PERSP"
    camera.ortho_scale = c["ortho_height"]
    camera.lens = 18 / math.tan(math.radians(c["fov_y"]) / 2)
    camera.shift_x = c["shift"][0] * c["aspect"] / 2
    camera.shift_y = c["shift"][1] / 2
    camera.clip_start, camera.clip_end = c["near"], c["far"]
    r = scene.render
    r.resolution_x, r.resolution_y = state["size"]
    r.resolution_percentage = 100


def capture(directory):
    state = json.loads((directory / "state.json").read_text())
    info = json.loads((directory / "prepared.json").read_text())
    for old in list(bpy.data.objects):
        bpy.data.objects.remove(old, do_unlink=True)
    scene = bpy.context.scene
    import_reference(directory, state)
    set_camera(scene, state, info)
    obj = scene.camera
    r = scene.render
    c = state["camera"]
    r.image_settings.file_format = "PNG"
    r.image_settings.color_depth = "8"
    r.filepath = str(directory / "reference.png")
    scene.view_settings.view_transform = "Standard"
    scene.view_settings.exposure = c["exposure"]
    if state["reference"] == "Blender viewport":
        r.engine = "BLENDER_WORKBENCH"
        scene.display.shading.color_type = "TEXTURE"
        scene.display.shading.light = "STUDIO"
        result = bpy.ops.render.opengl(write_still=True, view_context=False)
    else:
        r.engine = "CYCLES"
        scene.cycles.samples = 8
        scene.cycles.use_denoising = True
        if not scene.world:
            scene.world = bpy.data.worlds.new("Reference sky")
        if not any(o.type == "LIGHT" for o in scene.objects) and not scene.world.use_nodes:
            scene.world.color = (0.8, 0.8, 0.8)
        result = bpy.ops.render.render(write_still=True)
    if "FINISHED" not in result:
        raise RuntimeError(str(result))
    (directory / "blender.json").write_text(
        json.dumps(
            dict(
                camera=[list(row) for row in obj.matrix_world],
                time=scene.frame_current_final,
                version=bpy.app.version_string,
                engine=r.engine,
                meshes=sum(o.type == "MESH" for o in scene.objects),
            )
        )
    )


if __name__ == "__main__":
    capture(Path(sys.argv[-1]))
    if not bpy.app.background:
        bpy.ops.wm.quit_blender()
