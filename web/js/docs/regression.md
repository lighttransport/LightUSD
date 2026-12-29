# Web regression gate

Use `node tests/webgpu-mtlx-chrome.mjs --hardware --numeric-only` to isolate
WGSL value-kernel validation from renderer pipeline compilation. This uses a
blank same-origin page and includes blackbody branch/clamp/HDR checks,
color-correction operation ordering and alpha, compositing, and trianglewave.
It does not replace the full renderer/ShaderBall gate below.

`node tests/webgpu-mtlx-chrome.mjs --hardware --opacity-only` renders analytic
emissive cutouts at opacity 0, .25, .5 and 1, plus six transparent planes
crossing a dispatch boundary. It checks known Bernoulli expectations and exact
transparent/opaque endpoints on the physical path tracer. The test server
disables HMR so edits cannot reload a running validation page.

`node tests/webgpu-mtlx-chrome.mjs --hardware --frames-only` checks actual
normal-map orientation on standard, rotated and mirrored UVs. Every physical
pixel is compared to analytic linear emission, and raster capture pixels are
compared after the display transfer. Numeric checks include degenerate UVs.

`node tests/webgpu-mtlx-chrome.mjs --hardware --bump-only` checks six analytic
textured bump/height-to-normal scenes in physical and raster modes, including
rotated/mirrored UVs. The numeric gate checks constant/procedural heights and
height-to-normal scaling, transformed texcoords, encoding and degenerate UVs.

`--library-only` executes ten cases through the pinned stdlib/cmlib/pbrlib
definitions, including graph-expanded bump and glossiness, default geometry
bindings, and both artistic IOR outputs. It complements the direct emitters
tested by `--numeric-only`.

The fresh WebGPU MaterialX baseline has a focused Windows/Chrome hardware gate:
`node tests/webgpu-mtlx-chrome.mjs --hardware --shaderball --performance`.
Use `--authored-lights` with `--shaderball` for the authored RectLight path-tracing
smoke scene (materials remain diagnostic overrides). The focused harness also
checks real pinned MaterialX library graphs, resource includes/EXR decoding, and
seeded analytic transport scenes. See the status document for coverage limits.
Its pure Node graph/scene tests are included in the aggregate Node profile.
After rebuilding the core WASM binding, run
`node tests/webgpu-mtlx-usd-graph.mjs` for typed USD shading connections and
connected defaults; `--shaderball` also runs that fixture inside Chrome.
It covers color-space metadata and asset opinions on untyped overrides. The
ShaderBall gate requires source-layer provenance for every composed texture key.
Image tests cover bounded downsampling and mip-budget rejection; renderer options
`textureMaxDimension` and `textureMaxBytes` feed that path.
The graph suite also checks Standard Surface/OpenPBR spelling aliases and rejects
nonzero layered lobes that the approximate terminal cannot represent.
The optional `--authored-materials` ShaderBall flag loads every library file from
the pinned 1.39.5 catalog and
attempts strict translation of every composed Material prim, reporting explicit
per-material diagnostics for unsupported graphs without replacing render slots.
Mesh subset ranges are expanded to per-triangle material IDs and overlapping or
misaligned ranges are rejected before scene upload.
The current pinned ShaderBall corpus yields ten translated and ten WGSL-compiled
documents. Seven report missing MaterialX surface terminals. The 7,500² ground
EXR is decoded through the bounded downsample path; texture diagnostics remain
empty in the Chrome JSON.
The Chrome fixture additionally translates a native USD emission graph through
the pinned MaterialX definitions and checks every rendered pixel analytically.
See [implementation status and setup](webgpu-mtlx.md) for the pinned fixtures,
generated artifacts, measured coverage, and unfinished reference-rendering work.

Authored-render preflight note: oversized EXR maps are diagnosed from their
header before allocation and omitted from the partial authored-material render;
remaining maps use bounded downsampling.

The synthetic reference-image gate also covers the `hair` MaterialX scene;
Chrome hardware completed it at 32 spp alongside native copper/glass, SSS and
displacement scenes.

The same gate covers the `thin-film` scene, exercising the bounded RGB
interference Fresnel path in Chrome hardware.

It also covers the `subsurface` scene, exercising authored subsurface color and
weight closure mixing; this is not yet a random-walk BSSRDF reference. Its
authored radius also feeds the bounded scattering-lobe roughness.

The subsurface closure now uses a distinct bounded diffusion-profile evaluator
and cosine sampler; true random-walk BSSRDF transport remains future work.

