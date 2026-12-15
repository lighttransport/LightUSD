#!/usr/bin/env python3
"""Fail when the host, CUDA/HIP, and Vulkan material layouts drift apart."""

from pathlib import Path
import re
import sys


def require(text: str, pattern: str, label: str) -> None:
    if re.search(pattern, text, re.MULTILINE) is None:
        raise SystemExit(f"GPU material ABI mismatch: {label}")


root = Path(sys.argv[1]).resolve()
abi = (root / "examples/common/render-material/gpu_material_abi.h").read_text(encoding="utf-8")
bridge = (root / "examples/common/render-material/lightrt_mtlx_bridge.hh").read_text(encoding="utf-8")
kernel = (root / "examples/lusdview/raytracer_kernel_src.txt").read_text(encoding="utf-8")
cpu = (root / "examples/lusdview/cpu/cpu_raytracer.cc").read_text(encoding="utf-8")
raster_graph = (root / "examples/common/render-material/raster_surface.cc").read_text(encoding="utf-8")
shader = (root / "src/external/lightrt/vk/shaders/trace_materialx_path.comp").read_text(encoding="utf-8")
viewer_vk_shader = (root / "examples/lusdview/vk/shaders/raytrace.comp").read_text(encoding="utf-8")
viewer_swrt_shader = (
    root / "examples/lusdview/vk/shaders/raytrace_swbvh.comp"
).read_text(encoding="utf-8")
viewer_raster_shader = (root / "examples/lusdview/vk/shaders/mesh.frag").read_text(encoding="utf-8")
viewer_environment_shader = (
    root / "examples/lusdview/vk/shaders/environment.frag"
).read_text(encoding="utf-8")
viewer_vk_source = (root / "examples/lusdview/vk/vk_renderer.cc").read_text(encoding="utf-8")
openpbr = (root / "src/tydra/openpbr-params.hh").read_text(encoding="utf-8")
vk_header = (root / "src/external/lightrt/lightrt_c_vk.h").read_text(encoding="utf-8")
vk_source = (root / "src/external/lightrt/lightrt_c_vk.c").read_text(encoding="utf-8")

values = {
    "LIGHTUSD_GPU_OPENPBR_FLOATS": 80,
    "LIGHTUSD_GPU_MATERIAL_TEX_PARAM_FLOATS": 155,
    "LIGHTUSD_GPU_MATERIAL_TEX_SLOTS": 12,
    "LIGHTUSD_GPU_RASTER_PBR_VEC4S": 20,
    "LIGHTUSD_GPU_GRAPH_OUTPUTS": 49,
    "LIGHTUSD_GPU_GRAPH_HEADER_FLOATS": 51,
    "LIGHTUSD_GPU_GRAPH_NODE_FLOATS": 21,
    "LIGHTUSD_GPU_GRAPH_MAX_NODES": 64,
    "LIGHTUSD_GPU_GRAPH_FLOATS": 1395,
    "LIGHTUSD_GPU_LIGHTRT_LIGHT_FLOATS": 16,
    "LIGHTUSD_GPU_LIGHTRT_TEXTURE_DESC_INTS": 8,
}

for name, value in values.items():
    require(abi, rf"^#define\s+{name}\s+{value}\b", f"canonical {name}")

for name in (
    "LIGHTUSD_GPU_OPENPBR_FLOATS",
    "LIGHTUSD_GPU_MATERIAL_TEX_PARAM_FLOATS",
    "LIGHTUSD_GPU_MATERIAL_TEX_SLOTS",
    "LIGHTUSD_GPU_GRAPH_FLOATS",
    "LIGHTUSD_GPU_GRAPH_HEADER_FLOATS",
    "LIGHTUSD_GPU_GRAPH_NODE_FLOATS",
    "LIGHTUSD_GPU_GRAPH_MAX_NODES",
):
    require(kernel, rf"^#define\s+{name}\s+{values[name]}\b", f"CUDA/HIP {name}")

