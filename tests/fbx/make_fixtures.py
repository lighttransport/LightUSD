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
"""
import math
import os
import sys

import bpy

OUT = sys.argv[sys.argv.index("--") + 1]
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


textured(True)
textured(False)
multimat()
hierarchy("hierarchy.fbx")
hierarchy("zup.fbx", axis_forward='Y', axis_up='Z', global_scale=0.01,
          apply_unit_scale=True, bake_anim=False)
print("fixtures written to", OUT)