The `normalmap` scene covers authored normal connections in both path and
realtime shader pipelines.

The `open-pbr-normal` scene covers the OpenPBR `geometry_normal` alias.

Graph assertions cover both `color3` and `vector3` normal-map inputs.

The `normalmap-image` fixture covers a packed raw-color image feeding the
normal-map node. The graph/packing check passes in Node; its focused spectral
Chrome run is currently isolated from the default matrix because it stalls
before reporting a sample.

The `ops` fixture covers rotate, remap, conditional, extraction, and typed
combine nodes in a single compiled surface graph.

The `ops-advanced` fixture covers vector conversion/swizzle, separate, power,
dot/cross, and equality-selection nodes.

The `layered` fixture covers an Oren–Nayar BSDF layered over an anisotropic VDF
interior in the compiled scene path.

The `edf` fixture covers a uniform EDF connected to a surface terminal and
emission-only realtime rendering.

The `native-film` fixture covers thin-film controls on a direct dielectric BSDF.
Chrome verification is pending for its native-film pipeline compile.
Compiler coverage also checks thin-film propagation on a direct conductor BSDF.

The displacement fixture uses two levels of linear refinement before baking;
this is still not Catmull-Clark subdivision or adaptive tessellation.
The bake also smooths normals across matching material/UV vertices while
retaining seam boundaries.

The `opacity` scene covers realtime opacity discard/scaling behavior.

Its shader assertion also guards opacity scaling on direct-light contributions.
The compute-preview realtime branch is covered by the same generated shader
source and opacity fixture.
The physical preview source also asserts stochastic alpha continuation for
partial opacity.

The normal-map fixture also covers authored-normal use in the realtime raster
lighting path.

The `thin-walled` fixture also compiles the realtime environment-refraction
approximation.


The `bump` scene covers scalar `bump3` height-to-normal fallback in both
pipelines; it does not claim texture-aware finite-difference conformance.

For expensive focused scenes, `--reference-samples=N` bounds the reference-image
loop for diagnostics; the default and pre-merge matrix remain 32 spp.
Focused diagnostics also accept `--reference-mode=path-physical` to separate
image-resource failures from spectral transport; the default remains
`path-spectral`. `--reference-mode=realtime` runs one raster frame and enables
the image-backed normal-map fixture without requiring linear path capture.

The Chrome resource check now verifies bounded downsampling and rejection for
oversized regular raster images, matching the existing EXR budget coverage.

The authored ShaderBall gate reuses the already-loaded authored scene for its
diagnostics; hardware Chrome now completes seven compiled authored slots and
51,008 triangles without a duplicate asset decode.
Realtime loads compile the physical pipeline lazily; the gate therefore checks
the authored raster path without waiting on unused path-tracing compilation.
Material replacement follows the same demand-driven pipeline path, preventing
concurrent physical shader builds during interactive edits.
Scene-load mode changes are also covered: realtime image scenes no longer wait
on a physical pipeline inherited from the previous scene.
The graph suite validates supported MaterialX unit annotations and rejects
unknown unit names; the `ops` realtime fixture exercises the updated compiler.
Path shader generation also checks that image sampling receives a nonzero UV
footprint estimate for mip selection; exact ray differentials remain future
work.
The image-backed path reference gate is opt-in with
`--include-image-path`; its current physical transport case does not converge
within the bounded browser harness and remains under investigation.
Diagnostic runs may override its workload with `--reference-width` and
`--reference-height`; the default reference resolution remains 192x128.
Normal-map transport applies a geometric-hemisphere correction before BSDF
sampling; realtime image coverage remains the browser regression for this path.

The synthetic hardware matrix also covers the `coat` dielectric-lobe path.

It also covers the `sheen`/`fuzz` diffuse-sheen fallback path.

The sheen fixture also exercises authored `sheen_roughness` propagation.

The `thin-walled` scene covers Standard Surface thin-walled glossy transmission
and verifies the physical transport path without a medium-stack mutation.

The `transmission-depth` scene covers bounded Beer-Lambert attenuation from
authored transmission depth/scatter controls, including the spectral pipeline.

The targeted `generalized-schlick` Chrome run covers authored color-at-normal,
color-at-grazing and exponent transport controls.

The `open-pbr-weight` scene covers OpenPBR `base_weight` propagation into the
compiled base-color contribution.

It also covers OpenPBR `specular_weight` scaling of the terminal microfacet
contribution. Graph assertions cover the diffuse-roughness aliases.

