# Renderer comparison MCP

Register the stdio server with an MCP client. It can run local renderers and
collect OpenUSD references from configured SSH workers. The server writes each PNG, native log and JSON
manifest into its own directory. Pillow is required for the `compare` tool
and Storm PNG background composition.

```sh
python3 tools/render_compare/render_compare_mcp.py \
  --lusdview build_ninja/lusdview \
  --lusdrender build_ninja/lusdview_lightrt_c_build/lusdrender \
  --lusdquicklook build_ninja/lusdquicklook \
  --artifacts /tmp/lightusd-captures
```

Use `--ld3d12view` with the built executable on Windows. D3D12 captures use
offscreen render targets and work without a DXGI swapchain. Choose `warp`
explicitly to test the software adapter. On Linux the server uses
`scripts/xctest.sh` for windowed OpenGL captures and uses headless HIP captures in `lusdview`.

| App | Capture backends | Material views |
| --- | --- | --- |
| lusdview | `gl`, `vk`, `vkr`, `hip`, `metal` | Albedo, roughness and metallic where the renderer implements those views |
| lusdrender | `cpu`, `vk`, `vkraster`, `vkr`, `hip`, `d3d11`, `metal` | Albedo on Metal and Vulkan raster; roughness and metallic on Vulkan raster; float albedo on descriptor-backed Vulkan RT |
| lusdquicklook | `cpu`, `gl`, `vk`, `metal` | Albedo, roughness and metallic |
| lmetalview | `metal` | Albedo |
| ld3d12view | `d3d12`, `warp` | Albedo, roughness and metallic |
| usdview | `default`, `storm`, `embree` | Shaded viewport |
| usdrecord | `default`, `storm`, `gl`, optional `vulkan`, `embree` | Shaded frame |

`list_backends` lists configured binaries and host capture options.
`capture` checks the native backend and adapter reported by the binary.
`inspect_material` reads material diagnostics from the resulting capture.
Set `camera` to the same authored USD Camera path/name for each app in a
comparison. OpenUSD `usdrecord` and `usdview` accept that camera through their
capture arguments; LightUSD apps accept it through their matching camera
options. `view_dir: [x, y, z]` sets the target-to-camera direction for
`lusdview` and `lusdrender` when no authored camera is selected. For other
apps, pass a scene layer containing the shared camera with `capture_scene` and
select it using `camera`.
For `lusdrender`, `sphere_subdivisions` sets the generated USD Sphere icosphere
level (0..6; default 4) consistently for CPU and GPU raster captures. OpenUSD
uses its own parametric sphere mesh, so choose a LightUSD level with comparable
triangle density when comparing raster output.
Set `openusd_primitive_tessellation: true` to use OpenUSD's generated mesh
density for Capsule, Cone, Cylinder, and Sphere prims when comparing the raster
backends. It passes `-openusdPrimitives` to `lusdrender`.
For CPU-only material diagnostics, set `material_shading` to `legacy` or
`lightrt-bsdf`. The legacy preview remains the default. The experimental
LightRT BSDF option can make CPU captures more comparable to GPU raster for
metallic and coated materials; it does not change GPU captures. Set
`path_trace_max_depth: 1` for a direct-light-only CPU comparison; larger values
allow secondary bounces up to 64 and the renderer's built-in preview limit.
Quick Look CPU and OpenGL, the Metal rasterizers, and D3D12 execute a bounded
surface graph with arithmetic, swizzles, UVs and up to four resident 2D textures.
The graph can drive base color, metalness, roughness, opacity, and emission
color. Unsupported graphs use the semantic material inputs and report a
fallback reason. Quick Look evaluates the first authored UV stream.
`lusdview`, `lusdrender`, `lmetalview`, and `ld3d12view` carry both streams.

For example, call `capture` with the following arguments twice, then pass the
returned IDs as `left` and `right` to `compare`:

```json
{
  "app": "lusdquicklook",
  "backend": "gl",
  "scene": "tests/usda/lusdview-materialx-swizzle.usda",
  "mode": "albedo",
  "require_graph": "/World/Material"
}
```

`require_graph` fails the capture unless the selected material has an
execution report from the native backend. The `lusdview` native JSON report
contains resolved graph data useful for inspection. Material AOV comparisons convert samples to linear RGB and retain the
source precision in the report. When both captures carry an alpha mask,
the error is calculated over the matching foreground. Shaded comparisons
use display RGB over the whole frame. Use matching authored cameras to
compare geometry coverage across apps. Quick Look captures the viewport without UI chrome. Build with both
`LIGHTUSD_BUILD_QUICKLOOK=ON` and `LIGHTUSD_BUILD_GUI_VIEWER=ON` to enable its
shared Vulkan raster backend on Linux and Windows.

For `lusdrender`, `vk` selects Vulkan compute intersections. The
`vkraster` capture uses the shared Vulkan raster pass, exposed as
`-vkRaster` when lusdview is built with Vulkan.

LightUSD comparison captures select the `default` and `proxy` purposes,
matching usdrecord's default purpose selection.
For `lusdrender` CPU and Vulkan raster captures, the optional `ambient` value
sets the preview ambient term. The USD assets batch uses usdrecord's 0.01
scene ambient when it selects or adds the reference camera light, with
per-scene overrides. The chosen value is stored in the capture settings.
For NormalsTextureBiasAndScale, the comparison keeps the authored distant
light, applies its solid-angle factor, and adds the recorder camera light
with the same SimpleLight normalization used for camera-only captures.
The focused RX 9070 XT AOV check compared CPU shading normals with Vulkan
raster normals across 82,434 covered pixels and measured a mean vector error
of 0.0022. This rules out a LightUSD CPU/Vulkan bias/scale or normal-orientation
mismatch. It does not settle the larger shaded RGB difference from OpenUSD:
so I added a mapped-normal diagnostic below.
OpenUSD Storm's `Neye` AOV is not a mapped-shading-normal reference: the
render-pass shader writes the geometry normal passed from the mesh pipeline,
while PreviewSurface/MaterialX applies the normal map inside material shading.
I captured this AOV headlessly on the RX 9070 XT and confirmed it shows the
three cubes' flat face normals. It cannot establish whether Storm and LightUSD
use the same perturbed normal; the 0.0022 vector check is specifically
LightUSD CPU versus Vulkan raster.
A temporary diagnostic layer reconstructs each authored scale/bias variant as
a MaterialX normalmap and emits `0.5 * N + 0.5` as color. The GPU comparison
uses the authored camera at 640×467, matching LightUSD's float
`shadingNormal` AOV. A known-color emission ramp showed that usdview's PNG
capture applies an output transform; disabling color correction and calibrating
the remaining small channel offset against the ramp produced a mean vector
error of 0.0225 for the flat-normal control and 0.0244 for the mapped normals
over 82,434 pixels. More directly, Storm's mapped-minus-flat normal change
differs from LightUSD's by 0.0129 mean (p95 0.0414). This supports matching
normal-map perturbation in the two renderers for this asset. The earlier
uncalibrated PNG-to-float comparison is superseded by these measurements. The
0.0022 CPU/Vulkan shading-normal error remains a separate LightUSD-internal
result.
A fresh 640×467 headless RX 9070 XT batch measured CPU and Vulkan-raster MAE
of 9.47 and 11.11 sRGB levels against dev Storm. The `normal_texture` debug
AOV shows the three authored scale/bias variants decode to the same relief,
matching the asset's stated intent; the final-normal AOV and CPU/Vulkan vector
check also agree between LightUSD CPU and Vulkan raster. The calibrated
MaterialX emission diagnostic also finds close mapped-normal agreement between
Storm and LightUSD for this asset.
To check the asset independently of cube placement, temporary review layers
bound each of its three materials to the same cube mesh and hid the other two.
The three images differed by at most 0.80 mean sRGB levels in Storm and 0.75
in LightUSD CPU (p95 2 in both), confirming that the authored texture
scale/bias variants produce equivalent shading within each renderer. A second
control disconnected the normal maps and used a flat normal; CPU and Storm
then differed by 1.02 mean levels over covered pixels. Texture decoding and
the USD description are therefore consistent. The larger RGB gap is in
shading response; the mapped-normal control points to lighting/BRDF and the
flat-normal baseline as the remaining areas to investigate.
For unbound meshes in CPU and Vulkan raster camera-only captures, the
comparison uses Storm's display-color fallback, including the neutral
Blinn–Phong highlight.
Shaded Vulkan raster comparison captures use zero exposure stops by default,
matching usdrecord. Set `exposure_stops` explicitly to inspect another value;
the choice is recorded in the capture settings.