for name, value in {
    "MAT_STRIDE": 80,
    "GRAPH_OUTPUTS": 49,
    "GRAPH_HEADER": 51,
    "GRAPH_NODE": 21,
    "GRAPH_NODES": 64,
    "TEX_DESC_STRIDE": 8,
    "LIGHT_STRIDE": 16,
}.items():
    require(shader, rf"^const uint\s+{name}\s*=\s*{value}u;", f"Vulkan {name}")

# lusdview's Vulkan ray-query, compute-BVH and native Slang graph readers
# name the packed layout instead of repeating its numbers.
viewer_slang_shader = (
    root / "examples/lusdview/slang/rt/vk/swbvh_path_shared.slang"
).read_text(encoding="utf-8")
for rt_shader, label in ((viewer_vk_shader, "lusdview Vulkan ray query"),
                         (viewer_swrt_shader, "lusdview Vulkan compute BVH"),
                         (viewer_slang_shader, "lusdview Slang")):
    for name, value, suffix in (("GRAPH_FLOATS", 1395, "u"), ("GRAPH_HEADER", 51, "u"),
                                ("GRAPH_NODE", 21, "u"), ("GRAPH_NODES", 64, ""),
                                ("GRAPH_OUTPUTS", 49, "")):
        require(rt_shader, rf"^(static )?const (uint|int)\s+{name}\s*=\s*{value}{suffix};",
                f"{label} {name}")
    if any(re.search(r"\b1395u\b|\+ 51u \+ uint\(", line) and
           not re.match(r"\s*(static )?const uint GRAPH_", line)
           for line in rt_shader.splitlines()):
        raise SystemExit(f"GPU material ABI mismatch: {label} repeats a graph layout number")

require(openpbr, r"kLightRtOpenPBRVec4s\s*=\s*20", "Tydra OpenPBR vec4 count")
require(bridge, r"kLightRtOpenPBRFloats\s*==\s*LIGHTUSD_GPU_OPENPBR_FLOATS", "bridge OpenPBR guard")
require(kernel, r"base\s*\+\s*LU_GRAPH_HDR\s*\+\s*i\s*\*\s*LU_GRAPH_NODE", "CUDA/HIP graph record offset")
# Packed rows (no LU_GRAPH_SLOTTED) use the ABI layout ...
require(kernel, r"#define LU_GRAPH_STRIDE LIGHTUSD_GPU_GRAPH_FLOATS", "CUDA/HIP packed graph stride")
require(kernel, r"#define LU_GRAPH_HDR LIGHTUSD_GPU_GRAPH_HEADER_FLOATS", "CUDA/HIP packed graph header")
require(kernel, r"#define LU_GRAPH_NODE LIGHTUSD_GPU_GRAPH_NODE_FLOATS", "CUDA/HIP packed graph node")
# ... and the slotted rows the layout of mtlx_graph_slots.hh.
slots = (root / "examples/common/render-material/mtlx_graph_slots.hh").read_text()
def slot_const(name):
    m = re.search(r"%s\s*=\s*([^;]+);" % name, slots)
    if not m:
        raise SystemExit(f"GPU material ABI mismatch: {name} missing")
    return int(eval(m.group(1), {}))
for define, name in (("LU_GRAPH_STRIDE", "kSlottedGraphFloats"),
                     ("LU_GRAPH_HDR", "kSlottedGraphHeaderFloats"),
                     ("LU_GRAPH_NODE", "kSlottedGraphNodeFloats")):
    require(kernel, r"#define %s %d\b" % (define, slot_const(name)), f"slotted {define}")
require(shader, r"r\s*<\s*GRAPH_OUTPUTS", "Vulkan graph output routing")
require(shader, r"op\s*==\s*21\)\s*value\[i\]\s*=\s*vec4\(graphs\[p\+14u\]\s*>=\s*0\.5\s*\?\s*uvb\s*:\s*uv,\s*0,\s*1\)",
        "Vulkan texcoord selects the UV set from the graph flag")
