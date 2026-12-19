# SPDX-License-Identifier: Apache-2.0
"""Generate the FBX importer fixtures (Blender 5.x, headless):

  blender -b --factory-startup --python tests/fbx/make_fixtures.py -- OUTDIR

Writes into OUTDIR (binary FBX 7.4, Blender's exporter, Y-up):
  textured.fbx       a UV-unwrapped cube (UV seams) with an image texture
                     embedded in the file (Video Content) and a vertex color
                     layer
  textured_ref.fbx   the same cube referencing checker.png next to the file
  checker.png        the 4x4 texture
  multimat.fbx       a cube with three materials (per-face material layer)
  hierarchy.fbx      nested objects with XYZ/ZXY/YXZ/ZYX rotation orders,
                     non-uniform scale, a mesh with an object-space offset and
                     an animated (unskinned) child: node transform animation
  zup.fbx            hierarchy's first objects exported with Z-up axes and a
                     unit scale of 0.01 (axis/unit conversion)
  camlights.fbx      a perspective camera aimed at the origin, an orthographic
                     camera, point/sun/spot/area lights (the spot animated)
  takes.fbx          an armature and an unskinned cube, each with two actions
                     (one animation stack per action)
  instances.fbx      one mesh shared by three objects (linked duplicates),
                     two UV sets and two vertex color sets

Names after OUTDIR select fixtures (default: all).
"""
import math
import os
import sys

import bpy
import mathutils

ARGS = sys.argv[sys.argv.index("--") + 1:]
OUT = ARGS[0]
ONLY = set(ARGS[1:])
os.makedirs(OUT, exist_ok=True)


def reset():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    s = bpy.context.scene
    s.render.fps = 24
    s.frame_start, s.frame_end = 1, 12
    return s


def export(name, **kw):
    opts = dict(filepath=os.path.join(OUT, name), use_selection=False,
                bake_anim=True, bake_anim_use_all_actions=False,
                bake_anim_use_nla_strips=False, add_leaf_bones=False)
    opts.update(kw)
    bpy.ops.export_scene.fbx(**opts)


def checker():
    img = bpy.data.images.new("checker", 4, 4, alpha=False)
    px = []
    for y in range(4):
        for x in range(4):
            v = 1.0 if (x + y) % 2 else 0.1
            px += [v, 0.5 * v, 0.2, 1.0]
    img.pixels = px
    img.filepath_raw = os.path.join(OUT, "checker.png")
    img.file_format = 'PNG'
    img.save()
    return img


def textured_material(img):
    mat = bpy.data.materials.new("checker_mat")
    mat.use_nodes = True
    nt = mat.node_tree
    bsdf = nt.nodes["Principled BSDF"]
    tex = nt.nodes.new("ShaderNodeTexImage")
    tex.image = img
    nt.links.new(tex.outputs["Color"], bsdf.inputs["Base Color"])
    bsdf.inputs["Roughness"].default_value = 0.4
    return mat


def textured(embed):
    s = reset()
    img = checker()
    bpy.ops.mesh.primitive_cube_add(size=2)
    ob = bpy.context.object
    ob.name = ob.data.name = "cube"
    ob.data.materials.append(textured_material(img))
    # a vertex color layer (face corner domain)
    attr = ob.data.color_attributes.new("Col", 'FLOAT_COLOR', 'CORNER')
    for i, d in enumerate(attr.data):
        d.color = ((i % 3) / 2.0, (i % 5) / 4.0, 0.25, 1.0)
    export("textured.fbx" if embed else "textured_ref.fbx",
           path_mode='COPY' if embed else 'RELATIVE', embed_textures=embed)


def multimat():
    reset()
    bpy.ops.mesh.primitive_cube_add(size=2)
    ob = bpy.context.object
    ob.name = ob.data.name = "box"
    for name, rgb in (("red", (0.8, 0.1, 0.1)), ("green", (0.1, 0.8, 0.1)),
                      ("blue", (0.1, 0.1, 0.8))):
        m = bpy.data.materials.new(name)
        m.use_nodes = True
        m.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (*rgb, 1)
        m.node_tree.nodes["Principled BSDF"].inputs["Metallic"].default_value = 0.25
        ob.data.materials.append(m)
    for i, p in enumerate(ob.data.polygons):
        p.material_index = i % 3
    export("multimat.fbx")


def hierarchy(name, **kw):
    reset()
    bpy.ops.object.empty_add(location=(1, 2, 3))
    root = bpy.context.object
    root.name = "root"
    root.rotation_mode = 'ZXY'
    root.rotation_euler = (math.radians(30), math.radians(-20), math.radians(45))
    root.scale = (1.0, 2.0, 0.5)
    prev = root
    for i, mode in enumerate(('XYZ', 'YXZ', 'ZYX')):
        bpy.ops.mesh.primitive_cube_add(size=0.5, location=(0, 0, 0))
        ob = bpy.context.object
        ob.name = ob.data.name = "part%d" % i
        ob.parent = prev
        ob.location = (0.5 * (i + 1), -0.25, 0.75)
        ob.rotation_mode = mode
        ob.rotation_euler = (math.radians(10 + 15 * i), math.radians(25), math.radians(-35 + 5 * i))
        ob.scale = (1.0, 1.0 + 0.5 * i, 1.0)
        prev = ob
    # animated, unskinned child
    bpy.ops.mesh.primitive_cube_add(size=0.3)
    spin = bpy.context.object
    spin.name = spin.data.name = "spinner"
    spin.parent = root
    for frame, deg, x in ((1, 0, 0.0), (6, 90, 1.0), (12, 180, 0.0)):
        spin.rotation_euler = (0, 0, math.radians(deg))
        spin.location = (x, 0, 0)
        spin.keyframe_insert("rotation_euler", frame=frame)
        spin.keyframe_insert("location", frame=frame)
    export(name, **kw)


