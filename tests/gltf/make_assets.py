# SPDX-License-Identifier: Apache-2.0
"""Generate the glTF importer test assets (Blender 5.x, headless):

  blender -b --factory-startup --python tests/gltf/make_assets.py -- OUTDIR

Writes into OUTDIR (all tiny; Blender's glTF exporter, Y-up):
  tex_cube.glb              textured cube, image embedded in the BIN chunk
  tex_cube.gltf/.bin, checker.png
                            the same cube with an external buffer and image
  multi_mat.glb             one mesh with two materials (two primitives):
                            "red" (metallic/roughness factors, emission with
                            KHR_materials_emissive_strength) and "glass"
                            (alpha BLEND, double-sided)
  hierarchy.glb             base (empty) -> arm (cube) -> tip (cube), with
                            translation/rotation/scale, an animated base
                            location, a perspective camera and a point light
  rig.glb                   a 3-joint chain skinning a column, action "bend"
  rig_ref.txt               rig.glb's deformed column in world space (Y-up)
                            at frames 1, 6, 12, 18, 24: one line per frame,
                            `frame x y z x y z ...` (Blender's own evaluation)
  morph.glb                 a cube with shape keys "puff" (animated) and
                            "lean" (static 0.4)
  morph_ref.txt             morph.glb's deformed cube, as rig_ref.txt
  features.glb              follow-up features: a normal-mapped "crate" mesh
                            shared by two objects (tangents exported; one
                            mesh, two nodes), KHR_materials_variants
                            ("Rusty" / "Clean" on the crate), a sun (3 W/m2)
                            and a spot light (500 W), and a 2-joint rig with
                            two actions ("wave", "nod") in NLA tracks (two
                            glTF animations)
  webp_fallback.glb         a textured quad whose texture has an
                            EXT_texture_webp source and a PNG fallback
  webp_only.glb             the same with only the WebP image
"""
import math
import os
import sys

import bpy

OUT = sys.argv[sys.argv.index("--") + 1]
os.makedirs(OUT, exist_ok=True)
FRAMES = (1, 6, 12, 18, 24)


def reset():
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.render.fps = 24
    scene.frame_start, scene.frame_end = 1, 24
    return scene


def export(name, **kw):
    args = dict(filepath=os.path.join(OUT, name), export_format='GLB', export_yup=True,
                export_apply=False, export_extras=False, export_cameras=False,
                export_lights=False, export_animations=False, use_selection=False)
    args.update(kw)
    bpy.ops.export_scene.gltf(**args)


def write_ref(name, obj):
    """World-space evaluated vertices of `obj` (Y-up), one line per frame."""
    scene = bpy.context.scene
    lines = []
    for frame in FRAMES:
        scene.frame_set(frame)
        deps = bpy.context.evaluated_depsgraph_get()
        ev = obj.evaluated_get(deps)
        me = ev.to_mesh()
        vals = []
        for v in me.vertices:
            p = ev.matrix_world @ v.co
            vals += [p.x, p.z, -p.y]
        ev.to_mesh_clear()
        lines.append(f"{frame} " + " ".join(f"{x:.6g}" for x in vals))
    with open(os.path.join(OUT, name), "w") as f:
        f.write("\n".join(lines) + "\n")
    scene.frame_set(1)


def checker_image():
    img = bpy.data.images.new("checker", 4, 4, alpha=False)
    px = []
    for y in range(4):
        for x in range(4):
            c = 1.0 if (x + y) % 2 else 0.1
            px += [c, c * 0.5, 0.2, 1.0]
    img.pixels = px
    img.filepath_raw = os.path.join(OUT, "checker.png")
    img.file_format = 'PNG'
    img.save()
    return img


def textured_material(img):
    mat = bpy.data.materials.new("checker_mat")
    nt = mat.node_tree
    bsdf = nt.nodes["Principled BSDF"]
    tex = nt.nodes.new("ShaderNodeTexImage")
    tex.image = img
    nt.links.new(tex.outputs["Color"], bsdf.inputs["Base Color"])
    bsdf.inputs["Roughness"].default_value = 0.6
    return mat


# --- tex_cube (GLB embedded and .gltf + .bin + .png)
reset()
img = checker_image()
bpy.ops.mesh.primitive_cube_add(size=1.0)
cube = bpy.context.object
cube.name = cube.data.name = "cube"
cube.data.materials.append(textured_material(img))
export("tex_cube.glb")
export("tex_cube.gltf", export_format='GLTF_SEPARATE', export_keep_originals=True)

# --- multi_mat: a 2-face strip, one material per face
reset()
import bmesh  # noqa: E402
me = bpy.data.meshes.new("strip")
me.from_pydata([(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0), (2, 0, 0), (2, 1, 0)], [],
               [(0, 1, 2, 3), (1, 4, 5, 2)])
