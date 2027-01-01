# lusdview

An interactive USD viewer example for lightusd, rendering with **OpenGL 3.3**,
**Vulkan** and native **Metal** on macOS behind a common backend interface. It loads a USD file
(`.usd/.usda/.usdc/.usdz`), converts it with the Tydra `RenderScene` API and
displays it with an ImGui docking UI.

Authored stereo pairs can be captured natively side by side from GL or Vulkan:

```sh
./build_ninja/lusdview --headless --backend vk --frames 1 --stereo \
  --camera Left --size 640x480 --screenshot stereo.ppm scene.usda
```

In a window, `--stereo` composes both authored eyes into the live viewport at
display resolution. The same compositor works with the legacy and core loaders.

The companion tool supplies the same workflow for external tracing modes
(`--size` is the per-eye resolution):

```sh
python3 examples/lusdview/render-stereo.py \
  --lusdview ./build_ninja/lusdview --core --size 640x480 \
  --output stereo.ppm scene.usda
```

Authored camera shutters can likewise drive deterministic raster motion exports:

```sh
./build_ninja/lusdview --core --backend vk --camera Shot --time 24 \
  --pt-motion-segments 8 scene.usda
```

When paused, native GL/Vulkan raster evaluates one midpoint shutter pose per
frame and holds the completed linear-light average. `--no-raster-motion` keeps
the selected timeline pose unchanged for external sampling or debugging. The
companion tool performs the same schedule in separate viewer processes:

```sh
python3 examples/lusdview/render-motion.py \
  --lusdview ./build_ninja/lusdview --core --backend vk --camera Shot \
  --time 24 --segments 8 --size 1280x720 --output motion.ppm scene.usda
```

## Features

- **USD composition with optional lazy payloads** — `.usd/.usda/.usdc` files are composed
  on load (subLayers / references / payload / inherits / variants / specializes,
  LIVRPS order). Payloads load by default so the initial scene is complete. With
  `--defer-payloads`, the scene opens showing non-payload content and the **Payloads**
  panel lists deferred payloads with per-prim **Load** buttons (plus
  **File ▸ Load All Payloads**); loading recomposes asynchronously on the worker
  thread. Headless/`--frames` runs load payloads eagerly so screenshots are
  complete. `--load-payloads` explicitly selects the default eager behavior;
  `--no-composition` loads the root layer only (legacy fast path, also used for
  `.usdz` archives for now). `--defer-references` extends the same lazy machinery
  to `references` arcs (the **Payloads** panel's **Arc** column shows
  `payload`/`reference`); it is **opt-in only and non-standard** — USD assumes
  references always resolve, so most scene content stays unloaded until you
  request it. Deferred references load on demand exactly like payloads (one
  whitelist drives both: loading a prim resolves its payloads and references).

- **Animation playback (Timeline panel)** — a **Timeline** panel docked along the
  bottom of the viewport plays time-sampled scenes. It reads `startTimeCode` /
  `endTimeCode` / `timeCodesPerSecond` from the stage and offers **Play/Pause**,
  **Stop** (reset to start), a frame **scrubber**, **Loop** and **Speed**. The
  viewer owns the playback clock; each new time re-evaluates the scene
  **asynchronously** (Tydra at `env.timecode`) on the worker thread and the
  request is **coalesced** (only one re-eval in flight — playback runs as fast as
  conversion sustains and never blocks the UI). Re-evaluation skips texture decode
  (`load_texture_assets=false`) and reuses the initial load's materials/textures,
  so only geometry/transforms are rebuilt. This animates **time-sampled
  transforms** (`xformOp` timeSamples), **deforming meshes** (time-sampled
  `points`), **value clips**, and **skeletal + blendshape animation**.
  Skinning (`skinning.cc`) runs on the **GPU by default** (`--skinning
  auto|cpu|gpu`): the rest mesh is uploaded once with per-vertex joint
  indices/weights, and each posed frame the viewer computes the skinning
  matrices (`inverse(bind)·posedWorld`, joint poses from the animation /
  blendshape weights from the stage's `SkelAnimation`, which Tydra does not
  emit), uploads them as an RGBA32F **bone-matrix texture**, and the vertex
  shader does linear-blend skinning. **Blendshapes** are applied in the **GPU
  vertex shader** too (before skinning): each target's primary + in-between
  samples become sparse per-vertex "channels", and a weight change uploads only a
  tiny per-channel coefficient array — no VBO re-upload. Deltas are stored
  half-precision; the shader skips the wide fetch for inactive channels (facial
  rigs: only a handful of 64+ targets active per frame). With displacement the
  morph + skin also run in the **GPU-tessellation** vertex stage, so deformed
  meshes tessellate the posed surface. The ray-tracing backends keep a CPU morph
  (baked into the traced geometry). **Animated node transforms** (a moving SkelRoot /
  parent Xform) are posed on the GPU path too: the affected mesh world matrices
  are re-evaluated from the stage each frame (`BuildXformNodeFromStage`, no
  geometry re-pack). The **CPU** path (`SkinPointsLBS`, full re-pose + upload) is
  the fallback, used when the renderer lacks GPU skinning or for the
  **ray-tracing** technique (whose BLAS needs baked vertices). For a static frame
  at a specific time (e.g. a headless screenshot), use `--time CODE` (alias
  `--frame`), which bakes the posed geometry too.

- **Dockable Unity-like layout** (Dear ImGui docking branch):
  - **Hierarchy** browser — the Stage prim tree (name + type), with an optional
    RenderScene-node view. The selected prim path is shown at the top, and
    double-clicking a hierarchy item frames that prim/subtree in the viewport.
    Selected paths are also shown as clickable breadcrumbs so you can jump back
    to ancestor prims quickly.
  - **Inspector** — a 2-column table of the selected prim's properties/values
    (via `tydra::GetPropertyNames` / `GetProperty`).
  - **Camera** — live eye/target/yaw/pitch/distance readout, preset view
    buttons, bookmark save/load controls, and interactive navigation tuning.
  - **Viewport** — the 3D scene rendered to an offscreen target and shown as an
    `ImGui::Image`.
  - **Stats** — fps, mesh/triangle/material/texture counts, scene bounds, and a
    list of anything skipped (UDIM/undecoded textures, empty meshes).
  - **Search boxes** in the Hierarchy (filters prims by name/type/path, keeping
    matches' ancestors and auto-expanding), the Inspector (filters properties by
    name/value), and the Stage metadata panel (filters by key/value).