The RoughnessTest scene has no authored lights, so it enables the reference camera light for GPU
captures. This makes the specular test visible with the same light position
as usdrecord, although the renderers' shading responses can still differ.
The focused RX 9070 XT capture measures the authored 0.33-roughness band at
246.2 red levels and its shoulder at 157.2, confirming the raster path reads
the roughness texture and produces the expected highlight contrast.
Reference-camera captures use the PreviewSurface metallic Fresnel tint from the
unattenuated base color. In `opacityMode="transparent"`, opacity reduces the
diffuse response while specular remains at full weight. The CPU BSDF capture
evaluates the PreviewSurface direct lobes in this mode.
The large release/dev difference on this fixture comes from its connected
opacity textures, not roughness sampling: OpenUSD's PreviewSurface shader
changed how it applies transparent opacity between v26.11 and dev. Their
standard captures differ by 14.00 mean foreground sRGB levels, while LightUSD
CPU and Vulkan raster differ from dev by 1.35 and 4.82 levels. In a review-only
layer that disconnected all six opacity inputs and set them to 1, v26.11 and
dev became pixel-identical; restoring the authored connections restored the
14-level difference. This supports the current LightUSD transparent-opacity
path and indicates a version-specific OpenUSD reference change rather than a
roughness-rendering defect. A fresh one-scene GPU batch through the documented
capture command completed all six captures with zero failures. Both `usdview`
profiles reported private Xvfb plus Mesa Zink on the RX 9070 XT, and their
images were pixel-identical to `usdrecord` from the same OpenUSD build. With the
current test-set camera, LightUSD CPU and Vulkan raster were 1.35 and 0.91
foreground levels from dev; the release/dev difference was 12.45 levels.
The batch composites this scene over black before browser display. Storm's
PreviewSurface transparent opacity mode can leave a specular contribution in
RGB even at zero alpha. The Vulkan raster passes shared by `lusdrender` and
`lusdview` retain specular and emission for PreviewSurface transparent
opacity. Weighted mode accumulates the contribution outside coverage
additively, an approximation when transparent layers overlap.
The batch runner applies that camera light to other scenes without authored
lights as well; a scene-specific `reference_camera_light` option overrides the
automatic choice. Scenes with authored lights retain their scene lighting.

For a scene without authored lights, set `reference_camera_light: true` on a
supported GPU `lusdrender` capture to use the constant-falloff camera light
used by `usdrecord`. This option replaces LightUSD's scene lights, so captures
of scenes with authored lights can still differ from OpenUSD's lighting.
Set `distant_solid_angle: true` on CPU, Vulkan, or Metal `lusdrender` captures
to scale unnormalized distant lights by their cone solid angle. The test-set
configuration enables this for the normal-map scene, whose distant light has
fallback intensity 50000 and authored angle 1°. LightUSD applies the authored
angle, giving a solid-angle-scaled intensity of about 11.97. The viewer labels
both options.

## macOS captures

Configure a macOS Ninja build with the four applications and their capture tests.
`LIGHTUSD_NO_WERROR=ON` allows the build to proceed on Apple Clang versions that
emit additional warnings in existing viewer code.

```sh
cmake -S . -B build_ninja -G Ninja \
  -DLIGHTUSD_BUILD_GUI_VIEWER=ON -DLIGHTUSD_BUILD_TOOLS=ON \
  -DLIGHTUSD_BUILD_QUICKLOOK=ON -DLIGHTUSD_BUILD_QUICKLOOK_WITH_TEXTOOLS=ON \
  -DLIGHTUSD_BUILD_LMETALVIEW=ON -DLIGHTUSD_BUILD_TESTS=ON \
  -DLIGHTUSD_NO_WERROR=ON
cmake --build build_ninja --target lusdview lusdrender lusdquicklook lmetalview
python3 tools/render_compare/render_compare_mcp.py \
  --lusdview build_ninja/lusdview \
  --lusdrender build_ninja/lusdview_lightrt_c_build/lusdrender \
  --lusdquicklook build_ninja/lusdquicklook \
  --lmetalview build_ninja/src/lmetalview_example/lmetalview.app/Contents/MacOS/lmetalview \
  --artifacts /tmp/lightusd-captures
```

Select `metal` for GPU captures and `cpu` for Quick Look CPU captures.
`lusdrender -metal` uses offscreen rasterization. Quick Look's `auto` selects
Metal on macOS and falls back to CPU when Metal is unavailable. OpenGL is a
deprecated compatibility selection on macOS.

## OpenUSD references

See the [OpenUSD build and setup guide](../../doc/openusd-build.md) for Linux
and Windows builds and a capture smoke test.
Machine-specific Windows checkout and USD-assets paths for local comparison
runs are recorded in [`.local/host-info.md`](../../.local/host-info.md). That
file is ignored by Git and is not included in public checkouts.

Set `OPENUSD_RELEASE_ROOT` and `OPENUSD_DEV_ROOT` to the checkout roots for
the release and development profiles, respectively.

Install to `install/` or `dist/` inside each checkout, or pass an installation
prefix with `--openusd-release` or `--openusd-dev`. The tools use OpenUSD's
installed Python launchers and the matching Python bindings. The interpreter
needs Qt/PySide and PyOpenGL for `usdview` and GPU `usdrecord` captures. Linux
`usdview` captures run in private Xvfb so they never open a window on the host.
For one-off MCP captures this can select llvmpipe; the Linux asset batch below
defaults to hardware Zink and rejects software renderers.

With both profiles available, request `profile: "v26.11"` or `profile: "dev"` in
`capture`. OpenUSD `usdrecord` uses Storm on OpenGL by default. Request
`backend: "gl"` to explicitly select OpenGL, or `backend: "vulkan"` when that
OpenUSD installation was built with HgiVulkan. The Vulkan choice sets
`HGI_ENABLE_VULKAN=1`; `list_backends` advertises it only when the plug-in is
installed (or a remote profile declares it in `gpu_backends`). Request
`backend: "embree"` for the optional CPU delegate. Stock OpenUSD has no HIP Hgi
backend, so HIP is not offered for `usdrecord`. `usdview` remains selectable by
Hydra delegate (`default`, `storm`, or `embree`). Each capture records the Hydra
delegate, selected Hgi, OpenUSD version, profile, host, and graphics details.
`usdrecord` creates an offscreen context and does not show a window. The Embree
delegate does not evaluate surface materials or texture networks; it uses `displayColor`
primvars when available and otherwise renders with delegate defaults.

```json
{
  "app": "usdrecord",
  "profile": "dev",
  "scene": "scene.usda",
  "camera": "/World/Camera",
  "time": 1.25,
  "width": 480
}
```

`usdview` renders the requested viewport width and height. `usdrecord` takes a
width and derives its height from the camera. Its manifest records the actual
PNG size. Use that size for the paired viewer or LightUSD capture. For pixel
comparisons, use the same authored camera and explicit time in every tool.
When `time` is omitted, `usdrecord` and CPU `lusdrender` use USD default time.
OpenUSD references are ordinary shaded images and include native renderer logs
and a JSON report. Fresh `usdview` captures hide application overlays such as
the viewport axis widget, HUD, camera guides, and selection overlays. USD-authored
guide geometry can be hidden for a scene with `hide_prims` in
`usd-assets-test-set.json`; the shared review layer applies the visibility
override to all compared renderers.

### Linux USD-WG `test_assets` capture set

The bounded test set in `usd-assets-test-set.json` covers composition,
geometry/schema, materials, textures and USDZ animation. Capture Linux
`usdrecord`, `usdview`, and LightUSD CPU and Vulkan raster images with matching
scene and output dimensions. The batch requests OpenUSD Storm through HgiGL for
`usdrecord`, captures the default Storm viewport in `usdview`, and includes both
OpenUSD installs (`v26.11` and `dev`):

```sh
python3 tools/render_compare/capture_usd_assets_test_set.py \
  --lusdrender build_ninja/lusdview_lightrt_c_build/lusdrender \
  --artifacts build_ninja/render-compare-usd-assets-linux \
  --display-mode headless-gpu \
  --require-gpu-name 'RX 9070 XT'
```

`--test-set PATH` selects another scene list; the scenes resolve relative to
`--assets-root` (which must still contain a `test_assets/` directory so the
viewer can key and reference them). `--skip-openusd` captures only lusdrender
and does not require the OpenUSD installs, while `--openusd-profiles` and
`--openusd-apps` focus a run (for example `--openusd-profiles dev
--openusd-apps usdrecord`).

