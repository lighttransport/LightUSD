"""Render a USD scene with Blender Cycles (headless) for lightrt comparison.

Copied from lightrt examples/mtlxrender/tools/cycles_render.py (keep the two in
sync); used by tools/render-parity as the Cycles reference renderer.

  blender -b --factory-startup --python tools/render-parity/cycles_render.py -- \\
      scene.usda out.exr [--size 512] [--spp 256] [--camera camera] \\
      [--device HIP|CPU] [--mtl converted.mtl] [--scene-json scene.json]

Geometry, camera and lights come from Blender's USD importer. Two importer
gaps are corrected so the comparison measures shading, not import policy:

  * materials: Blender only imports UsdPreviewSurface (no usdMtlx), so with
    --mtl every material is rebuilt from the MaterialX-in-MTL network written
    by tools/usd2objmtl.py, mapping open_pbr_surface onto the Principled BSDF
    (Blender's Principled v2 follows OpenPBR closely);
  * light units: the importer sets area-light power = intensity * pi with
    Light.normalize = False (power not divided by area); with --scene-json each light gets P = L * pi * A_world so its
    radiance equals the USD radiance (calibrated: Cycles L = P / (pi A)).

Output is a linear scene-referred EXR (Standard view, no denoise/filter
clamp), comparable 1:1 with lightrt's EXR.
"""
import json, os, shlex, sys
import bpy

argv = sys.argv[sys.argv.index('--') + 1:]
src, out = argv[0], argv[1]
opt = {'--size': '512', '--spp': '256', '--seed': '0', '--camera': 'camera', '--device': 'HIP', '--bounces': '8',
       '--mtl': '', '--scene-json': '', '--env': '', '--env-intensity': '1', '--subd': '2',
       '--min-bounces': '0'}
i = 2
while i < len(argv):
    opt[argv[i]] = argv[i + 1]
    i += 2


# --------------------------------------------------------------------------
# MaterialX-in-MTL reader (subset: what usd2objmtl.py writes)
def read_mtl(path):
    mats, cur = {}, None
    for line in open(path):
        tok = shlex.split(line.strip(), comments=True)
        if not tok:
            continue
        k = tok[0]
        if k == 'newmtl':
            cur = mats.setdefault(tok[1], {'surface': None, 'nodes': {}, 'inputs': {}, 'cs': {}})
        elif cur is None:
            continue
        elif k == 'mtlx_surface':
            cur['surface'] = (tok[1], tok[2])
        elif k == 'mtlx_node':
            cur['nodes'][tok[1]] = (tok[2], tok[3])
        elif k == 'mtlx_input':
            node, port = tok[1].split('.', 1)
            vals = tok[3:]
            if len(vals) == 1 and vals[0].startswith('@') and not vals[0].startswith('@@'):
                cur['inputs'][(node, port)] = ('conn', vals[0][1:].split('.')[0])
            else:
                cur['inputs'][(node, port)] = ('val', tok[2], vals)
        elif k == 'mtlx_colorspace':
            node, port = tok[1].split('.', 1)
            cur['cs'][(node, port)] = tok[2]
    return mats


def num(v):
    return [float(x) for x in v]


SCENE_MPU = 1.0
if opt['--scene-json']:
    SCENE_MPU = float(json.load(open(opt['--scene-json'])).get('metersPerUnit', 1.0))


