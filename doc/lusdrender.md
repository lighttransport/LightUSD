# lusdrender — GPU backend testing (Vulkan / Direct3D 11 / Direct3D 12 / HIP)

`lusdrender` (CPU preview ray-tracer, see
[`tools/lusdrender/README.md`](../tools/lusdrender/README.md)) has several optional
**GPU compute backends** that traverse the same LightRT BVH:

- **Vulkan** (`-vk` / `-vkr`) — `src/external/lightrt/lightrt_c_vk.c` +
  `lightrt_vkew.c`, driven by `lusdr_vulkan.cc`. Runtime-loaded via vkew (no
  Vulkan SDK to build), on by default (`-DLUSDRENDER_WITH_VULKAN=ON`). `-vkr`
  uses hardware ray tracing when present, else falls back to compute trace.
- **HIP/ROCm** (`-hip`) — `src/external/lightrt/lightrt_c_hip.c` +
  `src/external/hipew/hipew.c`, driven by `lusdr_hip.cc`. Runtime-loaded via
  hipew (opens `libamdhip64` + `libhiprtc`; no ROCm SDK to build), on by default
  (`-DLUSDRENDER_WITH_HIP=ON`, non-Windows). The trace kernel
  (`src/external/lightrt/hip/trace_bvh_hip.h`) is a **direct port of
  `trace_bvh.comp`** compiled at runtime with hiprtc, so it traverses the
  serialized LRTS BVH bit-for-bit identically to the Vulkan compute path
  (`-hip` ≈ `-vk`). Verified on AMD Radeon RX 9070 XT (gfx1201).

## Analytic geometry regression

The core loader CPU and GPU paths tessellate Cube, Sphere, Cone, Cylinder,
Capsule, and Plane primitives through the shared Tydra converter. Schema defaults,
time-sampled dimensions, generated normals/UVs, payload transforms, and native
and point instancing are preserved. Animated dimensions invalidate CPU geometry
between frames.

Run the bounded regression without loading external large scenes:

```sh
ctest --test-dir build_ninja -R '^tool-lusdrender-analytic-primitives$' --output-on-failure
python3 tools/lusdrender/check_analytic_primitives.py \
  build_ninja/lusdview_lightrt_c_build/lusdrender /tmp/analytic-gpu \
  --backends vk,vkr --require-hardware
```

The hardware check requires GPU device access and runs without a display.
Generated UV texture sampling is checked on CPU, compute, and descriptor
ray queries. The regression also covers authored textured Meshes and rotated UVs.
CPU and descriptor paths additionally check packed-channel roughness sampling
with scale/bias against an equivalent constant material. Legacy compute preview
uses constant roughness and does not evaluate that scalar texture check.

For material debugging, `-diagnosticMaterial roughness` or `metallic` outputs
the resolved native preview field from the original scene, including scalar
texture channel, scale/bias and UV selection. CPU preview (`-rtPreview`) and
flat Vulkan (`-vkr`, CPU material sampling after GPU intersections) support this
mode. Output uses sRGB without tone mapping, with the same bounded opacity
compositing as `-diagnosticEmission`. Instanced GPU, CUDA/HIP, path tracing and
data-AOV combinations are rejected. This does not compare BRDF integration.
RGB scalar outputs honor authored texture color space; alpha stays linear.
Unspecified/auto scalar texture color space defaults to raw data.

Diagnostic transparency supports hardware Vulkan ray-query chunks. One chunk's
acceleration structure stays resident at a time; CPU indexed positions are kept
for continuation rebuilds and texture footprints. This costs extra builds and
CPU storage. Compute-only chunked transparency remains unsupported. CPU and
Vulkan diagnostics fail explicitly when their 16-layer limit is exhausted,
without writing a partial image. Ordinary preview keeps its own recursion limit.

The streamed material adapter translates resolved semantic texture slots into
bounded graph routes for descriptor shading, including base color, metalness,
roughness, opacity, emission, normal, specular color, and coat inputs. Existing
retained MaterialX routes take precedence; shared UV coordinates are reused to
stay within the graph node budget. A capacity diagnostic identifies any route
that cannot fit.

## Animation (`-frames`)

`-frames FRAMESPEC` renders one image per time code in one process (usdrecord's
FRAMESPEC syntax; `#` in the output path is the frame number). The stage is loaded
once. When only the camera animates, the BVH is kept. Otherwise, on the CPU path
without native instancing, each frame:

- collects the mesh list at the new time and compares it with the previous frame;
- re-streams only the meshes whose world matrix moved or whose data can change
  (time-sampled properties, skinning, blend shapes), keeping their resolved
  materials and textures;
- rebuilds only the BVH chunks (`-triangleChunk`) that hold those triangles.

The frame is rebuilt from scratch when the mesh list or a mesh's triangle count
changes (animated visibility or topology), when material or shader inputs are
time-sampled, with value clips, native instances, curves, points or splats.
Either way each frame is byte-identical to a single `-timecode t` render
(`check_frames_update.py`, ctest `tool-lusdrender-frames-update`). `-stats` prints
`frame t: updated` or `frame t: rebuilt` with the stream and BVH times.

Time-sampled `visibility` is evaluated at the frame time.

## Rendering from another program (`lusdr_host.hh`)

Link the `lusdrender_obj` CMake target and include `lusdr_host.hh`:

- `lusdrender::Run(argc, argv, hooks)` runs lusdrender with a command line,
  as its `main()` does. The hooks can adjust each stage's resolver
  configuration, for example to add asset translators.
