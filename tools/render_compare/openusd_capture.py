# SPDX-License-Identifier: Apache-2.0
"""Capture installed OpenUSD applications locally or on an SSH worker."""
import base64
import ctypes
import json
import os
from pathlib import Path
import re
import runpy
import shlex
import signal
import struct
import subprocess
import sys
import tempfile
import time
import uuid

APPS = ("usdview", "usdrecord")
FILES = ("capture.png", "renderer.log", "native-report.json")
ARTIFACT_LIMIT = 32 * 1024 * 1024


def default_roots():
    return {name: Path(os.environ[variable]) for name, variable in
            (("v26.11", "OPENUSD_RELEASE_ROOT"), ("dev", "OPENUSD_DEV_ROOT"))
            if os.environ.get(variable)}


def install_root(profile):
    if not profile.get("root"):
        return None
    root = Path(profile["root"]).expanduser().resolve()
    for candidate in (root / "install", root / "dist", root):
        if (candidate / "bin").is_dir():
            return candidate
    return root


def has_hgi_vulkan(profile):
    root = install_root(profile)
    if not root:
        return False
    return any((root / relative).is_dir() for relative in (
        "plugin/usd/hgiVulkan", "lib/usd/hgiVulkan"))


def has_hgi_gl(profile):
    root = install_root(profile)
    if not root:
        return False
    return any((root / relative).is_dir() for relative in (
        "plugin/usd/hgiGL", "lib/usd/hgiGL"))


def supported_backends(profile, app):
    common = ("default", "storm", "embree")
    if app != "usdrecord":
        return common
    configured = profile.get("gpu_backends", ())
    configured = configured if isinstance(configured, (list, tuple)) else ()
    backends = ["default", "storm"]
    if has_hgi_gl(profile) or "gl" in configured:
        backends.append("gl")
    if has_hgi_vulkan(profile) or "vulkan" in configured:
        backends.append("vulkan")
    backends.append("embree")
    return tuple(backends)


def launcher(profile, app, root):
    if app in profile:
        path = Path(profile[app]).expanduser().resolve()
        if path.suffix.lower() in (".cmd", ".bat"):
            # OpenUSD installs a Python script beside its Windows wrapper.
            for script in (path.with_suffix(""), path.with_suffix(".py")):
                if script.is_file():
                    return script
        if path.is_file() and path.suffix.lower() not in (".cmd", ".bat", ".exe"):
            return path
        raise ValueError(f"{app} requires an installed OpenUSD Python launcher: {path}")
    if root:
        for name in (app, app + ".py"):
            path = root / "bin" / name
            if path.is_file():
                return path
    raise ValueError(f"{app} was not found under {root}; configure its launcher path")


def runtime(profile, executable, root):
    if profile.get("python"):
        return str(Path(profile["python"]).expanduser())
    with executable.open("rb") as source:
        line = source.readline(1024).decode("utf-8", errors="replace")
    if line.startswith("#!") and os.name != "nt":
        python = line[2:].strip()
        if Path(python).is_file():
            return python
    if root:
        for prefix in (root, root.parent):
            for name in ("venv/Scripts/python.exe", "venv/bin/python"):
                if (prefix / name).is_file():
                    return str(prefix / name)
    return sys.executable


def environment(profile, root):
    env = os.environ.copy()
    env.pop("PYTHONHOME", None)
    # Keep per-renderer comparisons reproducible when the user's shell has
    # OpenUSD diagnostic overrides enabled. The capture CLI/profile can still
    # opt into these switches explicitly through profile["env"].
    profile_env = profile.get("env", {})
    for key in ("USDIMAGINGGL_ENGINE_ENABLE_SCENE_INDEX",
                "USDSKELIMAGING_ENABLE_NORMAL_COMPUTATIONS"):
        if key not in profile_env:
            env.pop(key, None)
    if root:
        # Isolate the Python modules and plug-ins of the selected installation.
        paths = [root / "lib/python", root / "lib/site-packages",
                 *sorted(root.glob("lib/python*/site-packages"))]
        env["PYTHONPATH"] = os.pathsep.join(str(p) for p in paths if p.is_dir())
        env["PXR_PLUGINPATH_NAME"] = os.pathsep.join(
            str(p) for p in (root / "plugin/usd", root / "lib/usd") if p.is_dir())
        env["PATH"] = os.pathsep.join((str(root / "bin"), str(root / "lib"), env["PATH"]))
        if os.name != "nt":
            key = "DYLD_LIBRARY_PATH" if sys.platform == "darwin" else "LD_LIBRARY_PATH"
            env[key] = os.pathsep.join((str(root / "lib"), env.get(key, ""))).rstrip(os.pathsep)
    env.update(profile_env)
    env["QT_SCALE_FACTOR"] = "1"
    return env


