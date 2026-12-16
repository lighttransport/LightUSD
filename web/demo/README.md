# LightUSD Web Demos

Interactive browser demos for USD loading, MaterialX, hair/fur, skinning, animation,
physics simulation, composition, export, and more.

## Quick Start

```bash
# Production build (local core WASM)
npm install
npm run prepare:openchess
npm run build
npx vite preview          # or serve dist/ with any static server

# Development server
npm install
npm run prepare:openchess
npm run dev               # builds local WASM + starts Vite dev server
```

## Requirements

| Mode | Tools |
|------|-------|
| **Production and development** | Node.js 18+, npm, CMake, Ninja, Emscripten (`emcmake`) |

## Development Path

The dev server (`npm run dev`) builds LightUSD WASM from source using the
local Emscripten toolchain, then serves the demo from the local source tree.
The production build uses the same core module and keeps the deprecated
combined module for explicit compatibility demos.

```bash
# One-time: verify Emscripten + CMake
emcmake --version && cmake --version && ninja --version

# Install JS dependencies
npm install

# Start dev server (incrementally builds WASM, then starts Vite)
npm run dev

# Or run the prepare step manually if you already built WASM
npm run prepare:local-lightusd
vite --mode development
```

Large optional hair fixtures are generated separately. Run
`npm run check:optional-assets` when validating those fixtures; they are not
required to build the site.

### OpenChessSet MaterialX showcase

The full OpenChessSet asset is deliberately not committed. Prepare the pinned
CC BY 4.0 usd-wg asset before building the demo:

```bash
# Preferred local setup: repository-root usd-assets -> usd-wg/assets checkout
npm run prepare:openchess
USD_ASSETS_DIR=/path/to/usd-wg/assets npm run prepare:openchess
# Use -- --force to refresh an already prepared copy.
```

The preparation script first uses `USD_ASSETS_DIR`/`USD_WG_ASSETS_DIR`, then
the repository-root `usd-assets` symlink when present. If none is available it
performs a pinned sparse checkout.

The showcase defaults to lightweight WebGL2 raster rendering. It also exposes
LightRT CPU/WASM progressive path tracing and, when supported by the browser,
WebGPU raster and compute path tracing. Raster subsurface scattering is an
explicit approximation; the tracing modes are intended for slower reference
comparison. WebGL2 raster includes an optional screen-space depth-of-field pass
with orbit-target autofocus, click-to-focus USD primitive picking, manual focus,
focal-length, f-stop, maximum-blur, and resolution controls. The bundled Goegap HDRI is the default environment and
background. Lighting/background strength, blur, rotation, exposure, output
transform, and tone mapping are interactive; a lightweight ACES 2.0-style
display approximation is the default (with legacy ACES, AgX, and other curves
available for comparison).

### Hair and fur showcase

`hair-fur.html` renders USD `BasisCurves` as batched camera-facing ribbons in
WebGL2. Its lightweight Chiang/Principled Hair approximation provides R, TT,
and TRT lobes, absorption, IOR, and cuticle controls sourced from MaterialX
`ND_chiang_hair_bsdf`. Weighted blended transparency avoids sorting individual
strands. The default sample is generated in Blender 5.2.1 and contains
side-by-side `wStraight` and `wWavy` forms inspired by Cem Yuksel's public hair
models: 10,000 strands, 360,000 control points, and a 4.36 MiB USDC. Blender
exports Hair Curves natively. Since its MaterialX exporter reports Principled
Hair as unsupported, the generator installs a deterministic Chiang Hair export
hook before the final USDC conversion:

```bash
BLENDER=/path/to/blender npm run generate:blender-hair
npm run test:hair-demo
```

The smaller procedural fixture remains reproducible with
`npm run generate:hair-demo`. The demo also generates adjustable furball and
wind-animated grass scenes at runtime.

Implementation references: the MaterialX PBR specification's Chiang Hair BSDF,
NVIDIA's real-time hair course (camera-facing ribbon geometry), and McGuire and
Bavoil's *Weighted Blended Order-Independent Transparency* (JCGT 2013).

