"""Build the MaterialX shading stress scene in Blender.

  blender -b --factory-startup --python tools/render-parity/make_stress_scene.py -- OUTDIR
      [--materials 256] [--grid 16] [--segments 160] [--textures 96] [--tex-size 4096]
      [--max-layers 4] [--seed 1]

A grid of grid x grid spheres (2 x segments^2 / 2 triangles each, unique
meshes) on a ground plane, each with one of `materials` distinct procedural
graphs: 2..max-layers layers drawn from fractal noise (up to 8 octaves), wave,
checker, gradient, white noise and image textures, combined with math and mix
nodes into base color, roughness and sometimes coat or metallic. `textures`
generated textures of tex-size^2 pixels are shared among the image layers.
Defaults aim at a scene whose device memory grows past 8 GB in renderers
that keep every texture and triangle resident at full size.

Writes OUTDIR/scene.blend (Cycles/EEVEE) and OUTDIR/usd/scene.usda (exported
with generate_materialx_network, for lusdview) plus OUTDIR/textures/*.png.
Deterministic for a given seed.
"""
import os, random, sys

import bpy
import numpy as np

args = sys.argv[sys.argv.index('--') + 1:]
out = os.path.abspath(args[0])


def opt(name, default):
    if name in args:
        return type(default)(args[args.index(name) + 1])
    return default


n_mats = opt('--materials', 256)
grid = opt('--grid', 16)
segments = opt('--segments', 160)
n_tex = opt('--textures', 96)
tex_size = opt('--tex-size', 4096)
max_layers = opt('--max-layers', 4)
rng = random.Random(opt('--seed', 1))
os.makedirs(os.path.join(out, 'usd'), exist_ok=True)
os.makedirs(os.path.join(out, 'textures'), exist_ok=True)

bpy.ops.wm.read_factory_settings(use_empty=True)
sc = bpy.context.scene


# Textures: smooth multi-frequency patterns, written once as 8-bit PNG.
def make_texture(i):
    path = os.path.join(out, 'textures', 'tex_%03d.png' % i)
    if not os.path.exists(path):
        t = np.linspace(0.0, 1.0, tex_size, dtype=np.float32)
        x, y = np.meshgrid(t, t)
        r = np.random.default_rng(1000 + i)
        img = np.zeros((tex_size, tex_size, 4), np.float32)
        for c in range(3):
            v = np.zeros_like(x)
            for k in range(4):
                fx, fy, ph = r.uniform(1, 24, 3)
                v += np.sin(6.2832 * (fx * x + ph)) * np.cos(6.2832 * (fy * y + ph * 0.7)) / (k + 1)
            img[..., c] = 0.5 + 0.25 * v
        img[..., 3] = 1.0
        im = bpy.data.images.new('tex_%03d' % i, tex_size, tex_size, alpha=True)
        im.pixels.foreach_set(np.clip(img, 0.0, 1.0).ravel())
        im.filepath_raw = path
        im.file_format = 'PNG'
        im.save()
        bpy.data.images.remove(im)
    return bpy.data.images.load(path, check_existing=True)


images = [make_texture(i) for i in range(n_tex)]


def link(nt, a, b):
    nt.links.new(a, b)


def coord(nt, kind):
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


def mix(nt, fac, c1, c2):
    n = nt.nodes.new('ShaderNodeMix')
    n.data_type = 'RGBA'
    link(nt, fac, n.inputs['Factor'])
    for sock, c in ((n.inputs['A'], c1), (n.inputs['B'], c2)):
        if isinstance(c, tuple):
            sock.default_value = c
        else:
            link(nt, c, sock)
    return n.outputs['Result']


def color():
    return (rng.random(), rng.random(), rng.random(), 1.0)


def layer(nt):
    """One procedural layer: (scalar factor socket, color socket or None)."""
    kind = rng.choice(['noise', 'noise', 'wave', 'checker', 'gradient', 'white', 'image', 'image'])
    if kind == 'noise':
        n = nt.nodes.new('ShaderNodeTexNoise')
        n.inputs['Scale'].default_value = rng.uniform(2.0, 30.0)
        n.inputs['Detail'].default_value = float(rng.randint(1, 8))
        link(nt, coord(nt, 'Object'), n.inputs['Vector'])
        return n.outputs['Fac'], n.outputs['Color']
    if kind == 'wave':
        n = nt.nodes.new('ShaderNodeTexWave')
        n.inputs['Scale'].default_value = rng.uniform(1.0, 8.0)
        link(nt, coord(nt, 'Object'), n.inputs['Vector'])
        return n.outputs['Fac'], n.outputs['Color']
    if kind == 'checker':
        n = nt.nodes.new('ShaderNodeTexChecker')
        n.inputs['Scale'].default_value = float(rng.randint(2, 24))
        n.inputs['Color1'].default_value = color()
        n.inputs['Color2'].default_value = color()
        link(nt, coord(nt, 'UV'), n.inputs['Vector'])
        return n.outputs['Fac'], n.outputs['Color']
    if kind == 'gradient':
        n = nt.nodes.new('ShaderNodeTexGradient')
        link(nt, coord(nt, 'Object'), n.inputs['Vector'])
        return n.outputs['Fac'], None
    if kind == 'white':
        n = nt.nodes.new('ShaderNodeTexWhiteNoise')
        link(nt, coord(nt, 'Object'), n.inputs['Vector'])
        return n.outputs['Value'], n.outputs['Color']
    n = nt.nodes.new('ShaderNodeTexImage')
    n.image = rng.choice(images)
    link(nt, coord(nt, 'UV'), n.inputs['Vector'])
    return math(nt, 'MULTIPLY', n.outputs['Color'], 1.0), n.outputs['Color']