- `lusdrender::RenderView(view, hooks)` renders a `ViewRequest`: scene and
  output paths, size, time code, and either a scene camera or a free camera
  (eye, target, up, field of view or orthographic height, lens shift). These
  are applied as typed values, not as text; any other lusdrender options go
  in `extra_args`.
- `lusdrender::ViewCommandLine(view)` returns the equivalent command line,
  which gives the same image with the CLI.

Calls are serialized, because some renderer settings are process-wide.
lusdview's File > Render with lusdrender and `--capture-backend lusdrender`
use `RenderView`.

## Free camera (`-lookAt`, `-fov`, `-orthoHeight`, `-lensShift`)

`-lookAt EX,EY,EZ TX,TY,TZ [UX,UY,UZ]` places a perspective camera at the eye
looking at the target, with an optional up vector (default +Y). `-fov DEG` sets
its vertical field of view; without it the auto-fit field of view is used.
`-orthoHeight H` makes it orthographic instead: H scene units tall, with the
width from the image aspect. `-lensShift SX,SY` shifts the lens by normalized
filmback offsets (2 x apertureOffset / aperture, as for a UsdGeomCamera); SX
0.5 moves the image content left by a quarter of its width. Both need
`-lookAt`. The free camera takes precedence over `-camera`
and `-autoframe`. Without `-height`, the image is 16:9. The MCP `set_camera`
(with `ortho_height` for an orthographic camera) and `orbit` tools place the
camera the same way.

```sh
lusdrender scene.usda out.png -w 640 -height 360 \
  -lookAt 0,1,6 0,0,0 0,1,0 -fov 30
```

## MCP server (`-mcp`)

`lusdrender -mcp [input.usd] [flags]` runs an MCP server (JSON-RPC 2.0) for coding
agents. It keeps one scene and its BVH resident; renders go through the same code as
the CLI, so a render with the same flags, camera and time is byte-identical to the
CLI's. It does not need QuickJS. Transports:

- stdio (default): one JSON message per line on stdin/stdout; logs go to stderr.
- HTTP: `-mcpHttp PORT` serves `POST /mcp` on 127.0.0.1 (one JSON-RPC message per
  request; notifications get 202). Requests carrying a non-local `Origin` header are
  refused. Stops on EOF on stdin.

Tools:

- `load` {path, args}: load a scene; `args` are lusdrender CLI flags
  (`-usdrecordLook`, `-camera /Cam`, `-w 640`, `-timecode 12`, ...).
- `set_time` {time}: move to a time code; only changing meshes are re-streamed
  (see Animation). Reports `updated`, `rebuilt` or `static`.
- `render` {path, width, height, msaa}: write a PNG, or return it inline (base64
  image content) without `path`. Size and msaa persist for later renders.
- `render_frames` {frames, path}: usdrecord FRAMESPEC, `#` in the path. Sends
  `notifications/progress` when the call has `_meta.progressToken`, and stops
  between frames on `notifications/cancelled`.
- `set_resolution` {width, height}.
- `set_camera` {eye, target, up, fov or ortho_height}, `orbit` {azimuth,
  elevation, distance}:
  a free camera, kept across `set_time`. `autoframe`, `use_camera` {path} and
  `list_cameras` return to scene cameras.
- `list_prims` {root, depth, type, limit}, `inspect_prim` {path, time}: prim
  tree, attribute values at a time (arrays over 16 elements summarized),
  relationships and children.
- `compare` {a, b, threshold}: pixels whose largest channel difference is above
  the threshold (default 8), max and mean difference, changed bounding box.
- `get_scene_info` (alias `stats`), `bounds`.
- `eval` {script}: JavaScript against the `lusdrender.*` API (QuickJS builds only).

Tool errors return `isError` results. `load` re-parses flags only; switches the CLI
applies before rendering (scene-preview LOD selection, memory-cap printing) are not
applied. Test: `check_mcp.py` (ctest `tool-lusdrender-mcp`).

## Shared lusdview RT materials (Vulkan, CUDA, and HIP)

`-cuda`, `-vkr`, and the default `-hip` mode use the GUI-free RT core shared with
`lusdview`. The streamed lusdrender scene is adapted directly to `DrawScene`,
including semantic textures, UV transforms, alpha modes, the canonical OpenPBR
parameter block, and retained MaterialX node-graph JSON. Arbitrary MaterialX
image nodes are resolved relative to the input layer and baked into the shared
texture table. Authored point, sphere, rect, disk, cylinder, distant, and dome
lights are converted to the same shared RT light records; a neutral distant key
is used only when the stage has no authored light. Use `-gpuShade cpu` with `-hip` to select the older LightRT
shade-after-hit path explicitly.

The same CLI can exercise preview and production modes without a display:

```sh
lusdrender scene.usda preview.png -cuda -gpuShade preview -autoframe
lusdrender scene.usda vk-final.png -vkr --path-trace --pt-samples 256 -autoframe
lusdrender scene.usda final.png -cuda --path-trace --pt-quality final \
  --pt-samples 1024 --pt-max-depth 12 -autoframe
lusdrender scene.usda hip.png -hip --path-trace --pt-samples 256 -autoframe
```

