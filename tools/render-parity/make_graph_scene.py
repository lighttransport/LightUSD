"""Build the MaterialX graph benchmark scene in Blender.

  blender -b --factory-startup --python tools/render-parity/make_graph_scene.py -- OUTDIR [--const]

Writes OUTDIR/scene.blend (rendered natively by Cycles/EEVEE) and
OUTDIR/usd/scene.usda (exported with generate_materialx_network, rendered by
lusdview). A ground plane and a 3x3 grid of spheres each carry one shader
graph, from a constant Principled BSDF to procedural stacks, so per-hit shading
cost dominates. The two renders evaluate the "same" graphs through different
implementations (Blender noise vs the exported MaterialX nodes), so the scene
measures speed; images are similar, not identical.

--const writes the same scene with every link into the BSDFs removed: each
material keeps its constant parameters and no graph is evaluated, so the
render-time difference to the graph scene is the cost of the graphs.
"""
import os, sys

import bpy

args = sys.argv[sys.argv.index('--') + 1:]
out = os.path.abspath(args[0])
const_only = '--const' in args[1:]
os.makedirs(os.path.join(out, 'usd'), exist_ok=True)

bpy.ops.wm.read_factory_settings(use_empty=True)
sc = bpy.context.scene


def principled(name):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    nt = m.node_tree
    return m, nt, nt.nodes['Principled BSDF']


def link(nt, a, b):
    nt.links.new(a, b)


def mix_rgb(nt, fac, c1, c2):
    n = nt.nodes.new('ShaderNodeMix')
    n.data_type = 'RGBA'
    link(nt, fac, n.inputs['Factor'])
    for sock, c in ((n.inputs['A'], c1), (n.inputs['B'], c2)):
        if isinstance(c, tuple):
            sock.default_value = c
        else:
            link(nt, c, sock)
    return n.outputs['Result']


def noise(nt, scale, detail, coord=None):
    n = nt.nodes.new('ShaderNodeTexNoise')
    n.inputs['Scale'].default_value = scale
    n.inputs['Detail'].default_value = detail
    if coord is not None:
        link(nt, coord, n.inputs['Vector'])
    return n


def texcoord(nt, kind='Object'):
    return nt.nodes.new('ShaderNodeTexCoord').outputs[kind]


def math(nt, op, a, b):
    n = nt.nodes.new('ShaderNodeMath')
    n.operation = op
    for sock, v in ((n.inputs[0], a), (n.inputs[1], b)):
        if isinstance(v, (int, float)):
            sock.default_value = v
        else:
            link(nt, v, sock)
    return n.outputs[0]