### MetaHuman WebGL2 showcase

`metahuman.html` is a WebGL2-only local-export viewer for the output from
`tools/ue-metahuman-usd`. Select **Open Export Folder** and choose the folder
containing `MetaHuman_Hero.usda`, or select **Open MetaHuman USDZ** for a
self-contained package. The demo resolves sibling head/body USD layers without
uploading or committing the character. Create a package that preserves those
composition arcs with `tools/ue-metahuman-usd/package-usdz.sh`. It uses the shared
UsdSkel GPU skinning and generic USD blendshape animation paths, MaterialX /
OpenPBR skin with a bounded wrapped-diffusion SSS approximation, and the
weighted-transparent R/TT/TRT groom ribbon renderer. The public
`assets/metahuman-fixture` is a deliberately tiny proxy used for browser QA,
not a MetaHuman asset.

DNA/RigLogic deformation and Unreal PhysicsAsset simulation are reported as
deferred. The original MetaHuman remains outside the repository; for the
offline Ada export, fitted face DNA requires the opt-in UE cloud auto-rigging
step described by the exporter documentation.

### How it works

1. `prepare-local-lightusd.sh` configures two CMake builds:
   - `web/build_ninja/` — core WASM (`lightusd.wasm` + `lightusd.js`)
   - `web/build_ninja/` — core WASM (`lightusd.wasm` + `lightusd.js`)
2. Build artifacts are copied to `web/js/src/lightusd/`
3. Vite serves JS modules from `web/js/src/lightusd/` via the `lightusd` alias
4. Hot-reload is available for JS changes; WASM changes require re-running
   `npm run prepare:local-lightusd`

### Bootstrap scripts

Pre-configured CMake bootstrap scripts in `web/`:

| Script | Description |
|--------|-------------|
| `bootstrap-linux-ninja.sh` | Legacy WASM only (fastest) |
| `bootstrap-linux-core-only.sh` | Core WASM only |
| `bootstrap-linux-demodev.sh` | Both legacy + core, dev-optimized |
| `bootstrap-linux-release.sh` | Release build (optimized) |
| `bootstrap-linux-debug.sh` | Debug build with assertions |
| `bootstrap-linux-wasm64.sh` | 64-bit WASM build |
| `bootstrap-macos-wasm64.sh` | macOS 64-bit WASM |

```bash
# Example: full dev build with both backends
bash web/bootstrap-linux-demodev.sh
```

## Production Path

The production build uses the pre-built `lightusd` npm package (no Emscripten
toolchain needed).

```bash
# Install everything
npm install

# Build to dist/
npm run build

# Preview the build locally
npm run preview

# Deploy: serve dist/ with any static file server
```

### npm dependencies

| Package | Purpose |
|---------|---------|
| `lightusd` | Pre-built WASM + JS loader (production) |
| `three` | 3D rendering (MeshPhysicalMaterial, etc.) |
| `lil-gui` | GUI controls (sliders, color pickers) |
| `@lighttransport/mujoco-wasm` | MuJoCo physics WASM |
| `fzstd` | Zstd decompression for compressed WASM |

### Production build notes

- WASM files are emitted to `dist/assets/` with content hashes
- The `lightusd` package is excluded from Vite's dependency pre-bundling
  (`optimizeDeps.exclude`) to ensure correct WASM path resolution
- COOP/COEP headers (`Cross-Origin-Opener-Policy: same-origin`,
  `Cross-Origin-Embedder-Policy: require-corp`) are required for
  `SharedArrayBuffer` support (used by WASM threading)
- `?backend=core` selects the core rendering backend (if available in build)

## QA Testing

```bash
# Automated smoke test of all 22 demo pages
node scripts/test-all-demos.mjs

# With xvfb (headless server)
xvfb-run -a node scripts/test-all-demos.mjs

# Custom Chrome path or timeout
CHROME_PATH=/opt/chrome/chrome TEST_TIMEOUT=60000 \
  node scripts/test-all-demos.mjs
```

