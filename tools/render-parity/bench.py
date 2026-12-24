#!/usr/bin/env python3
"""Render time and GPU memory: lusdview backends vs Blender Cycles / EEVEE.

  python3 tools/render-parity/bench.py [--scenes graph,graph-const,gold,bubblegum]
      [--renderers lusdview-hip,cycles,eevee] [--cycles-device HIP]
      [--size 512] [--spp 128] [--bounces 8] [--min-bounces 0] [--repeat 3] [--out results.json]

Paths come from a render-parity node config (--node, see SETUP.md) or from
--lusdview / --blender / --assets / --scratch; GPU environment from the node's
gpu.<class>.env and cycles_env, plus any --env KEY=VALUE.

Scenes:
  graph        MaterialX graph scene (make_graph_scene.py, generated on first
               use under <scratch>/graphbench). lusdview renders its MaterialX
               export, Blender the .blend.
  graph-const  The same scene with every graph removed (make_graph_scene.py
               --const): its time is the graph scene's cost without graphs.
  stress       Shading stress scene (make_stress_scene.py, generated on first use
               under <scratch>/stressbench, ~40 min for its 96 4K textures):
               256 distinct procedural/texture graphs on 256 unique spheres,
               6.5M triangles. Pair it with --vram-budget (e.g. 4) to check
               that lusdview fits a device budget; Blender reports its peak.
  gold, plastic, glass, bubblegum and registered variants
               StandardShaderBall render-parity scenes; Blender imports them
               through cycles_render.py as the parity reference does.

Renderers: lusdview-hip, lusdview-cuda (queue wavefront, WF2),
lusdview-cuda-mk (CUDA megakernel),
lusdview-vk (Vulkan ray query), lusdview-slang (native Slang compute BVH),
cycles (on --cycles-device), eevee.

Per (scene, renderer):
  render_ms  lusdview: the backend's own trace time (LUSDVIEW_RT_TIMING; setup
             and readback excluded). Cycles: render_time from its EXR header
             (scene sync excluded). EEVEE: the render() call after warm-up.
  first_ms   lusdview: kernel/pipeline compile + load when logged. Blender:
             the first render() call (kernel load / shader compile + sync).
  vram_mib   peak device memory of the renderer process (gpumem.py), sampled
             every --mem-interval s. For Blender it spans all runs.
min and median over --repeat. The GPU may be shared: min is the best
estimate of uncontended speed; a wide min..median spread flags contention.
"""
import argparse, json, os, re, shlex, statistics, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
import gpumem  # noqa: E402
import render_parity as rp  # noqa: E402

# renderer -> (lusdview backend flags, GPU class for node env, extra env)
LUSDVIEW = {
    "lusdview-hip": ("--hip", "hip", {}),
    "lusdview-cuda": ("--cuda", "cuda", {}),
    "lusdview-cuda-mk": ("--cuda", "cuda", {"LUSDVIEW_CUDA_WF2": "0"}),
    "lusdview-vk": ("--backend vk", "vk", {"LUSDVIEW_RT_ALLOW_COLD_COMPILE": "1"}),
    "lusdview-slang": ("--backend vk", "vk", {"LUSDVIEW_RT_ALLOW_COLD_COMPILE": "1",
                                              "LUSDVIEW_RT_SLANG": "native",
                                              "LUSDVIEW_RT_FORCE_SW": "1"}),
}
# Backend timing lines printed with LUSDVIEW_RT_TIMING=1: (pattern, to-ms scale)
TRACE_RE = [(r"\[hip_raytracer\] \d+ pass\(es\): ([\d.]+) ms total", 1.0),
            (r"\[cuda_rt\] trace ([\d.]+) ms", 1.0),
            (r"\[vk_rt\] path trace \d+ spp: ([\d.]+) ms", 1.0)]
COMPILE_RE = [(r"kernel compile\+load: ([\d.]+) ms", 1.0),
              (r"CUDA kernel stages ready in ([\d.]+) s", 1000.0),
              (r"RT compute pipeline: ([\d.]+) s", 1000.0)]
