#!/usr/bin/env python3
"""render_parity.py - render StandardShaderBall scenes with lusdview / lusdrender /
lightrt backends and Blender Cycles on a configurable node, and compare.

Subcommands (see SKILL.md for the iteration procedure):
  nodes                         list configured nodes
  prepare  [--scenes ...]       USD -> lightrt OBJ/MTL conversion + USD wrappers (needs pxr python)
  variant  NAME --material M --set input=v [...]   make a variant scene on the node
  build    [--targets lusdview]  ninja the node's build dir
  shaders                       regenerate Vulkan embedded SPIR-V for changed .comp only
  run      --scenes a,b --renderers r1,r2 [--spp N --size N --bounces N ...]
  compare  --scenes a,b --renderers r1,r2 [--ref cycles] [--tol 0.01]
  grid     A.exr B.exr [--box 8]

Node config: $RENDER_PARITY_NODES, <repo>/.local/render-parity/nodes.json or
~/.config/render-parity/nodes.json (see SETUP.md; template:
nodes.example.json). A node with "ssh" set runs commands over ssh; outputs are
rsync'ed back into the local scratch. Comparison always runs locally.
"""
import argparse, hashlib, json, os, shlex, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
BASE_SCENES = ("gold", "plastic", "glass", "bubblegum")
# Renderer -> (run-order class, family). Vulkan runs last to limit interference
# with the desktop; HIP/CPU fill gaps first.
RENDERERS = {
    "lusdrender-cpu": ("cpu", "lusdrender"), "lightrt-cpu": ("cpu", "lightrt"),
    "lusdview-hip": ("hip", "lusdview"), "lusdrender-hip": ("hip", "lusdrender"),
    "lightrt-hip": ("hip", "lightrt"), "cycles": ("ref", "cycles"),
    "lusdview-cuda": ("cuda", "lusdview"), "lusdrender-cuda": ("cuda", "lusdrender"),
    "lusdview-metal": ("metal", "lusdview"), "lusdview-opencl": ("opencl", "lusdview"),
    "lusdview-vk": ("vk", "lusdview"), "lusdview-vk-sw": ("vk", "lusdview"),
    "lusdrender-vk": ("vk", "lusdrender"),
    "lusdview-d3d12-sw": ("d3d12", "lusdview"),
}
ORDER = {"cpu": 0, "hip": 1, "cuda": 1, "metal": 1, "opencl": 1, "ref": 2, "vk": 3,
         "d3d12": 3}
BALL_CROP_256 = (64, 32, 192, 160)


# ---------------------------------------------------------------- config / exec
def load_nodes():
    path = os.environ.get("RENDER_PARITY_NODES")
    if not path:
        repo_local = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..",
                                  ".local", "render-parity", "nodes.json")
        path = (os.path.normpath(repo_local) if os.path.exists(repo_local)
                else os.path.expanduser("~/.config/render-parity/nodes.json"))
    if not os.path.exists(path):
        sys.exit("no node config at %s (copy %s/nodes.example.json there)" % (path, HERE))
    return json.load(open(path)), path


def get_node(args):
    nodes, _ = load_nodes()
    if args.node not in nodes:
        sys.exit("unknown node %r (have: %s)" % (args.node, ", ".join(nodes)))
    n = dict(nodes[args.node])
    n["name"] = args.node
    for k in ("blender", "build", "repo", "assets", "scratch", "lightrt"):
        v = getattr(args, k, None)
        if v:
            n[k] = v
    for k in ("repo", "build", "assets", "scratch"):
        if k not in n:
            sys.exit("node %s: missing %r" % (args.node, k))
    return n


def q(p):
    """Shell-quote, keeping a leading ~/ expandable on the target host."""
    p = str(p)
    if p.startswith("~/"):
        return '"$HOME"/' + shlex.quote(p[2:])
    return shlex.quote(p)


def local_path(p):
    return os.path.expanduser(str(p))


def is_remote(node):
    return bool(node.get("ssh"))


