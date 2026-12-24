# lusdrender

CPU preview ray-tracer for USD scenes (LightRT BVH + the core lazy loader).
Renders large, reference- and instance-composed scenes directly, within a
bounded memory budget. Every input format (USDA/USDC/USDZ) takes the same core
path; `-subdiv N` refines authored subdivision surfaces on it. `-legacyLoad` is
accepted with a warning and ignored.

## Quick start

```sh
lusdrender scene.usd out.png -rtPreview -w 960 -height 540 -autoframe
```

The shared native Vulkan raster pass is available with `-vkRaster` when
`lusdview` is also built with Vulkan. Use the
[renderer comparison MCP server](../render_compare/README.md) to capture this
pass, the descriptor-backed Vulkan RT path, and the shared HIP RT path.

### MaterialX validation preview

```sh
lusdrender --mtlx material.mtlx material.png
lusdrender --mtlx material.mtlx material.png --mtlx-material MyMaterial -w 512 -height 512
lusdrender --mtlx material.mtlx node.pfm --mtlx-material MyMaterial --aov mtlxNode:BaseColor
lusdrender --mtlx material.mtlx lobe.pfm --mtlx-material MyMaterial --aov mtlxDiffuseWeight
lusdrender --mtlx material.mtlx beauty.pfm --path-trace --pt-samples 1024 --pt-seed 1 --pt-max-depth 6
```

This CPU-only entry point evaluates the selected MaterialX surface with
LightUSD's resolved document (including nested XIncludes, version upgrades,
scoped attributes, and nodedef defaults) through LightRT's MaterialX graph
evaluator, binds the resulting OpenPBR parameters to a generated sphere, and
renders under a uniform white `DomeLight` with LightRT BSDF shading. The
resolved graph is evaluated at each hit, with world position, shading
and geometric normals, UVs, UV screen derivatives, and tangent directions. This
preserves spatially varying procedural and texture outputs through the render.
When the graph requests `geompropvalue` or `geompropvalueuniform`, the validation
scene uses generated flat and instanced meshes and supplies matching typed USD
primvars at triangle hits; float, color, and vector primvars are interpolated by
barycentric weights, and integer primvars retain their typed values.
The render-side primvar stream is included in the configured memory-budget
check. Subdivision carries floating-point primvars through vertex/varying and
faceVarying interpolation, and replicates constant/uniform values onto refined
faces. Integer and boolean subdivision primvars are supported when constant or
uniform; vertex-interpolated categorical values keep the MaterialX default. The
validation regression captures float, integer, and uniform node AOVs after one
Catmull-Clark refinement level. Analytic primitives support constant custom
primvars; per-point and per-face values require mesh geometry.
`--mtlx-mipmaps` enables precomputed linear-RGBA texture mipmaps for this
validation path, selected using the hit's UV derivatives. The base textures
and mip pixels count together against `-texBudgetMb` when it is set.
The default image size is 512 by 512. `--mtlx-material` selects a named
MaterialX material. `--aov mtlxNode:NAME` writes the selected numeric node output
to a float PFM image (scalar values are repeated into RGB; vectors and matrices
show their first three components). The four `mtlx*Weight` AOVs show the
LightRT BSDF's diffuse, specular, coat, or transmission sampling probability at
each hit; these probabilities are diagnostic weights, not integrated energy
fractions. Data AOVs require `.pfm` output. The CPU BSDF also has a
deterministic white-furnace CTest that integrates diffuse and specular response
for diffuse, dielectric, metal, subsurface, coat, sheen, and colored materials
at normal and grazing views, plus an analytic Lambert check against its base
color. MaterialXView/OSL reference-image comparisons and full lobe-response
parity remain open.

`--path-trace` selects a CPU BSDF-sampling integrator for this sphere and
uniform environment. It re-evaluates the graph at every hit, including both
sides of the sphere, and uses deterministic per-sample random streams. Color
output with a `.pfm` extension is scene-linear float RGB; PNG uses the selected
display transform. `--pt-samples` sets a fixed sample count (defaults to 32 for
interactive quality and 256 for final quality); adaptive `--pt-variance` is
not implemented for this CPU path. Secondary rays do not carry texture
derivatives, and transmission and layered closures remain approximate.

Use `--displayTransform srgb` to compare linear render values against analytic
MaterialX results without the default filmic curve. The CPU renderer honors
this transform in its PNG output; `--displayTransform filmic` selects the
default tone-mapped output.

### Build and link time

On Linux, `lusdrender` automatically uses the first available fast linker in
the order mold, LLD, then gold. This is target-local—the rest of LightUSD keeps
the linker selected by the parent build. CMake prints the selected linker while
configuring. Versioned LLD installations are supported even when the system's
unversioned alternative is absent.

Do not infer the active phase from Ninja's abbreviated progress line. A measured
three-minute rebuild was GCC optimizing `lightrt_mtlx_bridge.cc`, while the
actual GNU BFD link took less than a second. The MaterialX graph compiler and
flat GPU ABI packing now use separate translation units, and the graph compiler
uses source-local `-O0` in Release/RelWithDebInfo to avoid GCC's pathological
IPA/PTA cost. On the reference Linux build this reduced GCC Release lowering
from 82.4 to 12.7 seconds, while the independently compiled packing phase uses
the target's normal optimization level and takes 4.7 seconds. Use
`/usr/bin/time -v cmake --build ...` plus Ninja's `.ninja_log` when diagnosing
a regression.

Disable the target-local selection when diagnosing a linker/toolchain issue:

```sh
cmake -S . -B build_ninja -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLUSDRENDER_USE_FAST_LINKER=OFF
```

Common flags:

| flag | meaning |
|------|---------|
| `-rtPreview` | ray-traced preview (the default for every CPU render; kept for compatibility) |
| `-vk` / `-vkr` / `-d3d` | GPU backends — Vulkan compute / Vulkan ray query / Direct3D 11 compute — see [`doc/lusdrender.md`](../../doc/lusdrender.md) for status + testing |
| `-vkRaster` | Shared offscreen Vulkan raster with MaterialX/OpenPBR shaders |
| `--raster-transmission native\|storm-opacity` | OpenPBR Vulkan mesh transmission. Defaults to native refraction. |
| `-distantSolidAngle` | Apply the distant-light cone solid angle on CPU, Vulkan compute, Vulkan ray query, and shared raster captures |
| `-ambient N` | CPU ambient term or Vulkan raster no-IBL floor; Vulkan raster retains its 0.12 preview default when omitted |
| `-vkDevice N` | Select a Vulkan physical-device index for explicit multi-GPU validation (`-1`/omitted means automatic selection) |
| `-cuda` / `-hip` | Headless RT using the GUI-free lusdview core, including packed MaterialX/OpenPBR preview shading |
| `--path-trace` | Production path tracing on `-vkr`/`-cuda`/`-hip`; tune with `--pt-quality`, `--pt-samples`, `--pt-max-depth`, and `--pt-rr-depth` |
| `--pt-opacity blend\|glass` | `-cuda`/`-hip` `--path-trace`: what a `UsdPreviewSurface` with an opacity below 1 is. `blend` (default, and what `-vkr` does) follows `opacityMode`: `transparent` fades the diffuse part and keeps the highlights, `presence` fades all; light samples stop at such a surface. `glass` reads an opacity from 0.125 as refracting glass, as assets such as ALab expect |
| `-enableDomeLightVisibility` | `-cuda`/`-hip`/`-vkr`/`-vkRaster`: show the DomeLight behind the scene. Without it the camera sees the background colour; the CPU shows the dome unless `-hideDome` is given |
| `-largeSceneProfile caldera\|island\|alab` | Vulkan large-scene preset over backend/LOD/shared memory policy; explicit flags win |
| `-w N -height N` | image size (`-height` omitted → from camera aspect) |
| `-autoframe` | usdrecord-style auto camera framing |
| `-camera <path>` | render through a named `UsdGeomCamera` |
| `-mask <prim,...>` | restrict to these prim subtrees; defer payloads that cannot intersect the selected subtrees |

To compare texture orientation, transforms, and clamping against the CPU
renderer using an external usd-assets checkout:

```sh
python3 tools/lusdrender/check_texture_transform_asset.py \
  build_ninja/lusdview_lightrt_c_build/lusdrender \
  "$USD_ASSETS/test_assets/TextureTransformTest/TextureTransformTest.usd" \
  --vk-device 0
```

The check compares the six panel interiors. The USD asset's marker meshes are
root siblings with their original glTF local translations, so their positions
do not match the nested marker positions in the original glTF reference.
Pass `--backend vkr` to check the Vulkan ray-tracing path instead of raster.

To verify the unlit color of an unbound `displayColor` prim on Vulkan raster:

```sh
python3 tools/lusdrender/check_raster_display_color.py \
  build_ninja/lusdview_lightrt_c_build/lusdrender
```

`tools/lusdrender/check_raster_ambient.py` verifies the Vulkan raster ambient
control and its unchanged default with the same renderer argument.
`tools/lusdrender/check_raster_texture_mips.py` checks Vulkan texture
minification using the renderer's mip chain.

For repeated parallel skinning captures with the external USD asset set:

```sh
python3 tools/lusdrender/check_skinned_lazy_samples.py \
  build_ninja/lusdview_lightrt_c_build/lusdrender \
  "$USD_ASSETS/test_assets/USDZ/BrainStem/BrainStem.usdz"
```