def display_command(command, env):
    if not sys.platform.startswith("linux"):
        return command
    wrapper = Path(os.environ.get("LIGHTUSD_ROOT", Path(__file__).resolve().parents[2])) / "scripts/xctest.sh"
    if not wrapper.is_file():
        raise RuntimeError(
            "Linux usdview capture requires scripts/xctest.sh to keep its Qt window "
            "inside a private Xvfb display")
    # usdview needs Qt/GLX internally, but the private Xvfb means it never
    # creates a window on the user's desktop. Keep this path identical to the
    # repository's headless GUI test wrapper; GPU mode adds Zink before this
    # wrapper and verifies the resulting GL device after capture.
    env["XCTEST_REAL_DISPLAY"] = "0"
    env["XCTEST_ACTIVE"] = "0"
    env["LIGHTUSD_USDVIEW_PRIVATE_DISPLAY"] = "1"
    return [str(wrapper), *command]


def run_capture(command, directory, timeout, env, needs_display):
    if needs_display:
        command = display_command(command, env)
    with (directory / "renderer.log").open("wb") as log:
        with subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL,
                              stdout=log, stderr=subprocess.STDOUT,
                              start_new_session=os.name != "nt") as child:
            try:
                return child.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                if os.name == "nt":
                    subprocess.run(["taskkill", "/F", "/T", "/PID", str(child.pid)],
                                   stdout=log, stderr=log, timeout=10, check=False)
                    child.kill()
                else:
                    os.killpg(child.pid, signal.SIGKILL)
                raise ValueError("OpenUSD capture timed out")