def sh(node, cmd, env=None, dry=False, check=True, capture=False):
    # Headless always (GUI windows steal focus); env exported so it reaches every
    # command of a compound line. Remote nodes get the script on stdin of
    # node["shell"] (default "bash -s"; Windows: Git Bash, e.g.
    # "& 'C:\\Program Files\\Git\\bin\\bash.exe' -s" since the ssh login shell
    # is PowerShell), which avoids nested quoting.
    envs = "".join("export %s=%s; " % (k, shlex.quote(str(v))) for k, v in (env or {}).items())
    pre = ("export PATH=%s:$PATH; " % node["path"]) if node.get("path") else ""
    full = "cd %s && unset WAYLAND_DISPLAY DISPLAY; %s%s%s" % (q(node["repo"]), pre, envs, cmd)
    print("[%s] %s" % (node["name"], full), flush=True)
    if dry:
        return ""
    if is_remote(node):
        argv = ["ssh", "-o", "BatchMode=yes", node["ssh"], node.get("shell", "bash -s")]
        r = subprocess.run(argv, input=full + "\n", stdout=subprocess.PIPE if capture else None,
                           universal_newlines=True)
    else:
        r = subprocess.run(["bash", "-lc", full], stdout=subprocess.PIPE if capture else None,
                           universal_newlines=True)
    if check and r.returncode != 0:
        print("  -> rc=%d" % r.returncode, file=sys.stderr)
    return r.stdout if capture else r.returncode


def scp_path(p):
    """Node path -> scp source path: Git Bash /d/x -> D:/x; ~/x stays."""
    import re
    m = re.match(r"^/([a-zA-Z])/(.*)$", p)
    return "%s:/%s" % (m.group(1).upper(), m.group(2)) if m else p


def fetch(node, remote, local, dry=False):
    os.makedirs(os.path.dirname(local), exist_ok=True)
    if not is_remote(node):
        return
    cmd = ["scp", "-q", "-o", "BatchMode=yes", "%s:%s" % (node["ssh"], scp_path(remote)), local]
    print("[fetch] " + " ".join(cmd))
    if not dry:
        subprocess.run(cmd)


def push(node, local, remote, dry=False):
    """Copy a local file to the node (scp)."""
    if not is_remote(node):
        return
    cmd = ["scp", "-q", "-o", "BatchMode=yes", local, "%s:%s" % (node["ssh"], scp_path(remote))]
    print("[push] " + " ".join(cmd))
    if not dry:
        subprocess.run(cmd, check=True)


def gl_host(node, r):
    """True when lusdview should run under xvfb with the software-GL window
    instead of --headless (which hosts on Vulkan): avoid_vulkan nodes for
    HIP/OpenCL, plus any renderer listed in the node's "gl_host" (e.g. CUDA on
    a node where headless would otherwise pick Vulkan)."""
    if r in node.get("gl_host", []):
        return True
    return node.get("avoid_vulkan", False) and r in ("lusdview-hip", "lusdview-opencl")


def node_commit(node, dry):
    if dry:
        return "DRYRUN"
    out = sh(node, "git rev-parse --short HEAD; git diff --quiet HEAD -- . ':!resume.md' || echo dirty",
             capture=True) or ""
    parts = out.split()
    return parts[0] + ("-dirty" if "dirty" in parts[1:] else "") if parts else "unknown"


def rocm_env_prefix():
    return ('export LD_LIBRARY_PATH="$(dirname "$(find /opt/rocm* -name libamdhip64.so 2>/dev/null | head -1)")'
            ':${LD_LIBRARY_PATH:-}";')


# ------------------------------------------------------------------- scenes
def scenes_registry():
    return json.load(open(os.path.join(HERE, "scenes.json")))


def scene_paths(node, scene):
    """(usd, conv_dir) on the node for a base scene or a registered/created variant."""
    assets = node["assets"].rstrip("/")
    if scene in BASE_SCENES:
        conv = "%s/lightrt/standard_shader_ball_%s" % (assets, scene)
        return conv + "/usd/scene.usda", conv
    vdir = "%s/variants/%s" % (node["scratch"].rstrip("/"), scene)
    return vdir + "/scene.usda", vdir + "/conv"


def ensure_variant(node, scene, dry):
    if scene in BASE_SCENES:
        return
    reg = scenes_registry().get("variants", {})
    if scene not in reg:
        return  # assume created with `variant`
    v = reg[scene]
    sets = " ".join("--set %s" % shlex.quote(s) for s in v["set"])
    sh(node, "python3 tools/render-parity/variants.py --assets %s --material %s %s --out %s" % (
        q(node["assets"]), v["material"], sets, q("%s/variants/%s" % (node["scratch"].rstrip("/"), scene))), dry=dry)


