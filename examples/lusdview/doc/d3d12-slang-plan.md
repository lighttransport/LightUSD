# lusdview: D3D12 compute backend + Slang kernel migration (plan)

Status: plan (2026-12-11). Branch context: `fix/lusdview-mtlx-bake-texture-path`.

## Why

There are three hand-maintained copies of the path tracer today:

| Copy | Lines | Backends |
|---|---|---|
| `raytracer_kernel_src.txt` (CUDA-dialect C, now also valid OpenCL C) | 3.4k | HIP, CUDA, Metal (hipew shim + MSL rewrite), OpenCL (hipew shim) |
| `vk/shaders/raytrace.comp` (GLSL, HW ray query) | 5.1k | Vulkan RT |
| `vk/shaders/raytrace_swbvh.comp` (GLSL, compute BVH) | 3.2k | Vulkan without RT hardware |

Every shading fix this cycle had to be ported three times: F82-tint Fresnel, the subsurface walk, and MIS for BSDF-hit area lights. Each port also needed its own parity run to catch drift.

On Windows the only cross-vendor path is Vulkan. AMD's Windows Vulkan compiler crashed on the full MaterialX shader on the RX 570 (`amdvlk64`, and a hang of more than 15 minutes without `DISABLE_OPTIMIZATION`).

D3D12 is the best-tested native compute API on Windows. Slang can emit D3D12's shader format and every other target we ship from a single source.

Goals:
1. A Windows-native **D3D12 compute** backend: compute BVH on every DX12 GPU, plus DXR 1.1 inline `RayQuery` where available.
2. **One kernel source in Slang** generating HLSL/DXIL (D3D12), SPIR-V (Vulkan), Metal and CUDA. HIP keeps the CUDA output or the existing C kernel (see M4).
3. Retire the GLSL and CUDA-C copies once parity is proven.

Non-goals: raster passes (mesh/shadow/OIT stay GLSL/Vulkan, GL, Metal), and DirectML or other ML denoisers.

## Target matrix after migration

| Backend | Slang target | Traversal |
|---|---|---|
| D3D12 (new) | `dxil` (SM 6.6) | inline DXR `RayQuery` (SM 6.5+, DXR 1.1 hardware) / compute BVH |
| Vulkan | `spirv` | `rayQueryEXT` / compute BVH |
| Metal | `metal` | compute BVH (as today); MTL ray tracing later |
| CUDA | `cuda` (via NVRTC) | compute BVH; OptiX stays separate |
| HIP | `cuda` → hipify-compatible source, or keep `raytracer_kernel_src.txt` | compute BVH |
| OpenCL | none (Slang has no OpenCL C target) | keeps the C kernel; frozen and deprecated after M5 |

Slang's CUDA output is C++ with Slang's prelude. HIP compiles most CUDA C++, so M4 tests whether hiprtc accepts it with a small prelude shim. If it doesn't, HIP and OpenCL stay on the C kernel, which becomes "generated reference + legacy".

## Kernel architecture in Slang

- `rt/core/*.slang` modules:
  - `math`, `rng` (PCG `rndf(inout uint)`; `inout` replaces the pointer form);
  - `sampling`, `bsdf_openpbr` (F82, coat, sheen, thin film), `sss_walk`, `volume`, `lights` (NEE, MIS, deferred), `env`;
  - `mtlx_interp` (the MaterialX graph interpreter), `textures` (UDIM, LOD, transfer);
  - `gaussians`, `points`.
- `rt/traverse/`: a `ITraversal` interface with two conformances, `SwBvh` (BLAS/TLAS `Node`/`Inst` arrays shared by every backend) and `HwRayQuery` (DXR/Vulkan ray query). These are Slang generics, specialised at compile time with no dynamic dispatch.
- `rt/entry/trace.slang`: one `[numthreads(8,8,1)]` entry. Resources go through a `ParameterBlock<SceneParams>`. Slang maps it to a root signature (D3D12), descriptor sets (Vulkan), argument buffers (Metal), or a struct of pointers (CUDA).
- Buffers are typed `StructuredBuffer<T>`, or `ByteAddressBuffer` for `geo` / `texels`. The ~45-parameter `trace(...)` signature collapses into `SceneParams`, which also removes the arg-packing code in the Metal/OpenCL shims.
- Feature switches (compact vs full MaterialX, AOV modes) become Slang `static const` link-time constants or `[SpecializationConstant]`. This replaces `MaterialsNeedFullRtShader` choosing between two GLSL files.
- Translation rules from the current sources:
  - pointer out-params → `out`/`inout`;
  - `LU_DEV`/`LU_TH` → dropped;
  - recursion → none today (the path loop is iterative);
  - `half` → renamed;
  - CUDA intrinsics → Slang stdlib.

