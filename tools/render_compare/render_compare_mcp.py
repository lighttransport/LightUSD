#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stdio MCP server for LightUSD and OpenUSD renderer comparisons."""
import argparse
from array import array
import json
import math
import ntpath
import os
from pathlib import Path
import re
import signal
import socket
import struct
import subprocess
import sys
import uuid

import openusd_capture

BACKENDS = {
    "lusdview": ("gl", "vk", "vkr", "hip", "metal"),
    "lusdrender": ("cpu", "vk", "vkraster", "vkr", "hip", "d3d11", "metal"),
    "lusdquicklook": ("cpu", "gl", "vk", "metal"),
    "lmetalview": ("metal",),
    "ld3d12view": ("d3d12", "warp"),
}

CAPTURE_SCHEMA = {
    "app": {"type": "string", "enum": [*BACKENDS, *openusd_capture.APPS]},
    "profile": {"type": "string", "description": "Configured OpenUSD release or dev profile"},
    "scene_path": {"type": "string", "description": "Path to the same scene on the OpenUSD capture host"},
    "capture_scene": {"type": "string", "description": "Composed scene or temporary camera layer to render; comparison matching still uses scene"},
    "backend": {"type": "string", "description": "Renderer backend. usdrecord supports gl and build-dependent vulkan; OpenUSD uses default when omitted."},
    "scene": {"type": "string"},
    "width": {"type": "integer", "minimum": 16, "maximum": 2048},
    "height": {"type": "integer", "minimum": 16, "maximum": 2048},
    "camera": {"type": "string"},
    "view_dir": {"type": "array", "items": {"type": "number"}, "minItems": 3, "maxItems": 3,
                  "description": "World-space direction from the view target to the camera; used when no authored camera is selected."},
    "time": {"type": "number"},
    "frame_label": {"type": "string", "description": "Human-readable label for a sampled animation frame."},
    "autoframe": {"type": "boolean", "description": "Use usdrecord-style framing for lusdrender."},
    "fit_scale": {"type": "number", "minimum": 0.01, "maximum": 10,
                  "description": "lusdrender camera fit multiplier, useful for matching OpenUSD framing."},
    "openusd_sphere": {"type": "boolean", "description": "Use the OpenUSD sphere tessellation in lusdrender."},
    "openusd_primitive_tessellation": {
        "type": "boolean",
        "description": "Match OpenUSD implicit-surface tessellation for generated Capsule, Cone, Cylinder, and Sphere prims in lusdrender."},
    "sphere_subdivisions": {"type": "integer", "minimum": 0, "maximum": 6,
                            "description": "Generated Sphere tessellation level for lusdrender (0..6)."},
    "complexity": {"type": "string", "enum": ["low", "medium", "high", "veryhigh"],
                   "description": "Mesh refinement preset for OpenUSD and lusdrender; implementations may tessellate differently."},
    "background": {"type": "array", "items": {"type": "number", "minimum": 0, "maximum": 1},
                   "minItems": 3, "maxItems": 3,
                   "description": "Linear RGB background for lusdrender, usdview, or an sRGB usdrecord capture."},
    "ambient": {"type": "number", "minimum": 0,
                "description": "Optional CPU ambient term or Vulkan raster no-IBL floor."},
    "samples": {"type": "integer", "minimum": 1, "maximum": 64,
                "description": "Deterministic samples per pixel for lusdrender CPU captures."},
    "cpu_subsurface": {"type": "string", "enum": ["surface", "random-walk"],
                       "description": "Subsurface mode for lusdrender CPU."},
    "subsurface_seed": {"type": "integer", "minimum": 0, "maximum": 1000000,
                        "description": "CPU random-walk seed."},
    "path_trace_max_depth": {"type": "integer", "minimum": 1, "maximum": 64,
                             "description": "Maximum CPU LightRT BSDF path depth; use 1 for direct-only comparison."},
    "smooth": {"type": "boolean", "description": "Interpolate authored normals in lusdrender CPU captures (default true; set false for flat shading)."},
    "no_shadows": {"type": "boolean", "description": "Disable shadow rays in lusdrender CPU captures."},
    "material_shading": {"type": "string", "enum": ["legacy", "lightrt-bsdf"],
                         "description": "CPU lusdrender shading path. lightrt-bsdf uses the experimental LightRT BSDF for closer comparison with GPU raster shading."},
    "exposure_stops": {"type": "number", "minimum": -8, "maximum": 8,
                       "description": "Vulkan raster exposure in stops (comparison default 0)."},
    "raster_transmission": {"type": "string", "enum": ["native", "storm-opacity"],
                            "description": "OpenPBR Vulkan mesh transmission mode."},
    "raster_transparency": {"type": "string", "enum": ["sorted", "weighted"],
                            "description": "Vulkan raster transparency method; weighted composites in linear light."},
    "reference_camera_light_add": {"type": "boolean", "description":
                                   "Add the usdrecord camera light to the authored lights."},
    "reference_camera_light": {"type": "boolean", "description":
                               "Use the usdrecord-style camera light on the CPU and supported lusdrender GPU backends."},
    "distant_solid_angle": {"type": "boolean", "description":
                            "Scale distant lights by their solid angle for Storm-style lighting."},
    "disable_camera_light": {"type": "boolean", "description":
                            "Pass --disableCameraLight to usdrecord for authored-light-only references."},
    "dome_light_visible": {"type": "boolean", "description":
                           "Render the DomeLight texture in the camera background (usdrecord hides it like FrameRecorder; usdview defaults to visible). False also passes -hideDome to lusdrender."},
    "mode": {"type": "string", "enum": ["shaded", "albedo", "roughness", "metallic"]},
    "display_transform": {"type": "string", "enum": ["srgb", "filmic"], "description":
                          "Shaded lusdrender CPU PNG transform. sRGB also selects the OpenUSD GPU default."},
    "require_graph": {"type": "string", "description": "USD material prim path"},
}


def tool(name, description, properties=None, required=()):
    return {
        "name": name,
        "description": description,
        "inputSchema": {
            "type": "object", "properties": properties or {},
            "required": list(required), "additionalProperties": False,
        },
    }


TOOLS = [
    tool("list_backends", "List configured applications and their capture backend options."),
    tool("capture", "Render a LightUSD or OpenUSD frame and retain its image and diagnostics.",
         CAPTURE_SCHEMA, ("app", "scene")),
    tool("inspect_material", "Read the material execution report from a capture.",
         {"capture": {"type": "string"}, "prim_path": {"type": "string"}},
         ("capture", "prim_path")),
    tool("compare", "Compare compatible PNG or float material captures and save a difference image.",
         {"left": {"type": "string"}, "right": {"type": "string"},
          "resize": {"type": "boolean", "description": "Resize the right image to the left image dimensions."}}, ("left", "right")),
]