strip = bpy.data.objects.new("strip", me)
bpy.context.scene.collection.objects.link(strip)
red = bpy.data.materials.new("red")
b = red.node_tree.nodes["Principled BSDF"]
b.inputs["Base Color"].default_value = (0.8, 0.1, 0.1, 1)
b.inputs["Metallic"].default_value = 0.25
b.inputs["Roughness"].default_value = 0.75
b.inputs["Emission Color"].default_value = (1, 0.5, 0, 1)
b.inputs["Emission Strength"].default_value = 4.0
glass = bpy.data.materials.new("glass")
g = glass.node_tree.nodes["Principled BSDF"]
g.inputs["Base Color"].default_value = (0.2, 0.4, 0.9, 1)
g.inputs["Alpha"].default_value = 0.35
glass.surface_render_method = 'BLENDED'
glass.use_backface_culling = False
me.materials.append(red)
me.materials.append(glass)
me.polygons[1].material_index = 1
export("multi_mat.glb")

# --- hierarchy (+ node animation, camera, light)
scene = reset()
base = bpy.data.objects.new("base", None)
scene.collection.objects.link(base)
base.location = (1, 2, 3)
base.rotation_euler = (0, 0, math.radians(90))
bpy.ops.mesh.primitive_cube_add(size=0.5)
arm = bpy.context.object
arm.name = arm.data.name = "arm"
arm.parent = base
arm.location = (2, 0, 0)
arm.scale = (1, 2, 1)
bpy.ops.mesh.primitive_cube_add(size=0.25)
tip = bpy.context.object
tip.name = tip.data.name = "tip"
tip.parent = arm
tip.location = (0, 0, 1)
for frame, z in ((1, 3.0), (24, 5.0)):
    base.location.z = z
    base.keyframe_insert("location", frame=frame)
cam_data = bpy.data.cameras.new("cam")
cam_data.lens = 50
cam = bpy.data.objects.new("cam", cam_data)
scene.collection.objects.link(cam)
cam.location = (0, -5, 1)
cam.rotation_euler = (math.radians(90), 0, 0)
light_data = bpy.data.lights.new("lamp", 'POINT')
light_data.energy = 100
light_data.color = (1, 0.9, 0.8)
lamp = bpy.data.objects.new("lamp", light_data)
scene.collection.objects.link(lamp)
lamp.location = (0, 0, 4)
scene.frame_set(1)
export("hierarchy.glb", export_cameras=True, export_lights=True, export_animations=True)

# --- rig: 3-joint chain skinning a column, action "bend"
scene = reset()
ring = [(-0.2, -0.2), (0.2, -0.2), (0.2, 0.2), (-0.2, 0.2)]
verts = [(x, y, 3.0 * k / 6) for k in range(7) for (x, y) in ring]
faces = []
for k in range(6):
    for i in range(4):
        a, c = 4 * k + i, 4 * k + (i + 1) % 4
        faces.append((a, c, c + 4, a + 4))
me = bpy.data.meshes.new("body")
me.from_pydata(verts, [], faces)
body = bpy.data.objects.new("body", me)
scene.collection.objects.link(body)
bpy.ops.object.armature_add(enter_editmode=True, location=(0, 0, 0))
rig = bpy.context.object
rig.name = rig.data.name = "rig"
eb = rig.data.edit_bones
root = eb[0]
root.name = "root"
root.head, root.tail = (0, 0, 0), (0, 0, 1)
spine = eb.new("spine")
spine.head, spine.tail, spine.parent, spine.use_connect = (0, 0, 1), (0, 0, 2), root, True
head = eb.new("head")
head.head, head.tail, head.parent, head.use_connect = (0, 0, 2), (0, 0, 3), spine, True
bpy.ops.object.mode_set(mode='OBJECT')
body.select_set(True)
rig.select_set(True)
bpy.context.view_layer.objects.active = rig
bpy.ops.object.parent_set(type='ARMATURE_AUTO')
bpy.ops.object.mode_set(mode='POSE')
action = bpy.data.actions.new("bend")
rig.animation_data_create().action = action
for frame, deg in ((1, 0), (12, 40), (24, 0)):
    for name in ("spine", "head"):
        pb = rig.pose.bones[name]
        pb.rotation_mode = 'XYZ'
        pb.rotation_euler = (math.radians(deg), 0, 0)
        pb.keyframe_insert("rotation_euler", frame=frame)
bpy.ops.object.mode_set(mode='OBJECT')
scene.frame_set(1)
export("rig.glb", export_animations=True, export_skins=True, export_def_bones=True)
write_ref("rig_ref.txt", body)

# --- morph: shape keys
scene = reset()
bpy.ops.mesh.primitive_cube_add(size=1.0)
box = bpy.context.object
box.name = box.data.name = "box"
box.shape_key_add(name="Basis")
puff = box.shape_key_add(name="puff")
lean = box.shape_key_add(name="lean")
for i, v in enumerate(box.data.vertices):
    puff.data[i].co = v.co * 1.5 if v.co.z > 0 else v.co
    lean.data[i].co = (v.co.x + 0.3 * (v.co.z + 0.5), v.co.y, v.co.z)
lean.value = 0.4
for frame, w in ((1, 0.0), (12, 1.0), (24, 0.25)):
    puff.value = w
    puff.keyframe_insert("value", frame=frame)