require(shader, r"vertices\[i0\*10u", "Vulkan 10-float vertex stride")
require(shader, r"vec2 uv; vec2 uvb;", "Vulkan Hit carries the second UV set")
require(shader, r"evalGraphAll\(h\.mat,h\.uv,h\.uvb", "Vulkan graph receives both UV sets")
require(shader, r"vec3 tangent; vec3 tangentb;", "Vulkan Hit carries the second tangent")
require(shader, r"graphs\[gb\+50u\]\s*>=\s*0\.5\s*\?\s*h\.tangentb\s*:\s*h\.tangent",
        "Vulkan normal route selects the UV-set tangent")
if re.search(r"base\s*\+\s*46\s*\+\s*i\s*\*\s*21", kernel):
    raise SystemExit("GPU material ABI mismatch: stale CUDA/HIP graph header")
if ("(int)(graph[base + 1 + route] + 0.5f)" in kernel or
        "(int)(graph[p+1]+0.5f)" in kernel or
        "(int)(graph[p+16]+0.5f)" in kernel):
    raise SystemExit("GPU material ABI mismatch: CUDA/HIP truncates -1 graph sentinels")
require(kernel, r"floorf\(graph\[base \+ 1 \+ route\] \+ 0\.5f\)",
        "CUDA/HIP graph output sentinel decode")
require(kernel, r"floorf\(graph\[p\+1\]\+0\.5f\)",
        "CUDA/HIP graph input sentinel decode")
require(kernel, r"floorf\(graph\[p\+16\]\+0\.5f\)",
        "CUDA/HIP graph texture sentinel decode")
require(kernel, r"float context\[4\]", "CUDA/HIP MaterialX context ABI")
require(kernel, r"graphSceneTime,graphSceneFrame",
        "CUDA/HIP production MaterialX time/frame transport")
require(shader, r"vec4 context;\s*// MaterialX time, frame",
        "Vulkan MaterialX context ABI")
require(shader, r"pc\.context\.x,pc\.context\.y,gr",
        "Vulkan MaterialX time/frame transport")
require(viewer_vk_shader,
        r"evalMaterialXGraphNodes\([^)]*graphNormal[^)]*graphPosition[^)]*graphViewDirection",
        "lusdview Vulkan MaterialX hit context")
require(viewer_vk_shader, r"vec4 context;\s*// MaterialX time, frame",
        "lusdview Vulkan MaterialX context ABI")
require(viewer_vk_shader, r"pc\.context\.x,\s*pc\.context\.y",
        "lusdview Vulkan MaterialX time/frame transport")
require(viewer_vk_source,
        r"kMaterialBindingCount\s*=\s*34\s*\+\s*2\s*\*\s*kRasterMaterialGraphImageCount",
        "lusdview raster scene-color descriptor count")
require(viewer_vk_source, r"LUSDVIEW_RT_ALLOW_COLD_COMPILE",
        "lusdview hardware RT cold-compile opt-in")
require(viewer_vk_source,
        r"hardware RT pipeline requires blocking cold compilation",
        "lusdview non-blocking hardware RT fallback")
require(viewer_raster_shader,
        r"binding\s*=\s*48\)\s*uniform\s+sampler2D\s+uOpaqueSceneColor",
        "lusdview weighted-OIT opaque scene color")
require(viewer_raster_shader, r"screenRefractionUv",
        "lusdview screen-space refraction projection")
require(viewer_raster_shader, r"blockerDepth",
        "lusdview high-quality PCSS blocker search")
require(viewer_raster_shader,
        r"coatThroughput = mix\(vec3\(1\.0\), sampledCoatTint, cw\)",
        "lusdview raster coat tint on substrate IBL")
require(viewer_raster_shader,
        r"coatAttenuation = mix\(vec3\(1\.0\), sampledCoatTint, cw\)",
        "lusdview raster coat tint on direct substrate")