def host_backends(app):
    if sys.platform == "darwin":
        return tuple(backend for backend in BACKENDS[app] if backend in ("cpu", "metal"))
    omitted = ("hip", "metal") if os.name == "nt" else ("d3d11", "d3d12", "warp", "metal")
    return tuple(backend for backend in BACKENDS[app] if backend not in omitted)


def settings(args, remote=False):
    source = args["scene"]
    if not isinstance(source, str) or not source:
        raise ValueError("scene must identify a USD file")
    scene = Path(source).expanduser()
    if scene.suffix.lower() not in {".usd", ".usdc", ".usda", ".usdz"}:
        raise ValueError("scene must identify a USD file")
    if not remote or scene.is_file():
        scene = scene.resolve(strict=True)
        if not scene.is_file():
            raise ValueError("scene must be a USD file")
        source = str(scene)
    width, height = args.get("width", 480), args.get("height", 360)
    if any(type(n) is not int or not 16 <= n <= 2048 for n in (width, height)):
        raise ValueError("width and height must be integers in [16, 2048]")
    camera, time = args.get("camera"), args.get("time")
    if camera is not None and (not isinstance(camera, str) or not camera or camera.startswith("-")):
        raise ValueError("camera must be a USD camera name, prim path, or index")
    if time is not None and (type(time) not in (int, float) or not math.isfinite(time)):
        raise ValueError("time must be finite")
    view_dir = args.get("view_dir")
    if view_dir is not None and (
            not isinstance(view_dir, (list, tuple)) or len(view_dir) != 3 or
            any(type(value) not in (int, float) or not math.isfinite(value) for value in view_dir) or
            sum(value * value for value in view_dir) < 1e-12):
        raise ValueError("view_dir must contain three finite values and have nonzero length")
    if camera is not None and view_dir is not None:
        raise ValueError("camera and view_dir are mutually exclusive")
    frame_label = args.get("frame_label")
    if frame_label is not None and (not isinstance(frame_label, str) or len(frame_label) > 80):
        raise ValueError("frame_label must be a string up to 80 characters")
    capture_scene = args.get("capture_scene")
    if capture_scene is not None:
        capture_path = Path(capture_scene).expanduser()
        if remote:
            capture_scene = str(capture_path)
        else:
            capture_scene = str(capture_path.resolve(strict=True))
    autoframe = args.get("autoframe")
    if autoframe is not None and type(autoframe) is not bool:
        raise ValueError("autoframe must be a boolean")
    fit_scale = args.get("fit_scale")
    if fit_scale is not None and (
            type(fit_scale) not in (int, float) or not math.isfinite(fit_scale) or
            not 0.01 <= fit_scale <= 10):
        raise ValueError("fit_scale must be finite and in [0.01, 10]")
    openusd_sphere = args.get("openusd_sphere", False)
    if type(openusd_sphere) is not bool:
        raise ValueError("openusd_sphere must be a boolean")
    openusd_primitive_tessellation = args.get("openusd_primitive_tessellation", False)
    if type(openusd_primitive_tessellation) is not bool:
        raise ValueError("openusd_primitive_tessellation must be a boolean")
    sphere_subdivisions = args.get("sphere_subdivisions")
    if sphere_subdivisions is not None and (
            type(sphere_subdivisions) is not int or
            not 0 <= sphere_subdivisions <= 6):
        raise ValueError("sphere_subdivisions must be an integer in [0, 6]")
    complexity = args.get("complexity")
    if complexity is not None and complexity not in CAPTURE_SCHEMA["complexity"]["enum"]:
        raise ValueError("complexity must be low, medium, high, or veryhigh")
    background = args.get("background")
    if background is not None and (
            not isinstance(background, (list, tuple)) or len(background) != 3 or
            any(type(value) not in (int, float) or not math.isfinite(value) or
                not 0 <= value <= 1 for value in background)):
        raise ValueError("background must contain three finite linear RGB values in [0, 1]")
    ambient = args.get("ambient")
    if ambient is not None and (type(ambient) not in (int, float) or
                                not math.isfinite(ambient) or ambient < 0):
        raise ValueError("ambient must be a nonnegative finite number")
    samples = args.get("samples")
    if samples is not None:
        if type(samples) is not int or not 1 <= samples <= 64:
            raise ValueError("samples must be an integer in [1, 64]")
        if args.get("app") != "lusdrender" or args.get("backend") != "cpu":
            raise ValueError("samples requires lusdrender backend cpu")
    cpu_subsurface = args.get("cpu_subsurface")
    subsurface_seed = args.get("subsurface_seed")
    if cpu_subsurface is not None:
        if cpu_subsurface not in ("surface", "random-walk"):
            raise ValueError("cpu_subsurface must be surface or random-walk")
        if (args.get("app"), args.get("backend")) != ("lusdrender", "cpu"):
            raise ValueError("cpu_subsurface requires lusdrender backend cpu")
        if cpu_subsurface == "random-walk" and args.get("material_shading") != "lightrt-bsdf":
            raise ValueError("random-walk requires lightrt-bsdf material shading")
    if subsurface_seed is not None and (
            cpu_subsurface != "random-walk" or type(subsurface_seed) is not int or
            not 0 <= subsurface_seed <= 1000000):
        raise ValueError("subsurface_seed requires random-walk and an integer in [0, 1000000]")
    path_trace_max_depth = args.get("path_trace_max_depth")
    if path_trace_max_depth is not None and (
            type(path_trace_max_depth) is not int or
            not 1 <= path_trace_max_depth <= 64):
        raise ValueError("path_trace_max_depth must be an integer in [1, 64]")
    if path_trace_max_depth is not None and (
            args.get("app") != "lusdrender" or args.get("backend") != "cpu"):
        raise ValueError("path_trace_max_depth requires lusdrender backend cpu")
    smooth = args.get("smooth")
    if smooth is None and args.get("app") == "lusdrender" and args.get("backend") == "cpu":
        smooth = True
    if smooth is not None and type(smooth) is not bool:
        raise ValueError("smooth must be a boolean")
    if smooth is not None and (args.get("app") != "lusdrender" or args.get("backend") != "cpu"):
        raise ValueError("smooth requires lusdrender backend cpu")
    material_shading = args.get("material_shading")
    if material_shading is not None and material_shading not in ("legacy", "lightrt-bsdf"):
        raise ValueError("material_shading must be legacy or lightrt-bsdf")
    if (material_shading is None and args.get("app") == "lusdrender" and
            args.get("backend") == "cpu"):
        material_shading = "legacy"
    exposure_stops = args.get("exposure_stops")
    if exposure_stops is not None and (type(exposure_stops) not in (int, float) or
                                       not math.isfinite(exposure_stops) or
                                       not -8 <= exposure_stops <= 8):
        raise ValueError("exposure_stops must be finite and in [-8, 8]")
    raster_transmission = args.get("raster_transmission")
    if raster_transmission is not None and raster_transmission not in ("native", "storm-opacity"):
        raise ValueError("raster_transmission must be native or storm-opacity")
    raster_transparency = args.get("raster_transparency")
    if raster_transparency is not None and raster_transparency not in ("sorted", "weighted"):
        raise ValueError("raster_transparency must be sorted or weighted")
    mode = args.get("mode", "shaded")
    if mode not in CAPTURE_SCHEMA["mode"]["enum"]:
        raise ValueError("unknown capture mode")
    reference_camera_light = args.get("reference_camera_light", False)
    if type(reference_camera_light) is not bool:
        raise ValueError("reference_camera_light must be a boolean")
    reference_camera_light_add = args.get("reference_camera_light_add", False)
    if type(reference_camera_light_add) is not bool:
        raise ValueError("reference_camera_light_add must be a boolean")
    if reference_camera_light and reference_camera_light_add:
        raise ValueError("Choose either replacement or additive camera light")
    distant_solid_angle = args.get("distant_solid_angle", False)
    if type(distant_solid_angle) is not bool:
        raise ValueError("distant_solid_angle must be a boolean")
    no_shadows = args.get("no_shadows", False)
    if type(no_shadows) is not bool:
        raise ValueError("no_shadows must be a boolean")
    disable_camera_light = args.get("disable_camera_light", False)
    if type(disable_camera_light) is not bool:
        raise ValueError("disable_camera_light must be a boolean")
    dome_light_visible = args.get("dome_light_visible")
    if dome_light_visible is not None and type(dome_light_visible) is not bool:
        raise ValueError("dome_light_visible must be a boolean")
    return dict(scene=source, capture_scene=capture_scene, width=width, height=height, camera=camera,
                view_dir=list(view_dir) if view_dir is not None else None,
                time=time, frame_label=frame_label, mode=mode, sphere_subdivisions=sphere_subdivisions,
                openusd_sphere=openusd_sphere,
                openusd_primitive_tessellation=openusd_primitive_tessellation,
                complexity=complexity, background=list(background) if background is not None else None,
                ambient=ambient,
                material_shading=material_shading, smooth=smooth, samples=samples,
                path_trace_max_depth=path_trace_max_depth,
                **({"cpu_subsurface": cpu_subsurface} if cpu_subsurface is not None else {}),
                **({"subsurface_seed": subsurface_seed if subsurface_seed is not None else 1}
                   if cpu_subsurface == "random-walk" else {}),
                no_shadows=no_shadows,
                disable_camera_light=disable_camera_light,
                dome_light_visible=dome_light_visible,
                exposure_stops=exposure_stops,
                raster_transmission=raster_transmission,
                raster_transparency=raster_transparency,
                autoframe=autoframe, fit_scale=fit_scale, reference_camera_light=reference_camera_light,
                reference_camera_light_add=reference_camera_light_add,
                distant_solid_angle=distant_solid_angle)


