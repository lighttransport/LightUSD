---
name: render-parity
description: Iteratively compare lusdview / lusdrender renders (HIP, CUDA, Vulkan ray-query, Vulkan compute-BVH, CPU) and lightrt against Blender Cycles on StandardShaderBall, isolate each gap with variant scenes, fix the renderer (or the reference), and re-verify. Use when asked to check, inspect or fix rendering differences vs Cycles, port a shading fix across backends, or run render parity on another node.
---

# render-parity: lusdview/lusdrender vs Cycles iteration loop

The driver is `tools/render-parity/render_parity.py` in the LightUSD repo.
Variants come from `variants.py`, and the Cycles reference from `cycles_render.py`.
`python3 tools/render-parity/render_parity.py -h` lists the subcommands.

## Setup (once per machine)
- **Node config:** copy `tools/render-parity/nodes.example.json` to `~/.config/render-parity/nodes.json`, or point `$RENDER_PARITY_NODES` at another file. Each node sets:
  - `ssh`: empty means local;
  - `repo`, `build`, `assets`, `scratch`;
  - `blender`: the path to Blender;
  - `lightrt`: a lightrt checkout, used for `exrcmp` and `usd2objmtl.py`;
  - `glslang`: must be new enough for GL_EXT_ray_query;
  - `pxr_python`;
  - `gpu.{hip,cuda,vk}`: `null` means the node has none; `env` holds e.g. `HSA_CU_MASK`;
  - `avoid_vulkan`: set to `true` on a Linux node where Vulkan must not be used. The runner refuses Vulkan jobs and runs lusdview HIP/OpenCL under private Xvfb with software OpenGL and Vulkan drivers disabled; lusdview's normal `--headless` mode initializes a Vulkan host;
  - `gl_host`: list of lusdview renderers (e.g. `["lusdview-cuda"]`) to run under Xvfb with the software-GL window, for nodes whose `--headless` host would pick Vulkan instead of the requested compute backend.
  - CUDA SM limit: set `LUSDVIEW_CUDA_SM_COUNT` (or `LUSDVIEW_CUDA_SM_FRACTION`) in `gpu.cuda.env`. The driver rounds up to its SM granularity (RTX 5060 Ti: multiples of 8 of 36). A node without Blender reuses the local Cycles cache (keys are node-independent); don't request `cycles` there.
  - `cycles_device` and `cycles_env`.
- **Per-run overrides:** `--node NAME`, `--blender PATH`, `--build DIR`, and so on.
- **Converted scenes:** `render_parity.py prepare` builds the StandardShaderBall conversions under `<assets>/lightrt/standard_shader_ball_<m>/` (OBJ/MTL plus `usd/scene.usda`). It needs pxr python.
- **Runner checks:** `python3 -m unittest discover -s tools/render-parity -p 'test_render_parity.py'` checks host selection without a GPU.

## The loop
1. **Baseline.** Run:
   ```
   render_parity.py run --scenes gold,plastic,glass,bubblegum --renderers lusdview-hip,lusdview-vk,lightrt-hip --spp 512
   ```
   - The Cycles reference renders at 2048 spp and is cached under `scratch/cycles/`, keyed by the scene, its settings and a hash of `cycles_render.py`.
   - Order is CPU, then HIP/CUDA, then Cycles, then **Vulkan last**.
   - The report shows whole-image and ball-crop luminance ratios, R/G/B ratios and relRMSE. Rows off by more than `--tol` (default 1%) are flagged.
   - Output: `scratch/<node>/<commit>/report.md`.
2. **Pick the largest flagged gap and localize it:**
   - **Where:** `render_parity.py grid ref.exr img.exr --box 8` shows which image regions differ.
   - **Which channels:** a single channel off means per-channel transport (subsurface radius, tints). All channels off together means energy or layering.
   - **Which lobe or term:** use `scenes.json` variants, or make one with `render_parity.py variant NAME --material M --set input=v`. Useful kinds:
     - single-lobe (`bg_spec`, `bg_diffuse`, black base);
     - per-channel (`bg_ronly`, `bg_bonly`);
     - degenerate (`bg_rs0` must equal `bg_diffuse`);
     - roughness or tint changes (`gold_rough`, `glass_white`).
   - **Which bounce:** sweep `--bounces 1,2,4,...`. Note that lusdview's depth 1 already includes one bounce.
   - **Tie-breaker:** lightrt (`lightrt-hip`/`lightrt-cpu`, `--lightrt-args --sss-walk`) matches Cycles closely. If lusdview disagrees with both, the bug is in lusdview.