# The studio fill light must not fire when a DomeLight IBL is active.
require(viewer_raster_shader,
        r"rasterLightInfo\.x == 0u && fr\.iblColor\.w < 0\.5",
        "lusdview raster studio fallback suppressed by IBL")
require(viewer_raster_shader, r"opaqueCoverage\s*=\s*0\.999",
        "lusdview mixed opacity-atlas coverage split")
require(viewer_environment_shader,
        r"binding\s*=\s*49\)\s*uniform\s+samplerCube\s+uEnvironmentMap",
        "lusdview raster environment background")
require(viewer_environment_shader, r"\(fr\.mode\.w\s*&\s*1\)\s*==\s*0",
        "lusdview raster dome camera visibility")
require(viewer_vk_source, r"fr->mode\[3\] = \(iblCameraVisible_ && !captureBlackBackground_ \? 1 : 0\)",
        "lusdview raster dome camera visibility transport")
for rt_shader, label in ((viewer_vk_shader, "hardware ray query"),
                         (viewer_swrt_shader, "compute BVH")):
    require(rt_shader, r"dielectricBlend",
            f"lusdview {label} PreviewSurface dielectric classification")
    require(rt_shader, r"transmission\s*=\s*max\([^;]*1\.0\s*-\s*resolvedOpacity",
            f"lusdview {label} opacity-derived transmission")
    require(rt_shader, r"Visibility\(",
            f"lusdview {label} transparent shadow visibility")
for op in (44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57,
           58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71,
           72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85,
           92, 93, 94, 95, 96, 97, 98, 99, 100, 106, 107, 108, 109,
           114, 115, 116, 117, 118, 119, 120, 121):
    require(viewer_vk_shader, rf"op\s*==\s*{op}\b",
            f"lusdview Vulkan graph op {op}")
require(viewer_vk_shader, r"op\s*>=\s*86\s*&&\s*op\s*<=\s*91",
        "lusdview Vulkan compositing op range")
require(viewer_vk_shader, r"op\s*>=\s*101\s*&&\s*op\s*<=\s*105",
        "lusdview Vulkan tiled-pattern op range")
require(viewer_vk_shader, r"op\s*>=\s*110\s*&&\s*op\s*<=\s*113",
        "lusdview Vulkan matrix op range")
for offset, label in (("p \\+ 1", "input"), ("p \\+ 16", "texture")):
    require(cpu, rf"floor\(\s*scene\.matGraph\[{offset}\] \+ 0\.5f\)",
            f"CPU graph {label} sentinel decode")
for operation in ("Arcsine", "Arccosine", "Arctangent", "Contrast", "Screen",
                  "Overlay", "Burn", "Dodge", "RampLR", "RampTB", "SplitLR",
                  "SplitTB", "Saturate", "IfGreater", "IfGreaterEqual",
                  "IfEqual", "RgbToHsv", "HsvToRgb", "Rotate2D", "Distance",
                  "Reflect", "Refract", "Premult", "Unpremult", "MinComponent",
                  "MaxComponent", "LogicalAnd", "LogicalOr", "LogicalXor",
                  "LogicalNot", "Inside", "Outside", "GeomColor", "Bitangent",
                  "Difference", "In", "Mask", "Matte", "Out", "Over",
                  "DisjointOver", "SetAlpha", "CellNoise2D", "CellNoise3D",
                  "Fractal2D", "WorleyNoise2D", "WorleyNoise3D", "Fractal3D",
                  "Cloverleaf", "Hexagon",
                  "Grid", "Crosshatch", "TiledCircles", "TiledCloverleafs",
                  "TiledHexagons",
                  "RampCoordinate", "Ramp", "RampGradient", "Flake",
                  "MatrixTransform", "MatrixTranspose", "MatrixInverse",
                  "MatrixDeterminant",
                  "Swizzle"):
    if operation in ("RampLR", "RampTB", "Swizzle"):
        # These are dispatched through the shared graph evaluator that both
        # the CPU raytracer and the Vulkan raster path call from the same ABI.
        require(raster_graph, rf"Op::{operation}\b",
                f"shared graph {operation} parity")
    else:
        require(cpu, rf"MaterialXGraphOpCPU::{operation}\b",
                f"CPU graph {operation} parity")