scene.frame_set(1)
export("morph.glb", export_animations=True, export_morph=True)
write_ref("morph_ref.txt", box)

# --- features: shared mesh + tangents + variants + lights + two actions
scene = reset()
bpy.context.preferences.addons['io_scene_gltf2'].preferences.KHR_materials_variants_ui = True
img = checker_image()
crate_mat = bpy.data.materials.new("crate_mat")
nt = crate_mat.node_tree
bsdf = nt.nodes["Principled BSDF"]
tex = nt.nodes.new("ShaderNodeTexImage")
tex.image = img
tex.image.colorspace_settings.name = 'Non-Color'
nmap = nt.nodes.new("ShaderNodeNormalMap")
nt.links.new(tex.outputs["Color"], nmap.inputs["Color"])
nt.links.new(nmap.outputs["Normal"], bsdf.inputs["Normal"])
rusty = bpy.data.materials.new("rusty")
rusty.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (0.5, 0.2, 0.05, 1)
clean = bpy.data.materials.new("clean")
clean.node_tree.nodes["Principled BSDF"].inputs["Base Color"].default_value = (0.9, 0.9, 0.9, 1)
bpy.ops.mesh.primitive_cube_add(size=1.0)
crate = bpy.context.object
crate.name = crate.data.name = "crate"
crate.data.materials.append(crate_mat)
crate2 = bpy.data.objects.new("crate2", crate.data)  # linked duplicate: one glTF mesh
scene.collection.objects.link(crate2)
crate2.location = (3, 0, 0)
variants = scene.gltf2_KHR_materials_variants_variants
for i, name in enumerate(("Rusty", "Clean")):
    v = variants.add()
    v.variant_idx = i
    v.name = name
dm = crate.data.gltf2_variant_default_materials.add()
dm.material_slot_index, dm.default_material = 0, crate_mat
for i, m in enumerate((rusty, clean)):
    d = crate.data.gltf2_variant_mesh_data.add()
    d.material_slot_index, d.material = 0, m
    d.variants.add().variant.variant_idx = i
sun_data = bpy.data.lights.new("sun", 'SUN')
sun_data.energy = 3.0
sun = bpy.data.objects.new("sun", sun_data)
scene.collection.objects.link(sun)
spot_data = bpy.data.lights.new("spot", 'SPOT')
spot_data.energy = 500.0
spot_data.spot_size = math.radians(60)
spot_data.spot_blend = 0.25
spot = bpy.data.objects.new("spot", spot_data)
scene.collection.objects.link(spot)
spot.location = (0, 0, 5)
me = bpy.data.meshes.new("stick")
me.from_pydata([(-0.1, 0, 0), (0.1, 0, 0), (0.1, 0, 2), (-0.1, 0, 2)], [], [(0, 1, 2, 3)])
stick = bpy.data.objects.new("stick", me)
scene.collection.objects.link(stick)
stick.location = (-3, 0, 0)
bpy.ops.object.armature_add(enter_editmode=True, location=(-3, 0, 0))
arm = bpy.context.object
arm.name = arm.data.name = "arm"
eb = arm.data.edit_bones
eb[0].name = "lower"
eb[0].head, eb[0].tail = (0, 0, 0), (0, 0, 1)
upper = eb.new("upper")
upper.head, upper.tail, upper.parent, upper.use_connect = (0, 0, 1), (0, 0, 2), eb[0], True
bpy.ops.object.mode_set(mode='OBJECT')
stick.select_set(True)
arm.select_set(True)
bpy.context.view_layer.objects.active = arm
bpy.ops.object.parent_set(type='ARMATURE_AUTO')
ad = arm.animation_data_create()
for name, bone, axis in (("wave", "upper", 1), ("nod", "lower", 0)):
    act = bpy.data.actions.new(name)
    ad.action = act
    pb = arm.pose.bones[bone]
    pb.rotation_mode = 'XYZ'
    for frame, deg in ((1, 0), (12, 45), (24, 0)):
        rot = [0.0, 0.0, 0.0]
        rot[axis] = math.radians(deg)
        pb.rotation_euler = rot
        pb.keyframe_insert("rotation_euler", frame=frame)
    pb.rotation_euler = (0, 0, 0)
    track = ad.nla_tracks.new()
    track.name = name
    track.strips.new(name, 1, act)
    ad.action = None
scene.frame_set(1)
export("features.glb", export_lights=True, export_animations=True, export_skins=True,
       export_tangents=True, export_animation_mode='NLA_TRACKS')

# --- webp textures (fallback PNG / WebP only)
reset()
img = checker_image()
bpy.ops.mesh.primitive_plane_add(size=1.0)
quad = bpy.context.object
quad.name = quad.data.name = "quad"
quad.data.materials.append(textured_material(img))
export("webp_fallback.glb", export_image_format='AUTO', export_image_add_compressed_images=True,
       export_compressed_images_type='WEBP', export_compressed_images_fallback=True)
export("webp_only.glb", export_image_format='WEBP')
print("wrote", sorted(os.listdir(OUT)))