- **Maya-style navigation & selection** (only when the viewport is hovered):
  - **Persistent layout** — docking plus native window position/size are saved
    to `imgui.ini` and restored on the next run. A clean 4K first run starts at
    2560×1600; `--size` and configured `window_size` remain explicit overrides.
  - `Alt + LMB` orbit, `Alt + MMB` pan, `Alt + RMB` / **mouse wheel** dolly.
  - `W` / `S` moves both camera eye and orbit pivot forward/backward for
    right-handed mouse navigation; `Up` / `Down` are aliases and `Shift`
    increases the step.
  - `V` cycles shaded, wireframe-only, and wireframe-with-shading views.
    Wireframe is depth tested by default so hidden edges are occluded; `X`
    toggles x-ray mode to draw every edge through surfaces.
  - `N` cycles the master navigation sensitivity through `0.25x`, `0.5x`,
    `1x`, and `1.5x`; the Camera panel also accepts a precise numeric scale.
    Orbit and dolly use a calmer, Maya-like per-pixel response.
  - **Navigation HUD** — an in-viewport cheatsheet/status overlay is shown by
    default and can be toggled with `F1`.
  - **Click or drag to pick** — a plain left click or drag selects the nearest
    prim under the cursor (world-space ray vs. per-mesh AABB then
    ray/triangle, with alpha-cutout rejection), updating the hierarchy
    highlight, inspector and selection bbox. A merged static batch resolves to
    the individual prim under the cursor, not the batch's representative path.
  - **Marquee (multi-prim) selection** — **`Shift` + left-drag** selects every
    prim *visible* inside the rectangle (the marquee is sampled with the same
    exact per-pixel picker, so occluded prims behind the surface are not
    selected). The Selection panel lists every selected prim; the highlight
    outlines each of them (up to 96 prims / 200k line vertices are outlined,
    the list always holds them all).
  - **Multi-selection in the Hierarchy** — `Ctrl`+click toggles a prim in the
    selection; the right-click menu offers **Select group (descendants)** to
    select every renderable prim under a group prim, and **Select parent prim**
    to focus the containing group. The focused prim (first item) drives the
    inspector, `F` framing (which frames the union of a multi-selection) and the
    gizmo; the rest are highlighted together.
  - **Hierarchy sync** — viewport or MCP selection auto-expands and scrolls the
    hierarchy to the focused prim when possible.
  - **Selection stepping** — `[` / `]` move to the previous/next visible
    renderable selection, making scene review faster without clicking.
  - **Selection history** — `Alt+Left` / `Alt+Right` move backward and forward
    through previously focused prims.
  - `F` frames (fits) the **selected** mesh (falls back to the whole scene);
    `A` frames the whole scene.
  - **Preset views** — `0` home, `5` isometric, `1 / Shift+1` front/back,
    `3 / Shift+3` right/left, `7 / Shift+7` top/bottom.
  - **Camera bookmarks** — `Ctrl+1..3` recall a saved view and
    `Ctrl+Shift+1..3` save the current camera/selection to a bookmark slot.
  - **Safe quit shortcuts** — `Ctrl+Q` exits immediately; Escape must be
    pressed twice within 600 ms, so a single Escape cannot close the viewer.
  - **Hide family** (Maya 2016+): `H` toggle-hide the selection, `Ctrl+H` hide,
    `Shift+H` show, `Alt+H` isolate (hide everything else). **View ▸ Unhide all**
    restores. Visibility is viewer-side (raster paths; the RT path traces all
    meshes) and is not written back to the USD `visibility` attribute.
  - **Selection overlay controls** — `Shift+K` cycles off, bounds only,
    depth-tested wireframe, and X-ray wireframe. `K` quickly hides or restores
    the last visible mode without clearing the selection. X-ray deliberately
    shows hidden edges for topology debugging.
- **Skeleton (UsdSkel) display** — the joint hierarchy is drawn as world-space
  bone line segments (parent→child) plus a small cross per joint, as an **X-ray
  overlay** (depth-test disabled, so bones stay visible through solid geometry).
  Joint bind poses are placed by the skinned mesh's world matrix (so bones align
  with the mesh even across an up-axis conversion). Toggle from **View ▸ Skeleton**.
- **Material textures** on both raster backends: base color, metal/rough,
  normal, emissive, and separate scalar opacity masks. Opacity honors selected
  channels, scale/bias, UV transforms and UV sets; ordinary and UDIM masks are
  supported. Varying `primvars:displayOpacity` modulates raster and RT output.
- **Native Ptex materials** — rectangular, bounded atlases preserve texture-
  local face IDs and intrinsic face UVs. Base color, metal/rough, normal,
  emissive, opacity, occlusion, specular color, and coat weight/color/roughness
  are sampled on OpenGL, Vulkan raster, Vulkan ray-query, and CUDA/HIP paths;
  displacement is baked once into the traced/raster geometry. Atlas residency
  is capped by the configured GPU budget, with representative-face fallback
  and render-report counters for downsampling, truncation, and degradation.
- OpenPBR surface lobes (transmission, subsurface, sheen/fuzz, anisotropy,
  thin-film and dispersion) are preserved in the canonical material record and
  evaluated by the real-time preview backends. Volume output is preserved and
  evaluated through a homogeneous realtime fallback, with the same packed
  material values available to raster and ray-tracing paths.
- **Live OpenPBR material editor** — the dedicated dock panel follows the
  selected mesh, exposes constant base/specular/transmission/subsurface/coat/
  fuzz/film/emission/opacity inputs, and rerenders on every adjustment. Vulkan,
  CUDA, and HIP update material buffers without rebuilding geometry or BVHs;
  texture- and nodegraph-connected controls are disabled and identified. The
  material combo also exposes dual-authored PreviewSurface/OpenPBR materials;
  **Use constant OpenPBR** creates a session-local, connection-free OpenPBR
  preview for parameter studies such as the StandardShaderBall neutral shell.
  Overrides do not modify the source USD.
- **Authored USD lighting** on both raster backends: up to 16 supported direct
  lights are evaluated in stage order with diffuse/specular multipliers,
  shaping cones, and per-mesh `collection:lightLink` masks, alongside
  DomeLight IBL. DistantLight and finite sphere/point, rect, disk, and cylinder
  records share the same packed GL/Vulkan interface; finite area shapes use
  deterministic eight-point rectangle/disk/cylinder samples in raster and
  stochastic samples in RT. GeometryLight targets are resolved to emissive
  triangle ranges in the software-BVH path, IES profiles are parsed and packed
  into the shared light record, and PortalLight uses deterministic rectangular
  opening samples. Raster GeometryLight uses eight area-stratified samples from
  its resolved emissive mesh and reports unresolved sources. Vulkan RT
  scenes carrying these extended payloads use the hardware shader when
  available, with compute-BVH as the capability fallback. Native Points/Curves currently receive all packed direct lights
  because their light-link carrier mapping has not landed yet.
- **UsdGeomPoints and curves (`--core`)** — Points plus BasisCurves,
  HermiteCurves, and NurbsCurves retain evaluated widths, displayColor,
  displayOpacity, material binding, purpose, animation time, and transforms.
  OpenGL and Vulkan raster draw world-sized camera-facing point discs and
  tessellated curve ribbons; Vulkan ray query and CUDA/HIP trace width-aware
  solid octahedron/tube proxies. Under a bounded `--max-tris` RT profile,
  legacy carriers use compact analytic splats (`max-tris / 8` samples) instead
  of materializing all triangle proxies. Viewport click-picking for these carriers
  remains a roadmap item; mesh picking is unchanged.
- **Moving Points and curves (`--cuda --moving-curves`)**: Points and BasisCurves
  with time samples follow the timeline as balls and round tubes, for instance a
  PDB trajectory (`doc/usdpdb.md`). They share one BVH that is rebuilt on the GPU
  for every pose (`moving_curves.hh`, LightRT `lightrt_c_cuda_curves_*.h`).
  Camera rays of the preview modes run as small programs of their own, with the
  same image, 1.4 (with a mesh behind) to 3.3 times faster at 1M segments
  (`LUSDVIEW_CUDA_PRIMARY=0`: off).
  On NVIDIA GPUs with linear swept spheres (RTX 50, Linux) Vulkan traces those rays
  and the shadow rays of up to 4 lights in hardware: 1M segments with one light at
  1080p took 78 instead of 490 ms on a shared RTX 5060 Ti
  (`LUSDVIEW_CUDA_SWEPT_SPHERES=0`: off). Ambient occlusion, soft shadow and rays
  through transparent surfaces stay on CUDA, which builds its tree only for them.
  Scenes without textures, material graphs, splats and volumes shade in a smaller
  build of the preview program (`LUSDVIEW_CUDA_LEAN=0`: off), which takes half the GPU
  time or less.
  GPU memory, traced in hardware: about 75 bytes per segment when nothing moves and
  130 when it does, 8 more per point if colours vary and 4 for each primvar of values,
  and 56 per pixel with one light, 36 more for each other light. 50M still segments
  with values took 4.6 GB with everything else at the highest, while loading. The tree
  of CUDA's own rays takes about 130 bytes per segment more to build.
  Limits: colours stay those of the load time; curves with `normals` (cartoon
  helices and strands) need a new scene build for each pose, as do poses far
  outside the first one; raster views and the other ray tracers still show the
  pose of the load time; not in MSVC builds.