require(raster_graph,
        r"for\s*\(int lane = 0; lane < vectorComponents; \+\+lane\)\s*d \+= a\[lane\] \* b\[lane\]",
        "shared graph dot component width")
for label, graph_shader in (
    ("Vulkan RT", viewer_vk_shader),
    ("Vulkan software RT", viewer_swrt_shader),
    ("Vulkan raster", viewer_raster_shader),
):
    require(graph_shader,
            r"op\s*==\s*8\)\s*v\[i\]\s*=\s*mix\(av,\s*bv,\s*cv\)",
            f"{label} MaterialX mix extrapolation")
    require(graph_shader,
            r"op\s*==\s*10\)\s*\{\s*int width = clamp\(int\(floor\([^)]*p \+ 3u\][^)]*\)\), 1, 4\);\s*float d = width == 1 \? av\.x \* bv\.x\s*: width == 2 \? dot\(av\.xy, bv\.xy\)\s*: width == 3 \? dot\(av\.xyz, bv\.xyz\)\s*: dot\(av, bv\)",
            f"{label} MaterialX dot component width")
    if label != "Vulkan raster":
        require(graph_shader,
                r"op\s*==\s*21\)\s*v\[i\]\s*=\s*vec4\(\(c >= 0 \? cv\.x == 1\.0 : graphRows\[p \+ 14u\] > 0\.5\)\s*\? uv1 : uv0, 0\.0, 1\.0\)",
                f"{label} MaterialX texcoord set")
    require(graph_shader,
            r"op\s*==\s*136\)\s*v\[i\]\s*=\s*mix\(sign\(av\) \* pow\(abs\(av\), bv\), vec4\(0\.0\),\s*equal\(av, vec4\(0\.0\)\)\)",
            f"{label} MaterialX safe power at zero")
    require(graph_shader,
            r"op\s*==\s*38\)\s*\{\s*float ang = radians\(av\.x\);\s*vec3 q = cv\.xyz;\s*float axisLength = length\(bv\.xyz\);\s*if \(axisLength > 1e-6\)",
            f"{label} MaterialX zero-axis rotation")
    require(graph_shader,
            r"op\s*==\s*11\)\s*\{\s*int width = clamp\(int\(floor\([^)]*p \+ 3u\][^)]*\)\), 1, 4\);\s*float nlength = width == 1 \? abs\(av\.x\)",
            f"{label} MaterialX normalize width and zero vector")
    require(graph_shader,
            r"op\s*==\s*26\)\s*\{\s*vec4 t = clamp\(\(av - bv\) / max\(cv - bv, vec4\(1e-6\)\),",
            f"{label} MaterialX smoothstep degenerate range")
    require(graph_shader,
            r"op\s*==\s*33\)\s*\{\s*vec4 divisor = max\(abs\(bv\), vec4\(1e-6\)\);\s*v\[i\] = av - divisor \* trunc\(av / divisor\);",
            f"{label} MaterialX modulo truncation")
if "r<44" in shader:
    raise SystemExit("GPU material ABI mismatch: stale Vulkan graph route count")
require(vk_header, r"LRT_VK_MATERIAL_PATH_LIGHT_FLOATS\s+16u", "LightRT host light stride")
require(vk_source, r"nlights\s*\*\s*LRT_VK_MATERIAL_PATH_LIGHT_FLOATS\s*\*\s*sizeof\(float\)", "LightRT light upload")

print("GPU material ABI: host, CUDA/HIP, and Vulkan layouts agree")
