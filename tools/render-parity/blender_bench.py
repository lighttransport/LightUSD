"""Time Blender (Cycles or EEVEE) on a render-parity scene.

  blender -b --factory-startup --python tools/render-parity/blender_bench.py -- \\
      scene.usda out.exr [cycles_render.py options] \\
      [--engine CYCLES|BLENDER_EEVEE] [--repeat 3]

Runs tools/render-parity/cycles_render.py unchanged (its hash keys the cached
Cycles reference images) for the scene setup, then replaces its final render
call with --repeat timed renders. Each prints one line

  blender-bench: engine=CYCLES device=GPU run=0 wall_ms=1234.5

Run 0 includes kernel/shader compilation and scene sync; later runs reuse the
loaded kernels and compiled shaders, so min(run>=1) is the steady-state time
and run0 - min(run>=1) approximates time to first pixel overhead. For EEVEE,
--spp sets eevee.taa_render_samples.
"""
import os, sys, time

import bpy

HERE = os.path.dirname(os.path.abspath(__file__))
argv = sys.argv[sys.argv.index('--') + 1:]
engine, repeat, rest = 'CYCLES', 3, []
i = 0
while i < len(argv):
    if argv[i] == '--engine':
        engine = argv[i + 1]; i += 2
    elif argv[i] == '--repeat':
        repeat = max(1, int(argv[i + 1])); i += 2
    else:
        rest.append(argv[i]); i += 1
sys.argv = sys.argv[:sys.argv.index('--') + 1] + rest

# A .blend scene (make_graph_scene.py) is rendered as authored: only the
# render settings are applied here, no USD import or material rebuild.
if rest and rest[0].endswith('.blend'):
    opt = {'--size': '512', '--spp': '256', '--seed': '0', '--device': 'HIP', '--bounces': '8',
           '--min-bounces': '0'}
    for k in range(2, len(rest) - 1, 2):
        opt[rest[k]] = rest[k + 1]
    bpy.ops.wm.open_mainfile(filepath=os.path.abspath(rest[0]))
    sc = bpy.context.scene
    if opt.get('--camera') in bpy.data.objects:
        sc.camera = bpy.data.objects[opt['--camera']]
    r = sc.render
    r.engine = 'CYCLES'
    r.resolution_x = r.resolution_y = int(opt['--size'])
    r.resolution_percentage = 100
    r.image_settings.file_format = 'OPEN_EXR'
    r.image_settings.color_depth = '32'
    sc.view_settings.view_transform = 'Standard'
    cy = sc.cycles
    cy.samples = int(opt['--spp'])
    cy.seed = int(opt['--seed'])
    cy.use_denoising = cy.use_adaptive_sampling = False
    nb = int(opt['--bounces'])
    cy.max_bounces = cy.diffuse_bounces = cy.glossy_bounces = nb
    cy.transmission_bounces = cy.volume_bounces = nb
    # Bounces before Russian roulette may end a path (the bench sets the
    # same schedule for every renderer).
    cy.min_light_bounces = int(opt['--min-bounces'])
    cy.sample_clamp_direct = cy.sample_clamp_indirect = 0.0
    cy.filter_width = 1.0
    cy.device = 'CPU'
    if opt['--device'] != 'CPU':
        prefs = bpy.context.preferences.addons['cycles'].preferences
        prefs.compute_device_type = opt['--device']
        prefs.get_devices()
        for d in prefs.devices:
            d.use = d.type == opt['--device']
        if any(d.use for d in prefs.devices):
            cy.device = 'GPU'
    r.filepath = os.path.abspath(rest[1])
    src = 'import bpy\n' + 'bpy.ops.render.render(write_still=True)\n'
else:
    src = open(os.path.join(HERE, 'cycles_render.py')).read()
last = 'bpy.ops.render.render(write_still=True)'
assert src.count(last) == 1, 'cycles_render.py render call changed'


def _exr_attrs(path):
    """String attributes of an EXR header (Cycles writes its timing stats there)."""
    import struct
    out = {}
    with open(path, 'rb') as f:
        data = f.read(1 << 16)
    pos = 8
    while pos < len(data) and data[pos] != 0:
        n_end = data.index(b'\0', pos)
        t_end = data.index(b'\0', n_end + 1)
        size = struct.unpack_from('<i', data, t_end + 1)[0]
        name, typ = data[pos:n_end].decode(), data[n_end + 1:t_end].decode()
        val = data[t_end + 5:t_end + 5 + size]
        if typ == 'string':
            out[name] = val.decode(errors='replace')
        pos = t_end + 5 + size
    return out


def _secs(t):
    """'01:02.50' / '00:04.57' -> seconds."""
    sec = 0.0
    for part in t.split(':'):
        sec = sec * 60.0 + float(part)
    return sec


def _bench_render():
    sc = bpy.context.scene
    if engine != 'CYCLES':
        sc.render.engine = engine
        ee = getattr(sc, 'eevee', None)
        if ee is not None and hasattr(ee, 'taa_render_samples'):
            ee.taa_render_samples = sc.cycles.samples
    dev = sc.cycles.device if engine == 'CYCLES' else 'GPU'
    final = sc.render.filepath
    for run in range(repeat):
        # Every run writes its image: Cycles stores render_time (without scene
        # synchronization) and synchronization_time in the EXR header.
        sc.render.filepath = final if run == repeat - 1 else final[:-4] + '_run%d.exr' % run
        t0 = time.perf_counter()
        bpy.ops.render.render(write_still=True)
        ms = (time.perf_counter() - t0) * 1000.0
        extra = ''
        try:
            at = _exr_attrs(bpy.path.abspath(sc.render.filepath))
            for k, v in at.items():
                if k.startswith('cycles.') and k.endswith(('.render_time', '.synchronization_time')):
                    extra += ' %s_ms=%.1f' % (k.rsplit('.', 1)[1], _secs(v) * 1000.0)
        except (OSError, ValueError):
            pass
        print('blender-bench: engine=%s device=%s run=%d wall_ms=%.1f%s' % (engine, dev, run, ms, extra),
              flush=True)


exec(compile(src.replace(last, '_bench_render()'), 'cycles_render.py', 'exec'),
     {'__name__': '__main__', '_bench_render': _bench_render})