- **Streamlines and other curves with values (`--cuda --curve-color-by PRIMVAR`)**:
  colours Points and round BasisCurves by a primvar (`speed` or `primvars:speed`; a
  number or a vector's length, per point, curve or prim) through a colormap at the
  hit (`--curve-range MIN,MAX`, `--curve-colormap viridis|plasma|turbo|coolwarm|gray`).
  `--curve-clip MIN,MAX` shows only the parts within a range of `--curve-clip-by`,
  another primvar if need be: colour by speed, clip by time. `--curve-trail LENGTH`
  shows the last stretch up to the time code. Curves are cut where the value crosses
  the limit, with round ends. All of this is also under View > Curve values, and takes
  effect in the next frame without a new tree. Curves with values are traced as with
  `--moving-curves`, whether they move or not. NaN is grey, and hidden by a clip.
  The material's opacity and `displayOpacity` stay in effect.
  Limits: values are those of the load time; values per point need linear curves.
- **Level of detail for curves (`--cuda --curve-lod PIXELS`)**: Points and round
  BasisCurves that do not move are traced as with `--moving-curves`, but with only the
  points along each curve that the view needs: surfaces stay within `PIXELS` of where
  they were, and values and colours within 1/256 of their range (values of a clip
  within 1/1024). Strands stay whole, so transparent tubes have no seams; balls all
  stay. At 0.25 pixels a view of 1M streamline segments of 3 to 8 pixels kept 20% of
  them, and its image changed less than by moving the camera a quarter of a pixel.
  Hair of 60k strands (5.3M segments, `benchmark/curves/gen_scenes.py`) kept 22% of them
  close up, 11% with the whole head in view and 5% far away. Against 1024 samples per
  pixel, 16 samples had an rms error of 0.026, 0.032 and 0.031, and 0.022, 0.031 and
  0.030 with all segments.
  Leaving out whole strands and widening the others was tried and dropped: it traces no
  faster, and self-shadowing is lost, so that far hair gets up to 40% too bright.
  This saves GPU memory first of all: 50M segments took 1.8 instead of 4.6 GB at the
  highest. Opaque curves trace about as fast as before, transparent ones 20 to 35%
  faster. When the camera has moved by a quarter of its distance to the curves (among
  them: by 2% of their extent) or zooms in, the points are chosen anew and the tree is
  rebuilt: about 40 ms for 1M segments, 1 s for 50M, in which the view stands still.
  Limits: all points stay in host memory; if any curve or point moves, all keep their
  points.
- **Transparent Points and curves (`--moving-curves`)** show the outside of each
  strand only: a ray sees a tube twice, however short its segments and wherever it is
  cut. The preview goes on through up to 63 such surfaces. Those behind the first
  one have flat shading, as with meshes, and shadows are those of opaque curves.
  On swept spheres the hardware traces these surfaces too: about 63 ms of GPU time
  for 1M segments with an opacity of 0.3 at 1080p on an RTX 5060 Ti (CUDA on 8 of its
  36 SMs) instead of 1.3 s, and 80 ms instead of 670 with a mesh among them that hides
  a part. CUDA traces them in scenes with transparent meshes, volumes, splats or more than 4 lights
  with shadows, and if a curve's material has textures, a graph or transmission.
  With `--path-trace`, `--pt-denoise off` keeps thin transparent tubes sharp.
- Gaussian splat point carriers use analytic ellipses on Vulkan ray query and
  CUDA/HIP. Their BVH metadata is chunked; when point records exceed
  the configured GPU budget, one point/BVH chunk is uploaded and traced at a
  time, with nearest-depth/color reduction on CUDA/HIP. Vulkan ray query keeps
  analytic records resident; if its point-buffer ceiling is exceeded, it skips
  the temporary analytic descriptor/BVH build and uses the raster splat
  fallback, which rejects off-screen samples before expanding camera-facing
  quads. `LUSDVIEW_GAUSSIAN_GPU_BUDGET_MB` can rehearse a smaller device;
  otherwise the backend derives a ceiling from free VRAM with headroom.
  OpenUSD's float and half attribute families (`positions`/`positionsh`,
  `scales`/`scalesh`, orientations, opacities, and spherical harmonics) share
  the same bounded path, with float-over-half precedence. Points/Curves-only
  Vulkan RT scenes render their carrier fallback even when no triangle TLAS is
  present.
- **Surface displacement** (`UsdPreviewSurface inputs:displacement` — constant or
  a height texture, honoring the `UsdUVTexture` `scale`/`bias`). The **raster**
  paths displace in the vertex shader (coarse, no extra geometry), with an opt-in
  **GPU-tessellation** path (GL 4.1 / Vulkan tessellation shaders) for adaptive
  sub-triangle detail; **View ▸ Displacement** toggles it and exposes live scale +
  max-tess sliders (both live on GL and Vulkan). The tessellation vertex stage
  applies blendshape morph **and** skinning, so morphed/skinned displaced meshes
  tessellate the deformed surface (not the rest pose). The **ray-tracing** backends
  (Vulkan ray query, CUDA) intersect real triangles, so the displacement is baked
  into the geometry before the BLAS/TLAS is built. Geometric normals are used on
  displaced surfaces so the new detail shades correctly.
- **Subdivision-surface pre-tessellation** — explicitly authored Catmull-Clark, Loop and
  bilinear meshes are uniformly refined with `tinysubdiv` before raster or RT
  geometry is built. The default level is 2; use `--subdivision-level 0` to
  disable it or change **Scene ▸ Subdivision surfaces ▸ Pre-tessellation level**
  to rebuild the live scene. The default core loader refines face-varying UVs
  and recomputes normals along with the topology; the legacy loader additionally
  supports refined skin and blend-shape primvars.
- **Production path tracing** — `--path-trace` selects a separate multi-bounce
  integrator while preserving the fast `--rt` preview. Vulkan uses hardware ray
  query when the selected adapter exposes it; `--cuda` and `--hip` run the same
  software-BVH transport kernel through their runtime-loaded GPU APIs. The
  integrator evaluates the canonical OpenPBR/MaterialX graph used by
  OpenChessSet, including textured base/metal/roughness/emission, transmission,
  emissive hits, Russian roulette, IOR-aware GGX direct-light visibility, and a
  radius-aware subsurface interior random walk. Direct-light reservoir sampling
  skips inactive, unlinked, and dome lights instead of spending shadow rays on
  them. USD camera optics and
  `--f-stop`/`--focus-distance` drive deterministic thin-lens depth of field.
  Shaded GL and Vulkan raster views apply the same lens values as a deterministic
  screen-space depth-of-field pass; pinhole cameras and diagnostic AOVs bypass it.
  Named USD cameras also apply up to eight authored `clippingPlanes` equations
  to ordinary, tessellated, and instanced meshes in both GL and Vulkan raster.
  After picking an object, **Camera ▸ Depth of field ▸ Focus selected** moves
  the focal plane to the clicked surface (or to the bounds center for hierarchy
  and marquee selections). The persistent MCP `viewport` operation exposes the
  same action as `op=focus_dof` after `pick` or `set_focus`. The Camera panel
  also exposes live enable, focus-distance, 50 mm-equivalent F-stop, and exact
  stage-unit aperture-radius controls.
  Interactive and final presets expose sample/depth/seed controls; final uses a
  built-in variance-guided, row-parallel à-trous filter. Robust display-side
  firefly rejection also works with denoising disabled and is adjustable with
  `--pt-firefly-clamp` (lower is stronger, `0` disables it). All three GPU
  backends can stop at coarse checkpoints after
  scene-linear convergence; `--pt-variance 0` keeps the maximum-throughput exact
  sample-count path. `--linear-output image.exr` writes the
  unfiltered scene-linear half-float accumulation independently from the
  tone-mapped PNG/PPM display.