def build_material(bmat, m, mtl_dir):
    if m['surface'] is None or m['surface'][1] != 'open_pbr_surface':
        return False
    sname = m['surface'][0]
    nt = bmat.node_tree
    nt.nodes.clear()
    outn = nt.nodes.new('ShaderNodeOutputMaterial')
    bsdf = nt.nodes.new('ShaderNodeBsdfPrincipled')
    nt.links.new(bsdf.outputs['BSDF'], outn.inputs['Surface'])
    uv = nt.nodes.new('ShaderNodeUVMap')
    uv.uv_map = 'st'
    images = {}

    def image_node(name):
        if name in images:
            return images[name]
        f = m['inputs'].get((name, 'file'))
        if not f or f[0] != 'val':
            return None
        path = os.path.join(mtl_dir, f[2][0])
        tex = nt.nodes.new('ShaderNodeTexImage')
        tex.image = bpy.data.images.load(path, check_existing=True)
        cs = m['cs'].get((name, 'file'))
        names = {'acescg': ['ACEScg', 'ACES - ACEScg'], 'srgb_texture': ['sRGB']}.get(cs, ['Linear Rec.709', 'Linear'])
        for n in names:
            try:
                tex.image.colorspace_settings.name = n
                break
            except TypeError:
                pass
        print('cycles:   image', os.path.basename(path), 'colorspace', tex.image.colorspace_settings.name)
        ua = m['inputs'].get((name, 'uaddressmode'))
        if ua and ua[0] == 'val' and ua[2][0] == 'clamp':
            tex.extension = 'EXTEND'
        nt.links.new(uv.outputs['UV'], tex.inputs['Vector'])
        images[name] = tex
        return tex

    def source_socket(node_name):
        """Output socket for a connected MaterialX node (image / convert / extract)."""
        cat, typ = m['nodes'].get(node_name, (None, None))
        if cat == 'image':
            t = image_node(node_name)
            return t.outputs['Color'] if t else None
        if cat in ('convert',):
            src = m['inputs'].get((node_name, 'in'))
            return source_socket(src[1]) if src and src[0] == 'conn' else None
        if cat == 'extract':
            src = m['inputs'].get((node_name, 'in'))
            s = source_socket(src[1]) if src and src[0] == 'conn' else None
            if s is None:
                return None
            sep = nt.nodes.new('ShaderNodeSeparateColor')
            nt.links.new(s, sep.inputs['Color'])
            idx = m['inputs'].get((node_name, 'index'))
            k = int(float(idx[2][0])) if idx and idx[0] == 'val' else 0
            return sep.outputs[k]
        return None

    def get(port, default):
        v = m['inputs'].get((sname, port))
        if v is None:
            return default
        if v[0] == 'conn':
            s = source_socket(v[1])
            # unresolvable connection (e.g. image without a file): MaterialX
            # image default is 0
            if s is None:
                return [0.0, 0.0, 0.0] if isinstance(default, list) else 0.0
            return s
        if v[1] in ('string', 'boolean', 'filename'):
            return v[2][0]
        f = num(v[2])
        return f[0] if len(f) == 1 else f

    def setin(name, val):
        if name not in bsdf.inputs:
            print('cycles:   (no Principled input %s)' % name)
            return
        sock = bsdf.inputs[name]
        if isinstance(val, bpy.types.NodeSocket):
            nt.links.new(val, sock)
        elif isinstance(val, list):
            n = len(sock.default_value)
            sock.default_value = (list(val) + [1.0])[:n]
        else:
            sock.default_value = val

    def scaled(color, weight):
        """color * weight (weight constant)."""
        if isinstance(color, bpy.types.NodeSocket):
            if weight == 1.0:
                return color
            mul = nt.nodes.new('ShaderNodeMix')
            mul.data_type = 'RGBA'
            mul.blend_type = 'MULTIPLY'
            mul.inputs['Factor'].default_value = 1.0
            nt.links.new(color, mul.inputs['A'])
            mul.inputs['B'].default_value = (weight, weight, weight, 1)
            return mul.outputs['Result']
        return [c * weight for c in color]

    const = lambda v: not isinstance(v, bpy.types.NodeSocket)
    base_w = get('base_weight', 1.0)
    base_c = get('base_color', [0.8, 0.8, 0.8])
    trans_w = get('transmission_weight', 0.0)
    if const(trans_w) and trans_w > 0:
        # Principled tints transmission with Base Color, but applies its square
        # root at each refraction (so in-and-out of a closed object gives the
        # colour once). OpenPBR at transmission_depth = 0 (and its MaterialX
        # reference graph) tints every refraction by transmission_color itself,
        # so pass the square: the glass shader ball was ~1% too bright in Cycles.
        base_c = get('transmission_color', [1, 1, 1])
        if const(base_c) and not (const(get('transmission_depth', 0.0)) and
                                  get('transmission_depth', 0.0) > 0):
            base_c = [c * c for c in base_c]
        base_w = 1.0
    # Principled colours subsurface scattering with Base Color; OpenPBR has a
    # separate subsurface_color blended in by subsurface_weight. Without this a
    # pink full-SSS material (bubblegum) rendered white (base_color default).
    ssw = get('subsurface_weight', 0.0)
    ssc_col = get('subsurface_color', [0.8, 0.8, 0.8])
    if const(ssw) and ssw > 0 and const(base_c) and const(base_w) and const(ssc_col):
        bc = [c * base_w for c in base_c]
        base_c = [bc[i] + (ssc_col[i] - bc[i]) * min(ssw, 1.0) for i in range(3)]
        base_w = 1.0
    elif const(ssw) and ssw >= 1.0 and isinstance(ssc_col, bpy.types.NodeSocket):
        base_c, base_w = ssc_col, 1.0
    setin('Base Color', scaled(base_c, base_w if const(base_w) else 1.0))
    setin('Metallic', get('base_metalness', 0.0))
    setin('Diffuse Roughness', get('base_diffuse_roughness', 0.0))
    spw = get('specular_weight', 1.0)
    setin('Specular IOR Level', 0.5 * spw if const(spw) else 0.5)
    setin('Specular Tint', get('specular_color', [1, 1, 1]))
    setin('Roughness', get('specular_roughness', 0.3))
    setin('IOR', get('specular_ior', 1.5))
    setin('Anisotropic', get('specular_roughness_anisotropy', 0.0))
    setin('Transmission Weight', trans_w)
    setin('Subsurface Weight', get('subsurface_weight', 0.0))
    # OpenPBR's HG phase g (standard_surface: subsurface_anisotropy). Without
    # this every Cycles reference rendered an isotropic medium.
    sga = get('subsurface_scatter_anisotropy', None)
    if sga is None:
        sga = get('subsurface_anisotropy', 0.0)
    setin('Subsurface Anisotropy', sga)
    ssr = get('subsurface_radius', 1.0)
    ssc = get('subsurface_radius_scale', [1.0, 0.5, 0.25])
    if const(ssr) and isinstance(ssc, list):
        setin('Subsurface Radius', [ssr * c for c in ssc])
        # OpenPBR radius is in scene units; Blender imports the stage scaled to
        # metres and Cycles' radius is in world units, so scale by metersPerUnit
        # (Blender's default 0.05 made StandardShaderBall SSS 5x too wide).
        setin('Subsurface Scale', SCENE_MPU)
    setin('Coat Weight', get('coat_weight', 0.0))
    setin('Coat Tint', get('coat_color', [1, 1, 1]))
    setin('Coat Roughness', get('coat_roughness', 0.0))
    setin('Coat IOR', get('coat_ior', 1.6))
    setin('Sheen Weight', get('fuzz_weight', 0.0))
    setin('Sheen Tint', get('fuzz_color', [1, 1, 1]))
    setin('Sheen Roughness', get('fuzz_roughness', 0.5))
    tfw = get('thin_film_weight', 0.0)
    if const(tfw) and tfw > 0:
        setin('Thin Film Thickness', 1000.0 * get('thin_film_thickness', 0.5))
        setin('Thin Film IOR', get('thin_film_ior', 1.4))
    setin('Emission Color', get('emission_color', [1, 1, 1]))
    setin('Emission Strength', get('emission_luminance', 0.0))
    setin('Alpha', get('geometry_opacity', 1.0))
    return True