## D3D12 host backend (`examples/lusdview/d3d12/`)

- `d3d12_renderer.{cc,hh}`: device and queue setup.
  - Adapter choice: `IDXGIFactory6::EnumAdapterByGpuPreference`, with `--d3d12-adapter N`.
  - Allocation: D3D12MA (vendored, MIT) or simple committed resources at first.
  - Upload and readback through ring buffers.
- **Scene upload:** reuse `HipRayTracer`'s CPU-side flattening (BVH build, material packing, texture atlas). It is already API-neutral, so move it to a `gpu_rt_scene.{cc,hh}` shared by HIP, Vulkan and D3D12. This is the same data the hipew shims consume, and the refactor benefits all backends.
- **Hardware RT:** build BLAS/TLAS with `ID3D12Device5::GetRaytracingAccelerationStructurePrebuildInfo` when `D3D12_RAYTRACING_TIER_1_1` is available; otherwise fall back to the software BVH.
- **Shader compile:** Slang to DXIL offline at build time (`slangc -target dxil -profile sm_6_6`), embedded like the `.spv.h` headers. Optional runtime compile via the Slang API for the MaterialX full/compact specialisation, with a pipeline cache (`ID3D12PipelineLibrary`).
- **TDR safety:** tile the dispatch (for example 64×64 tiles per submit) and make spp-per-submit adaptive. Windows' default TDR of about 2 s is the main stability risk for long SSS walks.
- **Output:** a UAV accumulation buffer and readback to the existing `--screenshot` / `--linear-output` path. For the GUI, copy to a shared texture and present via a D3D12 swapchain, or interop to the GL viewer through `WGL_NV_DX_interop2` (Phase 2; headless first).
- **CLI:** `--backend d3d12`, `--d3d12-sw` (force the software BVH). New render-parity renderers `lusdview-d3d12` and `lusdview-d3d12-sw`, run order class `d3d12`.
- **Debug:** a `LUSDVIEW_D3D12_DEBUG=1` environment switch enables the debug layer and GPU-based validation. Device-removed state is reported through DRED breadcrumbs, since that is how a TDR shows up.

## Milestones

| # | Deliverable | Exit criterion |
|---|---|---|
| M0 | Toolchain: vendor or fetch the Slang release (`slangc` + `slang.dll`/`.so`/`.dylib`, MIT) behind `LUSDVIEW_WITH_SLANG`; CMake rule `.slang` → `.dxil.h` / `.spv.h`; CI smoke compile on Linux and Windows. | `slangc` builds a trivial kernel for all four targets on both hosts. |
| M1 | Shared host scene: extract `gpu_rt_scene` from `hip_raytracer.cc`; HIP, Metal and OpenCL unchanged in behaviour. | HIP renders bit-identical (exrcmp RMSE 0, as done for the OpenCL C-ification). |
| M2 | Slang core port: math, rng, sampling, OpenPBR BSDF, lights, MIS, SSS, volume, env, textures, MaterialX interpreter; compute-BVH traversal only. Running on **Vulkan** first (existing host, SPIR-V target), replacing `raytrace_swbvh.comp` behind `LUSDVIEW_RT_SLANG=native`. | `lusdview-vk-sw` with Slang within noise of current HIP on all four shader-ball materials (ball crop R/G/B ratios ±0.3% vs HIP, relRMSE no worse vs Cycles); `run-vk-rt-aov` suite passes. |
| M3 | D3D12 backend, software BVH: host, DXIL embed, tiling, readback; render-parity `lusdview-d3d12-sw`. | Windows RX 570: four materials, no TDR, parity as in M2; RX 9070 XT and NVIDIA (if available) smoke test. |
| M4 | Hardware traversal: `HwRayQuery` conformance → Vulkan replaces `raytrace.comp`, D3D12 adds DXR 1.1 inline. Evaluate Slang→CUDA for CUDA/HIP (hiprtc acceptance, performance vs the current kernel). | Vulkan RT and D3D12 RT parity; per-backend spp/s within 10% of current (Vulkan) or documented. |
| M5 | Retire copies: delete `raytrace.comp` / `raytrace_swbvh.comp`, switch Metal to the Slang `metal` target (drops the MSL regex rewrite in `metal_hip_shim.mm`), CUDA/HIP per the M4 decision. Freeze `raytracer_kernel_src.txt` for OpenCL only (or retire OpenCL if D3D12 + Vulkan cover its users). | One kernel source; render-parity on all nodes (local HIP/VK/OpenCL, mba Metal, win D3D12/VK). |