Transport assertions also cover matching the weighted specular sampling/PDF
probability.

The OpenPBR weighted fixture also covers authored `specular_color` tinting.

The `open-pbr-film` scene covers bounded OpenPBR thin-film weight, thickness,
and IOR propagation.
## Testing an isolated core WASM build

The Node profile includes `tests/core-c-dispatch.test.mjs`: object-ID generation
retirement, stale/wrong-class calls, explicit disposal, argument validation,
numeric/Unicode JSON fidelity, and malformed validation options. Run it on both
wasm32 and memory64 after changing the C dispatch or post-JS wrapper.

`tests/core-tydra-feature.test.mjs` checks a scene whose source fits a 1 MiB
limit but whose generated spheres exceed it. A failed full render load must
return an error, release the staged scene and allow a retry with more memory.
`tests/core-c-dispatch.test.mjs` also checks mesh-only loading, which defers
the geometry budget check until the caller requests a view.

`tests/core-mesh-budget-cache.test.mjs` compares scoped memory headroom to a
fresh Stage scan after limit changes, asset updates, retained USDC export and
forced heap growth. It also checks that owned mesh points survive growth.
Run on both pointer widths; `LIGHTUSD_MODULE` can select an isolated
module without replacing generated app files.

`tests/core-binding-copy-contracts.test.mjs` exercises raw C callers on both
pointer widths. It checks UTF-8 node-path size queries, untouched undersized
destinations, scene strings' separate truncation/NUL convention, invalid
handles/indices, and consistent streaming asset names across relative paths
and slash styles. It needs no external fixtures or combined module.

To exercise an isolated measurement build without replacing generated app
files, run from `web/js` (use an absolute module path):

```sh
LIGHTUSD_MODULE="$PWD/../build_ninja/core-artifacts/lightusd.js" \
  NODE_OPTIONS="--loader $PWD/tests/core-module-override.mjs" \
  node tests/run-regression.mjs --profile node
```

For memory64, set `LIGHTUSD_WASM64=1` and select `lightusd_64.js` from its
build directory. The override always loads the matching `.wasm`, even if a
test supplies `locateFile` for the application's normal artifacts. This is a
Node-only testing helper, not a production loader or a substitute for the
browser/physics gates below.

The combined WASM product and its typed compatibility adapter have been removed.
Core regressions load only `lightusd[_64].js` and independent feature modules.
`core-c-dispatch.test.mjs`, `core-allocation-failure.test.mjs`,
`core-usda-composition.test.mjs`, and `core-flatten-behavior-parity.test.mjs`
cover the maintained ownership, composition, flatten, and failure contracts.
Legacy comparison suites require separately built `lightusd_legacy[_64].js`
and run only under the explicit `--profile legacy` option; default CI does not
build or run legacy. The checked migration maps retain historical API mappings.

## Complete gate

All web/WASM regression procedures live under `web/js`. The canonical gate is
`npm test`; it runs the assertion-based Node/WASM suites, the physics-only
MuJoCo binding smoke test, the USD Physics simulation, every pinned MuJoCo
Menagerie model through MJCF → USD → MJCF, the `urdf.html` renderer, and the
real OffscreenCanvas/Web Worker renderer. The regular UI path uses five
representative models; the CLI closure and Worker path cover every discovered
primary Menagerie model.

## Setup

```bash
# From the repository root: explicit network/setup step.
scripts/verify.sh prepare --profile web
```

The dataset is stored in the ignored root cache at
`.cache/lightusd-verification/menagerie`. Set `MUJOCO_MENAGERIE` or
`MENAGERIE_DIR` to use another checkout. The setup script detaches the checkout
at `tests/fixtures/mujoco-menagerie.lock`; a moving branch is never used by the
regression gate.

Build both WASM modules before browser tests or after changing C++/WASM
bindings:

```bash
bash ../demo/scripts/prepare-local-lightusd.sh
```

This configures `web/build_ninja` for the core product and `web/build_ninja/mcp`
for the MCP server module, then writes the generated artifacts under
`web/js/src/lightusd/`.

The suites load the generated modules from `web/js/src/lightusd/`, so a build
that writes elsewhere (for example a CMake cache with
`LIGHTUSD_WASM_OUTPUT_DIRECTORY` pointing at its own `artifacts/` directory)
leaves stale modules behind and the parity suites fail against the old glue
instead of the current source. After such a build, copy the generated
`lightusd.*`, `lightusd_64.*` and the
`lightusd_{exr,validator,geometry,raytrace,tydra,mcp}[_64].*` feature modules into
`web/js/src/lightusd/`, or re-run the preparation script above.