def make_material(k):
    m = bpy.data.materials.new('stress_%03d' % k)
    m.use_nodes = True
    nt = m.node_tree
    p = nt.nodes['Principled BSDF']
    layers = [layer(nt) for _ in range(rng.randint(2, max_layers))]
    fac = layers[0][0]
    for f, _ in layers[1:]:
        op = rng.choice(['MULTIPLY', 'ADD', 'SUBTRACT', 'MAXIMUM', 'MINIMUM'])
        fac = math(nt, op, fac, f)
    if rng.random() < 0.5:
        fac = math(nt, 'POWER', math(nt, 'ABSOLUTE', fac, 0.0), rng.uniform(0.5, 2.0))
    fac = math(nt, 'MINIMUM', math(nt, 'MAXIMUM', fac, 0.0), 1.0)
    cols = [c for _, c in layers if c is not None]
    c1 = cols[0] if cols and rng.random() < 0.5 else color()
    link(nt, mix(nt, fac, c1, color()), p.inputs['Base Color'])
    rough = layers[-1][0]
    link(nt, math(nt, 'ADD', math(nt, 'MULTIPLY', rough, rng.uniform(0.2, 0.7)), rng.uniform(0.05, 0.3)),
         p.inputs['Roughness'])
    r = rng.random()
    if r < 0.2:
        p.inputs['Metallic'].default_value = 1.0
    elif r < 0.4:
        p.inputs['Coat Weight'].default_value = 1.0
        p.inputs['Coat Roughness'].default_value = rng.uniform(0.0, 0.2)
    return m


mats = [make_material(k) for k in range(n_mats)]

spacing = 2.3
for i in range(grid * grid):
    gx, gy = i % grid, i // grid
    x, y = (gx - (grid - 1) / 2.0) * spacing, (gy - (grid - 1) / 2.0) * spacing
    bpy.ops.mesh.primitive_uv_sphere_add(segments=segments, ring_count=max(segments // 2, 3),
                                         radius=1.0, location=(x, y, 1.0))
    o = bpy.context.active_object
    o.name = 'ball_%04d' % i
    bpy.ops.object.shade_smooth()
    o.data.materials.append(mats[i % n_mats])

half = grid * spacing
bpy.ops.mesh.primitive_plane_add(size=half * 1.2, location=(0, 0, 0))
ground = bpy.context.active_object
ground.name = 'ground'
gm = bpy.data.materials.new('ground')
gm.use_nodes = True
gm.node_tree.nodes['Principled BSDF'].inputs['Base Color'].default_value = (0.35, 0.35, 0.35, 1)
ground.data.materials.append(gm)

bpy.ops.object.light_add(type='AREA', location=(half * 0.3, -half * 0.4, half * 0.6))
L = bpy.context.active_object
L.name = 'key'
L.data.size = half * 0.3
L.data.energy = 16.0 * half * half  # ~2000 W at the graph scene's distance
L.rotation_euler = (0.5, 0.3, 0.4)

bpy.ops.object.camera_add(location=(0.0, -half * 0.95, half * 0.75), rotation=(0.9, 0.0, 0.0))
cam = bpy.context.active_object
cam.name = 'camera'
cam.data.name = 'camera'
cam.data.lens = 28.0
sc.camera = cam

w = bpy.data.worlds.new('World')
w.use_nodes = True
w.node_tree.nodes['Background'].inputs['Color'].default_value = (0.05, 0.06, 0.08, 1)
sc.world = w

bpy.ops.wm.save_as_mainfile(filepath=os.path.join(out, 'scene.blend'))
bpy.ops.wm.usd_export(filepath=os.path.join(out, 'usd', 'scene.usda'), export_materials=True,
                      generate_materialx_network=True, selected_objects_only=False,
                      export_textures_mode='KEEP')
# The exporter also copies the image textures beside the USD although the
# shaders keep referencing ../textures (KEEP): drop the unused copies (the
# baked world-colour EXR there is used).
usd_tex = os.path.join(out, 'usd', 'textures')
if os.path.isdir(usd_tex):
    for name in os.listdir(usd_tex):
        if name.startswith('tex_') and name.endswith('.png'):
            os.remove(os.path.join(usd_tex, name))
print('stress-scene: wrote %s (%d materials, %d spheres, %d textures of %d^2)'
      % (out, n_mats, grid * grid, n_tex, tex_size))