# ---------------------------------------------------------------- renderers
def render_cmd(node, r, usd, conv, out, a):
    build = node["build"].rstrip("/")
    lv = node.get("lusdview", build + "/lusdview")
    lr = node.get("lusdrender", build + "/lusdrender")
    mr = node.get("lightrt", "").rstrip("/") + "/examples/mtlxrender"  # optional unless lightrt-* runs
    png = out[:-4] + ".png"
    env = {}
    gpu = node.get("gpu", {})
    if r.startswith("lusdview-"):
        backend = {"lusdview-hip": "--hip", "lusdview-cuda": "--cuda",
                   "lusdview-metal": "--metal-rt", "lusdview-opencl": "--opencl-rt", "lusdview-vk": "--backend vk", "lusdview-vk-sw": "--backend vk",
                   # D3D12 is headless-only; the Vulkan host just loads the scene.
                   "lusdview-d3d12-sw": "--backend vk --d3d12"}[r]
        no_vk = gl_host(node, r)
        host = "xvfb-run -a %s --backend gl" % q(lv) if no_vk else "%s --headless" % q(lv)
        # One window frame establishes the scene; the screenshot path then
        # renders the full requested sample count using HIP/OpenCL.
        frames = 1 if no_vk else 8000
        cmd = ("%s --path-trace %s --pt-samples %d --pt-max-sss-events %d --pt-denoise off "
               "--pt-variance 0 --pt-firefly-clamp 0 --pt-max-depth %d --pt-rr-depth 99 --frames %d "
               "--size %dx%d --camera camera --screenshot %s --linear-output %s %s %s") % (
            host, backend, a.spp, a.sss_events, a.bounces, frames, a.size, a.size,
            q(png), q(out), a.extra, q(usd))
    elif r.startswith("lusdrender-"):
        # Flags from tools/lusdrender/lusdr_args.cc; verify against `lusdrender --help` on first use.
        backend = {"lusdrender-cpu": "", "lusdrender-hip": "--hip", "lusdrender-cuda": "--cuda",
                   "lusdrender-vk": "--vk"}[r]
        cmd = ("%s %s %s --path-trace %s --pt-samples %d --pt-seed %d --pt-max-depth %d --pt-rr-depth 99 "
               "--pt-variance 0 --width %d --height %d --camera camera --linear-output %s %s") % (
            q(lr), q(usd), q(png), backend, a.spp, a.seed, a.bounces, a.size, a.size, q(out), a.extra)
    elif r.startswith("lightrt-"):
        # lightrt counts the camera segment: --bounces N+1 == lusdview/Cycles depth N.
        cmd = ("%s/mtlxrender --tobj %s/standard_shader_ball_scene.obj --w %d --h %d --spp %d --bounces %d "
               "--backend %s %s --out %s") % (q(mr), q(conv), a.size, a.size, a.spp, a.bounces + 1,
                                               r.split("-")[1], a.lightrt_args, q(out))
    elif r == "cycles":
        cmd = ("%s -b --factory-startup --python tools/render-parity/cycles_render.py -- %s %s --size %d "
               "--spp %d --bounces %d --seed %d --device %s --mtl %s/standard_shader_ball_scene.mtl "
               "--scene-json %s/scene.json") % (q(node["blender"]), q(usd), q(out), a.size, a.ref_spp,
                                                a.bounces, a.seed, node.get("cycles_device", "CPU"), q(conv), q(conv))
        env.update(node.get("cycles_env", {}))
    else:
        sys.exit("unknown renderer " + r)
    cls = RENDERERS[r][0]
    gpu_classes = ("hip", "cuda", "vk", "metal", "opencl", "d3d12")
    if cls in gpu_classes and gpu.get(cls) is None and r != "cycles":
        return None, None
    env.update((gpu.get(cls) or {}).get("env", {}) if cls in gpu_classes else {})
    if r.startswith("lusdview-") and gl_host(node, r):
        # Keep the GL host on software and prevent its capability probe from
        # opening a hardware Vulkan driver, even if node env overrides exist.
        env["VK_DRIVER_FILES"] = "/dev/null"
        env["LIBGL_ALWAYS_SOFTWARE"] = "1"
    if r in ("lusdview-vk", "lusdview-vk-sw"):
        env["LUSDVIEW_RT_ALLOW_COLD_COMPILE"] = "1"
    if r == "lusdview-vk-sw":
        env["LUSDVIEW_RT_FORCE_SW"] = "1"
    if cls == "hip" or (r == "cycles" and node.get("cycles_device") == "HIP"):
        cmd = rocm_env_prefix() + " " + cmd
    return cmd, env