The order is chosen so each step is verifiable against an existing backend:
- M2 lands on Vulkan, whose host already exists, so only the kernel changes.
- M3 then changes only the host, with the kernel already proven.

### M2 performance investigation

The staged shader simplification work is in [slang-simplification-plan.md](slang-simplification-plan.md).

On the RX 9070 XT, one 64² bubblegum run at 32 spp and depth 32 took 39.21 s
with glslang and 40.20 s with native Slang. These are end-to-end times, not
isolated GPU timings, and do not explain the earlier 56 s vs 346 s observation.
The default Slang MaterialX SPIR-V is 3.5 MB with one inlined function; the
glslang version is 368 KB with 74 functions. Slang `-O0` produces a validated
265 KB module with functions preserved, but its image output and performance
still need comparison on an allowed Vulkan host before it can be selected.
On the Windows RX 570, a 64², 1-spp, depth-1 glslang reference completed;
the timed default native run reported a segmentation fault before producing an
image, without identifying the failing process or module. A separate `-O0` native
run also produced no image within four minutes. Both native shaders passed
offline validation; the `-O0` resource layouts matched the default native
shader. Neither result establishes native Windows parity.
A diagnostic full variant with the graph evaluator replaced by zero compiled
to 955 KB and completed the same small gold render in 41.7 s; its image is
intentionally invalid. A second run with a separate application cache returned
from full-pipeline creation in 1.47 ms, though the driver cache may be warm.
An API trace of the original full shader remained inside
`vkCreateComputePipelines` until a two-minute limit, before path-trace dispatch.
A later native gold run using the existing cache state completed pipeline
creation in 7.2 ms and matched the 64²/1-spp glslang image at 0.0058% relative
RMSE; this is a smoke check, not the full M2 parity gate.

### M3 results (2026-12-12): D3D12 wavefront kernels

The D3D12 compute tracer (`--d3d12`, `d3d12/`) runs the path tracer as five
small kernels (`slang/rt/wf/path_wf.slang`, `WF_KERNEL` 0-4: init, trace,
surface, shade, walk) instead of one megakernel. The integrator is shared with
the Vulkan megakernel through `PtState` step functions in
`swbvh_path_shared.slang` (`ptBeforeTrace`, `ptAfterTrace`/`ptWalkStep`,
`ptAfterSurfaceMain`/`WalkExit`, `ptLambertTail`); Vulkan output stayed
byte-identical on the NVIDIA Linux host (suzanne, gold, bubblegum) after every refactor.
`LUSDVIEW_D3D12_MEGAKERNEL=1` keeps the single-kernel tracer for A/B.

Why the megakernel failed on the RX 570 (AMD D3D12): DXIL inlines every call,
so the MaterialX interpreter, opacity test and BVH traversal were duplicated
at every call site. `-O0` DXIL compiled in 115 s and ran bubblegum at
22.8 s/spp at 64² (all locals in memory); optimized DXIL never finished
compiling. The surface code alone compiles in 1.6 s.

What made it fast:
- Build: Slang -> HLSL -> `dxc -O3` (CMake finds dxc in the Windows SDK).
  DXC `-O1`, which slangc `-O1`/`-O2` use, crashes the AMD driver compiler.
- `wf_trace.slangh`: ordered traversal with a groupshared stack (32 entries;
  the median-split BVH is ~log2(N/4) deep) and a caller-supplied `maxT`.
- Walks sample the flight first and trace only to it (same random sequence).
- Walk compaction: walking paths are queued; each walk dispatch advances them
  a few steps (default 4 dispatches x 8 steps per round,
  `LUSDVIEW_D3D12_WF_WALK=M,S`). Rounds stop when no path is live.
- One NEE call site for both Lambert vertices (`ptLambertTail`); no
  alpha-mask test in trace/walk unless the scene has cutout materials.

| RX 570, bubblegum | Megakernel | Wavefront |
|---|---|---|
| Cold driver compile | 115 s | ~17.5 s (shade 15.3 s; 5 pipelines in parallel) |
| 512² | ~365 s/spp (from 64²) | 0.96 s/spp |