def native_args(app, backend, spec, output, display_transform=None):
    scene = spec.get("capture_scene") or spec["scene"]
    camera, time, mode = (spec[key] for key in ("camera", "time", "mode"))
    view_dir = spec.get("view_dir")
    direction = (",".join(format(value, ".9g") for value in view_dir)
                 if view_dir is not None else None)
    width, height = str(spec["width"]), str(spec["height"])
    size = f"{width}x{height}"
    if app == "lusdview":
        native_backend = {"hip": "gl", "vkr": "vk"}.get(backend, backend)
        args = [scene, "--size", size, "--frames", "1", "--screenshot", str(output),
                "--backend", native_backend,
                "--render-report", str(output.with_name("native-report.json")),
                "--no-grid", "--no-axes", "--no-skeleton"]
        if backend in ("vk", "vkr", "metal", "hip"):
            args += ["--headless"]
        if backend == "vk":
            if spec.get("raster_transmission"):
                args += ["--raster-transmission", spec["raster_transmission"]]
            if spec.get("raster_transparency"):
                args += ["--transparency", spec["raster_transparency"]]
        if backend in ("vk", "vkr", "hip") and spec.get("background") == [0.0, 0.0, 0.0] and spec.get("dome_light_visible") is False:
            args += ["--capture-black-background"]
        if backend == "vkr":
            args += ["--rt"]
        if backend == "hip":
            if mode != "shaded":
                raise ValueError("lusdview HIP capture exposes shaded output")
            args += ["--hip"]
        if mode != "shaded":
            args += ["--mode", mode]
        return args + (["--camera", camera] if camera is not None else []) + (
            ["--view-dir", direction] if direction is not None else []) + (
            ["--time", str(time)] if time is not None else [])
    if app == "lusdrender":
        if spec["material_shading"] is not None and backend != "cpu":
            raise ValueError("material_shading applies to the lusdrender CPU backend")
        if spec["reference_camera_light"] and backend not in ("cpu", "vk", "vkr", "vkraster", "hip", "metal"):
            raise ValueError("reference_camera_light is unavailable for this backend")
        if spec["distant_solid_angle"] and backend not in ("cpu", "vk", "vkr", "vkraster", "metal"):
            raise ValueError("distant_solid_angle is unavailable for this backend")
        allowed_modes = {"shaded"}
        if backend in ("vkr", "vkraster", "metal"):
            allowed_modes.add("albedo")
        if backend == "vkraster":
            allowed_modes.update(("roughness", "metallic"))
        if mode not in allowed_modes:
            raise ValueError("this lusdrender backend does not support the requested capture mode")
        # usdrecord defaults to the default and proxy purposes; use the same
        # visibility for LightUSD captures so render-purpose geometry cannot
        # silently change the comparison.
        args = [scene, str(output), "-w", width, "-height", height, "-stats",
                "-purpose", "default,proxy"]
        source_scene = spec["scene"]
        asset_root = (ntpath.dirname(source_scene) if "\\" in source_scene
                      else str(Path(source_scene).expanduser().resolve().parent))
        if asset_root:
            args += ["-assetBaseDir", asset_root]
        if spec["autoframe"]:
            args += ["-autoframe"]
        if spec["fit_scale"] is not None:
            args += ["-fitScale", str(spec["fit_scale"])]
        args += {
            "cpu": [], "vk": ["-vk"], "vkraster": ["-vkRaster"],
            "vkr": ["-vkr", "-gpuShade", "preview"],
            "hip": ["-hip", "-gpuShade", "preview"], "d3d11": ["-d3d"],
            "metal": ["-metal"],
        }[backend]
        if spec.get("dome_light_visible") is False:
            # Match usdrecord's FrameRecorder: light with the dome, but do not
            # paint it behind the geometry. The GPU raster always hides it.
            args += ["-hideDome"]
        if spec["sphere_subdivisions"] is not None:
            args += ["-sphereSubdivisions", str(spec["sphere_subdivisions"])]
        if spec.get("openusd_sphere"):
            args += ["-openusdSphere"]
        if spec.get("openusd_primitive_tessellation"):
            args += ["-openusdPrimitives"]
        if spec["complexity"] is not None:
            args += ["-complexity", spec["complexity"]]
        if spec["background"] is not None:
            args += ["-bg", ",".join(format(value, ".9g") for value in spec["background"])]
        if spec["ambient"] is not None:
            if backend not in ("cpu", "vkraster"):
                raise ValueError("ambient is supported by the CPU and Vulkan raster backends")
            args += ["-ambient", str(spec["ambient"])]
        if backend == "vkraster" and mode == "shaded":
            args += ["-exposure", str(spec["exposure_stops"]
                                      if spec["exposure_stops"] is not None else 0)]
        if spec.get("raster_transmission") is not None:
            args += ["--raster-transmission", spec["raster_transmission"]]
        if spec["raster_transparency"] is not None:
            args += ["-rasterTransparency", spec["raster_transparency"]]
        if spec["reference_camera_light"]:
            args += ["-referenceCameraLight"]
        if spec.get("reference_camera_light_add"):
            if backend not in ("cpu", "vkr", "vkraster"):
                raise ValueError("reference_camera_light_add is unavailable for this backend")
            args += ["-referenceCameraLightAdd"]
        if spec["distant_solid_angle"]:
            args += ["-distantSolidAngle"]
        if display_transform is not None:
            args += ["--displayTransform", display_transform]
        if spec["material_shading"] is not None:
            args += ["-materialShading", spec["material_shading"]]
        if spec.get("smooth") is True:
            args += ["-smooth"]
        elif spec.get("smooth") is False:
            args += ["-flat"]
        if spec.get("no_shadows"):
            args += ["-noShadows"]
        if spec.get("samples") is not None:
            args += ["-samples", str(spec["samples"])]
        if spec.get("cpu_subsurface"):
            args += ["--cpu-subsurface", spec["cpu_subsurface"]]
        if spec.get("subsurface_seed") is not None:
            args += ["--pt-seed", str(spec["subsurface_seed"])]
        if spec.get("path_trace_max_depth") is not None:
            args += ["--pt-max-depth", str(spec["path_trace_max_depth"])]
        if mode == "albedo":
            args += ["-rtDebugAov", "base"]
            if backend == "vkr":
                args += ["-vkDumpF32", str(output.with_name("material.rgba32f"))]
        elif mode in ("roughness", "metallic"):
            args += ["-rtDebugAov", mode]
        return args + (["-camera", camera] if camera is not None else []) + (
            ["-viewDir", direction] if direction is not None else []) + (
            ["-timecode", str(time)] if time is not None else ["-defaultTime"])
    if app == "lusdquicklook":
        args = [scene, "--screenshot", str(output), "--size", size, "--frames", "8",
                "--backend", backend, "--shading-mode", mode, "--verbose"]
        return args + (["--camera", camera] if camera is not None else []) + (
            ["--time", str(time)] if time is not None else [])
    if app == "lmetalview":
        if mode not in ("shaded", "albedo"):
            raise ValueError("lmetalview exposes shaded and albedo captures")
        args = [scene, "--headless", "--size", size, "--screenshot", str(output), "--no-grid"]
        if mode == "albedo":
            args += ["--material-aov", mode, "--no-background"]
        return args + (["--camera", camera] if camera is not None else []) + (
            ["--time", str(time)] if time is not None else [])
    if camera is not None and (not camera.isascii() or not camera.isdecimal()):
        raise ValueError("ld3d12view camera selection uses a zero-based index")
    args = [scene, "--offscreen", "--no-hud", "--size", size, "--frames", "4",
            "--screenshot", str(output)]
    if mode != "shaded":
        args += ["--material-aov", mode, "--no-background", "--no-grid"]
    return args + (["--warp"] if backend == "warp" else []) + (
        ["--camera", camera] if camera is not None else []) + (
        ["--time", str(time)] if time is not None else [])