def cycles_key(node, scene, a):
    h = hashlib.sha1()
    h.update(open(os.path.join(HERE, "cycles_render.py"), "rb").read())
    reg = scenes_registry().get("variants", {}).get(scene)
    h.update(json.dumps([scene, reg, a.size, a.ref_spp, a.seed, a.bounces], sort_keys=True).encode())
    return "%s_%d_%d_s%d_b%d_%s.exr" % (scene, a.size, a.ref_spp, a.seed, a.bounces, h.hexdigest()[:10])


def out_paths(node, scene, r, a, commit):
    """(node-side path, local path) for a render."""
    if r == "cycles":
        rel = "cycles/" + cycles_key(node, scene, a)
    else:
        rel = "%s/%s/%s/%s_%d_%d.exr" % (node["name"], commit, scene, r, a.size, a.spp)
    return node["scratch"].rstrip("/") + "/" + rel, os.path.join(local_path(a.local_scratch), rel)


# ---------------------------------------------------------------- commands
def cmd_nodes(a):
    nodes, path = load_nodes()
    print(path)
    for k, v in nodes.items():
        print("  %-10s ssh=%-10s gpu=%s blender=%s" % (k, v.get("ssh") or "(local)",
                                                     ",".join(x for x, y in v.get("gpu", {}).items() if y is not None),
                                                     v.get("blender")))


def cmd_prepare(a):
    node = get_node(a)
    py = node.get("pxr_python", "python3")
    mr = node["lightrt"].rstrip("/") + "/examples/mtlxrender"
    src = node["assets"].rstrip("/") + "/usd-wg/assets/full_assets/StandardShaderBall/standard_shader_ball_scene.usda"
    for s in a.scenes.split(","):
        conv = "%s/lightrt/standard_shader_ball_%s" % (node["assets"].rstrip("/"), s)
        sh(node, "%s %s/tools/usd2objmtl.py %s -o %s --example %s && "
                 "python3 tools/render-parity/variants.py --assets %s --material %s --base-wrapper" % (
            q(py), q(mr), q(src), q(conv), s, q(node["assets"]), s), dry=a.dry_run)


def cmd_variant(a):
    node = get_node(a)
    sets = " ".join("--set %s" % shlex.quote(s) for s in a.set)
    sh(node, "python3 tools/render-parity/variants.py --assets %s --material %s %s --out %s" % (
        q(node["assets"]), a.material, sets, q("%s/variants/%s" % (node["scratch"].rstrip("/"), a.name))),
       dry=a.dry_run)


def cmd_ship(a):
    """Ship this checkout's HEAD to the node as branch `render-parity` in a
    dedicated worktree (node["repo"]), fetched into node["repo_base"]."""
    node = get_node(a)
    if not is_remote(node):
        sys.exit("ship: node %s is local" % node["name"])
    base = a.base or node.get("bundle_base")
    if not base:
        sys.exit("ship: give --base COMMIT present on the node (or bundle_base in nodes.json)")
    lb = os.path.join(local_path(a.local_scratch), "ship-%s.bundle" % node["name"])
    os.makedirs(os.path.dirname(lb), exist_ok=True)
    cmd = ["git", "bundle", "create", lb, "%s..HEAD" % base]
    print(" ".join(cmd))
    if not a.dry_run:
        subprocess.run(cmd, check=True)
    rb = node["scratch"].rstrip("/") + "/ship.bundle"
    sh(dict(node, repo="~" if node["scratch"].startswith("~") else "/"), "mkdir -p %s" % q(node["scratch"]),
       dry=a.dry_run)
    push(node, lb, rb, a.dry_run)
    wt = node["repo"]
    # Per-node branch: nodes sharing one repo_base each need their own branch,
    # because git checks a branch out in only one worktree.
    br = node.get("branch", "render-parity")
    sh(dict(node, repo=node["repo_base"]),
       "git fetch %s HEAD && git update-ref refs/heads/%s FETCH_HEAD && "
       "if [ -e %s ]; then cd %s && git reset -q --hard %s; "
       "else git worktree add %s %s; fi && cd %s && git log --oneline -1" % (
           q(rb), br, q(wt), q(wt), br, q(wt), br, q(wt)), dry=a.dry_run)