- **Runtime backend switch** — nine render techniques, switchable **live, without
  restarting**, from **View ▸ Render Technique** (or their startup CLI flags):
  GL Raster, Vulkan Raster, Vulkan RT, CUDA RT, HIP RT, CPU RT, plus Vulkan,
  CUDA, and HIP Path Trace. GL raster and
  Vulkan raster are window owners (switching between them tears down and rebuilds
  the renderer, then re-uploads the scene); Vulkan RT is a same-instance toggle on
  the Vulkan renderer (no reupload); CUDA RT, HIP RT, and CPU RT trace externally
  and composite the result over whichever window owner is active. A failed switch
  (e.g. CUDA RT with no NVIDIA GPU present) logs a warning and reverts to the
  previous technique instead of crashing; CUDA/HIP entries gray out in the menu
  once a switch attempt has proven the device unavailable. **CPU RT** has its own
  dedicated keybinding, **`R`** (viewport hovered), which toggles it on/off and
  restores whichever technique was active before.
  - **Vulkan ray tracing (ray query)** is enabled only when the GPU exposes
    `VK_KHR_acceleration_structure` + `VK_KHR_ray_query` (+ `bufferDeviceAddress`)
    and the project was built with an RT-capable `glslangValidator`; otherwise the
    viewer transparently falls back to Vulkan rasterization. The RT path builds a
    BLAS per mesh + a TLAS, then a compute shader (`vk/shaders/raytrace.comp`)
    traces primary + shadow rays with `rayQueryEXT` into a storage image that is
    copied into the displayed target. Shading evaluates the shared GGX/coat
    material constants, authored USD lights, DomeLight IBL, and per-light
    visibility rays. Start in RT with `--rt`. RT uses a ray-tracer-friendly
    conversion (no single-index dedup; `build_vertex_indices=false`); displacement
    is baked into the traced geometry. RT samples the six semantic material
    textures, including separate opacity, UV1/transforms, compressed-only
    sources, and sparse UDIMs; full ordinary, compressed, and UDIM mip chains use
    ray-footprint/projected-triangle LOD with trilinear filtering. Alpha-mask
    texels are rejected during traversal. Varying displayOpacity and material
    constants are also supported, including per-face materials bound through
    GeomSubsets. Helper lines, grid/axes, skeletons, volumes, and selection
    highlights are composited over the traced image without recreating the
    renderer.
  - **CUDA RT** / **HIP RT** flatten the scene to world-space triangles (instances
    expanded) and path-trace it (primary + one shadow ray) on the CUDA driver API
    (via cuew, NVRTC-compiled at runtime) or HIP/ROCm (via hipew, hiprtc). `--cuda`
    / `--hip` without `--headless` now drive the viewport **interactively** (build
    once, retrace on the orbit camera) instead of only writing a one-shot
    screenshot — that one-shot path is still used for `--headless --screenshot`.
  - **CPU RT** (`--cpu-rt`) flattens the scene the same way (reusing the CUDA/HIP
    tracers' `BuildHostScene` flattener) and traces it on CPU worker threads with
    the vendored `lightrt_c` BVH library (also used by `tools/lusdrender`), one
    sample per pixel with flat Lambertian + hard-shadow shading. Headless
    `--cpu-rt --screenshot` renders a one-shot CPU image, matching the CUDA/HIP
    capture workflow and making the CPU path usable in display-free tests.
  - **Gaussian splat kernel** (`--gsplat-kernel disc|cycles`, default `disc`).
    `cycles` traces `ParticleField3DGaussianSplat` prims with the Blender 5.3
    Cycles kernel (`src/tydra/gsplat-kernel.hh`): full 3D ellipsoids, a
    stochastic opacity test, and SH emission up to degree 3, composited with
    mesh hits by depth. It runs on every ray tracer: `--cpu-rt`, Vulkan
    `--rt` (ray-query pipeline), `--hip` and `--cuda`. Without a ray tracer
    flag it selects `--cpu-rt`. The GPU backends upload the LightRT splat
    encoding (`BuildGsplatGpuData`, `rt_scene_build.hh`) into the Gaussian
    point buffers, capped at `LUSDVIEW_GSPLAT_VRAM_MB` (default 4096). Vulkan's
    compute-BVH fallback (cold pipeline cache) has no Cycles path; it warns,
    and `LUSDVIEW_RT_ALLOW_COLD_COMPILE=1` compiles the ray-query pipeline.
    It is noisy at one sample: average with `--rt-samples N` (CPU/HIP/CUDA) or
    `--frames N` (Vulkan accumulation).
    As in Cycles, splats are full geometry. They block shadow rays on every
    tracer: CPU, Vulkan, HIP and CUDA, in preview and `--path-trace`. In
    `--path-trace` they also appear on bounce rays, so their emission lights
    nearby surfaces. With `--pt-max-depth 2` (Cycles' direct-light setting),
    the Blender mixed fixtures (`tests/usda/gsplat-mixed-*.usda`) give
    visibility 0.7219 vs Cycles 0.7218 and plane emission 0.0599 vs 0.0601 on
    Vulkan and HIP (`tests/check_gsplat_mixed.py`). Preview lighting is not
    Cycles' (ambient/headlight fill), so its splat shadows are checked for
    presence only. The preview tracers have no bounce rays.
    Motion blur: with `--camera` on a camera whose `shutter:open` <
    `shutter:close`, splats are sampled at `--gsplat-motion-steps N`
    (default 3) times across the shutter. Each sample (accumulated frame on
    Vulkan, `--rt-samples`/`--pt-samples` sample elsewhere) gets a shutter time
    that its shadow and bounce rays share. On the motion fixtures
    (`tests/usda/gsplat-mixed-motion-*.usda`, use `--time 1`), the path tracer
    matches Blender's 10x10 block maps at 0.0032 (0.0116 without blur) on
    Vulkan and HIP.
    Animated splat colour (per-key DC colour) is interpolated at each
    sample's shutter time on every tracer. Camera motion (and mesh motion)
    is rendered by the app in shutter segments (`--pt-motion-segments`, default
    16 with Cycles splats); splats are interpolated within each segment so they
    stay in step with the camera. Blender splat-only variants through
    `--path-trace`: 1.20-1.24x the noise floor, including motion, camera motion
    and animated colour (`tests/gsplat/check_cycles_compare.py variants
    --lusdview`). Adaptive convergence (`--pt-variance`) only stops after
    whole shutter-segment cycles, so the segments stay equally weighted.
    `--background black|white` sets
    the viewport/RT environment colour, now also honoured by the CPU, CUDA and
    HIP tracers.
    `--gsplat-colorspace srgb` decodes SH radiance as sRGB (Blender's
    convention); USD's default is linear.
- **Responsive, non-freezing UI**: USD parse → Tydra convert → DrawScene build
  run on a **worker thread** with a live progress modal; the GPU upload happens
  on the render thread when the worker finishes. The window stays interactive
  while a large file loads.
- **mmap + streaming/progressive loading** for interactivity:
  - The USDC file is **memory-mapped** (`io::MMapFile` + `LoadUSDFromMemory`,
    mapping kept alive for the Stage); uncompressed arrays stay zero-copy.
  - The Tydra conversion runs through the **streaming API**
    (`RenderSceneConverter::ConvertToRenderSceneStreaming`): the `DrawScene` is
    built **incrementally as each element is produced** — mesh geometry is
    interleaved as each mesh converts, world placement is applied when the node
    hierarchy is built, and textures/materials are decoded on completion (see
    `mesh_build.cc: BuildDrawSceneStreaming`). It produces a `DrawScene` identical
    to the monolithic `ConvertToRenderScene` + `BuildDrawScene` path.
  - Non-threaded OpenGL and Vulkan raster loads use a bounded producer/consumer
    stream: meshes are **streamed to the GPU progressively** (time-budgeted per
    frame) so geometry pops in incrementally, then **textures stream in lazily**
    (surfaces show base color until their texture lands). The render loop never
    stalls on one big upload. RT/CUDA/HIP paths retain their scene-owned upload
    paths, and headless `--frames` drains the stream synchronously for
    deterministic capture. Later payload, variant, and retained-layer edits
    prepare a `tydra::RenderSession` candidate on the loader worker and
    publish it through the same atomic GL/Vulkan transaction on the render
    thread. `LUSDVIEW_RENDER_SESSION_MAX_MB` bounds this prepared scene (256 MiB
    by default; `0` disables it for oversized scenes). PointInstancer transform,
    displayColor, displayOpacity, and count edits retain stable mesh slots; layout
    and opacity-class changes replace only the affected slot.
  - With an authored `--camera` (including the Caldera profile default), mesh
    admission inherits model/district extents and ranks conservative in-view
    bounds first. Static material batches are capped at 512K vertices during
    interactive streaming, so one scene-wide batch cannot delay the first real
    raster frame; exact frustum and projected-size LOD still run per frame.
  - The interactive **ALab** profile treats baked procedurals as refinement:
    loaded Curves use one tessellation sample per span and retain at most 64
    curve prims / 100,000 complete strands. Textures start at a 512px edge cap,
    use online device-native block compression, and skip eager mip generation.
    Explicit texture CLI choices and headless captures retain their requested
    quality.
    Ordinary filesystem textures reserve stable material slots without reading
    pixels; after geometry publication, up to four workers decode, resize, and
    CPU-encode GPU-native blocks while the viewport remains interactive. Each
    completed texture uploads independently. USDZ, UDIM, Ptex, and
    kept-compressed KTX2 retain their specialized synchronous readers for now.
    Native RT texture tables apply the same decoded-byte budget (normally 25%
    of probed device VRAM), deduplicate identical used images, and leave
    over-budget textures on the backend fallback image instead of risking an
    unbounded RT staging allocation. CUDA and HIP receive the same cap when
    building their host-side RT scene tables.
- **Interruptible / budgeted loading** so huge scenes can't freeze the app or
  thrash VRAM:
  - **Cancel** button in the loading modal (and an automatic conversion
    **time budget**) aborts mid-conversion.
  - **Triangle / vertex-memory budget** stops building once the cap is hit and
    marks the scene *truncated* (editable in the Stats > Render budget panel).
  - The probed host/VRAM resource budget also applies to ordinary `--core`
    loads, not only named large-scene profiles: composition retention, GPU
    geometry, upload staging, and decoded textures are capped before
    materialization. If authored composition exceeds the host cap, lusdview
    reports a bounded load error instead of allowing an OOM-sized allocation.
- **HiDPI-ready appearance**: Maya-like dark theme, **Cascadia Mono** font
  (embedded, `examples/common/cascadia_mono.h`), and a UI scale that defaults to
  **2×** for 4K panels (font 16 → 32 px, crisp — the scale is baked into the font
  size, not `FontGlobalScale`). Tune with `--ui-scale S`, or load `font_size`,
  `window_scale`, and `window_size` from a JSON config file.
- **Rendering foundation** copied from
  [light3d](https://github.com/lighttransport/light3d) into
  `examples/common/light3d` (math, camera, material incl. GLSL shaders, texture).
- Gracefully **skips** what the GPU path can't show directly (e.g. raw UDIM,
  undecoded textures) instead of failing.

## Build

GUI deps (OpenGL/GLFW, optionally Vulkan) are opt-in so headless CI is
unaffected:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DLIGHTUSD_NATIVE_PRODUCT=legacy \
  -DLIGHTUSD_BUILD_EXAMPLES=ON -DLIGHTUSD_WITH_TYDRA=ON \
  -DLIGHTUSD_BUILD_GUI_VIEWER=ON
cmake --build build -j16 --target lusdview
```

The compatibility product configures the viewer and links the refactored core
and Tydra libraries used by its default loader. See
[`doc/lusdview.md`](../../doc/lusdview.md#build) for the current Vulkan build setup.

- **Vulkan** defaults on, using vendored headers, the runtime-loaded volk loader
  and embedded SPIR-V. A Vulkan SDK and `glslangValidator` are unnecessary for
  this build. Force a GL-only build with `-DLUSDVIEW_WITH_VULKAN=OFF`.
- **Vulkan ray tracing** uses embedded shaders and selects hardware ray query or
  the compute-BVH fallback at runtime. Regenerating shaders requires
  `glslangValidator`; see the build and debugging procedure linked above.
- The **native file dialog** (File > Open) is enabled when GTK3 is available on
  Linux (always on Windows/macOS); otherwise pass a file on the command line.

## Run

```bash
./build/lusdview models/suzanne-pbr.usda
./build/lusdview --backend vk models/suzanne-pbr.usda
./build/lusdview --rt models/suzanne-pbr.usda          # Vulkan ray tracing (implies --backend vk)

# Headless smoke test / screenshot (renders N frames then exits):
./build/lusdview --frames 5 --screenshot out.ppm models/suzanne-pbr.usda
./build/lusdview --backend vk --rt --frames 8 --screenshot rt.ppm models/suzanne-pbr.usda

# HiDPI: 2x is the default; tune for your display:
./build/lusdview --ui-scale 1.5 model.usdz

# Load startup settings from JSON:
./build/lusdview --config /path/to/lusdview.json model.usdz

# Budget controls (also useful for scripting/CI):
./build/lusdview --max-tris 5000000 model.usdz     # cap geometry (triangles)
./build/lusdview --time-budget 10 model.usdz        # abort conversion after 10s

# USD composition / lazy payloads:
./build/lusdview --load-payloads scene.usda         # compose payloads eagerly
./build/lusdview --defer-payloads scene.usda        # explicitly request lazy payloads
./build/lusdview --defer-references scene.usda       # also defer references (opt-in, non-standard)
./build/lusdview --no-composition scene.usda        # root layer only (no arcs)

# Large-scene startup preview cache (interactive large-scene profiles):
./build/lusdview --large-scene-profile instance-heavy scene.usda
./build/lusdview --large-scene-profile instance-heavy --preview-cache refresh scene.usda
./build/lusdview --preview-cache off scene.usda
./build/lusdview --preview-cache-dir /fast/cache --preview-cache-max-gb 4 scene.usda

# Animation: scrub/play interactively from the Timeline panel, or render a
# static frame at a specific USD time code (headless screenshot of frame 12):
./build/lusdview --frames 4 --time 12 --screenshot frame12.ppm anim.usda

# Headless full-window screenshot (UI + viewport, GL backend):
./build/lusdview --frames 8 --window-shot ui.ppm model.usdz
```

Note: `--frames` loads synchronously (deterministic screenshots); interactive
runs load on the worker thread.

Interactive large-scene profiles cache their compact spatial preview as a
versioned USDC file. A warm run can display that preview while authoritative
composition continues in the background. Cache entries are invalidated when the
root or any physical composition dependency changes; composition policy,
payload/reference choices, variants, parent paths, and time code are part of the
cache key. `auto` is the large-profile default, `refresh` rebuilds the entry,
and `off` disables both reads and writes. The default cache limit is 8 GiB with
oldest-entry eviction.

### Startup config

lusdview can load a JSON startup config automatically from the platform default
location, or from `--config /path/to/config.json`.

- **Linux:** `$XDG_CONFIG_HOME/lusdview/config.json`, else `~/.config/lusdview/config.json`
- **macOS:** `~/Library/Application Support/lusdview/config.json`
- **Windows:** `%APPDATA%\\lusdview\\config.json` (falls back to `%LOCALAPPDATA%`)

The ImGui docking layout is loaded and saved as `imgui.ini` in the same
platform `lusdview` config directory. If an `imgui.ini` exists beside the
lusdview executable, that portable/local layout takes precedence and is also
the save target for that run.

Supported keys (snake_case and kebab-case are both accepted):

```json
{
  "font_size": 24,
  "window_scale": 1.25,
  "window_size": {
    "width": 1600,
    "height": 900
  },
  "navigation": {
    "orbit_sensitivity": 1.0,
    "pan_sensitivity": 1.0,
    "dolly_sensitivity": 1.0,
    "invert_dolly": false
  },
  "composition": true,
  "payload_policy": "defer"
}
```

- `font_size` sets the ImGui font size in pixels and scales widget metrics to
  match.
- `window_scale` scales the default `1280x800` window/composite size.
- `window_size` sets an explicit logical window size and overrides
  `window_scale`.
- `navigation.orbit_sensitivity`, `navigation.pan_sensitivity`, and
  `navigation.dolly_sensitivity` tune camera response.
- `navigation.invert_dolly` flips wheel / Alt+RMB dolly direction.
- `composition` enables/disables USD composition on load (default `true`;
  `--no-composition` overrides).
- `payload_policy` is `"defer"` (lazy) or `"load"` (eager, default);
  `--defer-payloads` / `--load-payloads` override.
- `--ui-scale` still works and overrides the config-derived font/window scaling
  for that run.

### Headless / CI (no physical display)

**Truly windowless (Vulkan, no X server at all)** — `--headless` skips GLFW, the
surface and the swapchain entirely: it renders the frame (and the full ImGui UI)
into an offscreen image on the GPU and reads it back. Nothing touches a display,
so it runs on a bare host with `DISPLAY` unset.

```bash
# 3D viewport screenshot, no display:
./build/lusdview --headless --frames 8 --screenshot out.ppm model.usdz

# Full UI composite (Hierarchy / Viewport / Inspector / Stage), no display:
./build/lusdview --headless --frames 8 --window-shot ui.ppm model.usdz

# Ray tracing works headless too:
./build/lusdview --headless --rt --frames 8 --screenshot rt.ppm model.usdz
```

`--headless` is Vulkan-only (OpenGL needs a window/context) and implies
`--backend vk`; it needs `--frames N` (windowless runs are bounded by frame
count). The composite size comes from `window_size`, or from `1280×800 ×
window_scale` / `--ui-scale` when no explicit size is configured. Unlike the GL
`--window-shot`, the headless `--window-shot` captures the **full UI** (it reads
the Vulkan composite image, not a GL back buffer).

**xvfb-run (either backend, in-memory X server)** — for the OpenGL backend (or
the windowed Vulkan path) on a machine with no display, wrap the run in
`xvfb-run`, which spins up a virtual X server. The GPU still does the rendering;
only window-system integration goes through the virtual display.

```bash
# No X server at all (Vulkan) — preferred when available:
./build/lusdview --headless --frames 8 --screenshot out.ppm model.usdz

# OpenGL offscreen render on a headless host (uses the real GPU, no monitor):
xvfb-run -a -s "-screen 0 1280x800x24" \
  ./build/lusdview --backend gl --frames 8 --screenshot out.ppm model.usdz

# Vulkan via xvfb also works (windowed path):
xvfb-run -a -s "-screen 0 1280x800x24" \
  ./build/lusdview --backend vk --frames 8 --screenshot out.ppm model.usdz
```

- **No-X option:** `--headless` (Vulkan, above) needs no X server at all — prefer
  it on bare hosts. Use `xvfb-run` for the **OpenGL** backend or when you need the
  windowed (swapchain) Vulkan path.
- Use a **24-bit** screen depth (`x24`); the `xvfb-run` default (8-bit) can't
  give GL/Vulkan a usable visual.
- The screenshot PPM is the **3D viewport** at the (clamped) window size — pass a
  smaller `--ui-scale` to make it deterministic regardless of the screen size.
- The GL `--window-shot` grabs the GL back buffer (full UI on the GL backend);
  for windowless Vulkan UI capture use `--headless --window-shot` (above).

## Persistent desktop review

On Linux with a systemd user session, run these commands from the checkout.
The first command opens a real desktop window. Repeating it attaches to the
managed viewer without changing the scene. Use `open` to switch files.

```sh
python3 scripts/lusdview-session.py start tests/usda/cube.usda
python3 scripts/lusdview-session.py status
python3 scripts/lusdview-session.py open /path/to/scene.usda
python3 scripts/lusdview-session.py watch on
python3 scripts/lusdview-session.py reload
python3 scripts/lusdview-session.py capture /tmp/view.png
python3 scripts/lusdview-session.py call viewport '{"op":"get"}'
python3 scripts/lusdview-session.py stop
```

Use `--port N` before the command for another session. The default user unit
is `lusdview-review` (logs via `journalctl --user -u lusdview-review`).
Use `restart` after rebuilding native code to restore the file, orbit,
selection paths, animation time and watch setting. Material previews live
only in the process. Set `LUSDVIEW_SESSION_OPTIONS` on initial start for
extra flags. For large local layers, explicit `--max-asset-bytes` also sets
the per-layer composition budget. `--max-layer-elements` controls the array
element limit separately. Keep limits appropriate to available host memory.

The launcher enables `--live-scene-reload`. Toggle **Tools > Live scene reload**
or call `reload_layer {"watch":true}`. A background scan checks timestamps
and sizes twice per second. Stable changes to the retained stage's layers
trigger layer reloads. Replacing a watched file texture triggers root
reconversion. Inspect `get_scene_info` for `watched_files`, `pending_changes`,
`last_reload`, `reload_error` and `stage_revision`. A rejected load keeps
the prior display. Wait for the first scan before editing.

Use `get_focused_prim` to find a material ID. Call `preview_material` with
`{"material_id":1,"values":{"specular_roughness":0.3}}` for PreviewSurface,
or `openpbr_material` for OpenPBR. Pass `make_constant:true` to detach maps.
Edits are session previews keyed by material prim path and survive compatible
layer reloads. Call `reload_layer {"clear_overrides":true}` to return to the
authored values. Update external texture files in place or edit the material
layer to change asset paths. No scene file is written by material previews.

## MCP server (drive the viewer from an LLM/agent)

lusdview embeds an **MCP (Model Context Protocol)** server so an LLM/agent can
inspect and control the running viewer. It speaks JSON-RPC 2.0 over two
transports:

For a viewer launched without MCP command-line options, open **Tools > MCP
Server**, edit the hostname and port (default `127.0.0.1:8080`), and choose
**Start server**. The panel can stop and restart the HTTP endpoint without
reloading the scene.

```bash
./build/lusdview --mcp-http=8080 model.usdz   # HTTP: POST JSON-RPC to http://localhost:8080/mcp
./build/lusdview --mcp-stdio    model.usdz     # stdio: JSON-RPC on stdin/stdout (logs on stderr)
./build/lusdview --mcp          model.usdz     # both (HTTP on 8080)
```

Tools (`tools/list` for schemas):

| tool | does |
|---|---|
| `load_usd {path}` / `load_usd {usda}` | load a USD path or inline USDA text (async; poll `get_scene_info`) |
| `get_scene_info` / `get_scene_bbox` | loading state/path, scene generation, filepath, stage revision, retained layer dependencies, mesh/triangle/material/texture counts, up axis, world-space AABB |
| `get_focused_prim` | selected prim: path, vertex/triangle counts, bbox, world matrix, material (id/name/base color/metal/rough) |
| `set_focus {path}` | select a prim by absolute path; returns the same info |
| `viewport {op}` | `orbit`/`pan {dx,dy}`, `dolly`/`forward`/`backward {amount}`, `fit`, `home`, `isometric`, `front`, `back`, `right`, `left`, `top`, `bottom`, `bookmark_save {slot}`, `bookmark_load {slot}`, `set {target,yaw,pitch,distance}`; returns the camera state |
| `list_prims {max?}` | renderable mesh prim paths |
| `load_payloads {paths?}` | load deferred USD payloads (and deferred references under `--defer-references`); omit `paths` = all; async, poll `get_scene_info`, which reports `deferred_payloads` (each with an `arc` field) |
| `reload_layer {path?}` | reload the retained root layer or an exact resolved dependency reported by `get_scene_info`; async and transactionally retains compatible GPU resource slots |
| `timeline {op, time?}` | animation playback: `op` = `play`/`pause`/`stop`/`seek {time}`; async re-eval, poll `get_scene_info` (reports `has_animation`/`time`/`start_time`/`end_time`/`fps`/`playing`) |
| `timeline {op:"pose", path, time?, rest?}` | Read skeleton joint names, parent indices and row-major USD world matrices without seeking. Set `rest:true` for local rest transforms with stage placement at the sampled time. |
| `render_settings {mode?, grid?, adaptive_quality?, target_render_fps?}` | change resettable render state between captures without restarting the viewer; `mode:"picking"` displays the depth-tested mesh/curve/points picking-ID buffer |
| `shader_reload {action, backend?, source?, watch?}` | inspect, explicitly recompile, or watch the active Vulkan GLSL / CUDA NVRTC / HIP hiprtc source while keeping the viewer and GPU scene alive |
| `get_render_stats {}` | report UI/render FPS, threaded-render state, adaptive tier, render scale, and target FPS |
| `screenshot {path}` | capture the current viewport as PNG, JPEG, or PPM (selected by extension) |
| `mouse {type,x,y,...}` | inject viewport-local mouse movement or button events; `type` is `move` or `button`, with `button=0/1/2` and `down=true/false` |
| `pick {x,y,x1?,y1?,select?}` | query one pixel, or pass the opposite `x1,y1` corner to select every prim visible in the region (multi-selection); returns USD path, carrier kind, `selected_count`, and the `paths` array (`path`, `mesh_index`, `source_prim`) |
| `select {op,path?}` | read or change the selection: `list`, `set`, `add`, `remove`, `group` (every renderable prim under `path`), `clear`; returns `count`, the focused `path`, and `items` |

Example:

```bash
curl -s -XPOST localhost:8080/mcp \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/call",
       "params":{"name":"viewport","arguments":{"op":"fit"}}}'
```

Mouse coordinates are pixels relative to the captured 3D viewport, not the
full application window. A click can be synthesized with a move followed by
separate left-button press and release calls. For deterministic inspection,
`pick` directly reports the carrier at a pixel and can update selection with
`select:true` (the default):

The View menu's **Show selected only** command (`Alt+H`) isolates the selected
prim, including all renderable descendants when an Xform or Scope is selected.
**Show all** restores meshes, curves, and points together.

```bash
curl -s -XPOST localhost:8080/mcp -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":2,"method":"tools/call",
       "params":{"name":"pick","arguments":{"x":320,"y":240}}}'