# Generated scenes: name -> (scratch subdirectory, generator script, its flags)
GRAPH_SCENES = {"graph": ("graphbench", "make_graph_scene.py", []),
                "graph-const": ("graphbench-const", "make_graph_scene.py", ["--const"]),
                "stress": ("stressbench", "make_stress_scene.py", [])}


def ex(p):
    return os.path.expanduser(p) if p else p


def last_match(patterns, text):
    for pat, scale in patterns:
        m = re.findall(pat, text)
        if m:
            return float(m[-1]) * scale
    return None


def run(cmd, env, log, interval):
    """Run cmd (shell) with its GPU memory sampled: (wall_ms, log text, rc, peak MiB)."""
    t0 = time.perf_counter()
    with open(log, "w") as f:
        p = subprocess.Popen(cmd, shell=True, env=env, stdout=f, stderr=subprocess.STDOUT,
                             cwd=REPO, executable="/bin/bash")
        with gpumem.GpuMemSampler(p.pid, interval) as mem:
            rc = p.wait()
    wall = (time.perf_counter() - t0) * 1000.0
    text = open(log, errors="replace").read()
    if rc != 0:
        print("  [fail rc=%d] see %s" % (rc, log))
    return wall, text, rc, mem.peak_mib


def scene_files(node, scene, scratch, blender, env):
    """(usd, blend or None, parity conversion dir or None)."""
    if scene in GRAPH_SCENES:
        sub, script, flags = GRAPH_SCENES[scene]
        g = os.path.join(scratch, sub)
        if not os.path.exists(os.path.join(g, "scene.blend")):
            if not blender:
                sys.exit("scene %s: generate it with Blender (--blender) first" % scene)
            subprocess.check_call([blender, "-b", "--factory-startup", "--python",
                                   os.path.join(HERE, script), "--", g] + flags, env=env)
        return os.path.join(g, "usd", "scene.usda"), os.path.join(g, "scene.blend"), None
    usd, conv = rp.scene_paths(node, scene)
    return ex(usd), None, ex(conv)


def bench_lusdview(node, r, usd, out, a, env, logdir):
    flags, cls, extra = LUSDVIEW[r]
    lv = ex(node.get("lusdview") or node["build"].rstrip("/") + "/lusdview")
    if cls in ("hip", "cuda"):
        # CUDA/HIP trace after the frame loop; a software GL host loads the scene.
        host = "xvfb-run -a %s --backend gl" % shlex.quote(lv)
        frames = 1
    else:
        host = "%s --headless" % shlex.quote(lv)
        frames = a.spp  # the loop runs until the target samples are accumulated
    cmd = ("%s %s --path-trace --pt-samples %d --pt-denoise off --pt-variance 0 "
           "--pt-firefly-clamp 0 --pt-max-depth %d --pt-rr-depth %d --frames %d --size %dx%d "
           "--camera %s --screenshot %s --linear-output %s %s %s") % (
        host, flags, a.spp, a.bounces, a.min_bounces + 2, frames, a.size, a.size, shlex.quote(a.camera),
        shlex.quote(out[:-4] + ".png"), shlex.quote(out),
        ("--vram-budget %g " % a.vram_budget if a.vram_budget else "") + a.extra, shlex.quote(usd))
    e = dict(env)
    e.update((node.get("gpu", {}).get(cls) or {}).get("env", {}))
    e.update(extra)
    e["LUSDVIEW_RT_TIMING"] = "1"
    e.pop("WAYLAND_DISPLAY", None); e.pop("DISPLAY", None)
    if cls in ("hip", "cuda"):
        e["VK_DRIVER_FILES"] = "/dev/null"
        e["LIBGL_ALWAYS_SOFTWARE"] = "1"
    rows = []
    for i in range(a.repeat):
        wall, text, rc, vram = run(cmd, e, os.path.join(logdir, "run%d.log" % i), a.mem_interval)
        trace = last_match(TRACE_RE, text)
        if rc or trace is None:
            continue
        rows.append({"render_ms": trace, "first_ms": last_match(COMPILE_RE, text),
                     "wall_ms": wall, "vram_mib": vram})
    return rows


