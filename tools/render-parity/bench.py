#!/usr/bin/env python3
"""Shading performance benchmark: lusdview vs Blender Cycles / EEVEE.

  python3 tools/render-parity/bench.py [--node local] [--scenes graph,gold,bubblegum]
      [--renderers lusdview-hip,cycles,eevee] [--size 512] [--spp 128]
      [--bounces 8] [--repeat 3] [--out results.json]

Scenes:
  graph        MaterialX graph scene from make_graph_scene.py (generated on
               first use under <scratch>/graphbench). lusdview renders the
               exported USD (MaterialX graphs), Blender renders the .blend.
  gold, plastic, glass, bubblegum
               StandardShaderBall render-parity scenes (constant OpenPBR);
               Blender imports them through cycles_render.py as the parity
               reference does.

Metrics per (scene, renderer), over --repeat process runs:
  lusdview: trace_ms (sum of per-pass GPU time, LUSDVIEW_RT_TIMING), compile_ms
            (hiprtc compile + module load), wall_ms (whole process).
  cycles / eevee: render_ms of runs >= 1 inside one Blender process (warm
            kernels and shaders), first_ms (run 0: kernel load / shader
            compile + sync + render).
Reported: min and median. The GPU may be shared (other processes): min is the
best estimate of uncontended speed; a wide min..median spread flags
contention.

Run locally only (node "local" of the render-parity config): it reads the
node's build/blender/assets/scratch paths and GPU env (HSA_CU_MASK).
"""
import argparse, json, os, re, shlex, statistics, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
import render_parity as rp  # noqa: E402

BLENDER_DEVICE = {"hip": "HIP", "cuda": "CUDA", "optix": "OPTIX", "cpu": "CPU"}


def ex(p):
    return os.path.expanduser(p)


def run(cmd, env, log):
    t0 = time.perf_counter()
    with open(log, "w") as f:
        rc = subprocess.call(cmd, shell=True, env=env, stdout=f, stderr=subprocess.STDOUT, cwd=REPO)
    wall = (time.perf_counter() - t0) * 1000.0
    text = open(log, errors="replace").read()
    if rc != 0:
        print("  [fail rc=%d] see %s" % (rc, log))
    return wall, text, rc


def scene_files(node, scene, scratch, blender, env):
    """(usd, blend_or_None, conv_dir_or_None)."""
    if scene == "graph":
        g = os.path.join(scratch, "graphbench")
        if not os.path.exists(os.path.join(g, "scene.blend")):
            subprocess.check_call([blender, "-b", "--factory-startup", "--python",
                                   os.path.join(HERE, "make_graph_scene.py"), "--", g], env=env)
        return os.path.join(g, "usd", "scene.usda"), os.path.join(g, "scene.blend"), None
    usd, conv = rp.scene_paths(node, scene)
    return ex(usd), None, ex(conv)


def bench_lusdview(node, backend, usd, out, a, env, logdir):
    lv = ex(node.get("lusdview", node["build"].rstrip("/") + "/lusdview"))
    flag = {"hip": "--hip", "cuda": "--cuda"}[backend]
    host = "xvfb-run -a %s --backend gl" % shlex.quote(lv)
    cmd = ("%s --path-trace %s --pt-samples %d --pt-denoise off --pt-variance 0 "
           "--pt-firefly-clamp 0 --pt-max-depth %d --pt-rr-depth 99 --frames 1 --size %dx%d "
           "--camera camera --screenshot %s --linear-output %s %s %s") % (
        host, flag, a.spp, a.bounces, a.size, a.size, shlex.quote(out[:-4] + ".png"),
        shlex.quote(out), a.extra, shlex.quote(usd))
    e = dict(env)
    e.update({"LUSDVIEW_RT_TIMING": "1", "VK_DRIVER_FILES": "/dev/null", "LIBGL_ALWAYS_SOFTWARE": "1"})
    e.pop("WAYLAND_DISPLAY", None); e.pop("DISPLAY", None)
    e.update((node.get("gpu", {}).get(backend) or {}).get("env", {}))
    rows = []
    for i in range(a.repeat):
        wall, text, rc = run(cmd, e, os.path.join(logdir, "run%d.log" % i))
        m = re.search(r"\] (\d+) pass\(es\): ([\d.]+) ms total", text)
        c = re.search(r"kernel compile\+load: ([\d.]+) ms", text)
        if rc or not m:
            continue
        rows.append({"trace_ms": float(m.group(2)), "passes": int(m.group(1)),
                     "compile_ms": float(c.group(1)) if c else None, "wall_ms": wall})
    return rows