def cmd_assets(a):
    """Send the StandardShaderBall source to the node and write its base-scene
    USD wrappers (node-local absolute paths). Cycles/lightrt conversions stay
    on the node that renders the Cycles reference."""
    node = get_node(a)
    if not is_remote(node):
        sys.exit("assets: node %s is local (use prepare)" % node["name"])
    nodes, _ = load_nodes()
    la = local_path(nodes["local"]["assets"])
    tgz = os.path.join(local_path(a.local_scratch), "ssb-assets.tgz")
    os.makedirs(os.path.dirname(tgz), exist_ok=True)
    cmd = ["tar", "czf", tgz, "-C", la, "usd-wg/assets/full_assets/StandardShaderBall"]
    print(" ".join(cmd))
    if not a.dry_run:
        subprocess.run(cmd, check=True)
    rt = node["scratch"].rstrip("/") + "/ssb-assets.tgz"
    push(node, tgz, rt, a.dry_run)
    py = node.get("python", "python3")
    mats = a.scenes.split(",")
    sh(node, "mkdir -p %s && tar xzf %s -C %s && for m in %s; do %s tools/render-parity/variants.py "
             "--assets %s --material $m --base-wrapper; done" % (
        q(node["assets"]), q(rt), q(node["assets"]), " ".join(mats), q(py), q(node["assets"])), dry=a.dry_run)


def cmd_build(a):
    node = get_node(a)
    if a.configure:
        if "configure_cmd" not in node:
            sys.exit("node %s has no configure_cmd" % node["name"])
        sh(node, node["configure_cmd"], dry=a.dry_run)
    tmpl = node.get("build_cmd", "ninja -C {build} -j{jobs} {targets}")
    sh(node, tmpl.format(build=q(node["build"]), jobs=a.jobs, targets=" ".join(a.targets.split(","))),
       dry=a.dry_run)
    if a.lightrt:
        sh(node, "make -C %s/examples/mtlxrender -j%d %s mtlxrender exrcmp" % (
            q(node["lightrt"]), a.jobs, node.get("lightrt_make", "")), dry=a.dry_run)


# Embedded SPIR-V headers produced per shader source (build-shaders.sh). The
# script rewrites every header; glslang drift changes unrelated ones, so keep
# only headers whose source changed.
SPV_OF = {
    "raytrace.comp": ("raytrace_comp", "raytrace_fast_comp", "raytrace_path_comp",
                      "raytrace_path_fast_comp", "raytrace_interactive_comp"),
    "raytrace_swbvh.comp": ("raytrace_swbvh_",),
}


def cmd_shaders(a):
    node = get_node(a)
    shd = "examples/lusdview/vk/shaders"
    changed = (sh(node, "git diff --name-only HEAD -- %s | grep -vE '/embedded/' || true" % shd,
                  capture=True, dry=a.dry_run) or "").split()
    keep = []
    for f in changed:
        b = os.path.basename(f)
        keep += SPV_OF.get(b, (b.replace(".", "_"),))
    print("changed shader sources: %s; keeping headers: %s" % (changed or "(none)", keep))
    sh(node, "bash %s/build-shaders.sh %s" % (shd, q(node.get("glslang", "glslangValidator"))), dry=a.dry_run)
    pat = "|".join(keep) if keep else "^$"
    sh(node, "git diff --name-only -- %s/embedded | grep -vE %s | xargs -r git checkout --; git status -s %s" % (
        shd, shlex.quote("/(%s)" % pat), shd), dry=a.dry_run)
    print("now: render_parity.py build (embedded headers are compiled into lusdview)")