Shadow-ray split (later the same day): probes (`WF_PROBE_NO_SHADOW`,
`WF_PROBE_NO_NEE`) showed shadow traversal was ~60% of shade GPU time and
nearly all of its 15 s compile. Shade now records up to three shadow rays per
path with their unoccluded weight (contributions are linear in visibility)
and kernel 5 (`shadow`) traces them, with an exact any-hit pre-pass
(`wfTraceAny`: no hit -> visible, linked blocker -> occluded, else the
ordered loop).

| RX 570 bubblegum 512² (per 4 spp) | before | after |
|---|---|---|
| cold compile, all kernels (parallel) | ~17.5 s | 2.4 s (shadow 2.4, shade 2.7 cold) |
| shade + shadow GPU | 1.61 s | 0.69 + 0.59 s |
| total | 0.97 s/spp | 0.92 s/spp |

128²/128 spp parity vs Vulkan unchanged on all four materials. The walk
kernel (1.25 s per 4 spp) is now the largest cost.

Subsurface walk (same day): the walk is traversal-bound, not memory-bound
(storing only the five changed fields on requeue made no difference; more
steps per dispatch was slower). `WF_STATS_NODES` counted 42.4 BVH node visits
and 3.4 triangle tests per walk step with the median-split BLAS. The BLAS is
now built with binned SAH (`BuildBvhSah`, iterative; a tree deeper than
max(24, median depth) falls back to the median split for the 32-entry
wavefront stack; `LUSDVIEW_BVH_MEDIAN=1` restores the old builder):
36.1 node visits and 2.1 triangle tests per step, bubblegum 512² 0.92 ->
0.82 s/spp (walk 1.31 -> 1.07 s, trace 0.60 -> 0.51 s, shadow 0.59 -> 0.52 s
per 4 spp). Parity unchanged; Vulkan output on the NVIDIA Linux host still byte-identical
(suzanne, gold, bubblegum). Unit test: `lusdview_bvh_test`.

Tried and dropped: a compressed 4-wide BLAS (8-bit quantized child boxes,
64-byte nodes, collapsed from the SAH tree; local branch `exp/bvh4-wf`). It
was correct (64² parity identical) but slower: 0.80 -> 1.00 s/spp (walk
1.03 -> 1.23 s, shadow 0.52 -> 0.94 s per 4 spp). Depth halved (23 -> 13)
but node visits per walk step stayed at 36: short walk and shadow rays start
inside overlapping boxes and enter about twice as many children per level,
so each visit does twice the box tests plus decode. Worst-case stack use also
exceeds the 32-entry wavefront stack (48 costs occupancy).

Compacted path queues and a material sort. Probe `WF_PROBE_WAVES=k`
(`LUSDVIEW_D3D12_WF_PROBE_WAVES=1` logs it) showed that the full-screen
kernels ran at 53-65% lane utilization in their live waves. Every kernel but
init now reads a compacted queue: trace (double-buffered by round parity),
shade, shadow. Producers append with one atomic per wave (`wfAppend`), which
keeps neighbouring pixels together. The thread -> queue entry mapping stays
the 8x8 screen-tile pixel index. A linear group * 64 + lane mapping fills
waves but is slower (walk 1.07 -> 1.24 s per 4 spp): a short queue packed
into a few full waves leaves most CUs idle, and the walk is latency-bound. A
lane-strided mapping that spreads entries as far as possible was far worse
(1.7 s/spp; no ray coherence).

`WF_PROBE_MIX=k` found 98% (bubblegum) and 99.5% (gold) of surface/shade
waves mixing materials (11 in the shader-ball scene). Kernel 6 (`sort`)
scatters the shade queue into 16 buckets (material % 14, walk exit, miss);
each thread computes the bucket offset from the 16 counts, and a wave appends
once per distinct bucket. Mixed waves drop to 15%. Surface and shade times
did not change: the materials run the same interpreter code. Trace and
shadow got faster instead, since the next round's queues follow the sorted
order (paths that hit the same surface): gold trace 0.55 -> 0.44 s, shadow
0.49 -> 0.37 s per 4 spp.

RX 570, 512², 4 spp, images byte-identical to before (bubblegum, gold,
glass at 128²):

| | before | queues | + sort |
|---|---|---|---|
| bubblegum s/spp | 0.82 | 0.77 | 0.78 |
| gold s/spp | | 0.60 | 0.56 |

Gate, Windows RX 570, 256²/512 spp vs Cycles, ball crop (no TDR):