def bench_blender(node, engine, usd, blend, conv, out, a, env, logdir):
    blender = ex(node.get("blender"))
    if not blender:
        print("  [skip] no Blender configured")
        return []
    if blend:
        src = "%s %s --camera %s" % (shlex.quote(blend), shlex.quote(out), shlex.quote(a.camera))
    else:
        src = ("%s %s --camera %s --mtl %s/standard_shader_ball_scene.mtl --scene-json %s/scene.json"
               " --seed 1" % (shlex.quote(usd), shlex.quote(out), shlex.quote(a.camera),
                              shlex.quote(conv), shlex.quote(conv)))
    warmup = a.cycles_warmup if engine == "CYCLES" else a.eevee_warmup
    cmd = ("%s -b --factory-startup --python %s -- %s --size %d --spp %d --bounces %d --device %s "
           "--engine %s --repeat %d --min-bounces %d") % (
                                         shlex.quote(blender), shlex.quote(os.path.join(HERE, "blender_bench.py")),
                                         src, a.size, a.spp, a.bounces, a.cycles_device, engine,
                                         warmup + a.repeat, a.min_bounces)
    e = dict(env)
    e.update(node.get("cycles_env", {}))
    e.pop("WAYLAND_DISPLAY", None); e.pop("DISPLAY", None)
    wall, text, rc, vram = run(cmd, e, os.path.join(logdir, "blender.log"), a.mem_interval)
    runs = []
    for line in re.findall(r"blender-bench: .*", text):
        w = re.search(r"wall_ms=([\d.]+)", line)
        rt = re.search(r"render_time_ms=([\d.]+)", line)
        runs.append({"wall": float(w.group(1)), "render": float(rt.group(1)) if rt else None})
    if len(runs) <= warmup:
        return []
    return [{"first_ms": runs[0]["wall"],
             "render_ms": r["render"] if r["render"] is not None else r["wall"],
             "call_ms": r["wall"], "wall_ms": wall, "vram_mib": vram} for r in runs[warmup:]]


def summarize(rows, key):
    v = [r[key] for r in rows if r.get(key) is not None]
    if not v:
        return None
    return {"min": min(v), "median": statistics.median(v), "max": max(v), "n": len(v)}