3. **Check the reference before blaming the renderer.** Cycles traps already found and fixed in `cycles_render.py`:
   - Blender's USD importer doesn't subdivide unless asked (`--subd`, default 2);
   - Cycles applies the square root of the transmission colour per refraction; OpenPBR applies the full colour, so the script passes it squared;
   - the subsurface radius must be scaled by metersPerUnit, and the subsurface colour must be mapped;
   - light power: area lights need `P = L·π·A`;
   - meshes without a material use their displayColor.

   Re-render Cycles with `--seed 2 --force-ref` to measure its own noise.
4. **Find the root cause** on CPU or HIP first. They're fast and don't freeze the GUI.
   - Add temporary probes: an env-gated code path, or a counter written to the image.
   - Back up the file before each experiment, and restore it afterwards.
   - Confirm the hypothesis with a variant that removes the suspected term.
   - Past root causes, to recognise the patterns:
     - Fresnel F90 rule: specular_weight is applied through the effective IOR;
     - subsurface layered under the wrong Fresnel;
     - radius floors that turn 0 into ε;
     - entry offsets comparable to the mean free path;
     - lights occluding;
     - shadow rays passing through glass (double counting);
     - missing MIS (fireflies);
     - no light sampling at walk exits;
     - wrong lobe-selection probabilities (fireflies at grazing).
5. **Fix, then port the fix to every backend** in this order:
   - HIP/CUDA kernel: `examples/lusdview/raytracer_kernel_src.txt`;
   - Vulkan ray-query: `examples/lusdview/vk/shaders/raytrace.comp`;
   - Vulkan compute-BVH fallback: `raytrace_swbvh.comp`, run with `lusdview-vk-sw`;
   - lusdrender, if affected;
   - lightrt `bsdf.c`, `gpu_pt_kernel.h` and `pt_vk.comp`, if the bug is shared.

   After editing a `.comp` file, run `render_parity.py shaders`, then `render_parity.py build`. The SPIR-V headers are embedded in the binary, so an edited `.comp` does nothing until both steps run. `shaders` reverts the headers that glslang drift touched for unchanged sources.
6. **Regression:**
   - re-run all four base scenes on every touched backend (`--renderers ...`) and confirm nothing else moved;
   - run lusdview's scripts headless:
     ```
     xvfb-run -a bash examples/lusdview/tests/<t>.sh $LUSDVIEW $PWD
     ```
     with `LUSDVIEW=<build>/lusdview LUSDVIEW_RT_ALLOW_COLD_COMPILE=1`. Scripts: `run-hip-render`, `run-hip-aov`, `run-cli-path-trace-options`, `run-vk-render`, `run-vk-swbvh-render`, `run-area-light-vulkan`, `run-opacity-material`, `run-rt-light-links`, `run-rt-geomsubset-material`, `run-backplate-display`.
   - Known pre-existing failure: `run-vk-rt-aov`, "masked opacity AOV was not binary".
7. **Commit** one fix per commit. Put before/after ratios in the message, end it with the session's Co-Authored-By line, and **never push** unless asked.
8. **Handoff.** If you stop mid-gap, write `resume.md` in the repo root with:
   - state and WIP (save a patch in the scratch directory);
   - hypotheses and the next checks;
   - exact repro commands.

## Rules
- **GPU sharing:**
  - Limit shared GPUs per node in nodes.json (`gpu.<backend>.env`), e.g. `HSA_CU_MASK` for HIP (Cycles HIP honours it too).
  - On Mesa RADV, `gpu.vk.env.AMD_CU_MASK` applies within each shader array, not across the entire GPU (with eight CUs per array, `0-3` selects four per array; `0-31` does not limit it). Check the driver accepts the mask and verify desktop responsiveness before long runs: fewer CUs do not guarantee responsive scheduling. Keep Vulkan last.
- **Headless only:** the driver unsets `DISPLAY` and `WAYLAND_DISPLAY`, and GUI tests go through `xvfb-run`.
- **Vulkan shader changes:** headless lusdview refuses a cold pipeline compile unless `LUSDVIEW_RT_ALLOW_COLD_COMPILE=1` is set; the driver sets it. `LUSDVIEW_RT_FORCE_SW=1` selects the compute-BVH fallback.
- **Comparisons:**
  - The ball crop is `64 32 192 160` at 256², scaled with `--size`.
  - At 512 spp the noise floor is about ±0.5% per channel on subsurface. Two seeds tell noise from bias.
  - Compare at an identical subsurface event budget (`--sss-events`, default 256).
- **Files:**
  - Mid-lived files go in the scratch directory (`RENDER_PARITY_SCRATCH`; see SETUP.md for local notes).
  - Never use bare `git stash`; use a WIP commit.
- **lusdrender profiles** (`lusdrender-cpu/hip/cuda/vk`) use flags from `tools/lusdrender/lusdr_args.cc`. Confirm them with `lusdrender --help` on first use, and fix `render_cmd()` if they differ.