CUDA, HIP, and Vulkan runtimes are loaded dynamically. The CTest GPU regression exits
with the standard skip code when no suitable device is present. Vulkan
ray-query uses descriptor-backed geometry, canonical MaterialX graph IR,
texture data, OpenPBR constants, and lights for both `-gpuShade preview` and
`--path-trace`; it needs no window system. `-vk` and `-gpuShade cpu` retain the
older LightRT compute/shade-after-hit reference paths.

The default `core` material converter retains connected MaterialX NodeGraphs
as executable IR rather than reducing them to constant/image fallbacks. The
Vulkan path evaluates the graph once per surface hit, routes 48 canonical and
advanced OpenPBR inputs (including live anisotropy, thin-film, dispersion,
transmission-medium, coat-IOR, subsurface-scale, and volume controls), and
supports packed multi-tile UDIM textures. Its production
integrator includes rotated anisotropic GGX, coat/sheen/subsurface and
transmission events, thin-film response, hero-wavelength dispersion, bounded
homogeneous volume attenuation/emission plus Henyey-Greenstein scattering,
analytic and emissive-triangle lights, and dome-environment MIS. Run the focused
headless gate with `ctest --test-dir build_ninja -R
tool-lusdrender-gpu-render --output-on-failure`; its graph fixture asserts that
non-empty executable graph topology reached the descriptor renderer.
The shared CUDA and HIP production path consumes the same 48-route graph ABI,
including the advanced and volume controls, and performs homogeneous
free-flight/Henyey-Greenstein scattering. The same headless gate renders the
MaterialX graph fixture through each available shared backend and checks that
non-empty executable graph topology reached it.
- **Direct3D 11** (`-d3d`) — `src/external/lightrt/lightrt_c_d3d11.cpp`, driven
  by `lusdr_d3d.cc`. Windows-only, on by default
  (`-DLUSDRENDER_WITH_D3D11=ON`); d3d11/dxgi/d3dcompiler ship with the OS, so no
  SDK is needed. Its compute shader (`d3d/shaders/trace_bvh.hlsl`) is
  **decompiled from the Vulkan SPIR-V with SPIRV-Cross**, so it traverses the
  BVH bit-for-bit identically; it just runs through the (much more mature on
  older AMD cards) D3D driver. Rays are traced per bounded geometry chunk in
  dispatches of at most 65535 x 64 rays.
- **Direct3D 12** (`-d3d12`) — `src/external/lightrt/lightrt_c_d3d12.cpp`.
  Windows 10+, on by default (`-DLUSDRENDER_WITH_D3D12=ON`); d3d12 ships with
  the OS and its headers with the Windows SDK. The same trace shader runs on a
  D3D12 compute queue with every resource bound as a root parameter (root
  constants b0, root SRVs t0..t2, root UAV u3), so no descriptor heaps.
  `LRT_D3D12_DEBUG=1` enables the D3D12 debug layer; `LRT_D3D12_WARP=1` uses
  the WARP software adapter.

`-vk` (compute trace), `-d3d` and `-d3d12` share one host path
(`lusdr_gpu_compute.cc`, `RunGpuComputeChunked`): the same camera rays, the
same chunked nearest-hit merge and the same host shading as the Vulkan compute
trace, so for the same scene the three backends write byte-identical images.

```sh
# CPU reference (always correct):
lusdrender models/suzanne-pbr.usda cpu.png -rtPreview -w 320 -height 240 -autoframe
# Vulkan compute trace:
lusdrender models/suzanne-pbr.usda vk.png  -vk  -w 320 -height 240 -autoframe
# Vulkan hardware ray query (RDNA2+; else falls back to compute trace):
lusdrender models/suzanne-pbr.usda vkr.png -vkr -w 320 -height 240 -autoframe
# GPU material preview (the default); use `-gpuShade cpu` for flat reference.
lusdrender models/suzanne-pbr.usda vk-preview.png -vkr -gpuShade preview \
  -w 320 -height 240 -autoframe
# Large-scene preset for Vulkan batch/validation runs. Explicit backend, LOD,
# camera, and memory flags still win; texture resize/compression flags are not
# changed by the profile.
lusdrender /path/to/island.usda island.png -largeSceneProfile island \
  -w 960 -height 540
# HIP/ROCm compute trace (AMD; kernel compiled at runtime via hiprtc):
lusdrender models/suzanne-pbr.usda hip.png -hip -w 320 -height 240 -autoframe
# Direct3D 11 / 12 compute trace (Windows):
lusdrender models/suzanne-pbr.usda d3d.png   -d3d   -w 320 -height 240 -autoframe
lusdrender models/suzanne-pbr.usda d3d12.png -d3d12 -w 320 -height 240 -autoframe
```

A correct GPU image must match the `-rtPreview` reference (same framed mesh).
The startup log prints the chosen device + path, e.g. `backend: LightRT VK
(compute trace)` / `LightRT D3D11 (compute trace, N rays in 1 dispatch)`.
GPU traversal is batched; the CPU-side BVH build and shade-after-hit stage honor
`-threads N` (`0` = hardware concurrency). On Vulkan hardware ray query (`-vkr`
with ray-query support), lusdrender skips the CPU LightRT BVH build and builds
the Vulkan acceleration structure directly from the flattened indexed geometry.
Successful `-vkr` ray-query renders log `ray_query, indexed Vulkan AS, CPU BVH
skipped`, which the GPU regression script checks. If the driver reports ray-query
support but AS build/trace fails, `-vkr` logs `compute trace, ray_query fallback`
and renders through the Vulkan compute path instead of returning a blank/failure.
Set `-forceVkrFallback` to exercise that fallback path in local tests.