def render(profile, app, backend, spec, scene_path, directory, timeout):
    if backend not in supported_backends(profile, app):
        raise ValueError(f"{app} backend {backend!r} is unavailable in this OpenUSD build")
    root = install_root(profile)
    executable = launcher(profile, app, root)
    scene = Path(scene_path).expanduser().resolve(strict=True)
    if not scene.is_file():
        raise ValueError(f"USD scene is not a file: {scene}")
    env = environment(profile, root)
    hardware_usdview = (sys.platform.startswith("linux") and app == "usdview"
                        and env.get("LIGHTUSD_USDVIEW_HEADLESS_GPU") == "1")
    if hardware_usdview:
        env.update(XCTEST_REAL_DISPLAY="0", XCTEST_ACTIVE="0",
                   MESA_LOADER_DRIVER_OVERRIDE="zink", LIBGL_KOPPER_DRI2="1")
    context_mode = env.get("LIGHTUSD_OPENUSD_GL_CONTEXT", "egl")
    if context_mode not in ("egl", "x11"):
        raise ValueError("LIGHTUSD_OPENUSD_GL_CONTEXT must be egl or x11")
    egl = (sys.platform.startswith("linux") and app == "usdrecord" and
           backend in ("default", "storm", "gl") and
           (backend == "gl" or env.get("HGI_ENABLE_VULKAN", "0").lower()
            not in ("1", "true", "yes", "on")) and
           context_mode == "egl" and
           env.get("XCTEST_REAL_DISPLAY") != "1")
    hardware_egl = egl and env.get("LIGHTUSD_USDVIEW_HEADLESS_GPU") == "1"
    if hardware_egl:
        env["MESA_LOADER_DRIVER_OVERRIDE"] = "zink"
    request = dict(app=app, backend=backend, spec=spec, scene=str(scene), egl=egl,
                   hardware_usdview=hardware_usdview,
                   launcher=str(executable), directory=str(directory), root=str(root) if root else None)
    request_file = directory / "launch.json"
    request_file.write_text(json.dumps(request), encoding="utf-8")
    command = [runtime(profile, executable, root), str(Path(__file__).resolve()),
               "--launch", str(request_file)]
    if app == "usdrecord" and backend in ("gl", "vulkan"):
        env["HGI_ENABLE_VULKAN"] = "1" if backend == "vulkan" else "0"
    if sys.platform.startswith("linux"):
        env.setdefault("XCTEST_SCREEN", "2560x2160x24")
    needs_display = app == "usdview" or (backend != "embree" and not egl)
    try:
        if run_capture(command, directory, timeout, env, needs_display):
            log_path = directory / "renderer.log"
            details = log_path.read_text(encoding="utf-8", errors="replace")[-3000:]
            raise ValueError(f"{app} failed; renderer log tail:\n{details}")
        report_path = directory / "native-report.json"
        report = json.loads(report_path.read_text(encoding="utf-8"))
        # Even when usdview delegates scene rendering to Embree, its viewport
        # still uses OpenGL for presentation. GPU display mode therefore must
        # verify the GL context for every usdview backend, not just Storm.
        if hardware_egl or hardware_usdview:
            require_hardware_gl(app, report, require_zink=True)
            expected_gpu = env.get("LIGHTUSD_OPENUSD_EXPECT_GPU_NAME", "").strip()
            if expected_gpu:
                graphics = report.get("graphics", {})
                actual_gpu = " ".join((str(graphics.get("vendor", "")),
                                       str(graphics.get("renderer", ""))))
                if expected_gpu.casefold() not in actual_gpu.casefold():
                    raise ValueError(
                        f"{app} GPU capture expected {expected_gpu!r}, "
                        f"OpenUSD reported {actual_gpu.strip() or 'unknown'!r}"
                    )
            report["gpu_capture"] = {
                "mode": "mesa-zink",
                "device_selection": env.get("MESA_VK_DEVICE_SELECT"),
                "expected_device": expected_gpu or None,
                "display": "private-xvfb" if app == "usdview" else "surfaceless-egl",
            }
        runtime_options = {
            key: env[key] for key in (
                "USDIMAGINGGL_ENGINE_ENABLE_SCENE_INDEX",
                "USDSKELIMAGING_ENABLE_NORMAL_COMPUTATIONS",
            ) if key in env
        }
        if runtime_options:
            report["runtime_options"] = runtime_options
        report_path.write_text(json.dumps(report, indent=2), encoding="utf-8")
    finally:
        request_file.unlink(missing_ok=True)
    if profile.get("root"):
        checkout = Path(profile["root"]).expanduser().resolve()
        if root != checkout and (checkout / ".git").exists():
            try:
                revision = subprocess.run(["git", "-C", str(checkout), "rev-parse", "HEAD"],
                                          capture_output=True, text=True, timeout=5, check=True)
            except (OSError, subprocess.SubprocessError):
                return
            report_path = directory / "native-report.json"
            report = json.loads(report_path.read_text(encoding="utf-8"))
            report["checkout_revision"] = revision.stdout.strip()
            report_path.write_text(json.dumps(report, indent=2), encoding="utf-8")