| Material | crop lum | R | G | B | Time |
|---|---|---|---|---|---|
| gold | 0.9973 | 0.9975 | 0.9973 | 0.9973 | 131 s |
| plastic | 0.9987 | 0.9990 | 0.9987 | 0.9985 | 101 s |
| glass | 0.9984 | 0.9987 | 0.9983 | 0.9984 | 100 s |
| bubblegum | 1.0018 | 1.0022 | 1.0001 | 1.0118 | 223 s |

These match the M2 Vulkan gate; bubblegum's blue flag is the kept
Lambertian walk exit. At 128²/128 spp, D3D12 vs native Vulkan on the same GPU
is within 0.15% per channel on all four materials.

Known differences and gaps:
- A walk ray with no hit before its flight distance scatters; the megakernel
  ends the path when there is no hit at all (only open meshes differ).
- Gaussian splats: `--gsplat-kernel cycles` uploads the Cycles splat buffers
  (t280-283; the shared `ptAfterTrace` already traces them). Front/back test
  scenes match Vulkan (mean lum 1.0002/1.0005, back splat occluded). Splat
  motion keys/shutter are not passed (static splats only).
- Dome lights: the baked environment cube (`--dome-ibl low|high`) is uploaded
  to t6 and matches Vulkan (HDR-dome sphere, 128²/64 spp: lum 1.0000, relRMSE
  0.1%). Without a bake the dome background is black, with a warning.
- Ptex: uncompressed RGBA8 atlases upload with their mip chain to t19+slot
  (lmetalview `ptex-texture.usda`: lum 1.0000, relRMSE 0.02% vs Vulkan).
  `--texture-compress bc7` needs nothing extra: the path tracers read the
  uncompressed CPU atlas (identical to the uncompressed render). Streamed
  atlases (page cache, `--ptex-initial-faces`) are rebuilt fully resident
  from the Ptex source for D3D12 (`MakePtexAtlasResident`, per-texture budget
  `LUSDVIEW_D3D12_PTEX_MB`, default 256): a 32-face grid with 31 lazy faces
  renders identical to the non-streamed load. The Vulkan ray tracers use
  the same rebuild (`rtTexturesForTracing()`, cached, with matching GPU images
  for the Ptex slots; `LUSDVIEW_RT_PTEX_RESIDENT_MB`); before, unloaded
  streamed faces rendered black there. Grid test: Vulkan streamed == Vulkan
  plain == D3D12 plain (relRMSE 0.0000).
- RX 9070 XT / NVIDIA D3D12 smoke test not done.

## Verification

- render-parity (`tools/render-parity/`) is the gate:
  - four materials, 512 spp at 256², against cached Cycles at 2048 spp;
  - ball crop and per-channel ratios, tolerance 1%;
  - flag any per-channel drift greater than 0.3% against the HIP reference.
- Bit-identity checks wherever a refactor should not change output (M1).
- Existing lusdview test scripts run headless under `xvfb-run`. Windows ctest runs on the Windows test host.
- Performance: spp/s per backend recorded in each milestone commit message.

## Risks and mitigations

| Risk | Mitigation |
|---|---|
| Slang codegen differences (fp contraction, `precise`, transcendental accuracy) shift results | Compare against HIP per channel; use `precise` / `-fp-mode precise` on Fresnel and SSS sampling if drift appears. |
| Slang `cuda` output not accepted by hiprtc | Keep the C kernel for HIP and OpenCL (M4 decision point), generated tests catch divergence. |
| Big entry-point register pressure (MaterialX interpreter) → spills or long DXC/driver compiles, like the amdvlk crash | Keep the compact and full specialisations; split the interpreter into a separate dispatch (wavefront path tracing) only if needed. |
| D3D12 TDR on long SSS walks (RX 570) | Tiled dispatch + adaptive spp per submit; DRED reports. |
| Toolchain weight (Slang binary ≈ 30 MB) | Optional `LUSDVIEW_WITH_SLANG`; ship pre-generated DXIL/SPIR-V headers in-tree, like the `.spv.h` headers, so a default build needs no Slang. |
| DXR unavailable on older GPUs (RX 570 = no hardware RT) | Software-BVH conformance is the default path, and hardware RT is opt-in by capability. |

## Open decisions

1. Generated shader headers checked in (as today for SPIR-V) or produced at build time only. Recommendation: checked in.
2. Whether to keep OpenCL after M5. Decide from the RX 570 OpenCL vs D3D12 results.
3. GUI presentation for D3D12: native swapchain or interop into the GL viewer.