def capture_backend(app, requested, log):
    """Extract native device evidence. Fail closed if the selected path is unclear."""
    if app == "lusdquicklook":
        hits = re.findall(r"\[lusdquicklook\] renderer: (\w+) \((.*)\)", log)
        return hits[-1] if hits else (None, None)
    if app == "lmetalview":
        found = re.search(r"lmetalview: renderer: metal \((.*)\)", log)
        return ("metal", found[1]) if found else (None, None)
    if app == "ld3d12view":
        found = re.search(r'ld3d12view: adapter "([^"]+)"', log)
        if found:
            adapter = found[1]
            warp = "basic render" in adapter.lower() or "warp" in adapter.lower()
            return ("warp" if warp else "d3d12"), adapter
        return None, None
    if app == "lusdview":
        if requested == "hip":
            found = re.search(r"HIP RT wrote [^\r\n]+, ([^,)]+)\)", log)
            return ("hip", found[1]) if found else (None, None)
        found = re.search(r"renderer: ([^,]+), GPU: ([^\r\n]+), API:", log)
        if found:
            name, device = found.groups()
            if "opengl" in name.lower() or name == "GL":
                return "gl", device
            if name == "Metal":
                return "metal", device
            if "vulkan" in name.lower():
                caps = re.findall(r"backend=vulkan [^\r\n]*?\brt=(\S+)", log)
                if caps:
                    return ("vk" if caps[-1] == "off" else "vkr"), device
                return ("vk" if "raster" in name.lower() or name == "Vulkan" else "vkr"), device
        return None, None
    if requested == "cpu":
        return "cpu", None
    patterns = {
        "vk": r"Vulkan device: ([^\r\n]+)",
        "vkr": r"Vulkan device: ([^\r\n]+)",
        "metal": r"backend: shared Metal raster \((.*)\)",
        "vkraster": r"backend: shared Vulkan raster \((.*)\)",
        "hip": r"(?:HIP device: |HIP device\[\d+\]: )([^\r\n]+)",
        "d3d11": r"Direct3D 11 device: ([^\r\n]+)",
    }
    if requested == "vkr" and "backend: LightRT VK (ray_query" not in log:
        return None, None
    if requested == "hip":
        found = re.search(r"backend: shared HIP RT \((.*)\)", log)
    else:
        found = re.search(patterns[requested], log)
    return (requested, found[1].split(" (WARNING:", 1)[0]) if found else (None, None)


def read_float_aov(path, dimensions):
    with Path(path).open("rb") as source:
        header = source.read(8)
        if len(header) != 8 or struct.unpack("<ii", header) != dimensions:
            raise ValueError("invalid float AOV dimensions")
        count = dimensions[0] * dimensions[1] * 4
        values = array("f")
        try:
            values.fromfile(source, count)
        except EOFError as error:
            raise ValueError("incomplete float AOV") from error
        if source.read(1):
            raise ValueError("trailing float AOV data")
        if sys.byteorder != "little":
            values.byteswap()
        return values