def inspect_scene(profile, scene_path, framing_prims=None, bounds_time=None):
    """Read camera, time range, and world bounds with the selected OpenUSD runtime."""
    root = install_root(profile)
    executable = launcher(profile, "usdrecord", root)
    code = r'''import json, os, sys
from pxr import Gf, Usd, UsdGeom, UsdLux, UsdSkel
stage = Usd.Stage.Open(sys.argv[1])
if not stage:
    raise RuntimeError("could not open stage")
framing_paths = sys.argv[2:]
framing_roots = [stage.GetPrimAtPath(path) for path in framing_paths]
for path, prim in zip(framing_paths, framing_roots):
    if not prim:
        raise ValueError(f"framing prim does not exist: {path}")
if not framing_roots:
    framing_roots = [stage.GetPseudoRoot()]
start, end = stage.GetStartTimeCode(), stage.GetEndTimeCode()
samples = []
for prim in stage.Traverse():
    for attr in prim.GetAttributes():
        try:
            samples.extend(attr.GetTimeSamples())
        except Exception:
            pass
if samples and (end <= start or (start == 0 and end == 0)):
    start, end = min(samples), max(samples)
# Exporters may author a playback range on a wholly static stage.
animated = bool(samples) and (end > start or len(set(samples)) > 1)
times = [None]
if animated:
    times = [None, start, end, (start+end)*0.5,
             start + (end-start)*0.25, start + (end-start)*0.75]
camera_paths = [str(p.GetPath()) for p in stage.Traverse() if p.IsA(UsdGeom.Camera)]
has_lights = any(p.HasAPI(UsdLux.LightAPI) for p in stage.Traverse())
bound = Gf.Range3d()
skel_cache = UsdSkel.Cache()
skin_bindings = []
for prim in stage.Traverse():
    if prim.IsA(UsdSkel.Root):
        root = UsdSkel.Root(prim)
        if skel_cache.Populate(root, Usd.PrimDefaultPredicate):
            skin_bindings.extend(skel_cache.ComputeSkelBindings(root, Usd.PrimDefaultPredicate))
bounds_time = os.environ.get("LIGHTUSD_INSPECT_BOUNDS_TIME")
for value in times if bounds_time is None else [float(bounds_time)]:
    code = Usd.TimeCode.Default() if value is None else Usd.TimeCode(value)
    cache = UsdGeom.BBoxCache(code, [UsdGeom.Tokens.default_, UsdGeom.Tokens.render,
                                     UsdGeom.Tokens.proxy], useExtentsHint=False)
    for prim in framing_roots:
        current = cache.ComputeWorldBound(prim).ComputeAlignedRange()
        if not current.IsEmpty():
            bound.UnionWith(current)
    # BBoxCache can use joint extents instead of deformed mesh extents. In
    # particular, a skeleton's bind transform can put the actual skinned mesh
    # outside that range. Include the evaluated points at every capture time.
    xform_cache = UsdGeom.XformCache(code)
    for binding in skin_bindings:
        skeleton = binding.GetSkeleton()
        query = skel_cache.GetSkelQuery(skeleton)
        if not query:
            continue
        skinning_xforms = query.ComputeSkinningTransforms(code)
        if not skinning_xforms:
            continue
        world = xform_cache.GetLocalToWorldTransform(skeleton.GetPrim())
        for target in binding.GetSkinningTargets():
            if framing_paths and not any(target.GetPrim().GetPath().HasPrefix(prim.GetPath())
                                         for prim in framing_roots):
                continue
            mesh = UsdGeom.Mesh(target.GetPrim())
            if not mesh:
                continue
            points = mesh.GetPointsAttr().Get(code)
            if points and target.ComputeSkinnedPoints(skinning_xforms, points, code):
                for point in points:
                    bound.UnionWith(world.Transform(Gf.Vec3d(point)))
print(json.dumps({"start": start, "end": end, "animated": animated,
                  "times": times, "cameras": camera_paths,
                  "up_axis": UsdGeom.GetStageUpAxis(stage), "has_lights": has_lights,
                  "bounds": [list(bound.GetMin()), list(bound.GetMax())] if not bound.IsEmpty() else None}))
'''
    env = environment(profile, root)
    if bounds_time is not None:
        env["LIGHTUSD_INSPECT_BOUNDS_TIME"] = str(bounds_time)
    completed = subprocess.run([runtime(profile, executable, root), "-c", code,
                                str(Path(scene_path).expanduser().resolve(strict=True)),
                                *(framing_prims or ())],
                               env=env, capture_output=True, text=True, timeout=60, check=False)
    if completed.returncode:
        raise ValueError(f"OpenUSD scene inspection failed: {completed.stderr[-2000:]}")
    return json.loads(completed.stdout)


def gl_details():
    try:
        from OpenGL import GL
        values = {name: GL.glGetString(token) for name, token in
                  (("vendor", GL.GL_VENDOR), ("renderer", GL.GL_RENDERER),
                   ("version", GL.GL_VERSION))}
        return {key: value.decode(errors="replace") for key, value in values.items() if value}
    except Exception:
        return {}


def require_hardware_gl(app, report, require_zink=False):
    graphics = report.get("graphics", {})
    renderer = str(graphics.get("renderer", "")).strip()
    vendor = str(graphics.get("vendor", "")).strip()
    software_names = ("llvmpipe", "lavapipe", "softpipe", "swiftshader", "software rasterizer")
    if not renderer or any(name in f"{vendor} {renderer}".lower() for name in software_names):
        raise ValueError(
            f"{app} GPU capture requires a hardware OpenGL device; "
            f"OpenUSD reported vendor={vendor or 'unknown'!r}, "
            f"renderer={renderer or 'unknown'!r}"
        )
    if require_zink and "zink" not in renderer.lower():
        raise ValueError(
            f"{app} headless GPU capture requires Mesa Zink; "
            f"OpenUSD reported renderer={renderer or 'unknown'!r}"
        )


def checked_delegate(report, backend, plugin):
    actual = {"HdStormRendererPlugin": "storm", "HdEmbreeRendererPlugin": "embree"}.get(
        str(plugin), str(plugin))
    if not actual or (backend != "default" and actual != backend):
        raise RuntimeError(f"Hydra selected {plugin!r} for requested backend {backend!r}")
    report.update(delegate=str(plugin), backend=actual)