## Fixed (was: "GPU backends mis-render") — 2026-06-28

The `-vk` / `-vkr` (and `-d3d`) backends previously mis-rendered — `-vk` a
**sparse, holey silhouette**, `-vkr` **fully blank** — while the CPU `-rtPreview`
was correct. This was first suspected to be an AMD **Radeon RX 570** / amdvlk
GCN/Polaris driver bug. Retesting on an NVIDIA **GeForce RTX 5060 Ti** (Linux,
driver `610.43.02`, Vulkan 1.4) reproduced the *exact same* symptoms — which
ruled out a vendor driver and pinned the fault to **CPU-side geometry/setup in
`lusdrender` itself**, not the GPU trace. Root causes (all now fixed):

1. **Polygons were not triangulated.** The GPU geometry collector in
   `lusdrender.cc` copied `faceVertexIndices` verbatim and the backends chunked
   it into groups of three. Suzanne is **468 quads + 32 tris**, so chunking the
   1968 indices by 3 produced 656 scrambled triangles instead of the 968 a proper
   fan-triangulation yields — hence the holes/sparseness. Fixed by triangulating
   with `faceVertexCounts` once, at collection (so `-vk`, `-vkr` **and** `-d3d`
   all get correct geometry).
2. **`-vkr` was fed the wrong vertices.** The ray-query BLAS expects a de-indexed
   triangle soup (9 floats/tri, `VK_INDEX_TYPE_NONE`), but `lusdr_vulkan.cc`
   passed the *indexed* unique-vertex array — over-reading and building garbage
   geometry, so every ray missed → blank. Fixed by expanding the indexed mesh to
   a soup before `lrt_vk_rtx_scene_build`.
3. **One GPU round-trip per pixel** (and, on `-vkr`, an acceleration-structure
   rebuild per pixel) made it minutes-slow at 320×240. Fixed by generating all
   primary rays and tracing the whole frame in **one batched dispatch** (build the
   AS once); 320×240 now finishes in well under a second.
4. **The GPU dispatch used a different camera** (the tilted auto-fit
   `MakeCameraFrame`) than `-rtPreview` (the `MakeUsdRecordCamera` record camera),
   so the same scene framed differently. Fixed by resolving the camera through the
   same path as `ResolveCameraNext`.

Verified on the NVIDIA RTX 5060 Ti: `-vk` and `-vkr` now render the solid,
correctly-framed Suzanne (968 triangles, same dimensions as `-rtPreview`), and
the two paths agree to the byte (compute trace vs hardware ray query). The
`tool-lusdrender-smoke` ctest now asserts this — matching triangle count vs the
CPU reference, non-blank, matching dimensions, and `-vk` ≈ `-vkr` — see
`tools/lusdrender/check_lusdrender_smoke.py` (`check_vulkan`). The GPU path
flat-shades with geometric normals, so it is darker than the CPU image; that is a
shading-model difference, not a geometry error.

```sh
# A correct GPU image now matches the -rtPreview framing/silhouette:
lusdrender scene.usda cpu.png -rtPreview -w 320 -height 240 -autoframe
lusdrender scene.usda vk.png  -vk        -w 320 -height 240 -autoframe
lusdrender scene.usda vkr.png -vkr       -w 320 -height 240 -autoframe
```

### Debugging Vulkan with the Khronos validation layers

If a future change regresses the Vulkan path, the **Khronos validation layers**
give a definitive reason. Build/run them with the helper added for lusdview
(`scripts/setup-vulkan-validation.ps1 -FromSource` on Windows, or build from
source on Linux — see [`doc/lusdview.md`](lusdview.md)); the layer works for any
Vulkan app:

```sh
VK_LAYER_PATH=/path/to/Vulkan-ValidationLayers/build/layers \
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation \
  lusdrender scene.usda vk.png -vk -w 320 -height 240 -autoframe 2>&1 |
  grep -E 'VUID|Validation'
```