When `-mask` is used with the core loader, payloads whose authored
prim path is outside (and does not contain) the requested subtree are left
deferred during composition. This keeps a per-element render from first
materializing the whole payload set; a selected payload may still contain its
own nested payloads. The loader reports the number of deferred payloads.
| `-complexity low\|med\|high\|veryhigh` | subdivision preset |
| `-sphereSubdivisions N` | generated `Sphere` icosphere level, 0..6 (default 4; triangle count is `20 * 4^N`). Use this to tune parametric sphere density independently of subdivision-surface complexity. |
| `-openusdPrimitives` | use the OpenUSD implicit-surface adapter tessellation for generated Capsule, Cone, Cylinder, and Sphere prims (10 radial segments; Capsule caps use 4 axial segments). Useful for image comparisons against `usdrecord`. |
| `-rasterTransparency sorted\|weighted` | Vulkan raster transparency (default sorted). Weighted blends in linear light and approximates ordering of overlapping surfaces; capture waits for the weighted pipeline and fails if it is unavailable. |
| `-smooth` | interpolate authored normals (default) |
| `-flat` | use per-face geometric normals for polygon meshes |
| `-threads N` | cap build and CPU shade-after-hit worker threads (`0` = auto) |
| `-displaceScale <f>` | `UsdPreviewSurface` displacement multiplier (default 1.0; `-noDisplace` disables) |
| `-materialResolver legacy\|tydra\|compare` | core material resolver. `tydra` is the default shared path; `legacy` keeps the hand-rolled compatibility path; `compare` renders legacy and reports resolver field differences. |
| `-materialShading legacy\|lightrt-bsdf` | CPU shading path. `lightrt-bsdf` is experimental and evaluates direct-light/headlight response through the shared LightRT OpenPBR BSDF; `legacy` remains the default. |
| `--cpu-subsurface surface\|random-walk` | CPU USD rendering with `-materialShading lightrt-bsdf`. `surface` is the default. |
| `-maxMem <GiB>` | memory cap override (automatic policy reserves 2 GiB on the 32 GiB target) |
| `-texMaxSize <N>` | longest texture edge cap; derived automatically from the host/VRAM budget unless explicitly set |
| `-texBudgetMb <N>` | decoded texture residency budget; derived automatically from the host/VRAM budget unless explicitly set |
| `-memProfile speed\|balanced\|compact\|auto` | curve memory against render time, default `compact`; see [Curve memory](#curve-memory) |
| `-curveFilter` | smooth round curves at few samples (CPU); see [Curve filtering](#curve-filtering) |
| `-stats` | print mesh/triangle/memory/timing stats, the memory of each kind of geometry and the process size after each build step |

The opt-in CPU subsurface random walk uses a closed, consistently oriented
OpenPBR mesh with homogeneous inputs, an index-matched interface, and distant
or dome lighting. It samples the per-channel scattering distance in stage
units. Use `-samples` for paths per pixel and `--pt-seed` for repeatable
sampling. Unsupported surfaces fall back to the BSDF approximation and emit a
diagnostic. The walk uses Russian roulette and caps each path at 64 collisions.

The headless MaterialX/OpenPBR parity regression runs the production Vulkan
ray-query, CUDA, and HIP paths when they are available:

```sh
ctest --test-dir build_ninja \
  -R '^tool-lusdrender-materialx-openpbr-parity$' --output-on-failure
```

It checks PreviewSurface/OpenPBR/standard_surface color semantics, executable
MaterialX graph retention, a typed `color4` to `color3` swizzle result, tight
CUDA/HIP image parity, `atan` plus spec-matched `screen`, `overlay`, `burn`, and
`dodge` blend execution, and
exposure-independent Vulkan/shared-backend chromaticity parity. A committed
six-panel OpenPBR visual reference separately locks base, coat, transmission,
subsurface, emission, and opacity output for the Vulkan and shared CUDA/HIP
integrators. To turn missing hardware into a failure for a GPU validation host,
set `LUSDR_PARITY_REQUIRE_BACKENDS=vkr,cuda,hip`. Set
`LUSDR_PARITY_REQUIRE_HARDWARE=1` to require NVIDIA identity on CUDA and AMD
identity on HIP. Multi-GPU Vulkan validation accepts an explicit index/vendor
matrix such as `LUSDR_PARITY_VULKAN_DEVICES=0:NVIDIA,1:AMD`; every listed
device must expose hardware ray query and pass the semantic grid.

Spatial graph coverage includes standard `ramplr`, `ramptb`, `splitlr`, and
`splittb` nodes. The ramp fixture checks red-to-blue horizontal variation and an
independent green vertical gradient, including implicit hit UV when no texcoord
input is connected. The split fixture drives both axes through a connected
MaterialX texcoord node and verifies the resulting image quadrants.

Color-adjust coverage follows MaterialX semantics for `saturate`: `amount`
mixes the input away from or toward its luminance, rather than acting as a
shader-language shorthand for clamping values to `[0, 1]`. The headless
blend-chain fixture executes this operation after screen, overlay, burn, and
dodge on every requested backend.

High-arity `ramp4` and `switch` nodes are lowered at graph compile time into
bounded extract/mix and equality-select primitives. This retains connected
inputs without expanding the fixed GPU material ABI. The spatial fixture uses
a connected texcoord-driven `ramp4`, while the color fixture selects through a
lowered switch on all hardware backends. Default CPU lusdrender separately runs
a deep 16-node graph regression; its evaluator and NodeGraph traversal share a
64-level safety bound with the runtime node limit.

CUDA cache transitions can be made part of the same headless gate. Point
`XDG_CACHE_HOME` at an empty temporary directory and set
`LUSDR_PARITY_CUDA_CACHE_EXPECT=cold` for the first run; repeat with `warm` and
the same directory. The cold run requires an NVRTC cache miss followed by a
persisted PTX entry, while the warm run requires an actual cache hit. Both also
run the typed graph-output checks. Include `cuda` in
`LUSDR_PARITY_REQUIRE_BACKENDS` so an unavailable device cannot turn this gate
into a skip.

The strict hardware wrapper can perform both passes automatically:

```sh
LUSDR_CI_CUDA_CACHE_CYCLE=1 \
  scripts/run-lusdrender-materialx-hardware-matrix.sh build_ninja
```

Texture decode is bounded for ordinary `-rtPreview` runs as well as the named
large-scene profiles. The derived cap applies before material conversion, and
the texture cache releases decoded pixels after upload; explicit texture flags
remain authoritative, including an explicit zero.

Large `ParticleField3DGaussianSplat` fields are built as bounded native ellipse
BVH chunks instead of one GPU allocation. Pure Gaussian scenes use the native
Vulkan ellipse path; stages that also contain meshes, ordinary Points, or
curves use the bounded tessellated
fallback so the splats are not lost when all geometry shares one flat trace. The
native Vulkan BVH is deferred until the scene is known to be pure Gaussian, so
mixed scenes do not build and then discard a second full splat representation.
The default chunk size is 262,144
splats; `-gaussianChunk N` tunes it for a smaller VRAM budget. CPU RT
tests all chunks directly, while the Vulkan and HIP paths upload/trace them
sequentially, keeps the closest hit per ray, and releases each LightRT BVH as
soon as that reduction completes; only compact per-splat shading metadata stays
resident until image output. Statistics report the retained sample count and
chunk count; a failed chunk reports its range and the tuning knob to reduce it.
For Vulkan/HIP, transformed ellipse inputs are retained as compact per-chunk
arrays and each LightRT BVH is materialized only immediately before its trace;
the input arrays and BVH are then released before the next chunk. This avoids
retaining a CPU BVH for every chunk during load and bounds the acceleration
structure working set to one chunk. The CPU path still builds its chunks during
extraction. Pure Gaussian scenes use the native ellipse path on HIP/ROCm as
well; mixed mesh+splat scenes (and D3D11) use the bounded tessellated fallback,
with SH/color buckets sharing one global `-gpuTriangleChunk` pending
budget rather than each of the 64 quantized buckets becoming a separate
multi-million-triangle allocation.
The OpenUSD float/half property pairs share float-over-half selection and
array-length validation across native and fallback paths.

For GPU mesh previews, core-loader traversal records are also collected and
converted one stage root at a time. This keeps large instancer/job lists from
being retained alongside the world-space geometry waiting for the GPU chunk
upload; the final nearest-hit reduction and material order are unchanged.
After a base BLAS group or mesh prototype is streamed, its consumed job records
and GeomSubset face masks are released before the next prototype build. Curve
job records are released immediately after native curve extraction as well, so
subset-heavy instanced scenes do not retain authored job metadata throughout
the entire BLAS/TLAS build.

The flat core-loader mesh path also splits its native LightRT triangle BVH when
needed. `-triangleChunk N` sets the triangle limit (default 262,144);
the integrator preserves global material/UV indices while checking every chunk,
and `-stats` reports aggregate chunk node/memory totals.
The Vulkan flat GPU path uses the same sequential strategy for oversized uploads;
`-gpuTriangleChunk N` (default 262,144) bounds each GPU BLAS/AS and
reduces the nearest hit across chunks before shading. This avoids requiring the
whole flat scene to fit in an 8-GiB device allocation.
The Direct3D 11 path uses the same chunk limit and nearest-hit reduction, rather
than flattening all source meshes into one long-lived BVH. Consumed source
geometry is released after each chunk is built.
Ordinary `UsdGeomPoints` are read through lazy array views and accumulated into
the same bounded GPU geometry chunks (disc primitives when normals are
authored, sphere primitives otherwise), so large point clouds do not create
full temporary array copies or one mesh/descriptors per point.
HIP/ROCm `-stats` reports the corresponding chunk count, flatten/BVH time, and
trace time to make AMD memory/performance tuning comparable to Vulkan.

UsdVol density grids are capped to a conservative share of the `-maxMem` budget
(64 MiB minimum, 512 MiB maximum). Oversized fields are nearest-sampled to the
bounded voxel count and later fields are skipped once the total is exhausted;
the loader reports the resident/budget MiB. VDB grid data is moved into the
raymarch carrier instead of copied, preventing a second full dense allocation
during extraction.
Multi-field volumes are composited once: `density` controls extinction, while
`temperature` and `emission`/`flame`/`heat` drive spatial blackbody/emissive
shading. CPU rendering samples independently transformed/resolved VDB fields;
the interactive GL/Vulkan paths resample auxiliary fields onto the density
lattice before uploading packed 3D textures.
`fieldClass = "levelSet"` fields are signed distance functions, not densities,
and are shaded as an isosurface: the CPU integrator sphere-traces the primary
ray to the first sign change (narrow-band grids included), takes the normal from
the distance gradient and shades it as a matte surface with the scene's
punctual lights and the volume's albedo/emission. It is composited only when it
lies in front of the scene geometry; shadow/indirect light and fog behind the
surface are not computed by this preview path. `-volumeLevelSet fog` instead
treats the SDF as a density (`clamp(-sdf)`) and marches it like any other
field, which for narrow-band grids fills just the band. `fogVolume` and other
classes keep the emission/absorption march below. A level-set Volume that
produced a blank image before this (the signed distances were read as a
density) now renders.
Inherited UsdShade material bindings are followed through `outputs:volume`.
Constant MaterialX/OpenPBR volume inputs for density, scattering color,
emission color, and emission intensity are honored; connected procedural
inputs resolve through Material/NodeGraph interfaces and MaterialX constant
nodes. Constant add/subtract/multiply/divide/min/max, clamp, and mix graphs are
evaluated without baking. Texture, noise, and other spatial procedural volume
graphs remain unsupported.

For an explicit MaterialX look on CPU volume previews, pass
`--volume-mtlx look.mtlx --volume-mtlx-look Look`. Assignments match volume prim
paths, and geometry-property nodes sample authored VDB fields in world space.
The marcher integrates RGB absorption, scattering and EDF emission per step.
MaterialX scattering uses the scene's finite, distant, and dome lights, a
Henyey–Greenstein phase functions for each VDF scattering lobe, and geometry,
level-set surface, and fog shadows when shadows are enabled. Volume evaluation
rejects graphs with more than 64 distinct scattering anisotropies. Dome lighting uses 16 deterministic phase-function
samples per step, so small or bright environment features can be undersampled.
Fog shadows accumulate RGB extinction through intersected media, using up to
approximately 128 steps per medium on each light ray. Level-set surfaces cast
shadows into fog but do not receive shadows. Rectangular, disk, cylindrical,
sphere and mesh lights use 16 stratified samples; sphere lights enclosing the
sample are approximated at their centers. Multiple scattering is not
implemented. Legacy fog mixed with a MaterialX volume still uses unit isotropic
illumination. Overlapping fog volumes
combine their coefficients at each step; stepwise integration approximates
spatially varying media. The preview caps each ray at 1,024 intersected fog
volumes and one million interval, light, and shadow sample checks, and limits
each interval to approximately 4,096 steps.
Level sets remain surfaces unless
`-volumeLevelSet fog` is selected. Negative coefficients fail the render.
The resolved field cache and per-worker texture caches have bounded budgets;
the latter share `-texBudgetMb` among bound volumes and workers, or 256 MiB
when that option is unset. This path does not support GPU backends.

### Path-traced volumes

`--volume-render path` traces fog volumes without a dense copy: each field stays a sparse
tree of 8³ bricks (LightRT's `light_volume.h`), light scatters any number of times, and the
result is unbiased apart from the limits below. It runs on the CPU and, with
`-cuda --path-trace`, on the GPU, where it is the default. Level sets are still surfaces.

```
lusdrender smoke.usda smoke.exr --volume-render path -samples 256
lusdrender smoke.usda smoke.png -cuda --path-trace --pt-samples 1024 --linear-output smoke.exr
```

- **Materials:** a UsdShade network whose volume shader is `ND_light_volume_volumeshader`,
  `ND_light_volume_spectral_volumeshader` or `ND_volume_volumeshader`, or a MaterialX look
  with `--volume-mtlx FILE --volume-mtlx-look NAME`. Fields are read by `geompropvalue`
  nodes under the names of the `field:*` relationships. Fire needs `light_volume` with
  `soot` and `temperature`. Without a MaterialX shader the constants of the preview are used
  (density, albedo, emission); a temperature field alone does not glow.
- **Memory:** `--volume-budget-mb N` (default 1024) limits the grids of all volumes. Over
  it, values are stored in 16 or 8 bits, then at half the resolution, with a message.
- **Defaults on the CPU:** surfaces use `-materialShading lightrt-bsdf` and `-ambient 0`,
  so that they see the same light as the volumes, and `.exr` and `.pfm` are linear.
- `--volume-events N` (default 64) ends a path after N scattering events.
- **Fire as a light:** surfaces and smoke sample the flames like lamps. `--volume-lamp 0`
  leaves them to rays that meet them by chance: the same light, but noisier (3 to 10 times on
  a floor beside `fire.vdb`).
- **Surfaces on the CPU** show volumes in reflections and through glass and receive the light
  that volumes scatter or emit. Their bounce rays follow `--pt-max-depth` (default 6); glass
  and facing mirrors need more. A dome image is sampled by brightness.

Limits: at most 8 volumes; all fields of a volume in one file under one transform; rendering
is in RGB, also for spectral materials; no motion blur; no light linking for volumes. Volumes
inside glass are not traced by the CUDA path tracer. Light that a small lamp or the sun sends
onto a surface by way of a mirror or glass is found only by chance and is noisy.
MSVC builds and the other GPU backends have only the dense
preview. `check_volume_path.py` checks all this on the OpenVDB sample files
(`LRT_VDB_SAMPLES`).

For a strict GPU CI gate covering Vulkan ray query on both configured physical
devices, CUDA on NVIDIA, and HIP on AMD, run:

```sh
scripts/run-lusdrender-materialx-hardware-matrix.sh build_ninja
```

The default Vulkan mapping is `0:NVIDIA,1:AMD`; heterogeneous workers can set
`LUSDR_CI_VULKAN_DEVICES` to the detected `INDEX:VENDOR` pairs. The gate rejects
software fallbacks and missing required backends rather than silently skipping.
The vendored TinyVDB reader accepts OpenVDB 1.x through 13.x scalar grids
(`bool`, integer, half, float, and double). Vec3 grids are reduced to vector
magnitude for the single-channel density renderer. ZIP, active-mask, BLOSC/LZ4,
and BLOSC/zstd payloads use lightusd's existing vendored codecs. PointDataGrid
assets are rejected explicitly because they are point payloads, not voxel-valued
UsdVol fields.

Curve point arrays use the same lazy view reader before conversion to the
native LightRT strand representation, so ordinary uncompressed USDC curves do
not hold both a source float array and a second temporary float copy.
Non-instanced round/flat curve strands are also split into bounded native BVHs;
`-curveChunk N` sets the segment limit (default 262,144; cubic
spans with the default `-memProfile compact`). The CPU integrator traces four or more chunks
through one tree over them, and Vulkan tessellates each chunk independently
when it needs its triangle upload fallback.
HermiteCurves use their authored `tangents` for cubic tessellation in both the
direct scene and instanced curve-BLAS paths; `-hermiteSegments N` selects
the samples per span (default 8, capped at 1024). Cubic BasisCurves are refined
the same way in the direct, instanced and GPU paths; when hair needs too much
memory, lower it. Invalid or missing tangents
fall back to the authored control polygon with a diagnostic warning.
The round-curve triangle fallback is shared by Vulkan, HIP/ROCm, and D3D11 and
is paged through the LightRT tessellator in the same bounded triangle chunks;
HIP-only and D3D11-only builds therefore retain curve coverage even when no
analytic curve API is available.

### Curve memory

`-memProfile` sets what the CPU renderer keeps for each curve segment:

| Profile | Stored | Per 8-segment cubic span |
| --- | --- | --- |
| `speed` | segments, plus a second copy for shading | about 1,060 B |
| `balanced` | each curve point once; segments refer to them | about 270 B |
| `compact` (default) | control points; the segments are made again for each ray | about 55-65 B |

`speed` and `balanced` give the same image; views full of Moana Island's hair
render up to about 20% faster with `speed`. `compact` covers round `bspline`,
`catmullRom` and `bezier` BasisCurves, drawn directly or instanced; ribbons,
Hermite, linear and NURBS curves are stored as in `balanced`. Ribbons take about
90 B per piece in both. `compact` differs by rounding: at most 78 of 168,000
pixels changed on an Island element. It builds about twice as fast, and tracing
hair takes about 1.3 times the CPU time of `balanced`. `auto` takes the fastest
profile whose curves are estimated to need less than half of what `-maxMem`
leaves.

`-maxMem` is checked against an estimate from `curveVertexCounts` before any
curve is built, and again before each chunk. A build that does not fit stops and
names the next smaller profile.

### Curve filtering

A strand thinner than a pixel is hit by few rays, so hair is noisy until many
`-samples` are taken. `-curveFilter` gives the primary rays a width, after
"Distance aware ray tracing for curves" (Nakamaru, Matsuoka and Fujita, 2012):
every round curve near a ray covers part of the pixel, and the strands are
blended front to back. RMS error against 400 samples (256x256,
`benchmark/curves`), and user-space instructions without loading:

| View | 1 plain | 1 filtered | 4 plain | 16 plain | Work: 1 filtered / 4 plain / 16 plain |
| --- | --- | --- | --- | --- | --- |
| hair, close | 0.120 | 0.052 | 0.055 | 0.023 | 18.7 / 18.7 / 74.8 G |
| hair, whole head | 0.050 | 0.019 | 0.028 | 0.014 | 8.0 / 4.1 / 16.4 G |
| hair, far away | 0.0082 | 0.0037 | 0.0047 | 0.0022 | 0.45 / 0.80 / 3.2 G |
| 1M-segment streamlines | 0.138 | 0.040 | 0.077 | 0.032 | 14.5 / 10.2 / 40.6 G |

So it is worth it for previews and for views from afar; close up, more plain
samples do as well for the same time. With more samples the filter narrows and
the image converges to the plain one, but for a small error left by treating
overlapping strands as independent. Only round curves drawn directly are
filtered, not instanced ones, ribbons or shadow rays; `-msaa`, AOVs and the GPU
backends ignore it.

## Composition, instancing, memory

* **Direct composition** — reference/payload/sublayer/variant/instancing arcs are
  resolved in place (full PCP engine), so reference-composed scenes (e.g. Caldera
  prefab stubs) render directly with no external `usdcat --flatten` step.
  Self-contained / pre-flattened inputs skip composition and render
  byte-identically to before.
* **Two-level (instanced) BVH** — native instances are placed by a LightRT TLAS
  with each prototype's geometry built once (BLAS), so a scene with millions of
  *visible* triangles only stores the *unique* prototype geometry.
* **Per-instance view-dependent LOD (`-rtLod`)** — at TLAS build time each mesh
  placement is classified from the resolved camera: distant prototypes collapse to
  a shared unit-box BLAS (box-fit onto the prototype AABB), sub-pixel placements are
  dropped, near ones keep the real BLAS. Parity with the interactive viewer's
  `--rt-lod` (`lusdr_rt_lod.{hh,cc}`). Tunables: `-rtLodFullPx` (promote-to-full
  radius, def 64), `-rtLodCullPx` (drop radius, def 2), `-rtLodNoProxy` (Full-or-Cull
  only). Off by default. **Offline caveat:** a path tracer needs off-screen geometry
  for shadows/reflections/GI, so frustum culling is a separate opt-in
  (`-rtLodFrustumCull`, faster but changes lighting); proxy/sub-pixel are softer
  approximations. Works on the CPU two-level TLAS path (`-rtPreview`) **and** the
  `-vk`/`-vkr`/`-d3d`/`-hip` GPU backends — the latter apply it *flatten-side*
  (classify the world-space placements once, Cull→drop, Proxy→box, Full→keep, before
  building the flat BLAS). The GPU collector now expands both `PointInstancer` and
  scenegraph (`instanceable`) native instances in place (world-space placements),
  so instanced geometry renders and LODs on `-vk`/`-vkr` too (flattened: a
  prototype's geometry is duplicated per instance). For instanced scenes,
  **`-vkInstanced`** (implies `-vkr`) builds a true two-level GPU TLAS — one BLAS
  per prototype shared across all instances — storing instanced geometry once
  (e.g. 800 tris vs 160 000 for a 200× scatter), pixel-identical to the flat path.
  See `doc/lusdrender.md`.
* **Shading** — bound `UsdPreviewSurface` (diffuse/normal/roughness/metallic/
  emissive/occlusion textures); for unmaterialed geometry, `primvars:displayColor`
  / `displayOpacity` are honored — constant (per-mesh) and per-vertex/faceVarying/
  uniform (barycentrically interpolated per hit), with opacity blended see-through.
  Geom-only assets (e.g. Animal Logic ALab) render in color with transparent
  glass. UsdGeomBasisCurves, HermiteCurves, and NurbsCurves render as LightRT hair.
  Authored `normals` are interpolated by default to match USD shading; `-flat`
  selects per-face geometric normals for polygon meshes.
  The default `-materialResolver tydra` path uses the shared material
  converter. The legacy and compare modes remain migration aids for the
  shared material-eval layer; measure coverage on usd-assets with:
  `USD_ASSETS_ROOT=/path/to/usd-assets LUSDR_RUN_MATERIAL_RESOLVER=1 ctest --test-dir build -R tool-lusdrender-material-resolver --output-on-failure`.
  Add `LUSDR_MATERIAL_SHADING=lightrt-bsdf` to smoke the experimental BSDF
  shading mode through the same curated loop.
  `-materialShading lightrt-bsdf` is the next experimental step: with
  `-materialResolver tydra`, lusdrender carries the shared OpenPBR block in
  per-material side tables, then evaluates direct-light and headlight response
  through LightRT's OpenPBR BSDF. The diffuse irradiance and prefiltered
  reflection IBL terms also use `bsdf_eval` in this mode, and opaque hits trace
  a bounded `bsdf_sample` continuation bounce for indirect reflection/
  transmission. Transmission uses Beer-Lambert extinction over the measured
  interior ray distance; subsurface uses a radius/scale-aware normalized
  diffusion response, fuzz uses the Charlie distribution, and thin film uses
  wavelength-sensitive Airy interference. Legacy material resolution still
  falls back to the slim material fields.
* **Back plates** — the core CPU backend composites the selected camera's first
  visible `BackPlateAPI` instance. Color and optional alpha/depth images,
  scale/translate/Z-rotation tweaks, luma gain/lift/gamma, and camera-space
  depth normalization are honored. GPU backends currently omit the plate.
* **Displacement** — `UsdPreviewSurface inputs:displacement` (constant or a
  height texture, honoring the `UsdUVTexture` `scale`/`bias`) offsets each vertex
  along its normal before the BVH build — coarse (no extra geometry), so it works
  on the CPU path tracer and the `-vk`/`-vkr`/`-vkInstanced` backends (the latter
  displaces once per prototype in object space). `-displaceScale <f>` tunes
  the amount; `-noDisplace` turns it off (byte-identical to before).
* **Lighting** — UsdLux finite lights (Rect/Sphere/Disk/Cylinder/Distant) are
  collected from the composed stage and shaded with soft area falloff; DomeLight
  is image-based lighting (`--env` overrides it). Scenes with no lights fall back
  to a camera headlight. This lights interiors a dome can't reach (e.g. ALab's
  shot lighting rig, which renders the full lit shot directly from `entry.usda`).
  For `-vkRaster`, the DomeLight latlong is baked into split-sum IBL (diffuse
  irradiance, GGX prefiltered mip chain, BRDF LUT); 8-bit maps are decoded from
  sRGB. Vulkan and HIP path tracing retain linear radiance from HDR and
  half-float OpenEXR maps in reflections and refractions. Like OpenUSD's
  FrameRecorder, the dome illuminates the scene with the camera backdrop
  hidden unless `-enableDomeLightVisibility` is given. `-gpuNoDome` disables
  dome lighting. `-cuda`, `-hip` and `-vkr` hide the back faces of meshes that
  are not `doubleSided` from the camera, as the CPU does; light samples and
  bounced rays still meet both sides. The modes that shade on the host (`-vk`,
  `-vkInstanced`, `-vkInstancedStream`, Direct3D, and `-vkr` in chunks) hide
  them, too. A back material (`material:binding:back`) shows from behind;
  `-vkInstanced` and `-vkInstancedStream` shade it with its constant colour and
  emission, not its textures. The finite lights honor
  `inputs:shadow:enable` and use a luminance-normalized temperature tint when
  `inputs:enableColorTemperature` is authored.
* **Memory cap** — the shared automatic host policy caps the target at 32 GiB
  and reserves 2 GiB for the OS/driver (30 GiB process cap; override with
  `-maxMem`). StageSession composition receives 55% of that cap, leaving room
  for streamed geometry and BVH construction. When a scene would exceed it,
  lusdrender aborts
  cleanly with an actionable message (raise `-maxMem`, narrow with `-mask`, or
  lower `-complexity`) instead of being OOM-killed.

## Gaussian splats with the Cycles kernel

`--gsplat-kernel cycles` renders `ParticleField3DGaussianSplat` prims (and
`.ply` 3DGS files) with the Blender 5.3 Cycles splat kernel. The kernel lives
in LightRT (`src/external/lightrt/lightrt_c_gsplat.{h,c}`), with CPU, Vulkan
compute (`vk/shaders/trace_gsplat.comp`) and HIP
(`hip/trace_gsplat_hip.h`) backends:

```sh
lusdrender scene.usda out.exr --gsplat-kernel cycles --gsplat-colorspace srgb \
    -samples 256 -vk            # or -hip; no flag = CPU
lusdrender scene.usda out.png --gsplat-kernel cycles -vk -maxVram 2
```

- The splats are split into spatially coherent chunks. Each chunk has its own
  BVH and is uploaded one at a time, with each ray's `tmax` clamped to its
  best hit so far. The result is bit-identical to a single-chunk trace on the
  same device.
- Device memory (chunk + ray/hit tile) stays under `-maxVram` GiB, which
  defaults to **4 GiB** for this path so a shared GPU keeps most of its VRAM.
- Ray `(y*w + x)*spp + s` uses that index as its stochastic seed on every
  backend. Backends agree statistically; the GPU rounds hit positions
  differently, so individual stochastic decisions differ.
- `-cuda` and `-d3d` are not supported for this path; they fall back to the
  CPU with a warning. A GPU trace failure also falls back to the CPU.

Validation against Blender 5.3 Cycles (`tests/gsplat/check_cycles_compare.py
roundtrip --backend cpu|vk|hip`, 320x180, 1024 spp, scene-linear EXR): every
backend is at 0.94x Blender's seed-to-seed noise floor, with mean brightness
within 0.3%. `test_lightrt_gsplat` checks the BVH against brute force, chunked
against single-chunk, GPU against CPU, and rejection of an over-budget chunk.
The two bundled ctest references under `tests/gsplat/refs/` include Blender
images and noise floors. Set `LIGHTUSD_ASSETS_ROOT` to the `lightusd-assets`
checkout, or `LIGHTUSD_GSPLAT_REFS` to its `lightusd/gsplat/refs` directory,
to use the full reference set. The bundled pure-splat scene needs no Blender;
for other pure-splat cases set `LIGHTUSD_BLENDER` to regenerate their source
scenes or `LIGHTUSD_GSPLAT_REFERENCE_SCENES` to pre-generated
`<case>/splats.usda` files. Tests with missing inputs skip. Set `LIGHTUSD_BLENDER` for the live
`*-blender-*` tests or to regenerate the references
(see [doc/gsplat-rendering-spec.md](../../doc/gsplat-rendering-spec.md)).

| Scene (RX 9070 XT, shared GPU) | Splats | Backend | Chunks | Trace+shade |
|---|---|---|---|---|
| ALab preview, 960x540x16 | 1.48M | Vulkan, 4 GiB | 1 | 0.70 s |
| | | Vulkan, 0.05 GiB | 32 | 6.5 s |
| | | HIP, 4 GiB | 1 | 0.66 s |
| | | HIP, 0.05 GiB | 32 | 3.4 s |
| Hotel preview, 960x540x32 | 0.77M | CPU (32 threads) | 1 | 0.58 s |
| | | Vulkan / HIP, 4 GiB | 1 | 1.4 / 1.2 s |

These views are mostly background, so ray upload and readback dominate and
the CPU is competitive. The GPU pays off when most rays hit splats.

### Mixed scenes (meshes + splats)

For mixed meshes and Gaussian splats, `--gsplat-kernel cycles` traces
splats on camera, bounce and shadow rays. They occlude meshes, cast
stochastic shadows and light nearby surfaces through BSDF-sampled bounce
rays. The CPU integrator defaults to `-materialShading lightrt-bsdf` and
`-ambient 0`. Select `-vk` for Vulkan hardware ray queries or `-hip` for
the HIP path tracer. Both write scene-linear EXR and support splat and
camera motion across the shutter.

```sh
lusdrender scene.usda mixed.exr --gsplat-kernel cycles --gsplat-colorspace srgb -vk --path-trace
```

The preview renderer reads the DC colour from static, uncompressed USDC
float3 and half3 coefficients in windows of up to 8192 triples. It can
borrow directly addressable float data and widen half data as needed.
Compressed integer-coded and lookup-table coefficient streams require
whole-array decoding. The deferred decode limit for those arrays is one
eighth of physical memory, with a 128 MiB minimum. Animated interpolation
checks the neighbouring samples against the same limit. Reading 16,777,216
mapped half3 triples in 8192-element windows reached 99.8 MiB peak RSS,
compared with 291.6 MiB for full float materialization. Both produced the
same component sum.

Validated by `tests/gsplat/check_mixed_scene.py` against Blender 5.3 direct
light (Lambert plane, sun, 160 splats). The comparison cancels the mesh BRDF:
- visibility = black-splat render / no-splat render (shadows and camera-ray
  transmittance): 1.01x Blender's noise floor, mean 0.7213 vs 0.7218.
- emission = splat render - black-splat render (including the lit plane):
  1.05x the noise floor, mean 0.0442 vs 0.0444.

Splat-only variants (`check_cycles_compare.py variants`: SH degree 0/1/2,
non-uniform object scale, orthographic camera, world colour, motion blur) are
each within 1.07x the noise floor and 0.7% mean brightness.

### Motion blur

When the camera's `shutter:open` < `shutter:close` (frames, relative to
`-timecode`), each ParticleField is sampled at `--gsplat-motion-steps` times
(default 3, as Cycles motion steps) across the shutter. Every sample includes
positions, orientations, scales, opacities and the object transform. Each ray
gets a stratified shutter time, and LightRT interpolates every splat linearly
between its two neighbouring keys (`lrt_gsplat_scene_build_motion`), on the
CPU, Vulkan and HIP. A splat whose count changes across the shutter stays
static.

Against Blender 5.3 (animated object, shutter 0.5, 17 exported transform
samples), the result is 1.07x the noise floor with 3 or 9 steps on all three
backends. With motion blur off it is 2.36x.

Mixed mesh scenes are blurred too. The CPU integrator traces each camera
sample, and its shadow and bounce rays, at the sample's shutter time.
`check_mixed_scene.py --motion` (animated splats casting moving shadows)
gives visibility 1.00x and emission 1.04x Blender's noise floor; without blur
it fails at 1.81x.

Camera motion blur: the camera is sampled at the same shutter keys, and each
ray is generated from the interpolated camera. This applies to splat-only and
mixed scenes; in mixed scenes the camera blurs even without splats. Blender
5.3 `cammotion`: 1.02x the noise floor (1.42x without blur). Mixed scene with
a moving camera: visibility 1.00x and emission 1.04x (3.6x without blur).

Animated colour: per-key DC (SH band 0) colour, as Cycles' radiance_base
motion, is interpolated at the hit's shutter time. Higher SH bands stay at
the render time, as in Cycles. Blender `colourmotion` (Geometry Nodes moving
and recolouring every splat): 1.00x the floor, 1.46x without colour
interpolation. Cycles only interpolates radiance_base for deforming splats;
here it is interpolated whenever the colour is animated.

## Validated benchmark — Activision Caldera maps

All six maps rendered directly from their raw `.usd` (no pre-flatten), 320×180,
`-autoframe`, on a host with ~49 GiB available (auto cap 24.5 GiB). "visible" is
the instance-expanded triangle count actually traced; "unique" is the prototype
geometry stored once.

| scene          | visible tris | unique stored | dedup | instances | peak RSS | wall  |
|----------------|--------------|---------------|-------|-----------|----------|-------|
| restaurant     | 2.4 M        | 764 K         | 3.2×  | 1.8 K     | 0.4 GB   | 1.2 s |
| power_station  | 19.8 M       | 5.7 M         | 3.5×  | 11 K      | 2.4 GB   | 6.9 s |
| beachhead      | 160 M        | 19.9 M        | 8.0×  | 105 K     | 9.9 GB   | 39 s  |
| phosphate_mine | 126 M        | 28.2 M        | 4.5×  | 73 K      | 11.7 GB  | 41 s  |
| airfield       | 163 M        | 35.3 M        | 4.6×  | 104 K     | 17.1 GB  | 64 s  |
| capital        | **195.7 M**  | 43.1 M        | 4.5×  | 136 K     | 21.3 GB  | 81 s  |

Notes:

* Instancing dedup is what keeps these in memory: capital's 195.7 M visible
  triangles would need ~40 GB as a flat array + BVH (which overflows the LightRT
  builder), but only 43.1 M unique are stored → 21.3 GB.
* These RSS figures scale with the host. On a 32 GiB machine the cap is ~16 GiB,
  so airfield/capital abort gracefully (use `-maxMem`/`-mask`) rather than
  OOM-killing.

## Moana Island per-element benchmark

A head-to-head against Pixar `usdrecord` (CPU **hdEmbree**) on the Disney Moana
Island per-element geometry files lives in
[`doc/benchmarks.md`](../../doc/benchmarks.md) (Part 1 — Island), with the reproducible
harness [`bench_island.py`](bench_island.py). Summary: lusdrender is 2.9–14×
faster with 2–9× lower RSS on light/medium elements. UsdGeomPointInstancer
geometry (the XGen ground cover / foliage) is expanded through the two-level
BLAS/TLAS path, so isBeach renders its 4.09 B effective triangles (22 M instances,
63 K unique) in 32 s / 11.7 GB — **2.2× faster and lower RAM than usdrecord**
(73 s / 15.2 GB). UsdGeomBasisCurves, HermiteCurves, and NurbsCurves are ray-traced as LightRT hair
strands; curve-prototype PointInstancers store the curve geometry once (a curve
BLAS) and instance it through the same TLAS as meshes, so isIronwoodA1's bonsai
foliage renders. The instanced (TLAS) path is memory-lean: the per-triangle
record is a 4 B material id (material in a per-BLAS table; positions read from the
LightRT-aliased vertex soup), and instance placements are a compact 3×4 float.
This cut isCoral 6.5 → 4.85 GB and isBeach 11.7 → 7.5 GB (both byte-identical).
The one genuinely geometry-bound element (isCoral, 87.5 M tris, no instancing
shortcut) is still ~3× slower than Embree at ~1.5× the RAM (memory-bandwidth
bound; the gap is architectural). The full
assembled `island.usda` (all 20 elements + XGen + curves + DomeLight) renders
directly from raw USD: **5.69 B effective triangles** (22.8 M instances, 56.6 M
unique) in **1 m 33 s / 25.9 GB** (`-maxMem`). See the doc's analysis and
follow-ups. That run predates cubic curve refinement: with 8 segments for each
span (154.8 M segments) the scene peaks at **9.1 GB**, or **12.8 GB** with
`-memProfile balanced`, in about 1.5 minutes on a 16-core machine. A
single-frame run frees the scene data of meshes, curves and materials once the
geometry is built; `-frames`, MCP and streaming sessions keep it.

Flat and instanced Vulkan ray-query capture also accept `--aov depth`,
`--aov geometricNormal`, and `--aov shadingNormal` with one sample per pixel
and `.pfm` output. These are raw triangle-hit distance and signed world-space
normals, before material normal mapping or face-forward adjustment. Misses are
zero. This diagnostic path does not apply material opacity/cutout filtering.
The explicit `-vkInstancedStream` mode keeps one TLAS slice resident while tracing every placement; it also supports these raw AOVs. `worldNormal`, prim IDs and RenderProducts remain CPU-only.
The analytic nonuniform-scale fixture has been checked on AMD hardware; CPU
agreement alone does not establish GPU traversal correctness.


Smooth shading respects mesh subdivision semantics: authored polygon normals are
interpolated when present; absent normals on `none` and `bilinear` meshes remain
flat, while supported smooth subdivision schemes generate vertex normals.
Authored +Z Plane texture coordinates are remapped from the canonical USD quad
order into generated corners. Vulkan mesh chunks preserve the same per-vertex
UV stream in both indexed and sequential copies.

### Explicit limits and diagnostics

Renderer configuration is carried by `lusdr::Options` and command-line flags.
Legacy `LUSDR_*` environment variables no longer configure renderer internals.
All counts below must be positive when provided; omitted flags retain defaults.

| Flag | Default / purpose |
| --- | --- |
| `-gpuTriangleChunk N` | 262144 triangles per GPU chunk; explicit use forces the chunk path |
| `-gpuMaterialPathTriangles N` | 1000000 triangles for the material path |
| `-triangleChunk N` | 262144 CPU triangles per chunk |
| `-curveChunk N` | 262144 direct segments or 1048576 prototype segments |
| `-gaussianChunk N` | 262144 splats per chunk |
| `-gaussianMax N` | No diagnostic splat cap unless supplied |
| `-hermiteSegments N` | 8, range 1..1024; Hermite and cubic curves |
| `-instChunkTris N` | 8388608 triangles per prototype BLAS |
| `-instBatchTris N` | 16000000 triangles per instanced build batch |
| `-instBudget N` | 16000000 instances, or 64000000 for streaming |
| `-forceVkrFallback`, `-forceWide` | Explicit backend diagnostic paths |
| `-noPtex`, `-gpuNoDome` | Disable Ptex or the GPU dome |
| `-coherentColors` | Store colors in BLAS leaf order |
| `-lightDoubleCount`, `-noLightNee` | Diagnostic lighting comparisons |
| `-ptexProbe FILE` | Per-render Ptex sample log |
| `-vkDumpF32 FILE` | Raw Vulkan RGBA: int32 width/height then float pixels |
| `-tempDirectory DIR` | Generated LOD wrapper directory |

`-rtDebugAov NAME` accepts `off`, `material`, `uv`, `opacity`,
`behind_material`, `behind_depth`, `emission`, `lit_diffuse`, `lit_spec`,
`route4`, `route44`, `route4_tex`, `ptex`, or `base`. Vulkan raster also
accepts `normal` to display the final shading normal, `normal_texture` for the
semantic texture sample after scale/bias, and `graph_normal` for the connected
graph output (each encoded to display RGB). `base_normal` displays the
pre-map normal; `material_terms` displays base weight, specular weight,
roughness, and occlusion in RGBA.
`roughness` and `metallic` show the corresponding sampled scalar channels.
`coat_color` and `coat_roughness` show the raster coat layer's evaluated tint
and roughness; these are useful when checking MaterialX coat routes.
Preview compute exposes `--preview-software`, `--preview-debug-validate`, and
`--preview-trace-pipeline`. Pass an explicit preview cache directory when a
user-specific cache root is required.