def require_private_x_display():
    """Fail early if the xctest.sh private X server is not reachable."""
    if os.environ.get("LIGHTUSD_USDVIEW_PRIVATE_DISPLAY") != "1":
        return
    display = os.environ.get("DISPLAY")
    if (not display or os.environ.get("XCTEST_ACTIVE") != "1" or
            os.environ.get("XCTEST_REAL_DISPLAY") == "1" or
            os.environ.get("WAYLAND_DISPLAY")):
        raise RuntimeError(
            "usdview requires the private Xvfb display created by scripts/xctest.sh")
    try:
        x11 = ctypes.CDLL("libX11.so.6")
        open_display = x11.XOpenDisplay
        open_display.argtypes = [ctypes.c_char_p]
        open_display.restype = ctypes.c_void_p
        close_display = x11.XCloseDisplay
        close_display.argtypes = [ctypes.c_void_p]
        close_display.restype = ctypes.c_int
        connection = open_display(display.encode("utf-8"))
    except (OSError, AttributeError) as error:
        raise RuntimeError(f"cannot check the private Xvfb display {display!r}: {error}") from error
    if not connection:
        raise RuntimeError(
            f"cannot connect to private Xvfb display {display!r}; "
            "run the capture with access to the xctest.sh X socket")
    close_display(connection)