The memory64 modules require Node 23 or newer
(`This emscripten-generated code requires node v23.0.0`); run the suite with a
newer `node` on PATH when the wasm64 rows are selected.

MuJoCo physics-only tests use the prepared cache when run through
`scripts/verify.sh`. Direct runs should set `MUJOCO_WASM_DIR`, or set
`MUJOCO_PHYSICS_JS` and `MUJOCO_PHYSICS_WASM` explicitly.

For a focused update and smoke test:

```bash
scripts/verify.sh prepare --target mujoco-wasm
scripts/verify.sh test --target mujoco-wasm
```

## Commands

```bash
node tests/run-regression.mjs --profile full --software
npm run test:node              # deterministic Node/WASM suites
npm run test:physics           # fixture simulation + Menagerie CLI closure
npm run test:browser           # conversion prerequisite + both browser paths
npm run test:quick             # alias for the Node/WASM profile
```

For focused debugging, the original scripts remain available, for example:

```bash
node tests/regression-usdzconvert-material-dedup.mjs
./run-mjcf-roundtrip.sh --all --closure
node tests/screenshot-urdf-batch.mjs --all --sw
node tests/screenshot-offscreen-batch.mjs --all --sw \
  --converted-dir .regression/mjcf-roundtrip
```

`tests/test-usdzconvert.js` checks STORE archive header consistency, directory
bounds, duplicate names, overlapping entries, and archive comments containing
ZIP signatures. Valid nonzero-offset input views retain borrowed entry data.
The conversion suites exercise USDA/USDC roots with core
WASM; repeat them with `LIGHTUSD_WASM64=1` after rebuilding memory64 modules.
`tests/udim-bake.test.mjs` covers atlas pixels/precision, tile and memory caps,
direct layer edits, clipping, geometry/file animation, skins, blendshapes,
subdivision, variants, instances, and streaming. Run it with
`LIGHTUSD_UDIM_COMBINED=1` as well as the default core selection on each
pointer width. `LIGHTUSD_UDIM_GLUE` selects an isolated artifact; setting
`LIGHTUSD_NATIVE_USDZCONVERT` includes native output/sidecar checks.
`tests/core-converter-orchestration.test.mjs` checks the public core folder and
streaming conversion paths: composition, variants, source-layer texture anchors,
animated asset paths, material/mesh optimization, ZIP sinks, missing dependencies,
input limits, texture-free defaults, and embedded assets with the legacy repack
shortcut disabled. `tests/core-converter-materials.test.mjs` and
`tests/core-converter-geometry.test.mjs` exercise the configured native export API
without high-level orchestration. All three honor `LIGHTUSD_WASM64=1`.
See [UDIM baking](udim-baking.md) for API controls and source requirements.

The full runner writes temporary output under `web/js/.regression`. Successful
runs remove it; use `--keep-output` to retain screenshots, converted USD/MJCF,
per-model summaries, and the aggregate `summary.json`.
Default output directories use unique temporary names so concurrent runs remain
isolated even when their containers report the same process ID.

`npm run test:browser` is independently runnable: if the Menagerie conversion
summary is absent or incomplete, it first creates the full MJCF/USD/MJCF
conversion output needed by both browser harnesses.

## Browser modes

Hardware runs should use Xvfb so Chrome remains off-screen while ANGLE/Vulkan
uses the GPU. The aggregate runner wraps each browser phase in `xvfb-run` when
it is available:

```bash
npm test
```

The browser runners automatically fall back to headless SwiftShader when the
GPU/X11 prerequisites are unavailable. Use `--software` on
`tests/run-regression.mjs` to force the fallback or `--hardware` to request the
GPU path explicitly.

Lucia Code browser smoke uses an ephemeral localhost port by default to avoid
collisions between concurrent runs. Set `LUCIA_SMOKE_PORT` to a specific port
when a CI environment requires fixed routing; the harness parses Vite's
advertised URL and reports child-process startup diagnostics on failure.

The regular browser check loads each MJCF into `urdf.html`, converts it to USD,
and verifies both visible views. The OffscreenCanvas check uploads the converted
USD to `offscreengl.html`, verifies the Worker message protocol and mesh count,
captures the canvas itself, and rejects blank renders and page errors. Both
browser runners accept `LIGHTUSD_VITE_TIMEOUT_MS` to override the cold Vite
startup budget; the default is 120 seconds for clean CI workspaces.