Note the layer output (and lusdrender's own diagnostics) goes to stderr/stdout;
capture both streams.

## Per-instance LOD on the `-vk` / `-vkr` GPU backends (flatten-side)

`-rtLod` works on the `-vk` / `-vkr` / `-d3d` / `-hip` GPU backends too, applied
**flatten-side**: the same `lusdr_rt_lod` classifier runs once over the already
world-space-flattened `geos` (in `lusdrender.cc`, right after the camera resolves,
before the GPU dispatch). Each `geos[i]` is one world-space mesh placement, so its
world AABB is the classifier input (identity `o2w` + the world AABB as the
prototype bounds):

- **Cull** → drop the placement from the flat soup (fewer triangles to trace).
- **Proxy** → replace its triangles with an axis-aligned box on its world AABB
  (`BoxFitO2W`, a 12-triangle cube) — collapses a dense distant mesh to 12 tris.
- **Full** → keep the real triangles.

Opt-in via `-rtLod` (byte-identical when off); same tunables as the CPU path
(`-rtLodFullPx` / `-rtLodCullPx` / `-rtLodNoProxy` / `-rtLodFrustumCull`). With
`-stats` it logs `[rt-lod] flatten-side: full=… proxy=… culled=…`. Verified on a
120×(10×10-grid) receding scene: 24000 tris → 1440 (all-Proxy) → 624 (Proxy+Cull);
proxy renders the same silhouette coverage as Full.

**Limitation vs the CPU two-level path.** This is flatten-side, not a GPU TLAS, so:

- No per-prototype geometry/memory sharing — Full placements still cost their full
  triangle count in one flat BLAS (the win is *fewer/cheaper* placements, not
  shared BLAS memory).
- It only sees what the GPU collector emits. `CollectRTPreviewMeshesNext` now
  **expands both `PointInstancer` and scenegraph (`instanceable`) native
  instances** in place (`expand_instancers=true` on the GPU flatten caller; see
  *Instancing on the GPU backends* below), so instanced geometry renders and LODs
  here. Flatten LOD therefore covers many-separate-`Mesh` scenes (Caldera's 10k+
  districts), PointInstancer scatters, and native-instanced subtrees alike.

### Instancing on the GPU backends (flatten-side expansion)

`CollectRTPreviewMeshesNext(..., expand_instancers=true)` — set by the GPU flatten
caller in `lusdrender.cc` — expands instancing into world-space `MeshJobNext`
placements instead of stopping at it:

- **`UsdGeomPointInstancer`** (`ExpandPointInstancerJobsNext`): for every visible
  instance (`invisibleIds` skipped) compose `prototype-local · InstanceTRS(pos,
  orient,scale) · instancer-world` and bake the prototype's meshes at that
  transform. Mirrors the CPU two-level `CollectPointInstancer` math (`InstanceTRS`,
  same prototype resolution by child-name then stage path).
- **Scenegraph native instances** (`ExpandNativeInstanceJobsNext`): a prim with
  `instance_prototype` meta is a proxy; bake the prototype's geometry
  (`CollectExpandedProtoJobsNext`, prototype-local) at the proxy's world transform.
  Mirrors the CPU `CollectSceneSplit` native-instance branch.

Both share `CollectExpandedProtoJobsNext` (prototype-local collection with nested
instancers expanded recursively). By default these expansions **flatten** to the
single GPU BLAS (`expand_instancers` defaults to **false**, so the two-level proto
collectors `CollectProtoJobs` stay byte-identical), which duplicates a prototype's
geometry per instance. For instanced scenes the `-vkInstanced` two-level path below
shares that geometry instead.

### `-vkInstanced`: true two-level GPU TLAS (per-prototype BLAS sharing)

`-vkInstanced` (implies `-vkr`) builds a genuine two-level acceleration structure:
**one BLAS per prototype** (geometry stored on the device ONCE) and **one TLAS
instance per placement** (the same prototype BLAS referenced under a per-instance
transform). Instanced geometry costs one BLAS, not one-per-instance — the memory
the flat path could not save.

How it reuses the existing trace **with no shader/SPIR-V change**: LightRT's
ray-query backend already builds a TOP_LEVEL TLAS over BLAS and the shader already
recovers the hit id as `instanceId*tri_chunk + primitiveIndex`. The new C API
`lrt_vk_rtx_scene_build_instanced` (`src/external/lightrt/lightrt_c_vk.{h,c}`) sets
`tri_chunk` to the max prototype triangle count and builds one BLAS per prototype +
a TLAS instance per placement (real transforms). The returned `prim_id` then
decodes as `instance = prim_id / stride`, `prototypeLocalTri = prim_id % stride`.
lusdrender groups the expanded `mesh_jobs` by source prim path into shared
prototypes + placements (`TryRunInstancedVk` in `lusdrender.cc`), and the CPU hit
resolver (`ShadeAndWriteImageInstanced` in `lusdr_gpu_common.cc`) decodes the
instance, looks up the prototype-local triangle, and transforms the object-space
normal by that instance's normal matrix (cofactor of the 3×4, so non-uniform scale
is exact).

A prototype larger than the per-BLAS chunk limit (8M triangles; overridable via
`-instChunkTris` for testing) is **chunk-split** into sub-prototypes of ≤
chunk triangles (vertices remapped per chunk, shading slices carried along), and a
placement of it is emitted once per sub-proto. Each sub-proto is just a smaller
prototype, so the `pid` encoding and hit decode are unchanged; this works around
drivers (RADV) whose AS build-size query overflows for very large single-BLAS
builds. Verified pixel-identical (MAD 0.000) to the unsplit render by forcing a
small chunk on the demo prototype (1200 tris → 24 sub-protos, 7200 instances, still
1200 unique tris stored).

Opt-in (`-vkInstanced`), falls back to the flat path when ray query is unavailable,
there are no shareable instances, or `ninsts*stride` would overflow the 32-bit
`prim_id` encoding (`stride` = max sub-prototype triangle count, so a huge prototype
chunked small still caps total instances). Validated **pixel-identical** to the flat
`-vkr` path (luminance MAD 0.000/255, silhouette IoU 1.000) on a 200×(800-tri)
PointInstancer (BLAS stores 800 tris vs 160 000 flattened — 200× smaller), a
4-instance orient/non-uniform-scale PointInstancer, and a 3-tree `instanceable`
scene. `UsdPreviewSurface inputs:displacement` IS applied (per prototype, in object
space — `ExtractProtoGeo` resolves the bound material's constant + scalar texture
and offsets along the area-weighted smooth normal, like the flat extractor);
verified pixel-identical to the flat path with displacement on, and the displaced
silhouette grows as expected.

#### `-vkInstanced` + `-rtLod`: per-instance LOD on the two-level TLAS