def plan_renders(a):
    rs = [r.strip() for r in a.renderers.split(",") if r.strip()]
    for r in rs:
        if r not in RENDERERS:
            sys.exit("unknown renderer %s (have: %s)" % (r, ", ".join(RENDERERS)))
    if a.ref and a.ref not in rs:
        rs.append(a.ref)
    return sorted(rs, key=lambda r: ORDER[RENDERERS[r][0]])


def cmd_run(a):
    node = get_node(a)
    if node.get("avoid_vulkan", False):
        prohibited = {"lusdview-cuda", "lusdview-vk", "lusdview-vk-sw", "lusdrender-vk"}
        selected = prohibited.intersection(r.strip() for r in a.renderers.split(","))
        if selected:
            sys.exit("node %s avoids Vulkan; cannot run %s" %
                     (node["name"], ", ".join(sorted(selected))))
    commit = node_commit(node, a.dry_run)
    scenes = a.scenes.split(",")
    for s in scenes:
        ensure_variant(node, s, a.dry_run)
    print("node=%s commit=%s order=%s" % (node["name"], commit, plan_renders(a)))
    for r in plan_renders(a):           # renderer-major: all HIP work, then Cycles, then Vulkan
        for s in scenes:
            usd, conv = scene_paths(node, s)
            rout, lout = out_paths(node, s, r, a, commit)
            if r == "cycles" and os.path.exists(lout) and not a.force_ref:
                print("[cache] %s" % lout)
                continue
            cmd, env = render_cmd(node, r, usd, conv, rout, a)
            if cmd is None:
                print("[skip] %s: node %s has no %s GPU" % (r, node["name"], RENDERERS[r][0]))
                continue
            sh(node, "mkdir -p %s && %s > %s 2>&1" % (q(os.path.dirname(rout)), cmd, q(rout[:-4] + ".log")),
               env=env, dry=a.dry_run)
            fetch(node, rout, lout, a.dry_run)
            fetch(node, rout[:-4] + ".log", lout[:-4] + ".log", a.dry_run)
    if not a.dry_run:
        a.commit = commit
        cmd_compare(a)


def exrcmp_bin(a):
    nodes, _ = load_nodes()
    lr = local_path(nodes.get("local", {}).get("lightrt", "~/work/lightrt"))
    b = os.path.join(lr, "examples/mtlxrender/exrcmp")
    if not os.path.exists(b):
        subprocess.run(["make", "-C", os.path.join(lr, "examples/mtlxrender"), "exrcmp"], check=False)
    return b


def exrcmp(a, ref, img, crop=None):
    cmd = [exrcmp_bin(a), ref, img, "--json"]
    if crop:
        cmd += ["--crop"] + [str(c) for c in crop]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True)
    try:
        return json.loads(r.stdout)
    except ValueError:
        return {"error": (r.stderr or r.stdout).strip()}


def cmd_compare(a):
    node = get_node(a)
    commit = getattr(a, "commit", None) or a.commit_id or node_commit(node, False)
    crop = None
    if a.crop == "ball":
        crop = tuple(int(c * a.size / 256) for c in BALL_CROP_256)
    elif a.crop:
        crop = tuple(int(x) for x in a.crop.split(","))
    rows = []
    for s in a.scenes.split(","):
        _, ref = out_paths(node, s, a.ref, a, commit)
        if not os.path.exists(ref):
            print("missing reference %s" % ref)
            continue
        for r in [x for x in plan_renders(a) if x != a.ref]:
            _, img = out_paths(node, s, r, a, commit)
            if not os.path.exists(img):
                rows.append((s, r, None, None, img))
                continue
            rows.append((s, r, exrcmp(a, ref, img), exrcmp(a, ref, img, crop) if crop else None, img))
    hdr = "| scene | renderer | all lum | crop lum | crop R | crop G | crop B | crop relRMSE | flag |"
    reference_spp = a.ref_spp if a.ref == "cycles" else a.spp
    lines = ["# render-parity: node %s commit %s, %d spp, %dx%d, ref %s (%d spp)" % (
        node["name"], commit, a.spp, a.size, a.size, a.ref, reference_spp), "", hdr, "|" + "---|" * 9]
    for s, r, w, c, img in rows:
        if w is None:
            lines.append("| %s | %s | missing | | | | | | %s |" % (s, r, img))
            continue
        if "error" in w:
            lines.append("| %s | %s | error | | | | | | %s |" % (s, r, w["error"][:60]))
            continue
        c = c or w
        ch = [b / a_ if a_ > 0 else float("nan") for a_, b in zip(c["mean_a"], c["mean_b"])]
        worst = max(abs(x - 1) for x in [w["lum_ratio_b_over_a"], c["lum_ratio_b_over_a"]] + ch)
        lines.append("| %s | %s | %.4f | %.4f | %.4f | %.4f | %.4f | %.4f | %s |" % (
            s, r, w["lum_ratio_b_over_a"], c["lum_ratio_b_over_a"], ch[0], ch[1], ch[2], c["rel_rmse"],
            "**OFF %.1f%%**" % (100 * worst) if worst > a.tol else "ok"))
    text = "\n".join(lines)
    print(text)
    rep = os.path.join(local_path(a.local_scratch), node["name"], commit, "report.md")
    os.makedirs(os.path.dirname(rep), exist_ok=True)
    open(rep, "w").write(text + "\n")
    print("\nreport: " + rep)