The test script:
- Starts a Vite dev server
- Opens each demo page in headless Chrome
- Captures console errors and warnings
- Takes a screenshot for visual inspection
- Saves results to `dist/qa-report.json`
- Exits with code 1 if any page fails

## Demo Asset Info

UsdCookie.usdz : Each asset has a license declared in the readme, typically
CC0 or something highly permissive.

Images are resized to 1024×1024.

## USD Assets Browser

The interactive USD Assets Browser (`usd-assets.html`) lists verified renderable USD
stages from [lightusd-assets](https://github.com/lighttransport/lightusd-assets)
and its [usd-wg/assets](https://github.com/usd-wg/assets) submodule. It uses
LightUSD's HTTP composition and Three.js WebGL2. Each stage links to its source
and, where available, the nearest README and license; asset licenses differ.
Some USD features and individual assets may not yet render correctly.

The checked-in catalog records both Git revisions so GitHub Pages fetches the
same files through the GitHub Contents API. GitHub rate limits apply. Local
Vite development can serve an existing checkout instead (the server confines
requests to the checkout):

```bash
export LIGHTUSD_ASSETS_ROOT=/path/to/lightusd-assets
cd web/demo
npm run generate:assets-catalog  # after updating either checkout
npm run audit:assets-catalog     # compose and check each stage locally
npm run check:assets-catalog
npm run dev
```

The submodule must be initialized at the revision recorded in the asset repo.
Regenerate and commit the catalog when updating the published revisions; local
uncommitted files are intentionally excluded. The renderability audit uses the
same LightUSD composition and scene conversion as the browser and keeps stages
with nonempty meshes, point clouds, or curves. Unsupported, empty, failed, and
timed-out stages are omitted; this is a geometry check, not a guarantee of
correct materials or appearance. The audit pins both source revisions and must
be regenerated when the catalog changes. Without `LIGHTUSD_ASSETS_ROOT`,
the development browser uses the same GitHub sources as the deployed demo.
The browser also accepts local USD files or a folder with dependencies.
Time-sampled scenes expose a play/pause control and scrubber; simultaneous
scene tracks play together. Loading shows transfer and conversion progress,
then reports download, composition (including dependency fetching), conversion,
scene-building, interactive-ready time, and deferred texture completion time.
Material records and identical unskinned geometry are deduplicated without
merging animated objects; textures continue loading after the scene appears.

To smoke-test local loading and composition in headless Chromium, start the
Vite server above, then run from `web/js`:

```bash
../../scripts/xctest.sh node tests/assets-browser-smoke.mjs http://127.0.0.1:5173/usd-assets.html
```

For a production bundle served by `vite preview`, set
`LIGHTUSD_ASSETS_MOCK_ROOT` to the same checkout when running the test to mock
GitHub Contents API and raw-content responses with local files.

To compare the optimized and unoptimized CarbonFrameBike paths in the local
browser, run `../../scripts/xctest.sh node tests/assets-browser-optimization.mjs`
from `web/js`. It waits for textures, freezes the same pose, compares viewport
pixels, and reports both timings. It needs the local asset server above.

### Batch preview generation

A Puppeteer-based batch runner in `../batch-runner/generate-previews.js`
renders preview images for all assets:

```bash
cd ../batch-runner
npm install
xvfb-run -a node generate-previews.js --output ./previews --timeout 180000
```

Camera positions and clear colors are controlled by
`../batch-runner/usd-assets-settings.json`. Resolution defaults to 1280×720.

## Online USD Viewer

`usd-viewer.html` accepts USD/USDA/USDC/USDZ files, folder uploads, and direct
HTTP URLs. Folder uploads preserve relative asset paths and prefer `root.*`,
`default.*`, `scene.*`, or `main.*` as the root. Each load is capped at 200 MiB
of unique USD and asset bytes across layers, references, payloads, and textures.

References compose first. Deferred payloads are exposed through a button, and
the material selector can rebuild the current scene with automatic,
UsdPreviewSurface, or MaterialX/OpenPBR shading. Animation clips expose a
small playback timeline. GitHub-hosted files are rewritten to the GitHub
Contents API, which works from GitHub Pages without a proxy; unauthenticated
GitHub API usage is still subject to rate limits. Other remote hosts must allow
CORS, and 403/429 responses are reported in the viewer.

## Demo List

| # | Demo | Key Feature |
|---|------|-------------|
| 1 | MaterialX OpenChess Rendering | WebGL/WebGPU raster and LightRT/WebGPU path tracing |
| 2 | MaterialX Node Graph | OpenPBR node graph inspector |
| 3 | MaterialX MeshPhysicalMaterial | USD → Three.js material conversion |
| 4 | USDLux Lighting | UsdLight / DomeLight rendering |
| 5 | Skinning | Skeletal animation binding |
| 6 | Node Xform + SkelAnimation | Combined transform + skeletal animation |
| 7 | USD Physics | Physics scene viewer |
| 8 | Asset Resolver Textures | HTTP texture resolution |
| 9 | USD Composition | Sublayer/reference composition |
| 10 | USD Export | USDA/USDC/USDZ export |
| 11 | USD Assets Browser | 263-asset catalog browser |
| 12 | USD Physics + MuJoCo | MuJoCo WASM physics simulation |
| 13 | Material Editor | Live PBR parameter editing |
| 14 | Animation Timeline | Timeline scrubber + speed control |
| 15 | USD Inspector | Prim hierarchy + metadata tree |
| 16 | Composition Layer Viz | Composition arc stack diagram |
| 17 | Streaming Loading Viz | WASM heap + HTTP fetch waterfall |
| 18 | Viewer Toolkit | Shading modes + exposure + toggles |
| 19 | Animation Blending | Per-clip weight crossfade |
| 20 | Procedural USD Builder | JSON → USD scene builder |
| 21 | USDZ Packager | Export with bundle visualization |
| 22 | USD Diff | Side-by-side comparison |
| 23 | Backend Comparison | Legacy vs core rendering comparison |
| 24 | Online USD Viewer | File/folder upload, deferred payloads, materials, and animation |

### USD validation

Open `validation.html` for the same validation UI as `web/js/validation.html`.
It shares the worker and full core-WASM lusdchecker API, including strict and
AOUSD profiles, dependency folders, custom JSON definitions, coverage reporting,
and JSON/SARIF downloads. See [the checker API guide](../../tools/lusdchecker/README.md#javascript--wasm).

### GitHub Pages

The Pages site contains the USD viewer, assets browser, OpenChessSet,
validation, and the Menagerie physics demo. Other demos remain in the source
and normal development build. OpenChess and the assets browser retrieve the
pinned USD Working Group and LightUSD root assets through the GitHub Contents API; referenced layers and textures use GitHub raw content to avoid exhausting the API quota.
### MuJoCo Menagerie

Run `npm run dev` in `web/demo` and open `physics-menagerie.html`. The npm dev and build
commands prepare the full MuJoCo runtime and stage it in `public/mujoco/`.
`npm run prepare:mujoco` performs that step on its own. The first source build
requires Git, Emscripten, CMake, Ninja, and network access. Later runs reuse a
cache under `web/build_ninja/mujoco/`. Set `MUJOCO_WASM_DIST` to a compatible
distribution containing `mujoco.js` and `mujoco.wasm` to use an existing build.

The catalog uses pinned Menagerie metadata. The viewer downloads only the
selected model's assets from GitHub. Physics opens with the bundled Simple Arm,
which uses primitive geometry and needs no Menagerie model downloads. The viewer
offers play/pause, reset, orbit, IK for Simple Arm and Panda, and Move base for models with a supported
root. Move base pauses playback. A fixed base stays at its new anchor during
playback, while gravity still acts on its movable joints. Gravity and the
ground plane start enabled. Physics prefers the ground
and gravity settings in the model's `scene.xml` when it provides a ground
surface for that model. Otherwise it uses the model's ground or adds a plane
at Z = 0. Changing the ground resets the simulation. Conversion uses two views and offers MJCF to USD and USD to MJCF with
downloads. The asset folder picker supplies sidecars for local MJCF files.
The Physics toolbar's **Collision meshes** toggle shows rigid colliders and
the live flex edges used by cloth and soft bodies.
Sensor previews keep their full clip range. The main viewport draws compact
sensor guides and fits the model independently of those guides.
In Physics mode, select a sensor site or camera from **Sensor**, then choose
**Translate sensor** or **Rotate sensor** and drag the gizmo. Editing pauses
playback and updates the sensor in the current simulation. A manually edited
tracking camera becomes body-mounted until reset. **Reset** restores the
authored sensor poses and camera modes.

For models such as MS Human 700, open **Tendon actuation** below the viewer.
Filter by actuator or tendon name, then select an actuator to highlight its
route and see tendon length and actuator force. Set the excitation and run
the simulation to see the muscle respond. Reset restores the initial controls.
The bundled **Muscle Arm** preset opens on a close-up and automatically
alternates between flexion and extension. The red flexor and blue extensor
thicken according to their MuJoCo activation, shown beside the elbow angle.
Use **Flex**, **Extend**, or **Relax** to take over, or use **Auto cycle** to
resume the demonstration. The actuator panel still offers individual excitation
controls.

Select **Pinned Cloth** in Physics mode, then press **Play simulation** to
watch the free edge fall under gravity while the seven pinned vertices stay
fixed. **Wind along X** sets the air speed and direction. Drag the cloth
directly to pull it, or drag the background to orbit. Grabbing a paused
cloth starts playback. **Reset** restores the flat sheet and keeps the wind
setting. The preset is bundled with the demo.

Select **Soft Block** to drop a tetrahedral block onto the ground. Grab its
surface to pull it, release to let it fall, and reset to put it back in its
starting pose.

To regenerate the catalog after updating the Menagerie lock, run
`node scripts/generate-menagerie-catalog.mjs` from `web/demo`.

Run the focused regression from the repository root with
`scripts/xctest.sh node web/js/tests/menagerie-browser.test.mjs`. Set
`MENAGERIE_MOCK_ROOT` to the pinned checkout for offline model downloads or
`MENAGERIE_TEST_URL` to the demo directory of a running production server.
Pass `--sensors` to check framing and sensor gizmos on Agility Cassie and
Berkeley Humanoid.

`web/site/build-pages.sh` uses the same MuJoCo preparation command and stages
the built demos in `web/site/dist/` for hosting under a project subpath.

`.github/workflows/static.yml` deploys only on `pages-v*` tag pushes or manual
`workflow_dispatch`, not on branch pushes. Configure Pages to use GitHub
Actions and allow the selected tag/ref in the `github-pages` environment's
deployment protection rules. Create and push a deployment tag only after the
repository's required push approval and audit; Pages tags are separate from
release tags. A manual run deploys the selected ref and is subject to the same
environment rules.

For an offline browser smoke test, serve `web/site/dist` at a project subpath
and run `web/js/tests/pages-smoke.mjs` with `PAGES_TEST_URL`,
`LIGHTUSD_ASSETS_MOCK_ROOT`, and `MENAGERIE_MOCK_ROOT` pointing to the URL and
pinned local checkouts. The test intercepts GitHub requests; it checks Pages
navigation, OpenChess loading, conversion, and simulation controls.

Pages builds cache exact-match LightUSD and MuJoCo JS/WASM products separately,
and cache Bun downloads. A default-branch workflow warms the caches so a
`pages-v*` deployment can restore them; a cache miss builds from source. The
keys include source/build inputs, the pinned MuJoCo revision, the Emscripten
version, and the runner platform. Missing LightUSD products force a rebuild.
The build still runs Vite for every deployment. GitHub may evict caches or
restrict access by ref, so a cache is an optimization rather than a dependency.

### WebGPU USD Viewer (experimental)

Run `npm ci` and `npm run dev` in `web/demo`, then open
`webgpu-viewer.html` on localhost. The viewer starts with the USD-WG
[StandardShaderBall](https://github.com/usd-wg/assets/tree/main/full_assets/StandardShaderBall)
and its OpenPBR plastic look. Use the scene and material selectors to try
the gold, glass, and bubblegum looks and edit their inputs. Open a single
USD file, select sidecar files or a folder, or provide an HTTP(S) asset URL.
The default scene and the MaterialX 1.39.5 library are fetched at pinned
revisions. The demo uses the existing local asset server when configured.

Raster and LightRT use the repository's WGSL MaterialX evaluator. LightRT
builds its triangle hierarchy in WASM and runs traversal and progressive
shading on WebGPU. Opaque looks use its fast path preview, while media and
transmissive looks request the split transport pipeline. MuTracer uses the
pinned `@meimu/mutracer` 0.4.0 package and translates supported graphs into
MuTracer materials, with progressive JNLM denoising enabled. Both paths
currently cover a bounded, tested MaterialX
subset; this demo does not claim complete 1.39.5 node or closure parity across
the renderers. Scene diagnostics report unresolved graphs and textures.
Displacement uses the shared geometry bake. Standalone volume graphs, UDIM
textures, and arbitrary closure graphs still need support in the MuTracer
adapter. Raster uses approximate direct lighting and refraction. The physical
LightRT path for transmissive looks is experimental: the glass ShaderBall
render completed on Linux hardware after about three minutes of cold shader
compilation. The viewer reports that wait while compilation runs. The opaque
StandardShaderBall preview is hardware-validated on both Linux and Windows.
The page requires WebGPU and a secure context.

Run the browser smoke test from the repository root with a production
demo serving `webgpu-viewer.html` on loopback. Set `CHROME_PATH` to use
the installed Chrome and `LIGHTUSD_WEBGPU_URL` to the served URL.

```sh
XCTEST_GPU=1 scripts/xctest.sh node web/js/tests/webgpu-viewer-chrome.mjs --hardware
```

The test captures GPU pixels from all three modes and checks that material
edits change the image. Set `LIGHTUSD_USD_WG_REPO` and
`LIGHTUSD_MATERIALX_REPO` to local Git checkouts to serve the pinned fixtures
through the harness. For Windows Chrome, use the
[loopback SSH procedure](../docs/remote-browser-profiling.md) and set
`LIGHTUSD_CHROME_CDP` to the forwarded DevTools URL. Blender 5.3 Cycles
references use the [full asset capture scripts](../../tools/render_compare/README.md).
Set `LIGHTUSD_CYCLES_DEVICE=CPU` for CPU reference rendering.

### SimReady Physics

Open `simready-physics.html` from the demo index. The catalog reads the
[NVIDIA SimReady dataset](https://huggingface.co/datasets/nvidia/simready-assets)
and the [SimReady Central preview manifest](https://huggingface.co/spaces/nvidia/simready-central)
at runtime. The demo downloads the selected lightweight USD and its collider
companion. LightUSD WASM composes the selected preview.

Choose **Box** for a MuJoCo drop test or **Dishwasher** to pose hinges and
sliders. **Show colliders** overlays the authored collider geometry. The
MuJoCo preview uses a ground plane and convex colliders. Joint sliders pose the
model within published ranges. Both controls depend on the selected asset’s
published physics data.

After preparing the demo WASM and installing the JS test dependencies, run
`scripts/xctest.sh node web/js/tests/simready-physics-browser.test.mjs` from the
repository root. Add `--live` to exercise the public assets or `--production`
to test a previously built demo.

The viewer selects the published web texture variant and loads tier-one KTX2
maps after drawing the geometry. The studio environment lights textured
UsdPreviewSurface materials and transmissive MaterialX glass.