## Pass criteria

- Every selected Node/WASM test exits zero.
- The physics-only MuJoCo module compiles a spatial tendon and returns a
  center-of-mass Jacobian distinct from the body-origin Jacobian.
- The physics fixture extracts its Physics/MuJoCo annotations and completes the
  MuJoCo simulation.
- Every discovered primary Menagerie MJCF has a successful forward conversion,
  return conversion, and closure count match. The structural sweep uses small
  placeholder OBJ meshes in the return leg; use `run-mjcf-roundtrip.sh --real-meshes`
  to exercise full mesh return/export.
- The regular browser smoke models load without page errors and produce
  nonblank split-view output.
- The OffscreenCanvas Worker loads every converted model without worker errors
  and produces nonblank canvas output.
- Generated assets stay outside Git-tracked paths.

## CTest integration and WASM threading

The same aggregate runner is registered as `wasm-regression-full` when CMake
browser regression tests are enabled:

```bash
ctest --test-dir ../build_ninja -R wasm-regression-full --output-on-failure
```

The default web build is deliberately non-threaded. `LIGHTUSD_ENABLE_THREAD`
must be `OFF`, and generated compile commands must contain no `-pthread`,
`PTHREAD`, or `LIGHTUSD_ENABLE_THREAD` define. `std::shared_ptr` remains valid here because
it provides ownership/lifetime semantics; it does not enable parallel
execution. The core WASM build uses `shared_ptr::use_count()` ownership
checks because `shared_ptr::unique()` is unavailable in the active C++20
standard library.

### Full lusdchecker WASM validation

`tests/core-checker.test.mjs` exercises the shared native/WASM checker engine:
strict and AOUSD profiles, missing coverage, run-local JSON definitions,
coherent time samples, dependency variants, stored packages, baselines, SARIF,
asset-store aliases and resolver settings across WASM heaps, and counted/heap-view
input contracts. It runs in the Node profile on wasm32
and memory64. When `LUSDCHECKER_PATH` (default `../../build_ninja/lusdchecker`)
is available, it compares complete reports with the native executable.

`tests/texture-loading-manager.test.mjs` checks that resetting an in-flight
texture load isolates the next session. `tests/core-texture-bindings.test.mjs`
also verifies deferred archive release, including callback failures with other
decoders still active, and prevents stale texture bindings. The
`tests/demo-resource-disposal.test.mjs` fixture checks disposal of scene-owned
textures, materials, geometry, and skeleton resources shared by meshes.
`tests/mesh-batching.test.mjs` checks batched world transforms under transformed
ancestors and roots, including singular root scales and subsequent root motion.

`tests/validation-browser.test.mjs` exercises **both** `web/js/validation.html`
and `web/demo/validation.html`, including strict profile controls, missing
coverage, supplied dependencies, and narrow-screen layout. It runs in the
browser profile and accepts `LIGHTUSD_MODULE` to test an isolated build:

```sh
LIGHTUSD_MODULE="$PWD/../build_ninja/checker/artifacts/lightusd.js" \
  NODE_OPTIONS="--loader $PWD/tests/core-module-override.mjs" \
  node tests/core-checker.test.mjs
LIGHTUSD_MODULE="$PWD/../build_ninja/checker/artifacts/lightusd.js" \
  node tests/validation-browser.test.mjs
```

Append `--production` to the browser test command to build and verify both
static bundles. `PUPPETEER_EXECUTABLE_PATH` selects an installed Chrome.