def launch(request):
    egl_context = None
    if request["app"] == "usdview":
        require_private_x_display()
    if request.get("egl"):
        from headless_egl import HeadlessEGL
        egl_context = HeadlessEGL()
    dll_paths = []
    if os.name == "nt" and request.get("root"):
        root = Path(request["root"])
        for folder in (root / "bin", root / "lib"):
            if folder.is_dir():
                dll_paths.append(os.add_dll_directory(str(folder)))
    from pxr import Usd

    spec, scene = request["spec"], request["scene"]
    directory = Path(request["directory"])
    report_path = directory / "native-report.json"
    output = directory / "capture.png"
    report = dict(openusd_version=".".join(map(str, Usd.GetVersion())),
                  launcher=request["launcher"], scene=scene,
                  requested_size=[spec["width"], spec["height"]])
    if request.get("root"):
        revision_file = Path(request["root"]) / "openusd-build-revision.txt"
        try:
            revision = revision_file.read_text(encoding="ascii").strip()
        except (OSError, UnicodeError):
            revision = ""
        if re.fullmatch(r"[0-9a-f]{40}|[0-9a-f]{64}", revision):
            report["build_revision"] = revision
    backend = request["backend"]
    renderer_backend = "storm" if backend in ("gl", "vulkan") else backend
    args = [request["launcher"]]
    if renderer_backend != "default":
        args += ["--renderer", renderer_backend.capitalize()]
    if request["app"] == "usdrecord" and spec.get("disable_camera_light"):
        args += ["--disableCameraLight"]
    if request["app"] == "usdrecord" and spec.get("dome_light_visible") is True:
        args += ["--enableDomeLightVisibility"]
    if spec["camera"] is not None:
        args += ["--camera", spec["camera"]]
    if spec.get("complexity") is not None:
        args += ["--complexity", spec["complexity"]]
        report["complexity"] = spec["complexity"]

    if request["app"] == "usdview":
        from pxr import Usdviewq
        from pxr.Usdviewq.common import CameraMaskModes, SelectionHighlightModes

        def capture_view(_launcher, _options, app, controller):
            if os.environ.get("LIGHTUSD_USDVIEW_PRIVATE_DISPLAY") == "1":
                if (not os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")
                        or os.environ.get("XCTEST_ACTIVE") != "1"
                        or os.environ.get("XCTEST_REAL_DISPLAY") == "1"):
                    raise RuntimeError(
                        "usdview capture must run on scripts/xctest.sh's private Xvfb display")
            view = controller._stageView
            view_settings = controller._dataModel.viewSettings
            if spec.get("background") is not None:
                from pxr.Usdviewq import viewSettingsDataModel
                from pxr.Usdviewq.common import ClearColors
                viewSettingsDataModel._CLEAR_COLORS_DICT[ClearColors.DARK_GREY] = (
                    *spec["background"], 1.0)
                view_settings.clearColorText = ClearColors.DARK_GREY
                report["background"] = spec["background"]
            # StageView paints the world axis unconditionally, separately from the HUD.
            view.DrawAxis = lambda _matrix: None
            view_settings.showHUD = False
            view_settings.showBBoxes = False
            view_settings.displayGuide = False
            view_settings.displayCameraOracles = False
            view_settings.cameraMaskMode = CameraMaskModes.NONE
            view_settings.showMask_Outline = False
            view_settings.showReticles_Inside = False
            view_settings.showReticles_Outside = False
            view_settings.selHighlightMode = SelectionHighlightModes.NEVER
            view_settings.colorCorrectionMode = "sRGB"
            report["display_transform"] = "srgb"
            if spec.get("disable_camera_light"):
                # Only affects usdview's selected-prim preview light; scene
                # lights still come from the stage.
                view_settings.ambientLightOnly = False
            if spec.get("dome_light_visible") is not None:
                view_settings.domeLightTexturesVisible = bool(
                    spec["dome_light_visible"])
            report["camera_light_enabled"] = bool(view_settings.ambientLightOnly)
            report["dome_light_enabled"] = bool(view_settings.domeLightEnabled)
            report["dome_light_visible"] = bool(
                view_settings.domeLightTexturesVisible)
            report["viewport_overlays"] = False
            app.processEvents()
            view.SetPhysicalWindowSize(spec["width"], spec["height"])
            # usdview initializes animated stages at their first numeric frame.
            # An omitted time is the USD default value, as it is for the other
            # capture tools, not the viewer's selected timeline frame.
            controller._dataModel.currentFrame = (
                Usd.TimeCode.Default() if spec["time"] is None
                else Usd.TimeCode(spec["time"]))
            camera = view_settings.cameraPrim
            if spec["camera"] is not None and not camera:
                raise ValueError(f"camera not found: {spec['camera']}")
            report["camera"] = str(camera.GetPath()) if camera else None
            frame = controller._dataModel.currentFrame
            report["time"] = None if frame.IsDefault() else frame.GetValue()
            view.updateGL()
            deadline = time.monotonic() + 45
            while True:
                app.processEvents()
                view.repaint()
                if view.GetCurrentRendererId() and view.IsRendererConverged():
                    break
                if time.monotonic() >= deadline:
                    raise RuntimeError("usdview viewport did not converge")
                time.sleep(0.01)
            checked_delegate(report, backend, view.GetCurrentRendererId())
            report["hgi"] = view.GetRendererHgiDisplayName()
            view.makeCurrent()
            report["graphics"] = gl_details()
            view.doneCurrent()
            if request.get("hardware_usdview"):
                report["graphics_context"] = "Private Xvfb with Mesa Zink"
            elif os.environ.get("LIGHTUSD_USDVIEW_PRIVATE_DISPLAY") == "1":
                report["graphics_context"] = "Private Xvfb"
            shot = controller.GrabViewportShot()
            if not shot.save(str(output), "PNG"):
                raise RuntimeError("could not save the usdview viewport")
            app.closeAllWindows()
            app.processEvents()

        Usdviewq.Launcher.LaunchProcess = capture_view
        args += ["--defaultsettings", scene]
    else:
        from pxr import UsdAppUtils

        factory = UsdAppUtils.FrameRecorder

        class Recorder:
            def __init__(self, *args, **kwargs):
                self.recorder = factory(*args, **kwargs)
                expected = "storm" if backend in ("gl", "vulkan") else backend
                checked_delegate(report, expected, self.recorder.GetCurrentRendererId())
                # usdrecord's FrameRecorder enables its camera light by
                # default; this capture wrapper does not pass
                # --disableCameraLight.
                report["camera_light_enabled"] = not spec.get("disable_camera_light", False)
                report["dome_light_visible"] = spec.get("dome_light_visible") is True
                report["requested_backend"] = backend
                if backend == "embree":
                    report["material_support"] = (
                        "HdEmbree does not evaluate surface materials or textures; "
                        "it shades displayColor primvars when available."
                    )
                if backend in ("gl", "vulkan"):
                    report["gpu_backend"] = backend
                    report["hgi"] = "HgiVulkan" if backend == "vulkan" else "HgiGL"
                elif backend in ("default", "storm"):
                    requested_hgi = os.environ.get("HGI_ENABLE_VULKAN", "0")
                    gpu_backend = ("vulkan" if requested_hgi.lower() in ("1", "true", "yes", "on")
                                   else "metal" if sys.platform == "darwin" else "gl")
                    report["gpu_backend"] = gpu_backend
                    report["hgi"] = {"vulkan": "HgiVulkan", "metal": "HgiMetal",
                                     "gl": "HgiGL"}[gpu_backend]
                report["graphics"] = gl_details()
                if report["graphics"]:
                    report["graphics_context"] = "EGL surfaceless OpenGL" if egl_context else "OpenGL"

            def __getattr__(self, name):
                return getattr(self.recorder, name)

            def Record(self, stage, camera, frame, filename):
                if spec["camera"] is not None and not camera:
                    raise ValueError(f"camera not found: {spec['camera']}")
                report["camera"] = str(camera.GetPath()) if camera else None
                code = frame if isinstance(frame, Usd.TimeCode) else Usd.TimeCode(frame)
                report["time"] = None if code.IsDefault() else code.GetValue()
                return self.recorder.Record(stage, camera, frame, filename)

        UsdAppUtils.FrameRecorder = Recorder
        args += ["--imageWidth", str(spec["width"])]
        if backend == "embree":
            args += ["--disableGpu", "--colorCorrectionMode", "disabled"]
            report["display_transform"] = "disabled"
        else:
            args += ["--colorCorrectionMode", "sRGB"]
            report["display_transform"] = "srgb"
        if spec["time"] is None:
            args.append("--defaultTime")
        else:
            args.append(f"--frames={spec['time']}")
            output = directory / "frame.####.###.png"
        args += [scene, str(output)]
    sys.argv = args
    try:
        if egl_context:
            module = runpy.run_path(request["launcher"], run_name="__lightusd_capture__")
            module["main"].__globals__["_SetupOpenGLContext"] = lambda *_: egl_context
            result = module["main"]()
            if result:
                raise SystemExit(result)
        else:
            runpy.run_path(request["launcher"], run_name="__main__")
    except SystemExit as error:
        if error.code:
            raise
    if output.name != "capture.png":
        frames = list(directory.glob("frame.*.png"))
        if len(frames) == 1:
            frames[0].replace(directory / "capture.png")
    report_path.write_text(json.dumps(report, allow_nan=False, indent=2), encoding="utf-8")
    if egl_context:
        egl_context.close()
    for dll_path in dll_paths:
        dll_path.close()