```

In addition to the viewer tools above, the server also exposes the **lightusd
library's own USD tools** (`stage_info`, `prim_list`, `prim_get`, `attr_get`,
`query_prims_by_type`, `search`, `run_script`, composition tools, …) — any tool
name that isn't a viewer tool is forwarded to `tydra::mcp::CallTool` and run
against a snapshot of the currently-loaded Stage. (Query tools see a per-load
snapshot; tool-side edits aren't reflected in the 3D viewport.)

Tool calls are marshalled onto the render thread (GL/VK/camera are
main-thread-only), so they take effect on the next frame. The server is built by
default (deps — `nlohmann/json` + civetweb — are vendored in `src/external`);
disable with `-DLUSDVIEW_ENABLE_MCP=OFF`. The HTTP transport is the minimal
"Streamable HTTP" subset (one JSON response per POST; no SSE).

### Live GPU shader and kernel iteration

Start one long-lived RT/path-trace viewer and let it watch the active backend's
development source:

```bash
./build_ninja/lusdview --backend vk --rt --path-trace \
  --live-shader-reload --mcp-http=8080 model.usdz
```

The default Vulkan source follows the active RT implementation:
`vk/shaders/raytrace.comp` for hardware ray query and
`vk/shaders/raytrace_swbvh.comp` for compute-BVH. CUDA/NVRTC and HIP/hiprtc
share `raytracer_kernel_src.txt`. Packaged builds or alternate working copies
can set an explicit path over MCP. Vulkan invokes `glslc`; set
`LUSDVIEW_GLSLC=/absolute/path/to/glslc` when it is not on `PATH`.

```bash
# Inspect generation, compile time, errors, watch state, and pending work.
curl -s -XPOST localhost:8080/mcp -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{
        "name":"shader_reload","arguments":{"action":"status"}}}'