def cmd_grid(a):
    b = exrcmp_bin(a)
    cmd = [b, a.a, a.b, "--box", str(a.box)]
    if a.heat:
        cmd += ["--heat", a.heat]
    subprocess.run(cmd)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--node", default="local")
    for k in ("blender", "build", "repo", "assets", "scratch", "lightrt"):
        ap.add_argument("--" + k, help="override the node's %s path" % k)
    ap.add_argument("--local-scratch", default=os.environ.get("RENDER_PARITY_SCRATCH",
                    os.path.join(tempfile.gettempdir(), "render-parity")))
    ap.add_argument("--dry-run", action="store_true")
    sub = ap.add_subparsers(dest="cmd")
    sub.required = True
    sub.add_parser("nodes")
    p = sub.add_parser("prepare"); p.add_argument("--scenes", default=",".join(BASE_SCENES))
    p = sub.add_parser("variant"); p.add_argument("name"); p.add_argument("--material", required=True)
    p.add_argument("--set", action="append", default=[], required=True)
    p = sub.add_parser("assets"); p.add_argument("--scenes", default=",".join(BASE_SCENES))
    p = sub.add_parser("ship"); p.add_argument("--base", help="commit present on the node")
    p = sub.add_parser("build"); p.add_argument("--targets", default="lusdview")
    p.add_argument("--jobs", type=int, default=16); p.add_argument("--lightrt", action="store_true")
    p.add_argument("--configure", action="store_true", help="run the node's configure_cmd first")
    sub.add_parser("shaders")
    for name in ("run", "compare"):
        p = sub.add_parser(name)
        p.add_argument("--scenes", default="gold,plastic,glass,bubblegum")
        p.add_argument("--renderers", default="lusdview-hip")
        p.add_argument("--ref", default="cycles")
        p.add_argument("--spp", type=int, default=512)
        p.add_argument("--ref-spp", type=int, default=2048)
        p.add_argument("--size", type=int, default=256)
        p.add_argument("--bounces", type=int, default=32)
        p.add_argument("--sss-events", type=int, default=256)
        p.add_argument("--seed", type=int, default=1)
        p.add_argument("--crop", default="ball", help="'ball' (scaled 64,32,192,160 @256), x0,y0,x1,y1, or ''")
        p.add_argument("--tol", type=float, default=0.01)
        p.add_argument("--extra", default="", help="extra lusdview/lusdrender args")
        p.add_argument("--lightrt-args", default="--sss-walk")
        p.add_argument("--force-ref", action="store_true")
        p.add_argument("--commit-id", default=None, help="compare: results of this commit dir")
    p = sub.add_parser("grid"); p.add_argument("a"); p.add_argument("b")
    p.add_argument("--box", type=int, default=8); p.add_argument("--heat")
    a = ap.parse_args()
    {"nodes": cmd_nodes, "prepare": cmd_prepare, "variant": cmd_variant, "build": cmd_build,
     "shaders": cmd_shaders, "ship": cmd_ship, "assets": cmd_assets, "run": cmd_run, "compare": cmd_compare, "grid": cmd_grid}[a.cmd](a)


if __name__ == "__main__":
    main()