def material_encoding(backend, linear_aov, mode):
    if linear_aov:
        return "linear-f32"
    if backend in ("vk", "vkr", "vkraster") or (backend == "metal" and mode != "albedo"):
        return "linear-u8"
    return "srgb-u8"


def material_pixels(record, dimensions):
    from PIL import Image

    raw = record.get("linear_aov")
    if raw:
        return read_float_aov(raw, dimensions), None
    with Image.open(record["image"]) as image:
        if image.size != dimensions:
            raise ValueError("captured image dimensions differ")
        rows = image.convert("RGBA").tobytes()
    transfer = record["encoding"]
    luma = [value / 255.0 for value in range(256)]
    if transfer == "srgb-u8":
        luma = [value / 12.92 if value <= 0.04045 else ((value + 0.055) / 1.055) ** 2.4
                for value in luma]
    mask = rows[3::4] if record["foreground_alpha"] else None
    return (luma[value] for value in rows), mask


def validate_openusd_time(settings, report):
    if "time" not in report:
        raise ValueError("OpenUSD capture did not report its evaluated time")
    requested_time, actual_time = settings.get("time"), report["time"]
    if ((requested_time is None) != (actual_time is None) or
        (requested_time is not None and
         (type(actual_time) not in (int, float) or
          not math.isclose(actual_time, requested_time, rel_tol=1e-9, abs_tol=1e-6)))):
        raise ValueError(f"OpenUSD evaluated time {actual_time!r}; requested {requested_time!r}")


def composite_usdrecord_background(path, background):
    """Composite Storm's sRGB-encoded premultiplied RGBA over linear RGB."""
    try:
        from PIL import Image
    except ImportError as error:
        raise ValueError("Pillow is required for usdrecord background composition") from error
    image = Image.open(path)
    if image.mode != "RGBA":
        raise ValueError("usdrecord background composition requires an RGBA PNG")
    if not any(background):
        # Storm already stores the sRGB encoding of the contribution over
        # black. Preserve RGB even when transparent specular has zero alpha.
        opaque = image.convert("RGBA")
        opaque.putalpha(255)
        image.close()
        raw_path = path.with_name("capture-uncomposited.png")
        path.replace(raw_path)
        opaque.save(path)
        return raw_path
    def decode(value):
        value /= 255.0
        return value / 12.92 if value <= 0.04045 else ((value + 0.055) / 1.055) ** 2.4
    def encode(value):
        value = min(1.0, max(0.0, value))
        result = 12.92 * value if value <= 0.0031308 else 1.055 * value ** (1 / 2.4) - 0.055
        return round(result * 255)
    decoded = [decode(value) for value in range(256)]
    tables = [[bytes(encode(decoded[value] + channel * (1 - alpha / 255.0))
                     for value in range(256)) for alpha in range(256)]
              for channel in background]
    source = image.tobytes()
    size = image.size
    image.close()
    result = bytearray(len(source))
    for offset in range(0, len(source), 4):
        alpha = source[offset + 3]
        for channel in range(3):
            result[offset + channel] = tables[channel][alpha][source[offset + channel]]
        result[offset + 3] = 255
    raw_path = path.with_name("capture-uncomposited.png")
    path.replace(raw_path)
    Image.frombytes("RGBA", size, bytes(result)).save(path)
    return raw_path