`-rtLod` composes with `-vkInstanced` and applies the `lusdr_rt_lod` Full/Proxy/Cull
selection at the two-level build — the structure LOD is actually designed for (real
per-instance TLAS selection, not the flatten-side approximation). After the camera
resolves, `TryRunInstancedVk` classifies each placement from its prototype's local
AABB + transform: **Cull** drops the instance (absent from the TLAS), **Proxy**
points it at a shared unit-box prototype (built once, 12 tris) via a `BoxFitO2W`
transform onto the prototype's local AABB (a near-zero AABB axis is padded so a
planar/linear prototype still yields a box that traverses — a zero-thickness box
collapses to degenerate triangles and a per-proxy BLAS, unlike a flat soup, then
returns no hits), **Full** keeps the real prototype BLAS. Same knobs as the CPU /
flatten paths (`-rtLodFullPx`/`CullPx`/`NoProxy`/`FrustumCull`); `-stats` logs
`[rt-lod] two-level: full/proxy/culled`. The box BLAS is stored ONCE and shared by
every proxy, so LOD keeps the memory win. Validated on a 200-instance scene: each of
Full-only, Proxy-only (proxy box pixel-covers the mesh, IoU 1.000), Cull-only, and a
Proxy+Cull mix; the 3D-cube proxy matches the Full silhouette exactly. If every
instance culls, it falls back to the flat path.

The GPU-instancing path is now feature-complete: render PointInstancer + native
instances, per-prototype BLAS sharing, per-instance LOD (flatten-side and
two-level), displacement, and >8M-triangle prototype chunking — all reusing
LightRT's existing ray-query shader (no SPIR-V change).

## Coding-agent headless comparison with usdrecord

[`tools/view_control/control.py headless`](../tools/view_control/HEADLESS.md)
provides one-shot and MCP control for same-state lusdrender/usdrecord renders,
including rolled/shifted orthographic cameras, purposes, time, sparse edits,
readable bone/selection diagnostics and image diffs. The fork's usdrecord EGL
path uses no desktop or display server; the controller records its actual GL
vendor/device. Batch wall times include startup/load/build/render/write and are
reported separately from image comparison. The existing resident `lusdrender -mcp`
interface remains available for its native CPU render context.

Raw CPU normal diagnostics distinguish `--aov geometricNormal` (triangle winding)
from `--aov shadingNormal` (authored/interpolated normals before material normal
maps). Both require `.pfm` output and preserve signed world-space float values.
`shadingNormal` enables authored normal extraction automatically. Normals use the
inverse transpose under nonuniform instance transforms. The older `worldNormal`
channel preserves its existing selected-shading behavior and may include normal
maps; use the explicit channels for diagnostics. These CPU captures do not certify
the GPU backend. `tool-lusdrender-capture-normals` checks the two channels against
an analytic nonuniformly scaled plane.

### Matching a usdrecord image on the CPU path

usdrecord (UsdAppUtilsFrameRecorder over Storm) differs from lusdrender's
defaults in five ways. The CPU preview path (`-rtPreview`) has an option for
each; the GPU backends reject them.

| usdrecord behaviour | lusdrender option |
| --- | --- |
| No back-face culling. Only doubleSided surfaces face their normal to the viewer | `-usdrecordSidedness` |
| Plain sRGB encoding, no tone map | `-displayTransform srgb` |
| Clear colour (0,0,0,0). Alpha is coverage, colour is premultiplied | `-transparentBackground` |
| 4x multisampling: coverage per sample, shading once per pixel | `-msaa 4` |
| Smooth generated normals for meshes without valid authored normals | `-usdrecordNormals` |

Under `-msaa` with a transparent background, a sample on another surface than
the pixel centre's is shaded itself, so edges where one mesh covers another
blend as in Storm. `-msaaPerPrimitive` shades every triangle a pixel's samples
see, as Storm's per-primitive shading does, so edges inside a mesh (overlapping
hair cards, an eyelid on skin) blend too; `-usdrecordLook` turns it on.
`-msaaPerMesh` (the default without `-usdrecordLook`) shades once per mesh, or
one of its geom subsets, together with any layer lying almost on it.

A covered sample is shaded at the pixel centre, as Storm evaluates a
fragment, with the triangle's attributes extrapolated past its edge. This
also applies on a silhouette, where the centre itself misses. Under
`-usdrecordSidedness`, faces whose depths agree to round-off (2e-6 of the
distance) count as coincident: a front face wins over a single-sided back
face, then a key from the geometry and the authored normals decides, so a
round trip that moves points by an ulp or reorders faces shows the same
surface. Faces farther apart are separate surfaces, and the nearer one wins
as in Storm's depth test.

`-usdrecordLook` turns on all five plus `-msaaPerPrimitive`, and also takes
usdrecord's shading and scene defaults:

| usdrecord behaviour | under `-usdrecordLook` |
| --- | --- |
| Camera headlight always on, added to authored lights | `-referenceCameraLightAdd` (`-disableCameraLight` turns it off) |
| UsdPreviewSurface direct lobes, no ambient term | `-materialShading lightrt-bsdf`, default `-ambient` 0 |
| Unbound prims: Hydra fallback simple material (Lambert + Blinn-Phong 32, 0.004 constant; scene lights /pi; dome irradiance + 0.04 dome ambient) | automatic |
| Unnormalized DistantLight scaled by its cone solid angle; no shadows | `-distantSolidAngle -noLightShadows` |
| Purposes default + proxy | unless `-purpose` is given |
| An untextured DomeLight lights only the fallback material, not UsdPreviewSurface | automatic |
| DomeLight lights the scene but is hidden from the camera | `-hideDome` (`-enableDomeLightVisibility` shows it) |
| Textured DomeLight maps as Storm builds them: the lat-long resampled to a cubemap of width/4 per face with 2x2 box mips (both convolutions sample that cube), a 1024-sample GGX prefilter per level with filtered importance sampling, lod = roughness x levels, irradiance over a 180 x 64 grid, bilinear lookups | automatic (`-ibl envmap` keeps the envmap backend) |
| Depth AOV is OpenGL window depth over the camera clipping range | `-aovDepthMode window` |
| Points are sprites sized from the authored width at the point's depth, enlarged below 16 px and edged by the MSAA disk mask (pointDisk.glslfx) | automatic |
| Unoriented BasisCurves (cubics after refinement) are camera-facing ribbons with square ends, lit with the ribbon's face normal | automatic |
| Neye AOV is UNorm8: negative components clamp to 0, values quantized to 1/255 | automatic |
| UsdPreviewSurface dome diffuse is diffuseColor x (1 - metallic) x (1 - F0) x irradiance, with no grazing falloff (the dome's EdotH is 1) | automatic |

With `-autoframe` and no `-camera`, the camera is resolved as usdrecord does: a
RenderSettings camera, else a prim named `main_cam`
(UsdUtilsGetPrimaryCameraName), else FrameRecorder's free camera. The free
camera frames implicit surfaces (Sphere, Cube, ...) by their analytic extent,
uses GfCamera's clipping range [1, 1e6] with FrameRecorder's near-plane
back-off, and the image height is `trunc(width / aspect)`.

In every mode, a primvar whose element count does not match its interpolation
(for example face-varying normals with more entries than face corners) is
ignored, as Hydra does.

```sh
lusdrender scene.usda out.png -rtPreview -usdrecordLook -autoframe
lusdrender scene.usda depth.pfm -usdrecordLook -autoframe --aov depth      # window depth
lusdrender scene.usda neye.pfm -usdrecordLook -autoframe --aov eyeNormal   # Storm Neye
lusdrender scene.usda mat.pfm -usdrecordLook -autoframe --aov materialId    # + mat.pfm.ids.json
```

`--aov materialId` writes the id of each pixel's bound material (GeomSubset
bindings included; 0 is background). `<out>.ids.json` maps the ids to material
paths, and prims without a bound material share the `<fallback>` entry.
Storm has no material AOV, so the parity check compares it against Storm's
primId: every Storm prim must map to a single material.

`tool-lusdrender-usdrecord-sidedness`, `tool-lusdrender-usdrecord-look` and
`tool-lusdrender-usdrecord-aovs` cover these options without OpenUSD.

#### Differential check against usdrecord

`tools/render_compare/check_usdrecord_parity.py` renders a generated corpus
(implicit and mesh primitives, Y/Z-up, `main_cam`, displayColor, UsdPreviewSurface
diffuse/metal/specular-workflow/clearcoat, purposes, DistantLight, DomeLight)
with both tools and compares colour (sRGB MAE/p99, alpha IoU), depth (window
depth error), Neye (angle) and primId (label agreement after one-to-one id
matching). It needs a usdrecord with the `--captureAov color|depth|Neye|primId`
extension (raw `.pfm` for data AOVs):

```sh
LIGHTUSD_OPENUSD_PYTHON=/path/to/OpenUSD/.venv/bin/python3 \
LIGHTUSD_OPENUSD_EXTRA_LIBS=/path/to/deps/lib \
python3 tools/render_compare/check_usdrecord_parity.py \
  --usdrecord-root /path/to/OpenUSD/install --lusdrender build/tools/lusdrender/lusdrender \
  --out /tmp/usdrecord-parity --limits tests/feat/usdrecord-parity/limits.json
```

On Linux usdrecord runs headless with `--egl`. On Windows it makes its OpenGL
context through Qt, so the check must run in an interactive desktop session
(not over SSH or as a service, where Storm finds no renderer). For example,
start it from a scheduled task created with `schtasks /Create ... /IT`. There,
`LIGHTUSD_OPENUSD_EXTRA_LIBS` (directories of dependency DLLs such as TBB,
OpenSubdiv and MaterialX) is added to `PATH`, and the Python running usdrecord
must be the one OpenUSD was built against. If MaterialX's standard library is
in a separate install, point `PXR_MTLX_STDLIB_SEARCH_PATHS` at its
`libraries` folder. On Windows all scenes pass with the same limits; the
per-scene colour MAE differs from Linux by a median of 0.001.

With `--assets-root` (or `LIGHTUSD_ASSETS_ROOT`) it also renders the
lightusd-assets corpus `lightusd/usdrecord-parity/scenes`: textures (colour
space, wrap, scale/bias, roughness/metallic, normal and emissive maps), opacity
and cutout, primvar interpolations, implicit prims, subdivision, transform
hierarchies, native and point instancing, GeomSubset materials, sidedness,
orthographic and lens-shifted cameras, and sphere/rect/distant/dome lights.
It also covers time samples (transforms, points, displayColor, visibility),
UsdSkel skinning, MaterialX standard_surface (constant and textured), linear
and cubic BasisCurves, Points, UsdTransform2d, primvar readers, authored
faceVarying normals, leftHanded orientation, negative scale, holes,
resetXformStack, references with variants, disk/cylinder/spot lights and
colour temperature/exposure, and combined cases: every UsdPreviewSurface
texture input on one lit card, a normal map under a rect light, texture alpha
blended over a textured card, a cut-out with a normal map, emissive next to lit
surfaces, a metal/dielectric roughness sweep, a four-light rig, a lat-long
textured dome, a spot cone on a floor, and clamp/black wrapping. A scene picks its render time with layer
`customLayerData` `usdrecordParityFrame` and a usdrecord `--complexity` with
`usdrecordParityComplexity` (curves and points need refined drawing). Per-scene
tolerances and known differences are in `limits.json` under `"scenes"`.