# Compile once. backend may be active, vulkan, cuda, hip, or all.
curl -s -XPOST localhost:8080/mcp -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":2,"method":"tools/call","params":{
        "name":"shader_reload","arguments":{"action":"reload",
        "backend":"active"}}}'

# Watch a different source. Saving it triggers a compile within 250 ms.
curl -s -XPOST localhost:8080/mcp -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{
        "name":"shader_reload","arguments":{"action":"watch",
        "backend":"vulkan","source":"/tmp/raytrace.comp","watch":true}}}'
```

Reload is transactional: lusdview creates and validates a replacement module
and entry point before swapping it. Compilation or pipeline-creation errors are
reported in `last_error`, while the previous generation keeps rendering and all
scene buffers, textures, acceleration structures, camera state, and accumulated
UI state remain resident. Windowed threaded Vulkan reports `pending:true` while
the render thread completes the swap; poll `status` before taking a comparison
`screenshot`. Vulkan's compact variant includes OpenPBR constants, all semantic
textures, and direct MaterialX image/tiledimage routes. Arithmetic or procedural
MaterialX networks promote transactionally to the full interpreter.
Both hardware ray query and compute-BVH support transactional live replacement;
an explicit MCP source remains selected until the client changes it.

CUDA/HIP source must preserve the exported `trace` entry point and its argument
ABI; Vulkan source must preserve the descriptor/push-constant ABI of the active
pipeline. MCP can read local source paths. Keep it local and set
`LUSDVIEW_MCP_TOKEN_FILE` to require a bearer credential for HTTP.

For render regressions, `tests/lusdview/mcp_render_batch.py` consumes a JSON
manifest and keeps one lusdview process alive for all compatible cases. Each
case may supply `path` or inline `usda`, expected scene-info fields,
`render_settings`, a `viewport` operation, and a screenshot name. Backend,
loader, RT implementation, startup environment, and other process-wide options
belong in separate batches. The `lusdview-mcp-render-batch` CTest is the compact
reference: it replaces three inline scenes and captures three render modes from
one Vulkan process. `lusdview-mcp-render-batch-gl-window` runs the same cases
through one real GLFW/OpenGL window under Xvfb. Both record the window and
renderer generations and fail if either resource is recreated within a batch.
The back-face material regression uses the same mechanism to keep one window or
offscreen renderer alive across its four fixture/camera combinations for GL,
Vulkan raster, and Vulkan RT. CUDA/HIP remain isolated because those backends
own and write their test screenshot during process shutdown.

## Architecture

```
USD ──LoadUSDFromFile──▶ Stage ──RenderSceneConverter──▶ tydra::RenderScene
                                                              │
                                            mesh_build.cc: RenderScene ▶ DrawScene
                                            (interleaved verts, submeshes, world
                                             matrices, decoded RGBA8 textures, AABB)
                                                              │
                                  ┌───────────────────────────┴──────────────┐
                            GLRenderer (GL330 uniforms)        VulkanRenderer (push-constants)
                                  └───────────── offscreen target ────────────┘
                                                              │
                                            ImGui::Image in the "Viewport" dock