def image_dimensions(path):
    with path.open("rb") as png:
        header = png.read(24)
    if len(header) != 24 or header[:8] != b"\x89PNG\r\n\x1a\n" or header[12:16] != b"IHDR":
        raise ValueError("OpenUSD produced no valid PNG header")
    return struct.unpack(">II", header[16:])


def ps_literal(value):
    return "'" + str(value).replace("'", "''") + "'"


def powershell_command(script):
    encoded = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
    return ["powershell", "-NoProfile", "-NonInteractive", "-EncodedCommand", encoded]


def remote_capture(ssh, request, directory, timeout):
    host = ssh["host"]
    if not re.fullmatch(r"[A-Za-z0-9_.@-]+", host) or host.startswith("-"):
        raise ValueError("invalid SSH host or alias")
    words = [ssh.get("python", "python3"), ssh["worker"], "--worker"]
    if ssh.get("platform") == "windows":
        script = "& " + " ".join(map(ps_literal, words)) + "; exit $LASTEXITCODE"
        command = " ".join(powershell_command(script))
        if ssh.get("interactive"):
            request = {**request, "interactive": True}
    else:
        command = shlex.join(words)
    result = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
                             "--", host, command],
                            input=json.dumps(request).encode(), capture_output=True,
                            timeout=timeout + 35, check=False)
    log = directory / "renderer.log"
    if result.returncode:
        log.write_bytes(result.stderr[-1024 * 1024:])
        raise ValueError(f"OpenUSD SSH worker exited with code {result.returncode}")
    if len(result.stdout) > ARTIFACT_LIMIT * 2:
        raise ValueError("OpenUSD SSH response exceeded the artifact limit")
    reply = json.loads(result.stdout)
    for name in FILES:
        if name in reply["files"]:
            data = base64.b64decode(reply["files"][name], validate=True)
            if len(data) > ARTIFACT_LIMIT:
                raise ValueError("OpenUSD SSH artifact exceeded the size limit")
            (directory / name).write_bytes(data)
    if reply.get("error"):
        raise ValueError(reply["error"])
    return reply["machine"]