`--envs` adds `dome_*` scenes: three spheres (rough dielectric, rough metal,
glossy) under each HDRI in `models/textures/envs` (`--env-dir` picks another
folder) and two synthetic float EXR maps, a sun and sky and
a studio with three softboxes. `--aov materialId` checks the material AOV
against Storm's primId.

It writes `results.json` and an `index.html` grid. The ctest
`tool-lusdrender-usdrecord-parity` runs it when `LIGHTUSD_USDRECORD_AOV_ROOT`
points at such an install and skips otherwise.

The default limits, about 1.3 to 2 times the measured worst case on 71 scenes,
are colour MAE 2 sRGB levels with p99 40 and alpha IoU 0.99, window depth
median 3e-4 with coverage agreement 0.99, Neye mean angle 0.8 degrees and primId
agreement 0.998. Scenes over a default carry an override in `limits.json` with
a `_note`. Known differences from Storm:

- Curves: Storm draws flat ribbons with square ends, lusdrender round tubes
  shaded facing the camera (colour MAE up to about 19, window depth median
  about 5e-4 because a tube's front lies nearer than a ribbon).
- Points: disc edges differ by about one pixel (colour MAE about 16, Neye about
  6 degrees).
- Implicit prims: Storm tessellates cylinders, cones and capsules more coarsely
  than the analytic normals lusdrender uses (Neye about 2.4 degrees).
- Translucent fallback-material prims (`displayOpacity`): Storm blends them in
  an order-dependent pass and alpha-blends their Neye.
- Translucent UsdPreviewSurface prims write no primId in Storm, so pixels under
  a blended surface report the opaque surface behind it.
- Glossy reflections of a low-resolution lat-long dome: Storm prefilters a
  cube map whose mip layout differs from lusdrender's lat-long mips; a shiny
  sphere reads about 4 levels brighter (colour MAE 2.6 for the scene).

The Storm reference must keep the sign of Neye: upstream Storm stores that AOV
as UNorm8, which clamps negative components to 0 and fails every scene. The
lighttransport OpenUSD fork stores it as half float.

Data AOVs follow Storm under `-usdrecordLook`: cut-out holes and translucent
UsdPreviewSurface prims write no depth, Neye or primId; Neye is the normal
before normal mapping, flipped toward the viewer on doubleSided back faces.
Cut-out holes are not coverage in the colour alpha either.

Under `-usdrecordLook`, also as Storm: subdivisionScheme "none" meshes without
normals shade flat, surfaces do not reflect each other, Points are ray-facing
discs and curves are shaded facing the viewer, and the free camera frames
points and curves by their widths (curves: control points padded by the
largest half-width). In every mode, Points render on the CPU path (spheres),
curves take displayColor and carry primId, cubic BasisCurves (bezier,
bspline, catmullRom) are evaluated instead of drawn as their control polygon,
constant curve widths apply to every point, constant display primvars are read
at the render time, and a MaterialX image without a colorspace is not
sRGB-decoded.

`-usdrecordLook` also follows Storm's light approximation (hdSt/light.cpp):
sphere, rect, disk and cylinder lights become point lights at their origin with
inverse-square falloff and intensity x 2^exposure x the facing-profile area
(pi r^2, w*h, length*radius; 1 when normalized), rect and disk acting as
spots (ShapingAPI cone angle, default 90, and focus exponent); and UsdUVTexture's `useMetadata` wrap (the default)
borders in black. In every mode, a mirroring transform (negative determinant)
keeps the authored front face, and a UsdPreviewSurface `diffuseColor` driven
by a `UsdPrimvarReader_float3` shades that primvar per corner.

With a textured DomeLight, `-usdrecordLook` lights UsdPreviewSurface as Storm's
previewSurface shader does: Storm evaluates the dome with the light at the eye,
so the diffuse term is irradiance x diffuseColor x (1 - F0) x (1 - metallic)
with no darkening toward the silhouette, and the specular term is the
prefiltered radiance x (F0 x A + B) from the split-sum table. The prefiltered
and irradiance lat-long maps are sampled bilinearly in every mode.
MaterialX standard_surface applies no coat darkening (that input exists only in
OpenPBR, whose default of 1 was previously applied to standard_surface too).

### Explicit large-array load limits

The native CLI fails when a referenced layer cannot be loaded, including parser
and resource-limit errors. Ordinary layer-relative paths remain supported.
`-maxMem` bounds the loader's input, dependency and resident byte budgets;
`-maxArrayElements N` independently raises the decoded-array count ceiling from
its finite default of16,777,216. For trusted Island validation use
`-maxMem 30 -maxArrayElements 67108864`, with the external RSS/VRAM supervisor.
A successful render with an omitted dependency cannot establish scene coverage.

Validation job JSON accepts `native_load_limits` globally or on a scene:
`{"max_memory_gib":30,"max_array_elements":67108864}`. A scene object overrides
the global object. The recorded renderer command retains both explicit values.