# --------------------------------------------------------------------------
bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.wm.usd_import(filepath=src, import_usd_preview=True, set_material_blend=True,
                      import_lights=True, import_cameras=True, import_subdivision=True)
sc = bpy.context.scene
# Without import_subdivision Cycles rendered catmullClark meshes as their
# coarse cage (StandardShaderBall's rims ~25% off). Match lightrt's --subd.
for o in sc.objects:
    for m in getattr(o, 'modifiers', []):
        if m.type == 'SUBSURF':
            m.levels = m.render_levels = int(opt['--subd'])
            print('cycles: subdivision', o.name, 'level', m.render_levels)

if opt['--mtl']:
    mats = read_mtl(opt['--mtl'])
    mdir = os.path.dirname(os.path.abspath(opt['--mtl']))
    for bm in list(bpy.data.materials):
        m = mats.get(bm.name) or mats.get('example_' + bm.name)
        if m is None:
            print('cycles: no MaterialX network for material', bm.name)
            continue
        if not bm.node_tree:
            bm.use_nodes = True
        ok = build_material(bm, m, mdir)
        print('cycles: material', bm.name, 'open_pbr->Principled' if ok else 'kept importer network')
    # meshes without any material: their displayColor (USD fallback surface,
    # as usd2objmtl.py / lusdview), else OpenPBR base 0.18
    for o in sc.objects:
        if o.type != 'MESH' or any(o.data.materials):
            continue
        col = (0.18, 0.18, 0.18)
        a = o.data.attributes.get('displayColor')
        if a is not None and len(a.data) > 0:
            vs = [tuple(d.color[:3]) for d in a.data]
            col = tuple(sum(v[i] for v in vs) / len(vs) for i in range(3))
        dm = bpy.data.materials.new('lightrt_default_%s' % o.name)
        dm.use_nodes = True
        dm.node_tree.nodes['Principled BSDF'].inputs['Base Color'].default_value = col + (1,)
        o.data.materials.append(dm)
        print('cycles: unbound mesh', o.name, 'base', tuple(round(c, 4) for c in col))