`tests/feat/openpbr-furnace` is a self-contained set that uses this batch: one
sphere under a uniform white `DomeLight`, one OpenPBR input changed per case,
rendered by `usdrecord`, `usdview`, lusdrender CPU and Vulkan raster, then
verified against the furnace expectation and the Storm reference. `--assets-root
tests/feat/openpbr-furnace --test-set tests/feat/openpbr-furnace/test-set.json`
plus `LIGHTUSD_COMPARE_ASSETS=$PWD/tests/feat/openpbr-furnace` (or the launcher's
`--assets-root`) puts it in the viewer. Scenes author `outputs:mtlx:surface`
and `MaterialBindingAPI`; without them Storm renders the fallback material
instead of the OpenPBR shader.

The default `--display-mode headless-gpu` runs `usdview` through
`scripts/xctest.sh` on a private Xvfb display, so no window appears on the
desktop. Mesa Zink routes its OpenGL viewport through Vulkan; the capture
records the adapter and rejects software renderers. It requires a Vulkan GPU
and access to its render device. Linux OpenGL `usdrecord` uses surfaceless EGL
and also selects Zink in this mode. `--display-mode gpu` remains an alias.
Use `--display-mode xvfb` for the private display path without forcing Zink. If
the Vulkan loader picks a software ICD or the wrong GPU,
the runner selects an installed ICD matching the first DRM render device. You
can override it with `--vulkan-icd /path/to/radeon_icd.json` or
`VK_DRIVER_FILES` / `VK_ICD_FILENAMES`; the selected manifest is recorded in
the batch report.
Use `--require-gpu-name 'RX 9070 XT'` to fail if the selected adapter does not
match a renderer-name substring; `LIGHTUSD_OPENUSD_EXPECT_GPU_NAME` sets the
same check for scripted runs. Each OpenUSD report records the selected adapter,
private display type, and requested name.
The capture isolates OpenUSD scene-index and skinned-normal switches from
inherited shell settings; set them through the capture options or configured
profile environment. Batch results record `openusd_skinned_normals` so the
chosen comparison mode is explicit.
The assets-repository copy defaults to its `usd-wg/assets` submodule; set
`USD_ASSETS_ROOT` or `--assets-root` for another checkout. Configure OpenUSD
roots with the environment variables above or `--openusd-release` and
`--openusd-dev`.

The USD-WG transform fixture authors `/World/axis` as ordinary referenced
geometry. Its batch entry now hides that guide in the shared review layer and
frames `/World/mesh`, leaving the source asset untouched. The refreshed RX
9070 XT captures completed for both OpenUSD builds and LightUSD CPU/Vulkan.
LightUSD and OpenUSD compute the same world transform matrix for the mesh to
floating-point precision. The LightUSD images differ from Storm by about 2.2
sRGB levels on shared foreground pixels (95th percentile 1). The former larger
image difference was dominated by the axis guide and its effect on auto-framing;
it did not show a transform-evaluation error.
Select `--openusd-backend default`, `storm`, or `embree` as needed. Use
`--scene test_assets/USDZ/AnimatedCube/AnimatedCube.usdz` to run a single scene.
The analytic primitives fixture requests `openusd_primitive_tessellation` for
LightUSD. This selects `lusdrender -openusdPrimitives`: 10 radial segments for
the analytic shapes and 4 axial segments per Capsule cap, matching OpenUSD's
implicit-surface adapters.
The runner records per-scene failures in
`usd-assets-test-set-results.json`, and continues after unsupported scenes.
It exits nonzero if any capture failed or if the batch produced no images.
Open the output directory with `serve_viewer.py` to browse and compare the
successful captures. Windows and macOS machines are not included in this set.
The default batch excludes `MaterialXTest/basic.usda` and
`TextureCoordinateTest/TextureCoordinateTestMaterialX.usda` while those fixtures
are part of a separate LEAN validation run. Requests naming either scene are
rejected; the explicitly requested `MaterialXTest/basicTextured.usda` remains
available.

The batch probes stage time ranges and authored cameras. It shares the first
authored camera unless `--camera` overrides it. When there is no authored
camera, it estimates a view direction and framing from prominent subjects in
an asset reference image, preferring clean glTF references and screenshots
over images containing viewer chrome. The foreground threshold adapts to
low-contrast references, such as translucent shadows. Disconnected subjects
can contribute to the frame; very thin detected regions are skipped because
they are often interface elements. It then writes a temporary camera layer
used by all capture apps. `scene_options` in the test-set JSON can supply a
known view direction and framing for individual scenes; `--view-dir x,y,z`
overrides the configured direction. Generated clipping planes include a margin
around the projected scene bounds, including planar and very small scenes.
The `complex_transform.usda` schema fixture was recaptured through the GPU
batch at 640×480. OpenUSD v26.11 and dev `usdrecord` were pixel-identical;
LightUSD CPU and Vulkan raster had the same object bounds as Storm and a
foreground-mask IoU of 0.991. Their four-pixel interior MAE was 0.13 and 0.08
sRGB levels, respectively. The remaining whole-foreground difference is at
the transformed mesh's raster edges, not a transform-stack mismatch.
The subdivision test scenes use the `high` complexity preset for OpenUSD and
LightUSD. An MCP capture can set `complexity` to `low`, `medium`, `high`, or
`veryhigh` for usdrecord, usdview, and lusdrender. LightUSD maps these presets
to uniform subdivision levels 0–3; Storm can use different tessellation, so a
matching preset does not imply identical geometry or limit normals. Captures
record the preset in their settings and show it in the viewer.
The capture request also accepts `background: [r, g, b]` in linear RGB for
lusdrender, usdview, and sRGB Storm usdrecord. usdview and lusdrender render
against that color. Storm's transparent sRGB premultiplied PNG is composited
in linear space after capture, with black as the default. This preserves
specular RGB even at zero alpha. The original is retained as
`capture-uncomposited.png`, and the native report records the composition.
`dome_light_visible: false` hides the DomeLight texture from the camera
background while still lighting the scene. `usdrecord` already does this
(FrameRecorder hides the dome by default); the option sets
`domeLightTexturesVisible=False` for `usdview`, passes `--enableDomeLightVisibility`
when true for `usdrecord`, and passes `-hideDome` to lusdrender CPU/RT. The
white-furnace set uses it so every renderer produces the same black backdrop.

This post-processing uses 8-bit PNG values and may differ by a quantization
step from rendering directly against the background. The alpha blend sorting
scene selects a shared dark gray background in the batch configuration.
For other shaded RGBA captures the viewer and MCP diff both display the
image over black. Material AOV comparisons keep their separate coverage rules.
Shaded comparisons also report mean error over the union of pixels with at
least one channel above 10/255 and overlap of those pixels between A and B.
These values prevent black borders from dominating the comparison.
The individual texture-file-format scenes use a front-facing camera because
the folder's contact-sheet screenshot is not a framing reference for any one
pair of planes. They are captured separately as well as in `all_files.usda`.
The internal-reference fixture sets `framing_prim` to the component so the
environment floor does not dominate the generated camera bounds.
The points-types fixture uses `framing_prims` to center its four drawable
meshes. The camera still captures the full stage, including any geometry a
backend unexpectedly draws from the malformed inputs.
Its comparison preserves the authored sphere lights and adds usdrecord's
camera light. CPU PreviewSurface comparison evaluates those lights at their
centers and the fixture disables CPU shadow rays to match Storm's default for
lights without an authored ShadowAPI setting. Both CPU and raster use the
sphere's projected area for the inverse-square approximation.
Their CPU captures use the normalized BSDF so the comparison includes the
PreviewSurface specular response under the shared camera light.
LightUSD's current texture cache narrows 16-bit integer PNG channels to 8 bits
for rendering, so these captures check appearance and alpha handling, not
preservation of 16-bit precision.
The AlphaBlendSortTest and AlphaBlendModeTest scenes use
`raster_transparency: "weighted"` for Vulkan raster. AlphaBlendModeTest layers
a fractional-alpha decal over a blended panel: weighted OIT reduced the blend
panel's mean RGB error against OpenUSD Storm from 18.2 to 7.6 (8-bit channel
levels) in the RX 9070 XT capture. It reduced whole-frame MAE from 1.21 to
0.89. Weighted transparency is approximate for overlapping colored surfaces;
other Vulkan raster captures explicitly request the sorted pass so manifests
and renderer logs record the method that was actually used.
For AlphaBlendSortTest, the CPU test-set capture uses `lightrt-bsdf`, 16
samples, and path depth 1. The legacy Lambertian preview differed from Storm by
6.99 foreground levels; the matched direct-light BSDF capture reduces this to
0.14 (median 0, 95th percentile 1). Vulkan weighted raster differs by 0.35
(median 0, 95th percentile 2). OpenUSD v26.11 and dev `usdrecord` are
pixel-identical, and each `usdview` capture differs from its matching
`usdrecord` by at most one channel level. The setting corrects the comparison's
CPU material model; the raster transparency setting remains specific to Vulkan.
The same CPU settings on AlphaBlendModeTest reduce its Storm foreground MAE
from 5.80 to 4.13; Vulkan weighted raster is 3.18. Both focused RX 9070 XT
captures completed all six app/profile captures without errors. The remaining
AlphaBlendMode difference is small in the rendered panels; the blend and cutoff
patterns remain visible with matching alpha coverage.
The capture fails if weighted rendering cannot become active, and the viewer
labels the selected method.
Static scenes produce one default/rest capture. Animated scenes produce six
samples: default/rest, start, end, middle, 1/4, and 3/4 of the stage range.
For each frame, the batch reuses a LightUSD capture across OpenUSD profiles
that produce the same resolution.
BrainStem uses 16 CPU samples per pixel to resolve the edges of its small
parts under the shared camera.
For default/rest, `usdview` is explicitly set to USD default time instead of
its initial timeline frame. The capture checks the time reported by OpenUSD;
the viewer excludes older captures whose reported time disagrees with their
manifest.
For skinned meshes, the shared framing also includes the evaluated skinning
points at those sample times; it does not yet include blend-shape deformation
in that bounds calculation.
The viewer labels each capture with its sample name. At USD default time,
LightUSD skinning uses skeleton rest transforms for joints whose animation
quaternion has no usable default value.