def bench_blender(node, engine, device, usd, blend, conv, out, a, env, logdir):
    blender = ex(node["blender"])
    if blend:
        src = "%s %s" % (shlex.quote(blend), shlex.quote(out))
    else:
        src = ("%s %s --mtl %s/standard_shader_ball_scene.mtl --scene-json %s/scene.json --seed 1"
               % (shlex.quote(usd), shlex.quote(out), shlex.quote(conv), shlex.quote(conv)))
    reps = a.repeat + 1 if engine == "CYCLES" else a.repeat + 2  # EEVEE optimizes shaders async
    cmd = ("%s -b --factory-startup --python %s -- %s --size %d --spp %d --bounces %d --device %s "
           "--engine %s --repeat %d") % (shlex.quote(blender), shlex.quote(os.path.join(HERE, "blender_bench.py")),
                                         src, a.size, a.spp, a.bounces, device, engine, reps)
    e = dict(env)
    e.update(node.get("cycles_env", {}))
    if engine != "CYCLES":
        e.pop("WAYLAND_DISPLAY", None); e.pop("DISPLAY", None)
    wall, text, rc = run(cmd, e, os.path.join(logdir, "blender.log"))
    runs = []
    for line in re.findall(r"blender-bench: .*", text):
        w = re.search(r"wall_ms=([\d.]+)", line)
        rt = re.search(r"render_time_ms=([\d.]+)", line)
        sy = re.search(r"synchronization_time_ms=([\d.]+)", line)
        runs.append({"wall": float(w.group(1)), "render": float(rt.group(1)) if rt else None,
                     "sync": float(sy.group(1)) if sy else None})
    if not runs:
        return []
    skip = 1 if engine == "CYCLES" else 2
    # Cycles: render_ms is its own render time without scene sync (EXR stats);
    # EEVEE has no such stat, so its render_ms is the warm render() wall time.
    return [{"first_ms": runs[0]["wall"], "render_ms": r["render"] if r["render"] is not None else r["wall"],
             "call_ms": r["wall"], "sync_ms": r["sync"], "wall_ms": wall} for r in runs[skip:]]


def summarize(rows, key):
    v = [r[key] for r in rows if r.get(key) is not None]
    if not v:
        return None
    return {"min": min(v), "median": statistics.median(v), "n": len(v)}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--node", default="local")
    ap.add_argument("--scenes", default="graph,gold,bubblegum")
    ap.add_argument("--renderers", default="lusdview-hip,cycles,eevee")
    ap.add_argument("--cycles-device", default="hip", choices=sorted(BLENDER_DEVICE))
    ap.add_argument("--size", type=int, default=512)
    ap.add_argument("--spp", type=int, default=128)
    ap.add_argument("--bounces", type=int, default=8)
    ap.add_argument("--repeat", type=int, default=3)
    ap.add_argument("--extra", default="", help="extra lusdview args")
    ap.add_argument("--lusdview", default=None, help="lusdview binary (default: the node's build)")
    ap.add_argument("--label", default="", help="tag stored with the results (e.g. a commit)")
    ap.add_argument("--out", default=None)
    a = ap.parse_args()
    for k in ("blender", "build", "repo", "assets", "scratch", "lightrt"):
        setattr(a, k, None)
    a.local_scratch = rp.local_path(os.environ.get("RENDER_PARITY_SCRATCH", "/tmp/render-parity"))
    node = rp.get_node(a)
    if a.lusdview:
        node["lusdview"] = os.path.abspath(a.lusdview)
    if node.get("ssh"):
        sys.exit("bench.py runs on the local node only")
    scratch = ex(node["scratch"])
    env = dict(os.environ)
    rocm = rp.rocm_env_prefix()
    libdir = subprocess.run(rocm + ' echo "$LD_LIBRARY_PATH"', shell=True, capture_output=True,
                            text=True, executable="/bin/bash").stdout.strip()
    if libdir:
        env["LD_LIBRARY_PATH"] = libdir
    stamp = time.strftime("%Y%m%d-%H%M%S")
    root = os.path.join(scratch, "bench", stamp)
    results = {"label": a.label, "stamp": stamp, "size": a.size, "spp": a.spp, "bounces": a.bounces,
               "repeat": a.repeat, "rows": []}
    for scene in a.scenes.split(","):
        usd, blend, conv = scene_files(node, scene, scratch, ex(node["blender"]), env)
        for r in a.renderers.split(","):
            logdir = os.path.join(root, scene, r)
            os.makedirs(logdir, exist_ok=True)
            out = os.path.join(logdir, "out.exr")
            print("%s / %s ..." % (scene, r), flush=True)
            if r.startswith("lusdview-"):
                rows = bench_lusdview(node, r.split("-", 1)[1], usd, out, a, env, logdir)
                s = {"trace_ms": summarize(rows, "trace_ms"), "compile_ms": summarize(rows, "compile_ms"),
                     "wall_ms": summarize(rows, "wall_ms")}
            elif r in ("cycles", "eevee"):
                engine = "CYCLES" if r == "cycles" else "BLENDER_EEVEE"
                rows = bench_blender(node, engine, BLENDER_DEVICE[a.cycles_device], usd, blend, conv,
                                     out, a, env, logdir)
                s = {"render_ms": summarize(rows, "render_ms"), "first_ms": summarize(rows, "first_ms")}
            else:
                sys.exit("unknown renderer " + r)
            results["rows"].append({"scene": scene, "renderer": r, "summary": s, "runs": rows,
                                    "image": out})
            print("  " + json.dumps(s), flush=True)
    path = a.out or os.path.join(root, "results.json")
    json.dump(results, open(path, "w"), indent=1)
    print("\n| scene | renderer | render ms (min / median) | per-sample ms | first / compile ms |")
    print("|---|---|---|---|---|")
    for row in results["rows"]:
        s = row["summary"]
        main_ = s.get("trace_ms") or s.get("render_ms")
        extra = s.get("compile_ms") or s.get("first_ms")
        if not main_:
            print("| %s | %s | failed | | |" % (row["scene"], row["renderer"]))
            continue
        print("| %s | %s | %.0f / %.0f | %.2f | %s |" % (
            row["scene"], row["renderer"], main_["min"], main_["median"], main_["min"] / a.spp,
            "%.0f" % extra["min"] if extra else "-"))
    print("\nresults:", path)


if __name__ == "__main__":
    main()