def make_node(a):
    """Paths and GPU env: the render-parity node config (--node), overridden by flags."""
    for k in ("build", "repo", "assets", "lightrt"):
        setattr(a, k, None)
    node = {}
    if a.node:
        try:
            node = rp.get_node(a)
        except SystemExit:
            if not (a.lusdview and a.scratch):
                raise
    if node.get("ssh"):
        sys.exit("bench.py runs on the machine it is started on; run it there "
                 "(e.g. in the node's shipped worktree) with --lusdview/--blender paths")
    for k, v in (("lusdview", a.lusdview), ("blender", a.blender), ("assets", a.assets_dir),
                 ("scratch", a.scratch)):
        if v:
            node[k] = os.path.abspath(ex(v))
    node.setdefault("name", a.node or "local")
    if "scratch" not in node:
        sys.exit("need --scratch (or a node config)")
    if "lusdview" not in node and "build" not in node:
        sys.exit("need --lusdview (or a node config with build)")
    return node


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--node", default=os.environ.get("RENDER_PARITY_NODE", "local"),
                    help="render-parity node config entry ('' for none)")
    ap.add_argument("--lusdview", help="lusdview binary (default: the node's build)")
    ap.add_argument("--blender", help="Blender executable (default: the node's)")
    ap.add_argument("--assets", dest="assets_dir", help="lightusd-assets checkout")
    ap.add_argument("--scratch", help="output directory root")
    ap.add_argument("--env", action="append", default=[], metavar="KEY=VALUE",
                    help="extra environment for every renderer")
    ap.add_argument("--scenes", default="graph,graph-const,gold,bubblegum")
    ap.add_argument("--renderers", default="lusdview-hip,cycles,eevee")
    ap.add_argument("--cycles-device", default="HIP", help="Cycles device: HIP, CUDA, OPTIX, METAL, CPU...")
    ap.add_argument("--camera", default="camera")
    ap.add_argument("--size", type=int, default=512)
    ap.add_argument("--spp", type=int, default=128)
    ap.add_argument("--bounces", type=int, default=8)
    ap.add_argument("--min-bounces", type=int, default=0,
                    help="bounces before Russian roulette may end a path, for every renderer "
                         "(Cycles min_light_bounces, Blender's default 0; lusdview "
                         "--pt-rr-depth N+2: both then roulette from the second hit on)")
    ap.add_argument("--repeat", type=int, default=3)
    ap.add_argument("--cycles-warmup", type=int, default=1,
                    help="Cycles renders excluded from timing (kernel load)")
    ap.add_argument("--eevee-warmup", type=int, default=2,
                    help="EEVEE renders excluded (shader compile, then its optimized pass)")
    ap.add_argument("--mem-interval", type=float, default=0.25, help="GPU memory sampling period (s)")
    ap.add_argument("--extra", default="", help="extra lusdview args")
    ap.add_argument("--vram-budget", type=float, default=0.0,
                    help="lusdview device memory budget in GiB (its --vram-budget)")
    ap.add_argument("--label", default="", help="tag stored with the results (e.g. a commit)")
    ap.add_argument("--out", default=None)
    a = ap.parse_args()
    a.local_scratch = rp.local_path(os.environ.get("RENDER_PARITY_SCRATCH", "/tmp/render-parity"))
    node = make_node(a)
    scratch = ex(node["scratch"])
    env = dict(os.environ)
    for kv in a.env:
        k, _, v = kv.partition("=")
        env[k] = v
    libdir = subprocess.run(rp.rocm_env_prefix() + ' echo "$LD_LIBRARY_PATH"', shell=True,
                            capture_output=True, text=True, executable="/bin/bash").stdout.strip()
    if libdir:
        env["LD_LIBRARY_PATH"] = libdir
    stamp = time.strftime("%Y%m%d-%H%M%S")
    root = os.path.join(scratch, "bench", stamp)
    results = {"label": a.label, "stamp": stamp, "node": node.get("name"), "size": a.size,
               "spp": a.spp, "bounces": a.bounces, "min_bounces": a.min_bounces, "repeat": a.repeat,
               "cycles_device": a.cycles_device, "rows": []}
    for scene in a.scenes.split(","):
        usd, blend, conv = scene_files(node, scene, scratch, ex(node.get("blender")), env)
        for r in a.renderers.split(","):
            logdir = os.path.join(root, scene, r)
            os.makedirs(logdir, exist_ok=True)
            out = os.path.join(logdir, "out.exr")
            print("%s / %s ..." % (scene, r), flush=True)
            if r in LUSDVIEW:
                rows = bench_lusdview(node, r, usd, out, a, env, logdir)
            elif r in ("cycles", "eevee"):
                rows = bench_blender(node, "CYCLES" if r == "cycles" else "BLENDER_EEVEE",
                                     usd, blend, conv, out, a, env, logdir)
            else:
                sys.exit("unknown renderer %s (have: %s, cycles, eevee)" % (r, ", ".join(LUSDVIEW)))
            s = {k: summarize(rows, k) for k in ("render_ms", "first_ms", "vram_mib", "wall_ms")}
            results["rows"].append({"scene": scene, "renderer": r, "summary": s, "runs": rows,
                                    "image": out})
            print("  " + json.dumps({k: v and round(v["min"], 1) for k, v in s.items()}), flush=True)
    path = a.out or os.path.join(root, "results.json")
    json.dump(results, open(path, "w"), indent=1)
    print("\n| scene | renderer | render ms (min / median) | ms/spp | first ms | peak VRAM MiB |")
    print("|---|---|---|---|---|---|")
    for row in results["rows"]:
        s = row["summary"]
        if not s["render_ms"]:
            print("| %s | %s | failed | | | |" % (row["scene"], row["renderer"]))
            continue
        f, m = s["first_ms"], s["vram_mib"]
        print("| %s | %s | %.0f / %.0f | %.2f | %s | %s |" % (
            row["scene"], row["renderer"], s["render_ms"]["min"], s["render_ms"]["median"],
            s["render_ms"]["min"] / a.spp, "%.0f" % f["min"] if f else "-",
            "%.0f" % m["max"] if m else "-"))
    print("\nresults:", path)


if __name__ == "__main__":
    main()