When the viewer is launched with an assets root (`--assets-root` or
`USD_ASSETS_ROOT`), it nests the scene browser by the `test_assets` directory
layout and displays every sibling `screenshot/` or `screenshots/` image, with
its filename as the caption, above “Choose renderings.”

To match Storm's sRGB display conversion, pass `"display_transform": "srgb"`
to a shaded `lusdrender` CPU capture. The default `"filmic"` mode applies a
Reinhard curve before sRGB encoding. The viewer identifies the transform in
the capture selectors and Settings. Compare reports the input PNG formats in
A/B order and measures display RGB for both RGB and RGBA inputs, ignoring alpha.
An equal display transform leaves lighting and material differences visible.

### Configuring paths and machines

Pass `--openusd-config profiles.json` to configure additional installations,
launcher overrides, environment variables, or SSH hosts. The config maps
profile names to objects. Paths in an SSH profile are evaluated on that host.
Place `openusd_capture.py` on the remote machine and provide its path in
`ssh.worker`. The SSH alias must allow noninteractive authentication. Use
`ssh.platform: "windows"` for Windows OpenSSH and `"posix"` for Linux.
The remote host already needs the scene and its dependencies.

Set `ssh.interactive: true` when Windows SSH has a service-session OpenGL
context below Storm's requirements. The SSH account must also be signed into
the Windows desktop. Put the worker in a directory writable by that account.
It starts the capture in that session using a temporary scheduled task,
then removes the task. A `usdview` window can appear
briefly on that desktop.

```json
{
  "linux-dev": {
    "root": "/path/to/openusd/dev",
    "python": "/path/to/openusd/venv/bin/python"
  },
  "windows-release": {
    "root": "D:/path/to/openusd/v26.11",
    "python": "D:/path/to/venv/Scripts/python.exe",
    "usdview": "D:/work/OpenUSD/v26.11/install/bin/usdview",
    "usdrecord": "D:/work/OpenUSD/v26.11/install/bin/usdrecord",
    "ssh": {
      "host": "winusd",
      "platform": "windows",
      "interactive": true,
      "python": "D:/path/to/venv/Scripts/python.exe",
      "worker": "D:/work/OpenUSD/openusd_capture.py"
    }
  }
}
```

Use `scene_path` in a capture request to specify that host's path to the same
asset. For example, pair local `scene: "tests/usda/example.usda"` with
`scene_path: "D:/assets/example.usda"`. The canonical `scene` is used to match
captures. The worker returns its PNG, log, and report to the MCP server's
artifact directory, where the browser viewer can use them directly.

## Visual review in a browser

```sh
scripts/run-render-compare-viewer.sh /tmp/lightusd-captures
```

The launcher defaults to port `8787` and the existing
`build_ninja/render-compare-usd-assets-linux` capture set. Set
`LIGHTUSD_COMPARE_PORT`, `LIGHTUSD_COMPARE_HOST`, or
`LIGHTUSD_COMPARE_ARTIFACTS` to change those defaults. The host defaults to
`127.0.0.1`; set it to a resolvable hostname or `0.0.0.0` to open the viewer
from another machine. With `0.0.0.0`, use the server's LAN or Tailscale IP
in the browser URL; wildcard binding does not accept arbitrary hostnames.
Pass multiple capture roots to compare runs from
different machines, or run without arguments to open the default directory:

```sh
LIGHTUSD_COMPARE_PORT=8788 scripts/run-render-compare-viewer.sh
LIGHTUSD_COMPARE_HOST=0.0.0.0 scripts/run-render-compare-viewer.sh
scripts/run-render-compare-viewer.sh /tmp/lightusd-captures build_ninja/openusd-captures
```