def aim(ob, target):
    d = mathutils.Vector(target) - ob.location
    ob.rotation_euler = d.to_track_quat('-Z', 'Y').to_euler()


def camlights():
    reset()
    bpy.ops.object.camera_add(location=(4, -3, 2))
    cam = bpy.context.object
    cam.name = "persp"
    cam.data.lens = 35
    cam.data.sensor_fit = 'HORIZONTAL'
    cam.data.sensor_width = 36
    cam.data.clip_start, cam.data.clip_end = 0.5, 250
    aim(cam, (0, 0, 0))
    bpy.ops.object.camera_add(location=(0, 0, 10))
    ortho = bpy.context.object
    ortho.name = "top"
    ortho.data.type = 'ORTHO'
    ortho.data.ortho_scale = 8
    for name, kind, loc, energy, color in (
            ("bulb", 'POINT', (2, 2, 3), 1000, (1, 0.5, 0.25)),
            ("sun", 'SUN', (0, 0, 5), 3, (1, 1, 1)),
            ("spot", 'SPOT', (-3, 0, 4), 500, (0.5, 0.5, 1)),
            ("panel", 'AREA', (0, 3, 3), 200, (1, 1, 1))):
        bpy.ops.object.light_add(type=kind, location=loc)
        ob = bpy.context.object
        ob.name = name
        ob.data.energy = energy
        ob.data.color = color
        aim(ob, (0, 0, 0))
        if kind == 'SPOT':
            ob.data.spot_size = math.radians(60)
            ob.data.spot_blend = 0.25
            for frame, x in ((1, -3), (12, 3)):
                ob.location.x = x
                ob.keyframe_insert("location", frame=frame)
            aim(ob, (0, 0, 0))
    export("camlights.fbx", object_types={'CAMERA', 'LIGHT'})


def takes():
    reset()
    bpy.ops.object.armature_add(location=(0, 0, 0))
    arm = bpy.context.object
    arm.name = "rig"
    bpy.ops.mesh.primitive_cube_add(size=1, location=(3, 0, 0))
    cube = bpy.context.object
    cube.name = cube.data.name = "mover"
    for ob, path, frames in ((arm, 'pose.bones["Bone"].rotation_euler', None),
                             (cube, "location", None)):
        for act_name, amount in (("walk", 1.0), ("jump", 2.0)):
            ob.animation_data_create()
            act = bpy.data.actions.new("%s_%s" % (ob.name, act_name))
            ob.animation_data.action = act
            for frame, v in ((1, 0.0), (12, amount)):
                if ob is arm:
                    pb = arm.pose.bones["Bone"]
                    pb.rotation_mode = 'XYZ'
                    pb.rotation_euler = (v, 0, 0)
                    pb.keyframe_insert("rotation_euler", frame=frame)
                else:
                    ob.location = (3, 0, v)
                    ob.keyframe_insert("location", frame=frame)
            act.use_fake_user = True
        ob.animation_data.action = None
    export("takes.fbx", bake_anim_use_all_actions=True)


def instances():
    reset()
    bpy.ops.mesh.primitive_plane_add(size=1)
    base = bpy.context.object
    base.name = base.data.name = "tile"
    me = base.data
    me.uv_layers.new(name="second")
    for i, d in enumerate(me.uv_layers["second"].data):
        d.uv = (0.5 * d.uv[0], 0.5 * d.uv[1] + 0.5)
    for name, rgba in (("Col", (1, 0, 0, 1)), ("Tint", (0, 0, 1, 0.5))):
        attr = me.color_attributes.new(name, 'FLOAT_COLOR', 'CORNER')
        for d in attr.data:
            d.color = rgba
    for i, loc in enumerate(((2, 0, 0), (0, 2, 0))):
        dup = base.copy()  # shares the mesh datablock
        dup.name = "tile_copy%d" % i
        dup.location = loc
        dup.rotation_euler = (0, 0, math.radians(30 * (i + 1)))
        bpy.context.collection.objects.link(dup)
    export("instances.fbx")


def want(name):
    return not ONLY or name in ONLY


if want("textured"):
    textured(True)
    textured(False)
if want("multimat"):
    multimat()
if want("hierarchy"):
    hierarchy("hierarchy.fbx")
    hierarchy("zup.fbx", axis_forward='Y', axis_up='Z', global_scale=0.01,
              apply_unit_scale=True, bake_anim=False)
if want("camlights"):
    camlights()
if want("takes"):
    takes()
if want("instances"):
    instances()
print("fixtures written to", OUT)