See [the checker API guide](../../../tools/lusdchecker/README.md#javascript--wasm)
for build options and the browser API. Legacy validation parity remains covered
separately by `core-validation-parity.test.mjs`.
## Independent core feature modules

Build `lightusd_core_distribution` to produce the main core module plus geometry,
raytrace, validator, EXR and Tydra, for each required pointer width. These are separate
WASM heaps. Feature consumers use `await module.loadFeature(name)` and call the
returned object. See [the packaging documentation](../../npm/README.md) for the
API migration and custom module locations.

`tests/core-features.test.mjs` runs the same contract in Node and a Node Worker.
Run with `LIGHTUSD_WASM64=1` for memory64.
`tests/core-features-browser.test.mjs` checks both widths in Chrome's main thread
and module Workers. Both are registered in the regression runner. Coverage
includes all ABI metadata mismatches, failed-load retry, promise deduplication,
independent heaps, core-to-feature array transfers, subdivision, simplification,
ray hits, validation, EXR encoding/decoding and the Tydra-owned render API. No external models are needed.

## USD-WG corpus parsing

Prepare the pinned corpus with `scripts/prepare-usd-assets.sh` from the repository
root. After preparing the WASM artifacts, run from `web/js`:

```sh
USD_WG_ASSETS_DIR="$PWD/../../.cache/lightusd-verification/usd-assets" \
  LIGHTUSD_SKIP_WASM_PREPARE=1 npm run test:corpus -- --wasm32
USD_WG_ASSETS_DIR="$PWD/../../.cache/lightusd-verification/usd-assets" \
  LIGHTUSD_SKIP_WASM_PREPARE=1 npm run test:corpus -- --wasm64
```

The runner uses `LayerDocument.load` with the default core module and
`loadAsLayerFromBinary` with the legacy module. It parses individual layers
without composition or rendering. The core document API enforces its 512 MiB
input/resident limit. `--max-fail 0`, supplied by the npm command, fails on any
rejected input; a missing loader API is an error. The pinned corpus currently
contains 280 USD-family files.

### Scene nodes and PreviewSurface texture transforms

`core-node-batch.test.mjs` compares batched and individual node copies and
checks memory limits and scope cleanup. `core-preview-uv-transform.test.mjs`
checks the PreviewSurface output bridge and texture cache for authored
UsdTransform2d scale, translation and rotation, including two materials
sharing one image with different transforms.

### Scene adapter geometry and material deduplication

`core-adapter-dedup.test.mjs` checks that exact duplicate unskinned geometry is
shared and distinct geometry remains separate, while cached material conversion
preserves material values and per-mesh records. Geometry sharing is opt-in:
its typed arrays are writable and must be treated as immutable by callers. The
asset browser keeps geometry and material deduplication off, and the test also
checks independent geometry ownership with its default settings. The optional
local `assets-browser-optimization.mjs` browser check compares a frozen textured
CarbonFrameBike viewport with scoped copying and material caching on and off.

### Online viewer rendering

#### Public USD-WG asset regression

The [public asset test](../tests/online-viewer-public-assets.mjs) runs the
Online USD Viewer in its OffscreenCanvas worker. It replaces scenes in the
same tab and checks rendered geometry, texture records on textured models,
animation clips on the bike, and nonuniform viewport pixels. The curated
`full_assets` set covers CarbonFrameBike, OpenChessSet, UsdCookie,
ElephantWithMonochord, and StandardShaderBall. ShaderBall covers the default
scene and all four MaterialX looks (bubblegum, glass, gold, plastic) with
both `standard_surface` and `OpenPBRSurface`. The test selects the authored
variants, verifies the corresponding local `.mtlx` responses, and checks
that the rendered ShaderBall surface uses the converted material. It frames
the surface and requires distinct captures for the four looks within each
shader model. These checks exercise viewer integration and preview shading.

Use a local [lightusd-assets checkout](https://github.com/lighttransport/lightusd-assets)
with its [USD-WG submodule](https://github.com/usd-wg/assets) initialized.
Set `LIGHTUSD_ASSETS_ROOT` to the top of that checkout. The test starts its
own loopback Vite server and uses its local asset route for the models and
dependencies. Machine-specific paths and browser configuration belong in the
ignored repository-root `.local/host-info.md`.

Run from the LightUSD repository root after installing the web dependencies
and preparing the WASM artifacts:

```sh
git -C "$LIGHTUSD_ASSETS_ROOT" submodule update --init usd-wg/assets
scripts/xctest.sh node web/js/tests/online-viewer-public-assets.mjs
XCTEST_GPU=1 scripts/xctest.sh node web/js/tests/online-viewer-public-assets.mjs --hardware
```

Export `LIGHTUSD_ASSETS_ROOT` before running the commands. The default uses
SwiftShader. On Linux, `--hardware` requests ANGLE/Vulkan in headless Chrome
and fails if the worker reports a software WebGL renderer. Linux needs the
GPU render device visible to the test process and a working Vulkan driver.
Check `vulkaninfo --summary` in the same execution environment. A restricted
container may need GPU device passthrough. Xvfb isolates the test from the
desktop while ANGLE uses the hardware render device. See
[headless hardware browser setup](headless-hw-browser.md) for driver details.
Set `PUPPETEER_EXECUTABLE_PATH` to use an installed Chrome or Chromium.
Set `LIGHTUSD_REGRESSION_OUT` to save PNG captures and JSON timings. Timings
are diagnostic and have no fixed pass threshold.

#### Focused viewer tests

The Node profile covers hierarchy pruning, point-instance batching, transform
caching, and disposal. For browser checks, start the demo Vite server with
`LIGHTUSD_ASSETS_ROOT` pointing at a prepared lightusd-assets checkout, then
run from `web/js` under `scripts/xctest.sh`:

```sh
../../scripts/xctest.sh node tests/online-viewer-progress.mjs
../../scripts/xctest.sh node tests/online-viewer-cancel.mjs
../../scripts/xctest.sh node tests/online-viewer-animation-cancel.mjs
../../scripts/xctest.sh node tests/online-viewer-render-idle.mjs
../../scripts/xctest.sh node tests/online-viewer-optimization.mjs
../../scripts/xctest.sh node tests/online-viewer-bounds-performance.mjs
../../scripts/xctest.sh node tests/online-viewer-clip-transforms.mjs
../../scripts/xctest.sh node tests/online-viewer-inspector.mjs
../../scripts/xctest.sh node tests/online-viewer-export.mjs
../../scripts/xctest.sh node tests/online-viewer-diagnostics.mjs
../../scripts/xctest.sh node tests/online-viewer-camera.mjs
../../scripts/xctest.sh node tests/online-viewer-variants.mjs
../../scripts/xctest.sh node tests/online-viewer-worker.mjs
../../scripts/xctest.sh node tests/online-viewer-benchmark.mjs
../../scripts/xctest.sh node tests/online-viewer-worker-benchmark.mjs
```

The optimization test compares rendered pixels, scene counts, draw calls, and
load time with optimization enabled and disabled for the bike, chess, and a
skinned scene. Set `VIEWER_OPT_ASSETS` to a comma-separated list of USD-WG
asset paths to run a subset. The bounds and clip-transform tests compare
animation results and report the work performed. Timings depend on the machine
and are diagnostic only.

`VIEWER_BENCH_ASSETS` selects comma-separated USD-WG paths. The frame benchmark
uses the compatibility renderer to measure WebGL submission and GPU time
directly. The worker responsiveness benchmark compares first-frame timing in
both rendering modes. `VIEWER_BENCH_CHROME_ARGS`
accepts a JSON array of additional Chromium flags for controlled experiments.
`VIEWER_BENCH_BATCH=1` enables multi-draw in the benchmark.
Set `VIEWER_MEASURE_GPU=1` on the optimization comparison to report optional
GPU timer-query and CPU submission measurements for both configurations.
Set `VIEWER_COMPARE_BATCH_ONLY=1` to compare the multi-draw switch while
holding the other viewer optimizations constant.
The worker responsiveness benchmark also samples Linux browser-process-tree
RSS; shared pages may be counted more than once, so it is an estimate.
Do not interpret SwiftShader results as hardware GPU frame times.

### Scene adapter heap ownership

`core-skinning-rest-bind.test.mjs` verifies that an authored rest pose which
differs from the bind pose deforms a skinned mesh correctly, including a
transformed skeleton parent.

`core-adapter-animation-heap.test.mjs` checks skeletal animation values across
successive scene loads. RenderStream's descriptors refer to its Tydra WASM
heap, which is separate from the core module heap. The asset-browser smoke test
also supports `LIGHTUSD_ASSETS_EXTENDED=1` to switch between textured USDZ,
skeletal USDZ, and referenced USD stages against a prepared local server.

### Composed-load dependency failures

A core RenderStream composed load fails when an external reference or payload
cannot load, including blocked parent-relative paths and missing assets after
an attached store is detached. It must clear prior render geometry and retain
the typed composition issue report. A successful empty/partial scene is not an
acceptable result for these cases. The USDA composition, C dispatch and loading
parity suites assert this contract; legacy parse-only loads may still succeed.
Incremental dependency discovery belongs to the flatten-session workflow.

### Core converter image regressions

`npm run test:core-image-convert` exercises the counted image bridge: owned result
buffers, invalid inputs and memory limits, scanline PNG fallback for a decoded
image larger than its working budget, uint16 PNG preservation/resizing, linear
and sRGB resize controls, optional EXR decoding/encoding and HDR tonemapping,
channel packing, and global size/quality fitting.

`npm run test:core-converter-textures` exercises ordinary folder and streaming
package conversion with USDA and USDC roots. It checks image format remapping,
root asset opinions, global fitting, and collision-safe archive filenames. Both
are included in the Node regression profile. Set `LIGHTUSD_WASM64=1` to exercise
the independently rebuilt memory64 distribution.

Native `core_lusdzconvert_images` checks ordinary uint16 texture resize and JPEG
conversion/remapping. This complements UDIM atlas precision tests, which do not
exercise the ordinary texture processing path.

`npm run test:core-xatlas` verifies the counted optional geometry API, normalized
charting at tiny/large finite scales, source-vertex mapping, UV triangles,
options, owned buffers, and the real Lucia worker handler. It is part of the
Node profile. `npm run test:core-generated-colors` covers generated-shape constant
and indexed uniform colors, opacity, welding at color discontinuities, and
Three.js attributes/material flags.

`npm run test:standalone-core-demos -- --production` checks the built `web/js/dist`
exports, validator Worker, Lucia startup and bundled xatlas Worker. Both Vite
projects share the runtime feature JS/WASM copy helper, including the core MCP
module for Lucia. Without `--production`, `npm run test:standalone-core-demos` starts a private Vite server and headless
Chromium. It checks USDA/USDC/USDZ downloads from the core export demo and the
independent validator Worker, including compatibility with an old backend URL.
`npm run test:lucia:browser` checks the full core editor workflow, including UDIM,
sculpting, geometry nodes, persistence and the 131,072-triangle performance scene.
The browser fixtures use valid USDA metadata/prim separators; their import
assertions must fail on a bad source instead of accidentally reusing the previous
scene.

`npm run test:core-physics-cli` checks the core USD-to-MJCF command against loose
USDA and nested USDZ inputs, including intermediate transforms and mirrored
winding in body-local OBJ geometry. Physics extraction remains independent of
render-only UV failures. The `physics` profile runs the core-backed `phys-sim`
robot-arm test with the configured MuJoCo physics-only module.

The standalone production smoke includes the MaterialX GL inspector on the core
loader, structured parameter edits, material implementation changes, live
OpenPBR uniform edits and shader compilation. `core-texture-bindings.test.mjs`
checks delayed texture completion across material clones/replacements and color
transform installation on the custom OpenPBR shader.

`npm run test:progress` now exercises the core adapter rather than the removed
native legacy constructor. The Node profile also includes
`core-loader-progress.test.mjs`: completion, AbortSignal (including timer-driven
cancellation without a progress callback), memory limits, concurrent loads,
callback exceptions and native cleanup. Optional external progress-CLI assets
may skip; its three generated scenes must all pass.

The MaterialX GL, WebGPU and debug inspectors are production Vite entries.
Run `npm run test:core-materialx-demos-browser` for the WebGPU/debug pair, or build
with `npm run build` and run
`node tests/core-materialx-demos.test.mjs --production` against the bundled pages.
This gate supplies a generated textured USDZ and HDR environment, checks metadata
and Z-up conversion, renders both physical/OpenPBR TSL modes, and requires a live
GPU device with no browser errors. Linux forces SwiftShader for Vulkan, ANGLE
and WebGPU together; forcing only a WebGL SwiftShader backend can leave Chromium
without a compatible WebGPU swapchain backing. On headless Linux hosts with no
GPU device this gate is environment-blocked: Chrome with the Vulkan SwiftShader
flags creates only a WebGL1 context (three.js r185 requires WebGL2, so the
debug page throws `Error creating WebGL context`), while flag combinations that
do provide WebGL2 expose no `navigator.gpu` adapter at all. Verified with
`--use-angle=vulkan --use-vulkan=swiftshader --use-webgpu-adapter=swiftshader`
versus `--use-angle=swiftshader`; `core-features-browser.test.mjs` still runs
in both widths on such hosts. See
[Chromium's SwiftShader configuration](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/docs/gpu/swiftshader.md).
The browser profile includes this gate and the standalone export/validation/GL
inspector gate before any optional Menagerie assets.

`core-render-inspector.test.mjs` runs with either WASM width
(`LIGHTUSD_WASM64=1` selects memory64 and needs Node 23+). It checks nested roots,
same-name texture collisions, named/cached/streamed root anchoring, byte-view
inputs, owned image data and malformed native/source-name records.
`core-image-texture.test.mjs` covers RGB expansion, 16-bit integer normalization,
Float16/Float32 HDR pixels and texture storage ownership.

The core streaming preview has its own pixel/resource regression:
`npm run test:core-streaming-demo-browser`. Add `-- --production` after building
the Vite distribution to test the bundled page. Both standard and incremental
paths exercise loose USDA, nested USDZ image resolution, transformed bounds,
non-uniform normal matrices, and native/GL resource cleanup. The browser profile
runs this check automatically.