def windows_interactive(request):
    # Run as the same signed-in user in the interactive graphics session.
    # SSH's service session can expose Microsoft OpenGL 1.1 to the same app.
    if os.name != "nt":
        raise ValueError("interactive SSH capture requires Windows")
    timeout = request["timeout"]
    task = ps_literal("LightUSD-OpenUSD-" + uuid.uuid4().hex)
    worker = Path(__file__).resolve()
    # The SSH service's temporary directory can be private to its logon
    # session. Put the request beside the worker where both sessions can read it.
    with tempfile.TemporaryDirectory(prefix="lightusd-openusd-task-", dir=worker.parent) as scratch:
        folder = Path(scratch)
        source = folder / "request.json"
        reply = folder / "reply.json"
        source.write_text(json.dumps(request), encoding="utf-8")
        python = Path(sys.executable)
        pythonw = python.with_name("pythonw.exe")
        if pythonw.is_file():
            python = pythonw
        arguments = subprocess.list2cmdline([str(worker), "--worker-file", str(source), str(reply)])
        schedule = f"""
$ErrorActionPreference = 'Stop'
$action = New-ScheduledTaskAction -Execute {ps_literal(python)} -Argument {ps_literal(arguments)} -WorkingDirectory {ps_literal(folder)}
$identity = [System.Security.Principal.WindowsIdentity]::GetCurrent().Name
& icacls.exe {ps_literal(folder)} /grant ($identity + ':(OI)(CI)(F)') | Out-Null
if ($LASTEXITCODE -ne 0) {{ throw 'Could not grant the signed-in user access to the capture request' }}
$principal = New-ScheduledTaskPrincipal -UserId $identity -LogonType Interactive -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit (New-TimeSpan -Seconds {timeout + 10})
Register-ScheduledTask -TaskName {task} -Action $action -Principal $principal -Settings $settings | Out-Null
Start-ScheduledTask -TaskName {task}
"""
        cleanup = f"""
Stop-ScheduledTask -TaskName {task} -ErrorAction SilentlyContinue
Unregister-ScheduledTask -TaskName {task} -Confirm:$false -ErrorAction SilentlyContinue
"""
        try:
            result = subprocess.run(powershell_command(schedule), capture_output=True,
                                    timeout=10, check=False)
            if result.returncode:
                raise ValueError(result.stderr.decode(errors="replace").strip() or
                                 "could not start the Windows interactive capture task")
            deadline = time.monotonic() + timeout + 5
            while time.monotonic() < deadline:
                if reply.is_file() and 0 < reply.stat().st_size <= ARTIFACT_LIMIT * 2:
                    try:
                        return json.loads(reply.read_bytes())
                    except (json.JSONDecodeError, PermissionError):
                        pass  # The child is still writing its reply.
                time.sleep(0.5)
            raise ValueError("Windows interactive capture did not return a result")
        finally:
            subprocess.run(powershell_command(cleanup), capture_output=True, timeout=8, check=False)


def worker(request):
    import socket

    if request.pop("interactive", False):
        try:
            return windows_interactive(request)
        except (OSError, ValueError, subprocess.TimeoutExpired) as error:
            return dict(error=str(error), machine=socket.gethostname(), files={})

    with tempfile.TemporaryDirectory(prefix="lightusd-openusd-") as scratch:
        directory = Path(scratch)
        response = dict(machine=socket.gethostname(), files={})
        try:
            render(directory=directory, **request)
        except (OSError, TypeError, ValueError, subprocess.TimeoutExpired) as error:
            response["error"] = str(error)
        for name in FILES:
            path = directory / name
            if path.is_file():
                if path.stat().st_size <= ARTIFACT_LIMIT:
                    response["files"][name] = base64.b64encode(path.read_bytes()).decode("ascii")
                else:
                    response["error"] = f"{name} exceeded the artifact limit"
        return response


if __name__ == "__main__":
    if sys.argv[1:] == ["--worker"]:
        print(json.dumps(worker(json.load(sys.stdin))))
    elif len(sys.argv) == 4 and sys.argv[1] == "--worker-file":
        request = json.loads(Path(sys.argv[2]).read_text(encoding="utf-8"))
        Path(sys.argv[3]).write_text(json.dumps(worker(request)), encoding="utf-8")
    elif len(sys.argv) == 3 and sys.argv[1] == "--launch":
        launch(json.loads(Path(sys.argv[2]).read_text(encoding="utf-8")))
    else:
        sys.exit("expected --worker or --launch REQUEST")