if opt['--scene-json']:
    sj = json.load(open(opt['--scene-json']))
    rad = {l['path'].rsplit('/', 1)[-1]: l for l in sj['lights']}
    for o in sc.objects:
        if o.type != 'LIGHT' or o.name not in rad:
            continue
        l = rad[o.name]
        L = max(l['radiance'])
        col = [c / L for c in l['radiance']] if L > 0 else [1, 1, 1]
        s = o.matrix_world.to_scale()
        if o.data.type == 'AREA':
            sy = o.data.size_y if o.data.shape in ('RECTANGLE', 'ELLIPSE') else o.data.size
            A = o.data.size * s[0] * sy * s[1]
            o.data.energy = L * 3.141592653589793 * A
        elif o.data.type == 'POINT':  # sphere light: L = P / (4 pi^2 r^2)
            r = o.data.shadow_soft_size * s[0]
            o.data.energy = L * 4 * 3.141592653589793 ** 2 * r * r
        o.data.color = col
        if hasattr(o.data, 'normalize'):
            # Blender 5 imports USD normalize=false lights as unnormalized
            # (L = P / pi regardless of size); we set physical power instead.
            o.data.normalize = True
        print('cycles: light', o.name, o.data.type, 'L=%g -> P=%g W' % (L, o.data.energy))

cams = [o for o in sc.objects if o.type == 'CAMERA']
cam = next((o for o in cams if o.name == opt['--camera']), cams[0] if cams else None)
if cam:
    sc.camera = cam
    cam.data.dof.use_dof = False
sz = int(opt['--size'])
r = sc.render
r.engine = 'CYCLES'
r.resolution_x = r.resolution_y = sz
r.resolution_percentage = 100
r.film_transparent = False
r.image_settings.file_format = 'OPEN_EXR'
r.image_settings.color_depth = '32'
sc.view_settings.view_transform = 'Standard'
sc.view_settings.look = 'None'
sc.view_settings.exposure = 0.0
cy = sc.cycles
cy.samples = int(opt['--spp'])
cy.seed = int(opt['--seed'])
cy.use_denoising = False
cy.use_adaptive_sampling = False
nb = int(opt['--bounces'])
cy.max_bounces = nb
cy.diffuse_bounces = cy.glossy_bounces = cy.transmission_bounces = cy.volume_bounces = nb
cy.transparent_max_bounces = 32
cy.min_light_bounces = int(opt['--min-bounces'])  # bounces before Russian roulette
cy.sample_clamp_direct = cy.sample_clamp_indirect = 0.0
cy.caustics_reflective = cy.caustics_refractive = True
cy.blur_glossy = 0.0
cy.filter_width = 1.0
cy.device = 'CPU'
dev = opt['--device']
if dev != 'CPU':
    prefs = bpy.context.preferences.addons['cycles'].preferences
    try:
        prefs.compute_device_type = dev
        prefs.get_devices()
        found = False
        for d in prefs.devices:
            d.use = (d.type == dev)
            found = found or d.use
        if found:
            cy.device = 'GPU'
        else:
            print('cycles: no', dev, 'device; using CPU')
    except Exception as e:
        print('cycles: GPU device unavailable, using CPU:', e)
if sc.world is None:
    sc.world = bpy.data.worlds.new('World')
sc.world.color = (0, 0, 0)
if opt['--env']:
    # lat-long HDRI, as lightrt --env / lusdview --envmap
    sc.world.use_nodes = True
    wn = sc.world.node_tree
    bg = wn.nodes.get('Background') or wn.nodes.new('ShaderNodeBackground')
    et = wn.nodes.new('ShaderNodeTexEnvironment')
    et.image = bpy.data.images.load(os.path.abspath(opt['--env']))
    wn.links.new(et.outputs['Color'], bg.inputs['Color'])
    bg.inputs['Strength'].default_value = float(opt['--env-intensity'])
    wo = wn.nodes.get('World Output') or wn.nodes.new('ShaderNodeOutputWorld')
    wn.links.new(bg.outputs['Background'], wo.inputs['Surface'])
elif sc.world.node_tree and 'Background' in sc.world.node_tree.nodes:
    sc.world.node_tree.nodes['Background'].inputs[1].default_value = 0.0
r.filepath = out
bpy.ops.render.render(write_still=True)
print('cycles: wrote', out, 'device', cy.device)