class CaptureServer:
    def __init__(self, binaries, artifacts, timeout, openusd_profiles=None):
        self.binaries = binaries
        self.artifacts = artifacts
        self.timeout = timeout
        self.openusd_profiles = openusd_profiles or {}

    def capture(self, args, *, native_extra=()):
        if args.get("openusd_sphere") and args.get("app") != "lusdrender":
            raise ValueError("openusd_sphere requires lusdrender")
        if (args.get("openusd_primitive_tessellation") and
                args.get("app") != "lusdrender"):
            raise ValueError("openusd_primitive_tessellation requires lusdrender")
        app = args["app"]
        if args.get("material_shading") is not None and (
                app != "lusdrender" or args.get("backend") != "cpu"):
            raise ValueError("material_shading requires lusdrender backend cpu")
        if args.get("ambient") is not None and app != "lusdrender":
            raise ValueError("ambient applies to lusdrender captures")
        if args.get("no_shadows") and (app != "lusdrender" or args.get("backend") != "cpu"):
            raise ValueError("no_shadows requires lusdrender backend cpu")
        if args.get("exposure_stops") is not None and (
                app != "lusdrender" or args.get("backend") != "vkraster" or
                args.get("mode", "shaded") != "shaded"):
            raise ValueError("exposure_stops requires shaded lusdrender vkraster")
        if (args.get("raster_transmission") is not None or
                args.get("raster_transparency") is not None) and (
                (app, args.get("backend")) not in (("lusdrender", "vkraster"), ("lusdview", "vk"))):
            raise ValueError("raster transmission and transparency require Vulkan raster")
        if args.get("background") is not None and app not in ("lusdrender", *openusd_capture.APPS):
            black_vulkan_view = (app == "lusdview" and args.get("backend") in ("vk", "vkr", "hip") and
                                 args.get("dome_light_visible") is False and
                                 args["background"] in ([0, 0, 0], (0, 0, 0)))
            if not black_vulkan_view:
                raise ValueError("lusdview Vulkan and HIP support a black background with a hidden dome")
        if args.get("complexity") is not None and app not in ("lusdrender", *openusd_capture.APPS):
            raise ValueError("complexity is supported for lusdrender, usdrecord, and usdview")
        if (args.get("reference_camera_light") or args.get("reference_camera_light_add")) and app != "lusdrender":
            raise ValueError("reference camera light options apply to lusdrender captures")
        if args.get("distant_solid_angle") and app != "lusdrender":
            raise ValueError("distant_solid_angle applies to lusdrender captures")
        if app in openusd_capture.APPS:
            return self.capture_openusd(args)
        backend = args.get("backend")
        if backend is None:
            raise ValueError("choose a backend for the LightUSD capture")
        if "profile" in args or "scene_path" in args:
            raise ValueError("profile and scene_path apply to OpenUSD captures")
        if app not in self.binaries:
            raise ValueError(f"{app} has no configured executable")
        if backend not in host_backends(app):
            raise ValueError(f"{backend} is unavailable for {app} on this host")
        spec = settings(args)
        if app == "lusdrender" and backend == "vkraster" and spec["mode"] == "shaded":
            spec["exposure_stops"] = 0 if spec["exposure_stops"] is None else spec["exposure_stops"]
        if spec["view_dir"] is not None and app not in ("lusdview", "lusdrender"):
            raise ValueError("view_dir is supported for lusdview and lusdrender; other apps need an authored camera path")
        display_transform = args.get("display_transform")
        if app == "lusdrender" and backend == "cpu" and spec["mode"] == "shaded":
            display_transform = args.get("display_transform", "filmic")
            if display_transform not in ("srgb", "filmic"):
                raise ValueError("display_transform must be srgb or filmic")
        elif "display_transform" in args:
            raise ValueError("display_transform requires shaded lusdrender CPU output")
        ident = uuid.uuid4().hex
        directory = self.artifacts / ident
        output = directory / "capture.png"
        command = native_args(app, backend, spec, output, display_transform) + list(native_extra)
        directory.mkdir()
        log_path = directory / "renderer.log"
        env = os.environ.copy()
        env["LIGHTUSD_RENDER_DIAGNOSTICS"] = "1"
        launch = [str(self.binaries[app]), *command]
        if sys.platform.startswith("linux") and app == "lusdview" and backend in ("gl", "hip"):
            wrapper = Path(os.environ.get("LIGHTUSD_ROOT", Path(__file__).resolve().parents[2])) / "scripts" / "xctest.sh"
            launch.insert(0, str(wrapper))
        with log_path.open("wb") as log_file:
            with subprocess.Popen(launch, stdin=subprocess.DEVNULL, stdout=log_file,
                                  stderr=subprocess.STDOUT, env=env,
                                  start_new_session=os.name != "nt") as process:
                try:
                    returncode = process.wait(timeout=self.timeout)
                except subprocess.TimeoutExpired as error:
                    if os.name == "nt":
                        process.kill()
                    else:
                        os.killpg(process.pid, signal.SIGKILL)
                    raise ValueError(f"capture timed out; log {log_path}") from error
        with log_path.open("rb") as log_file:
            log_file.seek(max(0, log_path.stat().st_size - 1024 * 1024))
            log = log_file.read().decode("utf-8", errors="replace")
        actual, adapter = capture_backend(app, backend, log)
        if returncode != 0 or not output.is_file() or actual != backend:
            raise ValueError(f"capture failed ({returncode}, backend {actual}); log {log_path}")
        native_report = directory / "native-report.json"
        materials = {}
        if native_report.is_file():
            report = json.loads(native_report.read_text(encoding="utf-8"))
            materials = report.get("materials", {})
        for match in re.finditer(r"^LIGHTUSD_MATERIAL (\S+) (\S+)(?: (.*))?$", log, re.M):
            path, mode, reason = match.groups()
            materials[path] = {"mode": mode, "detail": (reason or "").strip()}
        required = args.get("require_graph")
        if required is not None and materials.get(required, {}).get("mode") != "executable-graph":
            raise ValueError(f"graph execution for {required} was not confirmed; log {log_path}")
        linear = directory / "material.rgba32f"
        if app == "lusdrender" and backend == "vkr" and spec["mode"] == "albedo" and not linear.is_file():
            raise ValueError(f"capture did not produce the float material AOV; log {log_path}")
        manifest = dict(id=ident, app=app, requested_backend=backend,
                        actual_backend=actual, adapter=adapter,
                        operating_system={"win32": "Windows", "darwin": "macOS"}.get(sys.platform, "Linux"),
                        settings=spec,
                        image=str(output), log=str(log_path), materials=materials,
                        linear_aov=str(linear) if linear.is_file() else None)
        if display_transform is not None:
            manifest["display_transform"] = display_transform
        if spec["mode"] != "shaded":
            manifest["encoding"] = material_encoding(backend, manifest["linear_aov"], spec["mode"])
            manifest["foreground_alpha"] = (backend in ("vkraster", "metal") or app == "ld3d12view"
                                             or app == "lusdquicklook")
        (directory / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
        return manifest

    def capture_openusd(self, args):
        app, backend = args["app"], args.get("backend", "default")
        profile_name = args.get("profile")
        if profile_name is None:
            if len(self.openusd_profiles) == 1:
                profile_name = next(iter(self.openusd_profiles))
            elif "v26.11" in self.openusd_profiles:
                profile_name = "v26.11"
        if profile_name not in self.openusd_profiles:
            raise ValueError("select a configured OpenUSD profile from list_backends")
        profile = self.openusd_profiles[profile_name]
        supported = openusd_capture.supported_backends(profile, app)
        if backend not in supported:
            raise ValueError(f"OpenUSD {app} backend must be one of: {', '.join(supported)}")
        if args.get("require_graph") is not None or args.get("mode", "shaded") != "shaded":
            raise ValueError("OpenUSD reference captures support shaded output")
        if "display_transform" in args and (args["display_transform"] != "srgb" or
                                            (app == "usdrecord" and backend == "embree")):
            raise ValueError("OpenUSD supports the srgb display transform with a graphics context")
        ssh = profile.get("ssh")
        spec = settings(args, remote=bool(ssh or "scene_path" in args))
        scene = args.get("scene_path", spec["capture_scene"] or spec["scene"])
        if not isinstance(scene, str) or Path(scene).suffix.lower() not in (".usd", ".usda", ".usdc", ".usdz"):
            raise ValueError("scene_path must be a USD file path on the capture host")
        ident = uuid.uuid4().hex
        directory = self.artifacts / ident
        directory.mkdir()
        log = directory / "renderer.log"
        request = dict(profile={key: value for key, value in profile.items() if key != "ssh"},
                       app=app, backend=backend, spec=spec, scene_path=scene, timeout=self.timeout)
        output = directory / "capture.png"
        try:
            if ssh:
                machine = openusd_capture.remote_capture(ssh, request, directory, self.timeout)
            else:
                openusd_capture.render(directory=directory, **request)
                machine = socket.gethostname()
            report = json.loads((directory / "native-report.json").read_text(encoding="utf-8"))
            validate_openusd_time(spec, report)
            if app == "usdrecord":
                storm_srgb = (report.get("display_transform") == "srgb" and
                              report.get("backend") == "storm")
                if spec["background"] is not None and not storm_srgb:
                    raise ValueError("background composition requires an sRGB Storm usdrecord capture")
                if storm_srgb:
                    try:
                        from PIL import Image
                    except ImportError as error:
                        raise ValueError("Pillow is required for Storm PNG composition") from error
                    with Image.open(output) as png:
                        has_alpha = png.mode == "RGBA"
                    if has_alpha or spec["background"] is not None:
                        raw_path = composite_usdrecord_background(
                            output, spec["background"] or (0.0, 0.0, 0.0))
                        report["background_composition"] = "linear source-over from sRGB premultiplied RGBA"
                        report["uncomposited_image"] = raw_path.name
            width, height = openusd_capture.image_dimensions(output)
            if width != spec["width"] or not 1 <= height <= 8192:
                raise ValueError(f"unexpected OpenUSD capture size {width}x{height}")
            if app == "usdview" and height != spec["height"]:
                raise ValueError(f"usdview viewport returned {width}x{height}")
        except (OSError, KeyError, ValueError, subprocess.TimeoutExpired) as error:
            with log.open("a", encoding="utf-8") as diagnostics:
                diagnostics.write(f"\n{app} ({profile_name}): {error}\n")
            raise ValueError(f"{error}; log {log}") from error
        actual = report["backend"]
        report["image_size"] = [width, height]
        report["profile"] = profile_name
        report["machine"] = machine
        (directory / "native-report.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
        spec["height"] = height
        manifest = dict(id=ident, app=app, profile=profile_name, machine=machine,
                        operating_system=("Windows" if ssh and ssh.get("platform") == "windows"
                                          else "Linux" if ssh else
                                          {"win32": "Windows", "darwin": "macOS"}.get(sys.platform, "Linux")),
                        openusd_version=report["openusd_version"], delegate=report["delegate"],
                        build_revision=report.get("build_revision"),
                        checkout_revision=report.get("checkout_revision"),
                        hgi=report.get("hgi"), graphics_context=report.get("graphics_context"),
                        material_support=report.get("material_support"),
                        display_transform=report.get("display_transform"),
                        camera_light_enabled=report.get("camera_light_enabled"),
                        dome_light_enabled=report.get("dome_light_enabled"),
                        runtime_options=report.get("runtime_options", {}),
                        requested_backend=backend, actual_backend=actual,
                        gpu_backend=report.get("gpu_backend"),
                        adapter=report.get("graphics", {}).get("renderer"), settings=spec,
                        image=str(output), log=str(log), materials={}, linear_aov=None)
        if report.get("uncomposited_image"):
            manifest["uncomposited_image"] = str(directory / report["uncomposited_image"])
        (directory / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
        return manifest

    def load(self, ident):
        if not isinstance(ident, str) or not re.fullmatch(r"[0-9a-f]{32}", ident):
            raise ValueError("invalid capture ID")
        return json.loads((self.artifacts / ident / "manifest.json").read_text(encoding="utf-8"))

    def compare(self, left, right, resize=False):
        from PIL import Image, ImageChops, ImageStat

        a_settings, b_settings = left["settings"], right["settings"]
        for key in ("scene", "camera", "time", "mode"):
            if a_settings[key] != b_settings[key]:
                raise ValueError(f"capture {key} differs (A: {a_settings[key]!r}, B: {b_settings[key]!r})")
        dimensions = (a_settings["width"], a_settings["height"])
        source_dimensions = (b_settings["width"], b_settings["height"])
        if dimensions != source_dimensions and not resize:
            raise ValueError(f"capture resolution differs (A: {dimensions[0]}×{dimensions[1]}, "
                             f"B: {b_settings['width']}×{b_settings['height']}). "
                             "Use the same capture size. usdrecord derives height from the camera.")
        output = self.artifacts / f"diff-{uuid.uuid4().hex}.png"
        if a_settings["mode"] != "shaded":
            if source_dimensions != dimensions:
                raise ValueError("resizing material AOV comparisons is not supported")
            a, mask_a = material_pixels(left, dimensions)
            b, mask_b = material_pixels(right, dimensions)
            use_mask = mask_a is not None and mask_b is not None
            errors = bytearray()
            total, maximum, samples = 0.0, 0.0, 0
            for i, (x, y) in enumerate(zip(a, b)):
                if i % 4 == 3:
                    continue
                pixel = i // 4
                if use_mask and (mask_a[pixel] == 0 or mask_b[pixel] == 0):
                    errors.append(0)
                    continue
                error = abs(x - y)
                if not math.isfinite(error):
                    raise ValueError("nonfinite material sample")
                total += error
                maximum = max(maximum, error)
                samples += 1
                errors.append(round(min(error, 1.0) * 255))
            if not samples:
                raise ValueError("captures have no matching foreground pixels")
            Image.frombytes("RGB", dimensions, bytes(errors)).save(output)
            return {"space": "linear material RGB",
                    "region": "matching foreground" if use_mask else "whole frame",
                    "encodings": [left["encoding"], right["encoding"]],
                    "pixels_compared": samples // 3,
                    "image": str(output), "mean_absolute_error": total / samples,
                    "max_absolute_error": maximum}
        with Image.open(left["image"]) as a, Image.open(right["image"]) as b:
            if a.size != dimensions or b.size != source_dimensions:
                raise ValueError("PNG dimensions do not match the capture resolution")
            pixel_formats = [a.mode, b.mode]
            def on_black(image):
                if image.mode == "RGB" and "transparency" not in image.info:
                    return image.copy()
                rgba = image.convert("RGBA")
                return Image.alpha_composite(
                    Image.new("RGBA", rgba.size, (0, 0, 0, 255)), rgba).convert("RGB")

            rgb_a, rgb_b = on_black(a), on_black(b)
            if source_dimensions != dimensions:
                rgb_b = rgb_b.resize(dimensions, Image.Resampling.LANCZOS)
            diff = ImageChops.difference(rgb_a, rgb_b)
        # usdrecord can preserve Storm's per-pixel geometry coverage before
        # the image is composited over its background. This is a more reliable
        # foreground region than a luminance threshold for dark glossy scenes.
        reference_alpha = None
        for record in (left, right):
            raw_image = record.get("uncomposited_image")
            if raw_image:
                with Image.open(raw_image) as raw:
                    reference_alpha = raw.convert("RGBA").getchannel("A")
                if reference_alpha.size != dimensions:
                    reference_alpha = reference_alpha.resize(dimensions, Image.Resampling.NEAREST)
                break
        reference_foreground = None
        if reference_alpha is not None:
            foreground = reference_alpha.point([0] + [255] * 255)
            foreground_pixels = foreground.histogram()[255]
            if foreground_pixels:
                foreground_error = ImageStat.Stat(diff, foreground)
                foreground_extrema = foreground_error.extrema
                reference_foreground = {
                    "pixels": foreground_pixels,
                    "coverage": foreground_pixels / (dimensions[0] * dimensions[1]),
                    "mean_absolute_error": sum(foreground_error.mean) / (3 * 255),
                    "max_absolute_error": max(hi for _, hi in foreground_extrema) / 255,
                    "source": "OpenUSD uncomposited alpha",
                }
        # Report image-content differences alongside whole-frame values so
        # a large black border cannot hide small coverage or shading errors.
        def non_black_mask(rgb):
            r, g, b = rgb.split()
            maximum = ImageChops.lighter(ImageChops.lighter(r, g), b)
            return maximum.point([0] * 11 + [255] * 245)

        mask_a, mask_b = non_black_mask(rgb_a), non_black_mask(rgb_b)
        union = ImageChops.lighter(mask_a, mask_b)
        union_pixels = union.histogram()[255]
        non_black = None
        if union_pixels:
            common_pixels = ImageChops.darker(mask_a, mask_b).histogram()[255]
            non_black = dict(pixels=union_pixels, overlap=common_pixels / union_pixels,
                             mean_absolute_error=sum(ImageStat.Stat(diff, union).mean) / (3 * 255),
                             threshold=10)
        diff.save(output)
        return {"space": "display RGB", "region": "whole frame", "image": str(output),
                "background": "black",
                "non_black": non_black,
                "reference_foreground": reference_foreground,
                "pixel_formats": pixel_formats, "pixels_compared": dimensions[0] * dimensions[1],
                "resized": source_dimensions != dimensions, "resolution": list(dimensions),
                "source_resolution": list(source_dimensions),
                "mean_absolute_error": sum(ImageStat.Stat(diff).mean) / (3 * 255),
                "max_absolute_error": max(hi for _, hi in diff.getextrema()) / 255}

    def call(self, name, args):
        if name == "list_backends":
            configured = {app: {"executable": str(binary), "backends": host_backends(app)}
                          for app, binary in self.binaries.items()}
            for app in openusd_capture.APPS:
                profiles = {name: {"machine": profile.get("ssh", {}).get("host", "local"),
                                   "root": profile.get("root"), "executable": profile.get(app)}
                            for name, profile in self.openusd_profiles.items()
                            if profile.get("root") or app in profile}
                if profiles:
                    configured[app] = {
                        "backends": sorted({backend for name in profiles
                                             for backend in openusd_capture.supported_backends(
                                                 self.openusd_profiles[name], app)}),
                        "profiles": {
                            name: {**profile,
                                   "backends": openusd_capture.supported_backends(
                                       self.openusd_profiles[name], app)}
                            for name, profile in profiles.items()
                        },
                    }
            return configured
        if name == "capture":
            app = args["app"]
            if app not in BACKENDS and app not in openusd_capture.APPS:
                raise ValueError("unknown application")
            return self.capture(args)
        if name == "inspect_material":
            report = self.load(args["capture"])
            path = args["prim_path"]
            return {"prim_path": path, "material": report["materials"].get(path),
                    "capture": report["id"], "log": report["log"]}
        if name == "compare":
            return self.compare(self.load(args["left"]), self.load(args["right"]))
        raise ValueError("unknown tool")


def serve(server):
    for line in sys.stdin:
        msg = {}
        try:
            msg = json.loads(line)
            if not isinstance(msg, dict) or msg.get("jsonrpc") != "2.0":
                raise ValueError("invalid JSON-RPC request")
            method = msg.get("method")
            if "id" not in msg:
                continue
            if method == "initialize":
                version = msg.get("params", {}).get("protocolVersion")
                result = {"protocolVersion": version if version in
                          ("2024-11-05", "2025-03-26", "2025-06-18") else "2025-03-26",
                          "capabilities": {"tools": {}},
                          "serverInfo": {"name": "lightusd-render-compare", "version": "1.0"}}
            elif method == "ping":
                result = {}
            elif method == "tools/list":
                result = {"tools": TOOLS}
            elif method == "tools/call":
                try:
                    params = msg["params"]
                    payload = server.call(params["name"], params.get("arguments", {}))
                    result = {"content": [{"type": "text", "text": json.dumps(payload)}]}
                except (KeyError, TypeError, ValueError, OSError, ImportError, subprocess.TimeoutExpired) as error:
                    result = {"isError": True, "content": [{"type": "text", "text": str(error)}]}
            else:
                print(json.dumps({"jsonrpc": "2.0", "id": msg["id"],
                                  "error": {"code": -32601, "message": "Method not found"}}), flush=True)
                continue
            reply = {"jsonrpc": "2.0", "id": msg["id"], "result": result}
        except (KeyError, TypeError, ValueError) as error:
            reply = {"jsonrpc": "2.0", "id": msg.get("id") if isinstance(msg, dict) else None,
                     "error": {"code": -32600, "message": str(error)}}
        print(json.dumps(reply), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for app in BACKENDS:
        parser.add_argument(f"--{app}", type=Path)
    parser.add_argument("--openusd-config", type=Path, help="JSON object of named OpenUSD profiles")
    parser.add_argument("--openusd-release", type=Path, help="Install or checkout for OpenUSD v26.11")
    parser.add_argument("--openusd-dev", type=Path, help="Install or checkout for OpenUSD dev")
    parser.add_argument("--artifacts", required=True, type=Path)
    parser.add_argument("--timeout", type=int, default=180)
    options = parser.parse_args()
    if not 1 <= options.timeout <= 3600:
        parser.error("--timeout must be between 1 and 3600 seconds")
    binaries = {app: vars(options)[app].resolve(strict=True) for app in BACKENDS
                if vars(options)[app] is not None}
    artifacts = options.artifacts.resolve()
    artifacts.mkdir(parents=True, exist_ok=True)
    profiles = {}
    try:
        for name, root in openusd_capture.default_roots().items():
            install = openusd_capture.install_root({"root": str(root)})
            if (install / "bin").is_dir():
                profiles[name] = {"root": str(root)}
        if options.openusd_config:
            overrides = json.loads(options.openusd_config.read_text(encoding="utf-8"))
            if not isinstance(overrides, dict) or not all(isinstance(v, dict) for v in overrides.values()):
                raise ValueError("OpenUSD config must be a JSON object of profile objects")
            for name, profile in overrides.items():
                for key in ("root", "python", *openusd_capture.APPS):
                    if key in profile and (not isinstance(profile[key], str) or not profile[key]):
                        raise ValueError(f"OpenUSD profile {name}: {key} must be a path")
                env = profile.get("env", {})
                if not isinstance(env, dict) or not all(isinstance(v, str) for v in env.values()):
                    raise ValueError(f"OpenUSD profile {name}: env must map names to strings")
                gpu_backends = profile.get("gpu_backends", [])
                if (not isinstance(gpu_backends, list) or
                        any(backend not in ("gl", "vulkan") for backend in gpu_backends)):
                    raise ValueError(f"OpenUSD profile {name}: gpu_backends may contain gl and vulkan")
                if "ssh" in profile:
                    ssh = profile["ssh"]
                    if (not isinstance(ssh, dict)
                            or ssh.get("platform", "posix") not in ("posix", "windows")
                            or any(not isinstance(ssh.get(k), str) or not ssh[k] for k in ("host", "worker"))
                            or ("python" in ssh and not isinstance(ssh["python"], str))
                            or not isinstance(ssh.get("interactive", False), bool)
                            or (ssh.get("interactive") and ssh.get("platform") != "windows")):
                        raise ValueError(f"OpenUSD profile {name}: configure a valid SSH host and worker")
            profiles.update(overrides)
        if options.openusd_release:
            profiles["v26.11"] = {"root": str(options.openusd_release.resolve())}
        if options.openusd_dev:
            profiles["dev"] = {"root": str(options.openusd_dev.resolve())}
    except (OSError, ValueError) as error:
        parser.error(str(error))
    serve(CaptureServer(binaries, artifacts, options.timeout, profiles))


if __name__ == "__main__":
    main()