```

`renderer.hh` is the GL/Vulkan boundary; everything else (loader, mesh build,
camera, GUI, `DrawScene`) is backend-neutral.

Camera `BackPlateAPI:<instance>` schemas are decoded by the core loader when
that camera is selected with `--camera`. Every visible instance becomes a
camera-space textured grid in authored order. Optional alpha is merged into the
plate texture and optional depth drives the grid vertices, so the same ordinary
depth-tested draw stream displays the stack in both OpenGL and Vulkan raster.
Use `tests/run-backplate-display.sh <lusdview> <repo-root>` for the focused
headless Vulkan and Xvfb OpenGL regression.

## Threading model

USD parse, composition, Tydra conversion, and DrawScene construction run on a
CPU worker. Builds include the dedicated render-thread path by default
(`LUSDVIEW_ENABLE_GL_THREAD=ON`). Interactive Vulkan uses it by default so the
render thread owns the Vulkan queue while GLFW events and ImGui frame
construction remain responsive on the main thread. Use `--no-threaded` to opt
out, or `--threaded` to opt in for OpenGL. Disable the CMake option to omit this
path.

For dense BasisCurves, Vulkan raster retains every loaded prim and strand in a
persistent device-local carrier buffer. The vertex shader expands sampled
segments into camera-facing ribbons, avoiding per-frame CPU tessellation and
uploads. Quality defaults to 8 evenly distributed segments per strand and drops
temporarily to 2 while the camera moves. Change it live under **View > Curve
quality** (8/16/32/64), or choose full tessellation for comparison. Set
`LUSDVIEW_VK_CPU_CARRIERS=1` to exercise the compatibility fallback.

## Known limitations

- Vulkan/CUDA/HIP ray tracing samples base color, metallic, roughness, normal,
  emissive, and opacity images through the shared semantic table. The RT
  software texture path uses trilinear footprint/projected-triangle mip LOD,
  without raster anisotropy.
- Vulkan raster uses four bound descriptor sets and runs on low-limit software
  devices as well as desktop GPUs.
- Native point and curve carriers honor authored direct-light and shadow-light
  masks on both raster backends. Their carrier geometry participates in the
  corresponding planar or point shadow-map pass, subject to the same path and
  visibility filters as mesh geometry.
- Hardware and compute-BVH Vulkan rays traverse a bounded stack of
  alpha-blended layers (eight layers, with a conservative opaque tail).
  The nearest primary layer receives full shading; deeper primary layers use
  a bounded material/light response and inherit the nearest layer's refracted
  walk, so very deep stacks and multi-bounce lighting remain an approximation.
- CUDA/HIP primary rays use the same bounded front-to-back layer policy: the
  nearest layer is fully shaded and up to seven deeper accepted layers receive
  bounded material/light underlay shading along the carried refracted ray.
  Mask layers are rejected during traversal and do not occlude later layers.
- MaterialX image/procedural graphs are evaluated at asset-relative UV samples
  and baked into bounded 16x16 semantic maps when no extracted slot exists.
  Vulkan hardware ray-query and compute-BVH paths additionally evaluate the
  packed graph IR per hit for constants, resident image/tiled-image nodes,
  arithmetic, mix, clamp, dot, and normalize operations. CUDA/HIP consume the
  same packed IR, including resident UDIM/Ptex image sampling; the CPU fallback
  evaluates the same graph lanes needed by its preview path. Vulkan and OpenGL
  raster evaluate the resident graph lanes as well, including tangent-space
  normal maps and OpenPBR subsurface weight/color, with bounded preview lobes.
  Vulkan raster also carries OpenPBR transmission weight/color into a bounded
  colored back-light approximation; full secondary-ray refraction remains an RT
  feature. Transparent intermediate layers now carry bounded refraction in the
  CPU, hardware ray-query, and compute-BVH walks; very deep stacks still use a
  conservative layer budget. True MaterialX tile-placement semantics and full
  procedural-node parity remain open. Simple untextured Preview materials use
  a compact graph-free Vulkan RT shader; textured/OpenPBR materials retain the
  full-fidelity shader variant.

### Native Metal on macOS

macOS builds enable `LUSDVIEW_WITH_METAL` and select Metal by default. Use
`--backend metal` (or `mtl`) for native Metal.hpp rendering, or `--backend gl`
for OpenGL. Metal also supports `--headless --frames 4 --screenshot out.ppm`
and the View → Render Technique menu. The initial backend is a mesh raster
preview with instancing, basic materials/textures and ImGui; advanced
GL/Vulkan rendering features remain separate. See the build commands, feature
limits and GPU test in [Native Metal on macOS](../../doc/lusdview.md#native-metal-on-macos).

### Browser review and MCP annotations

To review a scene on the viewer host, run this command from the repository
root with a fresh config or your usual scene options.

```sh
scripts/xctest.sh env LUSDVIEW_STREAM_REVIEW_IPV4=127.0.0.1 \
  build_ninja/lusdview --headless --backend vk --frames 100000000 \
  --size 1600x960 --stream-http=8091 --stream-codec png --mcp-http=8082 scene.usda