Open the printed address (replacing `0.0.0.0` with a reachable server IP when
using wildcard binding) and choose a scene. Capture tiles show a
thumbnail, app/backend, machine, and resolution; assign any tile to A or B.
Repeated captures of the same scene, app, backend, and settings are collapsed
to the newest one so a scene has one tile per rendering. By default A selects
`lusdrender` Vulkan raster and B selects `usdrecord` GL (URL `left`/`right`
parameters still win). Selections carry to another scene when that rendering
is available, otherwise the side is left empty; **Lock A**/**Lock B** pins a
side's app/backend so scene changes keep that renderer instead of following a
manually chosen tile. **Wipe** scales B to A's dimensions
when the resolutions differ. Drag the line or its handle to reveal either
capture. A is on the left and B is on the right in the vertical wipe.
**Orientation** also offers horizontal and 45° diagonal wipes. Scroll over
an image or use the **Zoom** slider to magnify both captures together. Drag
either magnified image to pan both captures in sync.
Use **Select region** and drag a box to fit that area in the image views,
including **Wipe**. **Reset region** restores the full frame. **Compare**
resizes B to A's resolution and reports the source and comparison sizes. The **Difference**
view shows each pixel's largest absolute channel difference in false color.
The legend updates its saturation threshold as you adjust preview gain.
Select **RGB channels** to inspect the original per-channel difference.
The diagnostic panel lists material prims, fallback details, renderer
logs, and native reports. Hover over a capture to inspect PNG sample values.
The viewer converts linear material AOVs to sRGB for display.

Pass several capture roots to review runs from multiple machines. Copy each
capture folder intact, including its manifest, images, float AOV, and logs
where present. When hosts use different absolute paths for the same asset,
verify the asset matches and enable filename matching. Camera, time, resolution,
and capture mode still have to match. Log-only captures appear in the selectors
for diagnosis. Comparison images live in a temporary directory for the server
session. Pillow is required to calculate comparisons.

### TextureTransformTest reference and asset diagnosis

The Khronos glTF screenshot is a useful reference for the six texture panels,
but the `usd-assets` copy of `TextureTransformTest.usd` can place its small
result markers incorrectly. The original glTF makes the markers children of
the Rotation, Scale, and All panels; this USD has them as siblings while
retaining their former parent-relative transforms. OpenUSD Storm and
LightUSD therefore both render misplaced markers. This is a scene-conversion
problem, not evidence of a texture-transform implementation failure. The
panel textures in the tested USD match the reference visually. Compare the
panels separately from the markers when diagnosing renderer differences.
For example, the original glTF makes `Rotation - Correct` a child of
`Rotation`, while the converted USD authors `Rotation___Correct` beside
`Rotation` with its former local translation. The parent's translation is
therefore missing. The [current Khronos glTF nodes](https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Assets/main/Models/TextureTransformTest/glTF/TextureTransformTest.gltf)
and [test description](https://github.com/KhronosGroup/glTF-Sample-Assets/blob/main/Models/TextureTransformTest/README.md)
document the hierarchy and expected marker positions. The source glTF nests
the marker nodes under their respective panels; the converted USD has them as
root-level siblings. The reference is a qualitative transform check, not a
pixel-exact lighting reference. The six panel images match the reference in
the OpenUSD Storm capture.

`tools/lusdrender/check_texture_transform_asset.py` compares all six panel
regions between CPU and Vulkan raster. It detects renderer disagreement, but
agreement by itself does not prove that both renderers match the glTF
specification or that the converted marker placement is correct.
On the AMD Radeon RX 9070 XT, all six CPU/Vulkan-raster panels passed with
0.11–0.35 mean RGB channel levels of difference. The same check against the
Vulkan ray-query backend passed its texture-edge comparison at 2.58–5.37 mean
levels; its larger raw color difference is due to the different shading path.
For this unlit scene the batch configuration selects the reference camera
light. Vulkan raster scales the light's radiance by π to match Hydra's
SimpleLight convention. A white Lambertian surface facing a unit SimpleLight
receives a unit diffuse response. The texture-transform and texture-coordinate
captures use zero exposure stops.

A repeat 640×480 hardware batch completed all six captures without errors.
OpenUSD v26.11 and dev produced pixel-identical `usdrecord` and `usdview`
captures. Against the v26.11 Storm image, CPU and Vulkan-raster panel MAEs were
0.78–2.32 channel levels. The texture placements, offsets, scale, and rotation
agree across renderers and with the glTF reference; the misplaced lower-row
result markers remain a hierarchy error in the converted USD, as described
above.

To make an opt-in review layer that restores the marker placement without
editing the asset pack, run the following with an OpenUSD-compatible Python
interpreter and its `pxr` modules on `PYTHONPATH`. Use the same Python minor
version that the OpenUSD bindings were built for: loading bindings built for
Python 3.11 into Python 3.14 can crash the interpreter. OpenUSD's virtual
environment is a suitable choice when it matches the build:

```sh
python tools/render_compare/repair_texture_transform_test.py \
  /path/to/usd-assets/test_assets/TextureTransformTest/TextureTransformTest.usd \
  /tmp/texture-transform-repaired.usda
```

The generated layer references the original scene by absolute path and
overrides only the six marker transforms; retain the original scene and
textures at that path. It is for visual review and is not a replacement for
fixing the upstream asset conversion. This diagnosis applies to the inspected
asset version; the script checks for its expected prims before writing.
The review layer was rendered with OpenUSD Storm and with LightUSD CPU and
Vulkan raster; the indicators align with the glTF reference in all three.
An additional headless GPU capture of the original USD layer completed all six
captures with no errors: usdrecord and usdview on OpenUSD v26.11 and dev, plus
LightUSD CPU and Vulkan raster. Both OpenUSD builds used the RX 9070 XT through
Mesa Zink, with usdview isolated in private Xvfb. The usdview and usdrecord
images were pixel-identical for both builds. Against usdrecord, LightUSD CPU
and Vulkan raster differed by 2.10 and 1.94 mean sRGB channel levels over the
foreground. The texture panels match the glTF screenshot; the misplaced
result markers remain an authored USD hierarchy issue.

### MaterialXTest/basicTextured shading diagnosis

The brass color and roughness textures resolve in LightUSD's executable
MaterialX graph (nine nodes, two resident images), and the Vulkan `coat_color`
AOV shows the authored texture. LightRT's MaterialX validation mode also
produced visible `mtlxNode:image_color` and `mtlxNode:image_roughness` AOVs for
the same document. A fresh 640×480 RX 9070 XT batch used the same generated
camera and OpenUSD camera light for `usdrecord`, `usdview`, CPU, and Vulkan
raster. The camera prefers the scene-matched brass screenshot and uses its
approximate subject aspect and occupancy because the outdoor backdrop and
viewport overlays defeat automatic foreground extraction. OpenUSD `usdview` ran on private Xvfb with Mesa Zink; `usdrecord` used
surfaceless EGL with Mesa Zink. The two OpenUSD builds' captures were
pixel-identical. LightUSD Vulkan raster differed from dev Storm by 2.10 mean
sRGB levels over the union foreground mask, with 97.3% foreground overlap.

The USD graph is authored as intended: Standard Surface uses a white metallic
base and connects the brass color image to `coat_color`; the roughness image
drives both specular and coat roughness. Standard Surface defines `coat_color`
as the tint for light from layers beneath the coat, so this texture placement
is valid. Texture nodes resolve and the color and roughness AOVs show the
connected maps. The remaining CPU/GPU difference is in CPU BSDF shading, not
a missing texture or invalid USD connection. See the [MaterialX PBR
specification](https://github.com/AcademySoftwareFoundation/MaterialX/blob/main/documents/Specification/MaterialX.PBRSpec.md)
and [Autodesk Standard Surface reference](https://github.com/Autodesk/standard-surface/blob/master/index.html)
for the Standard Surface coat model.

The Vulkan raster graph parser had been discarding `tiledimage`'s
`uvtiling`, `uvoffset`, `realworldimagesize`, and `realworldtilesize` inputs
when it packed image nodes for the GPU. It now composes those numeric inputs
into each image node's packed UV scale and offset, matching the transform used
by the CPU MaterialX evaluator and OpenUSD's generated shader. The unit labels
remain metadata, consistent with OpenUSD's numeric transform behavior. A
focused graph test checks both the compiled transform and its packed values.
An isolated copy of this asset with an eightfold UV scale changed both Storm
and LightUSD Vulkan raster captures; their per-pixel texture-change deltas had
0.973 correlation. The original asset's numeric scale is one, so its capture
is unchanged by the fix. This confirms the Vulkan texture-transform path; the
remaining CPU shading difference below is still under investigation.

The CPU path also now applies graph UV transforms to every RenderTexture
record connected to an image node, scoped to the bound material. This matters
for shared graph outputs: `image_roughness` drives both specular and coat
roughness, so the converter keeps multiple texture records for one MaterialX
image. The previous CPU matcher treated those duplicate records as ambiguous
and skipped their graph transform. Headless captures on the RX 9070 XT, using
the same generated camera for the baseline and isolated eightfold UV variant,
raised the CPU-versus-Storm image-change correlation from 0.04 to 0.74 after
the fix. The remaining difference includes CPU BSDF shading and is not a direct
measure of UV-only parity.

The camera-framing estimator now prefers a reference image whose filename
matches the scene. This avoids using the neighboring `basic.png` viewport
screenshot (a blue sphere) to frame `basicTextured.usda` (the brass teapot).
The teapot screenshot has a changing outdoor background and viewer overlays,
so its foreground mask is not reliable; the test-set entry records the visible
object's approximate aspect and occupancy for that scene. This affects only
the generated comparison camera, not scene data or rendering.

The CPU evaluator previously treated Standard Surface metalness as the
generic OpenPBR Schlick base lobe and used EON diffuse. Standard Surface
instead has separate dielectric and conductor specular lobes and Oren-Nayar
diffuse. The typed Tydra conversion now preserves those closures for the
LightRT CPU evaluator, including per-hit roughness and textured base color.
The exact dielectric Fresnel is also used for its coat interface. Earlier
coat-throughput and material-control captures used the wrong neighboring
sphere screenshot for framing; those measurements are retained as history but
are not comparable to this scene-matched camera.

With the corrected camera, a second CPU LightRT bounce increased error against
Storm: alpha-covered mean absolute error was 0.59 sRGB levels at path depth 1,
1.29 at depth 2, and 1.85 at the default depth 6. Storm's viewport evaluates
the direct camera light without these CPU secondary bounces. The capture API
now exposes `path_trace_max_depth` for CPU captures, and this comparison set
uses depth 1 to match that direct-light setup; this does not change the
renderer default. A single CPU sample is sufficient for this direct-only
comparison and reduces stochastic highlight outliers: it gives 0.40 levels
over Storm's 18,976 alpha-covered pixels (median 0, 95th percentile 2), with
1.26 levels over the union brightness mask and 96.3% mask overlap. At 16
samples the alpha-covered error was 0.59 and the union-mask overlap was 94.9%.
The comparison set uses one CPU sample. Vulkan raster remains at 0.71
alpha-covered levels (median 0, 95th percentile 2) and 2.10 union-mask levels
with 97.3% overlap. Storm's uncomposited alpha mask avoids treating the mostly
black glossy object as empty; `reference_foreground` and `non_black` in the
comparison report expose both masks.

The asset itself has no DomeLight, so the standard comparison uses the
FrameRecorder camera light on a black background; the asset-pack reference
screenshots were captured in an application with a beach environment, which is
why they show environment reflections that the comparison images do not. An
opt-in review layer with a latlong DomeLight separates scene lighting from
texture routing: `coat_color` and `coat_roughness` AOVs show the authored brass
color/scratch pattern in Vulkan raster. The shared raster/RT scene now bakes a
split-sum IBL for DomeLights (previously the envmap texture was uploaded but
`DrawLightCPU::ibl` was empty, so the shader skipped IBL entirely), and 8-bit
LDR dome texels are linearized before CPU IBL precompute. The CPU split-sum IBL
also applies the coat's Fresnel attenuation and `coat_color` tint to specular,
matching the path-traced BSDF; on the env-lit review layer that reduced the
CPU/Storm foreground MAE from about 55 to 17 sRGB levels and restored the
brass appearance instead of a blue metallic reflection. The shared raster
environment background also honors the capture's "dome hidden from camera"
setting now, so env-lit raster captures and OpenUSD both render a black
background while still using the dome for lighting. The Vulkan raster IBL now
applies the sampled `coat_color` to the substrate as well as the coat reflection,
as the CPU split-sum path does; on this scene that reduced the env-lit
raster/Storm foreground MAE from about 45 to 38 sRGB levels and restored the
darker brass cast instead of a pale tan highlight.

The batch command above defaults to `--display-mode headless-gpu`. For Linux `usdview`,
the capture runner invokes `scripts/xctest.sh`, which removes the desktop
display and starts private Xvfb; it sets `MESA_LOADER_DRIVER_OVERRIDE=zink`
and verifies that the GL renderer is hardware-backed. `usdrecord` uses
surfaceless EGL with the same Zink GPU route. The six-capture focused run
completed with no errors, reported the RX 9070 XT for both OpenUSD profiles,
and produced pixel-identical `usdrecord` and `usdview` images for each build.
When the Vulkan loader's automatic choice is software or the wrong adapter,
pass `--vulkan-icd /path/to/radeon_icd.json`; the batch records the selected
manifest and still fails unless OpenUSD reports hardware Zink and the optional
`--require-gpu-name` check passes.

### TextureCoordinateTestMaterialX on AMD OpenGL

The MaterialX texture-coordinate scene is clean in LightUSD CPU and Vulkan
raster and in OpenUSD's surfaceless llvmpipe `usdrecord` capture. On the RX
9070 XT with Mesa 26.2, both OpenUSD `usdrecord` and `usdview` GL captures
intermittently contain magenta speckles in the lower texture panels; repeated
captures vary from clean to visibly corrupted. Five repeated LightUSD Vulkan
captures were clean. This is evidence of an OpenUSD/AMD OpenGL rendering-path
problem for this scene, not a malformed texture image or a stable USD material
result. Inspect multiple captures and prefer the clean Vulkan/CPU or llvmpipe
reference when judging the material graph; a single AMD OpenUSD GL image is not
reliable for this case.

### USD asset sweep on AMD GPU

The latest full Linux sweep rendered 39 configured, non-LEAN scenes across 79
selected sample times with LightUSD CPU/Vulkan raster and OpenUSD 26.11/dev
`usdrecord` and `usdview`: 474 captures, zero failures. It includes
`AnimatedCube`, `CesiumMan`, the non-MaterialX `TextureCoordinateTest`,
`TextureTransformTest`, `NormalsTextureBiasAndScale`, `RoughnessTest`, all nine
`TextureFileFormatTests` scenes, `DamagedHelmet`, `BrainStem`,
`AnimatedTriangle`, `BoxAnimated`, `RiggedFigure`, and `RiggedSimple`. The batch
runner uses private Xvfb plus Mesa Zink for `usdview` and surfaceless EGL for
`usdrecord`; manifests identify the AMD Radeon RX 9070 XT. No window appeared
on the desktop. This run used the default Storm normal computation
(`openusd_skinned_normals: false`); the two MaterialX LEAN scenes remain
excluded. The current results are in
`/tmp/lightusd-usdassets-default-skinning-2026-11-27/usd-assets-test-set-results.json`.

An image audit of that full sweep reports mean foreground MAE of 3.88
sRGB levels for CPU vs Storm and 4.10 for Vulkan raster vs Storm. Storm
`usdview` vs `usdrecord` averages 0.14 levels; its largest difference is 3.75
levels on the normals-types schema fixture. The largest LightUSD gaps are in
BrainStem (Vulkan raster 11.43–13.16) and
NormalsTextureBiasAndScale (CPU 9.47, Vulkan raster 11.11). BrainStem has no
textures; its residual is shading. The normal-map fixture's relief and decoded
normals remain visible. Its cross-renderer gap remains in the normal-mapped
shading path; Storm's `Neye` output does not expose its material-perturbed
normal. This is not missing texture support. The BrainStem results
use the current direct-light CPU depth-1 setting and `smooth: false`, matched
to Storm's default unskinned normals.

The scene-focused texture captures remain close to Storm: `basicTextured` is
0.40 MAE for CPU and 0.71 for Vulkan raster; `TextureTransformTest` is 2.08
and 1.91, with at least 99.5% mask overlap. AnimatedCube's animated texture
keeps 99.8% mask overlap (4.20 CPU and 1.46 Vulkan raster MAE). The remaining
CesiumMan difference follows the known skinned-normal behavior; its blue/green
texture bands remain visible and aligned.

Visual inspection found the CesiumMan color bands, AnimatedCube texture, and
DamagedHelmet maps visible in all viewers and both LightUSD backends.
For CesiumMan, the CPU log reports one resident texture and no missing
textures; the Vulkan raster log confirms its seven-node surface graph, and an
isolated Vulkan-raster base-color AOV shows the JPEG's blue and green bands
across the mesh. A temporary review layer routed that same base-color texture
to emission and disabled diffuse lighting. Headless Storm, LightUSD CPU, and
Vulkan-raster captures used the authored comparison camera; after eroding the
silhouette by four pixels, CPU and raster emission differed from Storm by 2.66
and 1.42 mean sRGB levels. The stripe placement matches in all three. This
confirms the texture is present and correctly routed; it does not explain the
larger shaded CPU difference.
OpenUSD Storm leaves `USDSKELIMAGING_ENABLE_NORMAL_COMPUTATIONS` disabled by
default. The comparison set now selects LightUSD CPU's `lightrt-bsdf` path at
direct-light depth 1 for this scene; the default Vulkan raster capture is
unchanged. A focused six-pose RX 9070 XT batch with Storm's default normal
policy lowered CPU MAE against dev Storm from 8.17–8.85 (legacy CPU) to
6.22–6.79 sRGB levels. The texture bands remained aligned. With
`--enable-openusd-skinned-normals`, which enables smooth CPU normals to match
Storm, the same CPU mode measured 3.30–3.84 levels; Vulkan raster measured
2.40–2.91. On the default/rest pose, CPU/raster normal AOVs differed by 0.0042
mean vector error (p95 0.0055) over 17,612 covered pixels, so the remaining
shaded difference is in the lighting response, not normal evaluation. The
scene-specific CPU settings are `material_shading: "lightrt-bsdf"` and
`path_trace_max_depth: 1` in the test-set configuration.
AnimatedCube's UV animation changes across the sampled times. The normal-map
relief, roughness bands, and JPEG/PNG RGB and grayscale fixtures are also
present. Foreground RGB mean absolute error between LightUSD CPU and Vulkan
raster was 0.38–1.54 for the image-format fixtures and 3.77 for DamagedHelmet;
that larger shaded difference did not correspond to a visible UV or texture
placement mismatch. No remaining texture omission or UV misrouting was found
in these cases. `RiggedSimple` has no texture map; its six poses match across
the renderers, so it validates time sampling but adds no UV coverage. BrainStem
is also not a texture test: its capture reports zero resident image textures
and uses constant-color PreviewSurface material assignments. Its foreground CPU/Vulkan
shaded error is 12.17–14.17, while CPU/OpenUSD is 4.30–4.94; this points to a
CPU-versus-raster shading difference, not missing or misplaced texture data.
A fresh six-capture hardware pass of DamagedHelmet completed without errors.
The CPU log reported five resident textures and no missing images; the Vulkan
log confirmed the 21-node material graph executed. Against dev Storm, CPU and
Vulkan raster foreground MAE measured 3.63 and 1.46 sRGB levels (3.36 and 0.68
after eroding four pixels). The texture details and decals remain visible and
aligned in all three images, so this pass found no renderer-side texture fix.
At frame 0, matched CPU and Vulkan-raster normal AOVs had identical foreground
masks (29,645 pixels) and mean vector difference 0.00394 (95th percentile
0.00571). All 59 authored PreviewSurface materials use roughness 1; metallic is
unauthored and defaults to 0. On the matched 640×480 default/rest captures,
CPU legacy/Vulkan raster MAE is 13.06 over the Storm foreground mask, 9.86 in
the interior after excluding a 4-pixel silhouette band, and 16.45 in that edge
band. CPU legacy/Storm MAE is 4.33, while Vulkan raster/Storm is 12.54. A CPU
`-smooth` capture rises to 9.68 against Storm; Vulkan's result is unchanged by
`-smooth`. This prompted a direct comparison against OpenUSD's skinned normals,
alongside the lighting/BRDF investigation.
An emissive-only review layer provides a lighting control: it copied each
PreviewSurface `diffuseColor` into `emissiveColor`, zeroed diffuse color, set
metallic to 1, and cleared clearcoat, without editing the USDZ. This removes
diffuse and specular lighting from the comparison. At default/rest with the
same camera, 640×480 size, and RX 9070 XT, the four-pixel interior MAE against
Storm was 2.98 for CPU legacy and 2.87 for Vulkan raster, compared with 3.38
and 8.04 for the shaded captures. The close emissive match rules out missing
material assignments as the main cause. With Storm's skinned-normal
computation enabled, the four-pixel interior MAE changed to 5.71 for CPU and
4.45 for Vulkan raster. This narrows the normal contribution to the GPU gap;
the remaining difference is in the renderers' lit shading response. A second
review layer cleared the authored normals on all 59 meshes:
Storm stayed pixel-identical, while Vulkan's interior MAE fell from 8.04 to
6.02 and CPU's rose from 3.38 to 7.36. Forcing every normal to +X also left
Storm unchanged. BrainStem is fully skinned: all 59 meshes bind to one
`UsdSkel.Skeleton`. OpenUSD's `USDSKELIMAGING_ENABLE_NORMAL_COMPUTATIONS`
setting defaults to `false`, so Storm does not skin the authored normals in
its default capture. With that setting enabled, forcing the normals to +X
changed 9.1% of pixels (112 foreground RGB levels mean absolute difference);
with the default setting, the image was pixel-identical to both the authored
normals and cleared-normal layers. This explains the inert default Storm
override and distinguishes its default from LightUSD's normal evaluation.
The v26.11 and dev OpenUSD checkouts both expose this setting. For the batch
runner, pass `--enable-openusd-skinned-normals`. For the MCP server, add the
setting to an OpenUSD profile's `env` map, for example:

```json
{
  "dev": {
    "root": "/path/to/openusd/dev",
    "env": { "USDSKELIMAGING_ENABLE_NORMAL_COMPUTATIONS": "1" }
  }
}
```

With normal computations enabled, matching 640×480 OpenUSD `usdrecord` and
LightUSD captures with the same camera, default time, and camera light gave a
four-pixel interior MAE of 5.71 for CPU and 4.45 for Vulkan raster. Under the
default Storm normal setting, the comparable earlier values were 3.38 and
8.04. Enabling Storm's skinned normals improves the Vulkan match but worsens
the CPU match; the remaining error is still in the renderer shading paths.
The focused batch option completed all 36 BrainStem captures with no errors:
both OpenUSD builds' `usdrecord` and `usdview` images were pixel-identical at
each of the six sampled times, and all 24 OpenUSD manifests recorded the
normal-computation setting. These single-frame values are retained as history;
the fresh multi-time measurements below use the current renderer build.

A fresh matched-camera RX 9070 XT sweep rendered all six BrainStem sample times
with and without `USDSKELIMAGING_ENABLE_NORMAL_COMPUTATIONS=1` (72 captures,
zero failures). That control kept LightUSD CPU smooth in both modes. With
Storm's default normal policy, its four-pixel interior MAE averaged 8.57 for
CPU and 10.22 for Vulkan raster across the six poses.
Enabling Storm's skinned normals lowered those averages to 4.70 and 4.92. The
RGB images from `usdview` and `usdrecord` match exactly with the toggle enabled;
without it, they differ by at most one sRGB level in one pixel at two sampled
times. The current comparison confirms that the normal-policy toggle explains
much of the shading gap, while a smaller lighting/BRDF difference remains.
BrainStem has no image textures, so these captures provide no evidence of a
texture or UV-routing defect.

For an independent normal check, all 59 BrainStem meshes with authored normal
primvars were evaluated with OpenUSD `UsdSkel.SkinNormals` and
`UsdSkelSkinningQuery.ComputeSkinnedPoints` at the six batch samples. LightUSD's
CPU `shadingNormal` AOV matched the baked static stage: mean vector error was
below 0.00024 and the 95th percentile below 0.00043 at every sample. Foreground
masks matched exactly except for two pixels at the middle sample. This confirms
LightUSD's skinned-normal result against OpenUSD's direct skinning evaluation;
the remaining BrainStem color gap is in the renderers' lighting or material
response, not a skinning-normal defect.

The test-set configuration uses CPU `lightrt-bsdf` at path depth 1 for
BrainStem, matching Storm's direct-light comparison. It now also sets CPU
`smooth: false` when the OpenUSD skinned-normal option is off, because Storm's
default leaves BrainStem's authored normals unskinned. In the refreshed
474-capture sweep, CPU interior MAE against dev Storm was 2.23–2.30 across the
six sample times, down from 5.98–8.83 with smooth interpolation under the same
camera and lighting. The results are in
`/tmp/lightusd-usdassets-default-skinning-2026-11-27/usd-assets-test-set-results.json`.

When `--enable-openusd-skinned-normals` is selected, the runner switches CPU
back to `smooth: true` for BrainStem. A matched 36-capture RX 9070 XT run
completed without errors; CPU interior MAE was 3.21–3.80 and Vulkan raster
was 4.69–5.12 across the six samples. This mode makes Vulkan raster much
closer to Storm than the default-normal comparison, while the default capture
continues to expose Storm's unskinned-normal behavior. The run is recorded at
`/tmp/brainstem-skinned-dynamic-2026-11-27/usd-assets-test-set-results.json`.

A temporary review layer added `inputs:specular = 0` to BrainStem's 59
PreviewSurface shaders. A matched RX 9070 XT rerun with the same camera and
lighting produced pixel-identical Storm `usdrecord` and `usdview` images with
and without that layer; LightUSD CPU and Vulkan raster were also pixel-identical
between the two captures. OpenUSD's `previewSurface.glslfx` currently fixes
`specularAmount` to 1 and derives its dielectric response from `ior`, so this
extra scalar is not a useful specular-isolation control. Discard the earlier
83.7-level Storm-change result; it did not come from this isolated override.
The source USDZ was not modified.

A second review layer set `inputs:ior = 1.0` on all 59 shaders. Across the
Storm foreground, the override changed OpenUSD by 2.06 RGB levels on average
and Vulkan raster by 2.12; CPU `legacy` remained pixel-identical because that
mode evaluates a Lambertian direct-light response without a specular lobe.
CPU `lightrt-bsdf` did respond to the IOR change, but its Storm foreground MAE
was 6.31 before and 6.29 after, so this control does not explain the remaining
scene-wide gap. The source asset was not modified. This separates the CPU
legacy shading model from missing IOR parsing, while leaving the broader
normal and lighting response as the open BrainStem comparison.

An independent skinned-normal check on RiggedSimple compared the CPU
`shadingNormal` AOV against OpenUSD `UsdSkel.BakeSkinning` at times 1, 13.25,
25.5, 37.75, and 50 using the same camera. The test mirrored its authored
`primvars:normals` to the schema normals attribute for baking, then copied the
baked samples back to the primvar. All five frames had zero silhouette-mask
mismatch; mean vector error was at most 0.00000023 across 9,316–9,624 foreground
pixels. This confirms the CPU skinned-normal path for this asset; no renderer
change was indicated.

The same AOV check on RiggedFigure compared a fresh LightUSD CPU capture with
OpenUSD `UsdSkel.BakeSkinning` at default/rest. Their normals match exactly over
10,543 covered pixels. Across the six sampled poses, enabling OpenUSD skinned
normal computation lowers the LightUSD CPU and Vulkan-raster shaded-color MAE
to 6.59–7.17 and 4.99–5.57 sRGB levels, respectively. Thus the remaining
RiggedFigure shaded difference is not caused by LightUSD's skinned-normal
transform; no normal-skinning code change is indicated by this comparison.
At default/rest, CPU `lightrt-bsdf` MAE is 9.24 against Storm and 8.43 in its
interior. CPU legacy remains closer to Storm, so `lightrt-bsdf` does not improve
Storm parity for this scene.
The CPU and Vulkan-raster camera-light diagnostic passes on the RX 9070 XT: the
50% diffuse sample is 187–188 sRGB levels at near and far camera positions,
additive camera light agrees, and dielectric workflow highlights match. Its
transparent-metal check uses a fully metallic material and a 9×9 center
average; the earlier partly metallic single-pixel probe included diffuse energy and incorrectly treated
its attenuation as a specular regression. CPU and Vulkan raster retain the
specular response across opacity values. The separate CPU opacity probe
confirms that transparent mode attenuates diffuse response, while presence
mode attenuates both diffuse and metal response.
The Vulkan reference-camera-light PreviewSurface branch now applies the
projected-light `N·L` factor to its direct GGX specular term, matching the
OpenUSD [`previewSurface.glslfx`](https://github.com/PixarAnimationStudios/OpenUSD/blob/dev/pxr/usd/plugin/usdShaders/shaders/previewSurface.glslfx)
equation. A new dielectric probe rotates the
surface normal through 0°, 30°, and 60°: CPU/Vulkan center samples agree within
2 sRGB levels at 0° and exactly at 30° and 60°. Diffuse samples also agree
within 1–2 levels at each angle. This controlled check passes, while the
BrainStem scene comparison below still shows a broader material-shading
difference that needs separate diagnosis.
OpenUSD's defaults use this camera light too: `FrameRecorder` in `usdrecord`
enables it by default, and `usdview` defaults to camera light on with its dome
light off. `FrameRecorder` also sets scene ambient to 0.01; the LightUSD
`ambient` option should therefore remain at 0.01 for this comparison. A
zero-ambient recapture of BrainStem increased the CPU-to-Storm foreground MAE
from 4.33 to 9.85, confirming that zero is not a matched setup. The capture
manifest now records these effective OpenUSD lighting states; LightUSD's
`reference_camera_light` field describes only the explicit LightUSD option.
On matching controlled PreviewSurface probes, the pure diffuse
plane matched Storm at 187–188 sRGB levels and the faceted diffuse sphere's
interior differed by 1.5–2.1 levels. CesiumMan's Mesh uses the standard vertex
`primvars:normals` and has no authored `normals` schema attribute; OpenUSD
documents both forms as valid. The default comparison disables OpenUSD's
experimental skinned-normal computation and sets CPU `smooth: false`, matching
Storm's default behavior. A fresh 36-capture RX 9070 XT run across both
OpenUSD profiles and six sample times completed with zero failures; CPU MAE
against dev Storm was 8.17–8.85 sRGB levels and Vulkan raster was 9.45–10.25.

When `--enable-openusd-skinned-normals` is selected, OpenUSD skins authored
normals for the comparison. The runner now pairs that mode with CPU
`smooth: true` for CesiumMan and records the choice as
`openusd_skinned_normals` in the batch result. The matching 36-capture run also
completed without failures; CPU MAE fell to 5.47–5.94 levels and Vulkan raster
to 2.40–2.91 across the six sample times. The blue and green texture bands
remain visible and aligned in both LightUSD renderers. This confirms the
remaining difference was partly a comparison-setting mismatch, not a missing
texture or malformed USD normal primvar. See the [OpenUSD skinned-mesh normal
issue](https://github.com/PixarAnimationStudios/OpenUSD/issues/3406) and its
[normal authoring guidance](https://github.com/PixarAnimationStudios/OpenUSD/blob/dev/docs/user_guides/render_user_guide.rst#understanding-intrinsic-and-explicit-normals).
AnimatedTriangle and RiggedFigure are untextured; BoxAnimated's colored parts
remain consistent across the captures.
The source capture set and per-frame manifests remain in
`/tmp/texturing-followup-gpu` for review; this was a read-only render of the
USD assets.

## USD WG full-assets GPU review

Run these phases from the repository root on a host with Vulkan ray query,
HIP, and the headless OpenUSD profiles available. The batch requires NumPy and
Pillow. FFmpeg decodes the offline EXRs for the comparison images and metrics.
When using the canonical copy in lightusd-assets, set `LIGHTUSD_ROOT` to the
LightUSD checkout and `USD_ASSETS_ROOT` to its `usd-wg/assets` submodule. Set
`OPENUSD_RELEASE_ROOT` and `OPENUSD_DEV_ROOT` to the OpenUSD installations;
the full-assets runner also accepts `--openusd-release` and `--openusd-dev`.
Select a Vulkan ICD with `--vulkan-icd` only when the host requires one.

```sh
out=build_ninja/full-assets-compare
runner=tools/render_compare/capture_full_assets.py
python3 "$runner" --artifacts "$out" --phase preview --tier 1
python3 "$runner" --artifacts "$out" --phase preview --tier 2
python3 "$runner" --artifacts build_ninja/full-assets-preflight --phase offline --size 256 --samples 16
python3 "$runner" --artifacts "$out" --phase offline
python3 "$runner" --artifacts "$out" --phase cycles --blender /path/to/blender
python3 tools/render_compare/serve_viewer.py --assets-root "$USD_ASSETS_ROOT" "$out" --batch-only
```

Set `LD_LIBRARY_PATH` to your ROCm runtime location if needed. Each phase skips
completed captures at the requested settings. Use `--scene` to retry a single
root stage and `--replace` to regenerate a completed capture. Run one phase at
a time for each output root. The viewer groups references under `full_assets`,
and preview and path-traced captures have independent settings and tiles.

Tier 1 includes `SubdivisionSurfaces/Creases_SpinningPyramids.usda` at frame
24 with its authored camera. Tier 2 includes StandardShaderBall looks for
bubblegum, glass, gold, and plastic in Standard Surface and OpenPBR. The
runner reads the constant inputs from the asset checkout's
`StandardShaderBall/example_materials/*.mtlx` files and writes named USDA
shots under the artifact directory. For example, select
`--scene StandardShaderBall/gold_openpbr.usda`. Use `--replace` after changing
the source material. Cycles maps the example materials to Principled BSDF and
records approximations. The neutral core uses the selected OpenPBR network's
default base color and zero specular weight; for glass with zero base weight,
the transmission tint maps to the Principled base color.

The repository-owned [subsurface anisotropic MaterialX look](materials/shaderball-subsurface-anisotropic.mtlx)
and its [configuration](materials/shaderball-subsurface-anisotropic.json) add
`StandardShaderBall/lightusd_subsurface_anisotropic.usda`. Its amber shell
combines subsurface scattering with partial transmission so the internal bars
remain visible, and uses anisotropic specular roughness. The configuration also
generates an isotropic control from the same material. Both appear under the
anisotropic scene in the viewer; select the look on each tile to compare them.
Use `--scene StandardShaderBall/lightusd_subsurface_anisotropic.usda` and
`--scene StandardShaderBall/lightusd_subsurface_isotropic.usda` together with
each phase above to regenerate both. Cycles uses Principled BSDF's random-walk
subsurface and shared base tint, so the separate MaterialX transmission tint is
an approximation in that reference.

`--phase offline --backend vkr` requires hardware ray query. On the first
`lusdview` hardware run after a shader change, set
`LUSDVIEW_RT_ALLOW_COLD_COMPILE=1` to populate the device's pipeline cache.
Use
`--phase offline --backend vksw` to capture the full MaterialX compute-BVH
path separately. The first compute-BVH run may spend time compiling the
shader. The report records the reference capture used for each scene.

The offline captures share a pinhole camera. The ChessSet uses a closer crop and
a black camera backdrop while keeping the dome illumination. Its
depth-of-field images are a separate f/4 view. Offline EXRs retain scene-linear RGB and the viewer
PNGs use the same Reinhard tone curve followed by sRGB. The capture folder
contains the native logs and the Cycles scene. The ChessSet Cycles material
mapping reports Standard Surface inputs without a direct Principled equivalent.

The Cycles repro script accepts `LIGHTUSD_CYCLES_PREPARE_ONLY=1` to save the
configured blend without rendering. For manual invocations, pass the source
or wrapper path, USD camera path, asset checkout root, existing output
directory, square frame size, sample count, and focus distance after Blender's
`--` separator. A focus distance of zero selects the pinhole camera.

For other USD-WG files, run Blender in background with
`--python tools/render_compare/repro_usd_wg_cycles.py -- INPUT.usd OUTPUT.blend`.
This generic setup imports Preview Surface, retains authored cameras and lights,
and adds a camera or light if needed. Inspect the accompanying JSON notes:
MaterialX and unsupported USD features may require scene-specific work.
Generated blends are local artifacts. `probe_usd_wg_blender.py` can test every
USD file and record import failures, including non-renderable component layers.
Cycles uses standard HIP by default. Set `LIGHTUSD_CYCLES_HIPRT=1` to request
HIPRT. The comparison report calculates EXR differences for matching image sizes.