mats = []
# 0: constant
m, nt, p = principled('g0_constant')
p.inputs['Base Color'].default_value = (0.8, 0.3, 0.2, 1)
p.inputs['Roughness'].default_value = 0.4
mats.append(m)
# 1: checker base color
m, nt, p = principled('g1_checker')
ck = nt.nodes.new('ShaderNodeTexChecker')
ck.inputs['Scale'].default_value = 8.0
link(nt, texcoord(nt, 'UV'), ck.inputs['Vector'])
ck.inputs['Color1'].default_value = (0.9, 0.9, 0.9, 1)
ck.inputs['Color2'].default_value = (0.1, 0.2, 0.6, 1)
link(nt, ck.outputs['Color'], p.inputs['Base Color'])
mats.append(m)
# 2: noise fbm -> color mix + roughness
m, nt, p = principled('g2_noise')
nz = noise(nt, 6.0, 4.0, texcoord(nt))
link(nt, mix_rgb(nt, nz.outputs['Fac'], (0.05, 0.3, 0.05, 1), (0.8, 0.7, 0.2, 1)), p.inputs['Base Color'])
link(nt, math(nt, 'MULTIPLY', nz.outputs['Fac'], 0.8), p.inputs['Roughness'])
mats.append(m)
# 3: wave + noise mixed
m, nt, p = principled('g3_wave_noise')
wv = nt.nodes.new('ShaderNodeTexWave')
wv.inputs['Scale'].default_value = 3.0
link(nt, texcoord(nt), wv.inputs['Vector'])
nz = noise(nt, 12.0, 6.0, texcoord(nt))
f = math(nt, 'ADD', math(nt, 'MULTIPLY', wv.outputs['Fac'], 0.6), math(nt, 'MULTIPLY', nz.outputs['Fac'], 0.4))
link(nt, mix_rgb(nt, f, (0.4, 0.2, 0.08, 1), (0.9, 0.75, 0.5, 1)), p.inputs['Base Color'])
mats.append(m)
# 4: metal with noise roughness + gradient tint
m, nt, p = principled('g4_metal_noise')
p.inputs['Metallic'].default_value = 1.0
nz = noise(nt, 20.0, 8.0, texcoord(nt))
link(nt, math(nt, 'ADD', math(nt, 'MULTIPLY', nz.outputs['Fac'], 0.5), 0.05), p.inputs['Roughness'])
gr = nt.nodes.new('ShaderNodeTexGradient')
link(nt, texcoord(nt), gr.inputs['Vector'])
link(nt, mix_rgb(nt, gr.outputs['Fac'], (0.95, 0.64, 0.54, 1), (0.91, 0.92, 0.92, 1)), p.inputs['Base Color'])
mats.append(m)
# 5: two-noise layered (deep chain)
m, nt, p = principled('g5_layered')
a = noise(nt, 4.0, 8.0, texcoord(nt))
b = noise(nt, 30.0, 8.0, texcoord(nt))
f = math(nt, 'MULTIPLY', a.outputs['Fac'], b.outputs['Fac'])
f = math(nt, 'POWER', f, 0.7)
link(nt, mix_rgb(nt, f, (0.02, 0.02, 0.05, 1), (0.6, 0.1, 0.5, 1)), p.inputs['Base Color'])
link(nt, math(nt, 'SUBTRACT', 1.0, a.outputs['Fac']), p.inputs['Roughness'])
mats.append(m)
# 6: white noise speckle + checker
m, nt, p = principled('g6_speckle')
wn = nt.nodes.new('ShaderNodeTexWhiteNoise')
link(nt, texcoord(nt), wn.inputs['Vector'])
ck = nt.nodes.new('ShaderNodeTexChecker')
ck.inputs['Scale'].default_value = 4.0
link(nt, texcoord(nt, 'UV'), ck.inputs['Vector'])
link(nt, mix_rgb(nt, math(nt, 'MULTIPLY', wn.outputs['Value'], 0.3), ck.outputs['Color'], (1, 1, 1, 1)), p.inputs['Base Color'])
mats.append(m)
# 7: coat + noise base
m, nt, p = principled('g7_coat')
nz = noise(nt, 8.0, 5.0, texcoord(nt))
link(nt, mix_rgb(nt, nz.outputs['Fac'], (0.6, 0.02, 0.02, 1), (0.9, 0.3, 0.05, 1)), p.inputs['Base Color'])
p.inputs['Coat Weight'].default_value = 1.0
p.inputs['Coat Roughness'].default_value = 0.05
mats.append(m)
# 8: glass with noise tint (transmission)
m, nt, p = principled('g8_glass')
p.inputs['Transmission Weight'].default_value = 1.0
p.inputs['Roughness'].default_value = 0.0
nz = noise(nt, 5.0, 3.0, texcoord(nt))
link(nt, mix_rgb(nt, nz.outputs['Fac'], (0.7, 0.9, 1.0, 1), (1.0, 1.0, 1.0, 1)), p.inputs['Base Color'])
mats.append(m)
# ground: large checker
gm, nt, p = principled('ground')
ck = nt.nodes.new('ShaderNodeTexChecker')
ck.inputs['Scale'].default_value = 20.0
link(nt, texcoord(nt, 'UV'), ck.inputs['Vector'])
ck.inputs['Color1'].default_value = (0.5, 0.5, 0.5, 1)
ck.inputs['Color2'].default_value = (0.2, 0.2, 0.2, 1)
link(nt, ck.outputs['Color'], p.inputs['Base Color'])

for k, mat in enumerate(mats):
    x, y = (k % 3 - 1) * 2.2, (k // 3 - 1) * 2.2
    bpy.ops.mesh.primitive_uv_sphere_add(segments=64, ring_count=32, radius=1.0, location=(x, y, 1.0))
    o = bpy.context.active_object
    o.name = 'ball_%d' % k
    bpy.ops.object.shade_smooth()
    o.data.materials.append(mat)
bpy.ops.mesh.primitive_plane_add(size=20.0, location=(0, 0, 0))
bpy.context.active_object.name = 'ground'
bpy.context.active_object.data.materials.append(gm)

bpy.ops.object.light_add(type='AREA', location=(3.0, -4.0, 7.0))
L = bpy.context.active_object
L.name = 'key'
L.data.size = 3.0
L.data.energy = 2000.0
L.rotation_euler = (0.5, 0.3, 0.4)

bpy.ops.object.camera_add(location=(0.0, -9.5, 7.5), rotation=(0.9, 0.0, 0.0))
cam = bpy.context.active_object
cam.name = 'camera'
cam.data.name = 'camera'
cam.data.lens = 30.0
sc.camera = cam

w = bpy.data.worlds.new('World')
w.use_nodes = True
w.node_tree.nodes['Background'].inputs['Color'].default_value = (0.05, 0.06, 0.08, 1)
sc.world = w

if const_only:
    for mat in bpy.data.materials:
        if not mat.node_tree:
            continue
        nt = mat.node_tree
        for bsdf in [n for n in nt.nodes if n.type == 'BSDF_PRINCIPLED']:
            for sock in bsdf.inputs:
                for ln in list(sock.links):
                    nt.links.remove(ln)
        for n in [n for n in nt.nodes if n.type not in ('BSDF_PRINCIPLED', 'OUTPUT_MATERIAL')]:
            nt.nodes.remove(n)

bpy.ops.wm.save_as_mainfile(filepath=os.path.join(out, 'scene.blend'))
bpy.ops.wm.usd_export(filepath=os.path.join(out, 'usd', 'scene.usda'), export_materials=True,
                      generate_materialx_network=True, selected_objects_only=False)
print('graph-scene: wrote', out)