```

Open `http://127.0.0.1:8091/` using the exact numeric address and port.
To also accept one private DNS name, set `LUSDVIEW_STREAM_REVIEW_HOST`
to the lowercase hostname without a port. The browser Host and Origin must
both match the configured alias and listener port.
For remote access, forward only the browser port through SSH with
`ssh -N -L 8091:127.0.0.1:8091 HOST`. Keep the MCP port local.
The browser checks the stream in three modes.

* **View** uses the wheel or +/− for image zoom, drag for pan and Fit to reset.
* **Edit** forwards pointer and keyboard input to the native UI. Click the
  canvas for keyboard focus. Drag to orbit, Shift-drag to pan, wheel to dolly
  and Ctrl-wheel to magnify the streamed pixels without moving the camera.
  Native menus can change files or quit the process. Only allow trusted users.
* **Annotate** freezes the displayed frame. Draw rectangles, ovals, freehand
  strokes or lines. Use Undo or Clear, add a note and click **Send to MCP**.
  After the revision appears, tell the agent in chat to inspect it. Sending
  saves a review in memory without starting an agent turn. Only the latest
  submission is retained, until replacement or process exit.

The local `stream_annotation` MCP tool returns `available`, the revision, note,
frame ID, time code, native window size, format and normalized top-left shape
coordinates. An optional `path` saves the original encoded image, which can be
a smaller JPEG during motion. Use the following helper with Pillow to save the
source, JSON and marked PNG together.

```sh
python3 scripts/lusdview-annotation.py --port 8082 /tmp/review.png
```

For a dedicated private interface, set `LUSDVIEW_STREAM_REVIEW_IPV4` to its
IPv4 address and `LUSDVIEW_STREAM_REVIEW_PEER` to one trusted client's IPv4
address (defaults to loopback). Review checks the browser origin and disables
the separate upload and path-loading endpoints. Add token authentication on shared networks as described below. For view-only sharing use `LUSDVIEW_STREAM_VIEW_ONLY_IPV4`
instead. It takes precedence and disables all browser input to the renderer.
Either mode can expose one comparison PNG via `LUSDVIEW_STREAM_COMPARISON_PNG`.
Bare `--stream-http` retains the legacy interactive page with upload support.

For an end-to-end test with Playwright and Chrome, start a disposable review
server as above and run `scripts/xctest.sh node examples/lusdview/tests/stream-review-test.js 8091 8082`.
The test changes the view and replaces the last annotation.


#### Stream access tokens

Set `LUSDVIEW_STREAM_TOKEN_FILE` to a separate owner-readable file for each
listener. The file must contain a single 32–256 character printable ASCII
token without spaces. Generate a fresh file before launching the viewer, e.g.

```sh
(umask 077 && set -C && openssl rand -hex 32 > "$HOME/.lusdview-review.token")
export LUSDVIEW_STREAM_TOKEN_FILE="$HOME/.lusdview-review.token"
```

Paste the token into the browser's **Bearer token** field. No username is
needed. A successful login caches the token in sessionStorage for this tab and
origin. Reloading the same tab reuses it. **Forget token** clears it and returns
to the login screen. If browser storage is blocked, login still works for the
current page. Invalid cached tokens are cleared on an HTTP 401 response.
The review and view-only pages reconnect automatically after transport loss.
A frozen review is tied to the original socket. After reconnecting, return to
View and freeze a new frame before submitting annotations. HTTP clients
send `Authorization: Bearer <token>`. Browser WebSocket connections offer
`lusdview` and `bearer.<hex-encoded token>` as subprotocols because the WebSocket
API cannot set the Authorization header. Only `lusdview` is negotiated. Keep
request headers out of logs, including `Sec-WebSocket-Protocol`. The page, PNG,
WebSocket upgrade and legacy uploads require authorization. Keep HTTP inside
a private encrypted connection such as Tailscale or SSH. The IP check remains
in effect. An invalid configured file prevents the listener from starting.
Omitting the setting leaves token authentication disabled. Restart to rotate
tokens after saving any pending review. The Chrome review test reads the same
environment variable and checks denial and authenticated playback.

### Comparing external reference images

Start with the [fresh checkout guide](../../tools/view_control/README.md#reproduce-a-comparison-from-a-fresh-checkout) for a complete test using the included animated scene.

**Tools > Compare viewers** supports camera-matched usdview, usdrecord,
Blender viewport and Blender Cycles snapshots through the
[reference controller](../../tools/view_control/README.md#capture-external-references-from-a-running-lusdview).
Pause playback and choose **Sync and capture** to transfer the current camera,
time and material edits. Use **Show saved pair** to switch between cached
comparisons. Select **Overlay** for adjustable opacity or **Side by side** to
see the external reference on the left and lusdview on the right.

Use **Correct animated extents** to diagnose skinned meshes culled at their
rest locations. Original and corrected OpenUSD pairs are stored separately.
With the controller's optional `--blender-mcp PORT` switch, **Blender follows
lusdview** links the running Blender window to camera and timeline changes.
See [interactive follow](../../tools/view_control/README.md#interactive-follow-in-an-existing-blender-window).
