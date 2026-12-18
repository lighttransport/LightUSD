# Slang path-tracer simplification plan

This is the next part of M2 in [the D3D12/Slang migration](d3d12-slang-plan.md).
Keep the current shader variants available as references while each change is
validated. Do not regenerate the hand-maintained Slang sources from GLSL.

## Diagnostic baseline

On the Windows RX 570, the native compact compute-BVH shader rendered the 64²
cube at 1 spp and depth 1 in 1.09 s; its relative RMSE against the glslang
reference was 7.7e-9. The reference completed in 0.57 s. These are end-to-end
wall times and may include different pipeline-cache states.

The full native MaterialX SPIR-V is 3.5 MB. A diagnostic that replaces the
MaterialX evaluator with a zero result is 955 KB and completed the 64² gold
scene in 41.7 s. A second run with a separate application pipeline cache took
18.1 s, with the full pipeline call taking 1.47 ms; the driver's own cache may
still have been warm. Its image has 23% of the reference mean luminance and is
intentionally incorrect. The full production shader remained inside
`vkCreateComputePipelines` until a two-minute test limit expired. The default
optimization run previously reported a segmentation fault without an
identified failing process or module, and the 265 KB `-O0` variant produced
no image within four minutes.
In a later run using the existing cache state, the unmodified native shader
completed full-pipeline creation in 7.2 ms and rendered gold at 64²/1 spp;
its relative RMSE against the glslang reference was 0.0058%. These observations
show that pipeline-creation time varies greatly between runs and cache states;
they do not establish the cause or the runtime cost of graph evaluation.

On Windows AMD, a ready marker previously changed the full pipeline from
`DISABLE_OPTIMIZATION` on the first run to default optimization on the next.
With the same application cache data, the default-optimization request timed
out after 120 seconds; a request with optimization disabled returned in 6 ms.
The full pipeline now uses disabled optimization consistently on Windows AMD,
and uses a separate ready marker for that variant. With an existing driver
cache, first and repeat gold runs created the full pipeline in 11.6 ms and
6.1 ms; a nonblocking 64²/8-spp bubblegum run also completed. This does not
measure a truly cold compile or establish performance on other devices. The
low-sample bubblegum image differs substantially from the saved glslang image
(relative RMSE 83%); full material parity remains unverified.

Keeping the evaluator as a `[noinline]` function reduced the shader to 1.0 MB
and about 64,000 SPIR-V instructions; additionally marking both texture-sampling
helpers `[noinline]` reduced it to 585 KB and about 35,000 instructions. Both
variants validated and retained the default shader's resource layouts, but
each still timed out during full-pipeline creation in a three-minute Windows
test. Marking only the texture helpers `[noinline]` produced a 1.6 MB shader
that also timed out in full-pipeline creation. Adding a non-inlined transfer
helper to the graph-and-texture candidate reduced it to 575 KB but also timed
out there. That last candidate reached DXIL validation but failed with
instruction-type errors in the tested Slang/DXC toolchain. None has passed
image or runtime parity checks.

Two further diagnostics also changed graph results and are not production
variants. A graph-only noinline shader with texture operations bypassed
completed full-pipeline creation in 88.0 s. A minimal evaluator retaining the
dynamic loop and 64-value array but removing its opcode implementations took
21.8 s. Both reached dispatch and wrote images; their pipeline-cache histories
were not identical, so these timings narrow the investigation without proving
that one particular operation causes the slowdown. Bypassing only Ptex graph
sampling, only the direct graph atlas path, or only graph texture transfer
conversion still timed out during pipeline creation in separate three-minute
tests. The Ptex path in the atlas diagnostic still calls the general sampler,
so this does not eliminate every atlas-related operation from the shader.

The shared compact Vulkan entry point also compiles to DXIL and passes
`dxc -dumpbin` offline; the full MaterialX entry point did not finish DXIL
compilation within three minutes. The compact entry point's automatically
assigned HLSL registers are not the Vulkan binding numbers, so this does not
validate a D3D12 root signature or resource mapping.

## NVIDIA result (RTX 5060 Ti, driver 620.70, 2026-12-12)

The default-optimized full shader (3.5 MB) compiled cold in about 10 minutes
on the NVIDIA Linux host and then lost the device on gold: NVIDIA Xid 13 (MMU fault). The
glslang shader compiled in 555 s and rendered correctly. Bisection with
`LUSDVIEW_RT_SLANG_FULL_SPV` showed that removing graph texture sampling, or
only the Ptex branch condition, stopped the fault, while semantically neutral
edits inside the Ptex branch (constant result, no descriptor access) did not.
Marking the evaluator and both samplers `[noinline]` instead left
`vkCreateComputePipelines` running past 30 minutes. Slang `-O0` (265 KB, no
cross-function inlining) compiled in 579 s and was bit-identical to glslang:
gold at depth 1, and gold and bubblegum at 64²/32 spp/depth 32 (27 s vs 28 s
and 29 s vs 29 s render). The MaterialX variant is therefore built at `-O0`
(commit 9341bfe33).

256²/512 spp, ball crop, native Slang compute-BVH on the 5060 Ti:

| Material | vs Cycles | vs CUDA (NVIDIA host) |
|---|---|---|
| gold | 0.9972 | 1.0001 |
| plastic | 0.9989 | 1.0002 |
| glass | 0.9990 | 1.0004 |
| bubblegum | 1.0023 (B 1.0121) | 1.0041 |

The bubblegum blue excess is the existing compute-BVH subsurface gap: the
glslang shader gives the same image (relative RMSE 0.04%).

Windows RX 570 (`9117e490f`, 64²/32 spp/depth 32): the `-O0` MaterialX
shader compiled cold in 310 s and matched glslang on gold (luminance 1.0000,
relative RMSE 0.03%) and bubblegum (1.0000, 0.01%); against CUDA (NVIDIA host) the
means are 1.0032 and 0.9926. The earlier 83% bubblegum discrepancy came from
the default-optimized build. Local RADV is not tested (Vulkan disabled there).

Windows RX 570, full gate (`9c122f96a`, 256²/512 spp, ball crop, native):
gold 0.9974, plastic 0.9988, glass 0.9989, bubblegum 1.0018 (B 1.0118, the
known compute-BVH SSS gap) vs Cycles; vs CUDA (NVIDIA host) 1.0002, 0.9999, 1.0000,
0.9994. Bubblegum first needed two host fixes: a ~3 s single-dispatch
sample on the unoptimized AMD pipeline tripped the Windows GPU watchdog
(LiveKernelEvent 141), and lusdview then waited forever on the lost fence.
`f05708d4c` exits on VK_ERROR_DEVICE_LOST; `9c122f96a` splits path-trace
samples into row bands (`LUSDVIEW_RT_SW_BAND_ROWS`, 128 on Windows).

Bubblegum blue flag (compute-BVH +1.2% vs Cycles), resolved as a known
difference: walk-only variants on the NVIDIA Linux host show the excess over CUDA only in
walked channels (R/B-only walks +0.6/+0.8%; no walk or diffuse-only within
0.1%). The walk itself is identical in both backends; the exit differs:
compute-BVH leaves through a Lambertian interface with NEE at the exit
(Cycles-like), CUDA/HIP continue straight out. A straight-exit probe of the
native shader matched CUDA (R 0.9999 G 1.0005 B 1.0001) and moved Cycles to
B +0.5% / R -0.6%. Decision (2026-12-12): keep the Lambertian exit; the
flag is the accepted exit-model difference, not a port bug.

The compute-BVH preview shader implements only shaded mode (its one use of
the render mode is `renderMode == 0`); AOV modes exist only in the hardware
ray-query shader. The native preview ports are pixel-identical to glslang in
shaded mode on the 5060 Ti.

## Work in order

1. **Measure the boundary.** Use `LUSDVIEW_VK_API_TRACE=1` on Windows to record
   cold and warm pipeline-creation times, peak memory, shader sizes and render
   time for compact, full, graph-stub and reduced graph variants. Use separate
   pipeline-cache directories for cold measurements. Record timeout and crash
   outcomes rather than treating a missing image as a rendering mismatch.
2. **Finish the shared source split.** Compact and full entry points now share
   one implementation with byte-identical SPIR-V. Put resource-dependent graph, texture,
   lighting, environment and traversal operations behind compile-time
   specialized scene interfaces, following the BVH interface. Keep the shared
   path loop and surface resolution selected with the compile-time MaterialX
   switch. Keep Vulkan binding numbers and scalar
   layouts unchanged; retain separate compact and full binaries. Do not make
   the scratch graph-interface experiment production code until checked.
3. **Reduce graph work.** For each shading context, determine which MaterialX
   outputs are actually needed and evaluate their shared nodes once in the
   existing order. Reuse results only when material, UVs, face and geometry
   properties are the same; shadow/opacity and surface contexts remain
   separate. Preserve operation semantics, bounds checks and fallback values.
   Measure instruction count, register/scratch use and performance; keep the
   current evaluator available for A/B comparison until parity is established.
4. **Reduce compiler expansion.** With the evaluator isolated, compare default
   Slang optimization, `-O0` and targeted loop/function controls. Prefer a
   statically specialized implementation that bounds shader size and driver
   compile time without changing floating-point behavior. If neither a shared
   function nor graph simplification is sufficient, prototype a separate graph
   dispatch; do not require it before measuring the simpler approaches.
5. **Prepare other backends.** Keep resource-independent logic in `rt/core` and
   provide backend-specific resource access; compile the core smoke kernel for
   SPIR-V, DXIL, HLSL, Metal and CUDA. Begin D3D12 host work only after the
   software-BVH shader passes the M2 gates.

## Validation and gates

- Offline-validate each new SPIR-V module and compare descriptor bindings,
  push constants and buffer layouts with the existing Vulkan shader before
  running it. Start at 64² on an allowed host; test compact, graph-free full,
  graph-bearing gold and bubblegum, including opacity and geometry properties.
- For refactors, require identical output where the same operations are
  retained. For intentional evaluation changes, compare deterministic renders
  against the pre-change shader and investigate any drift before increasing
  samples. Then run all four materials at 256²/512 spp against the default
  Vulkan shader, HIP and cached Cycles using the M2 thresholds in the parent
  plan, plus the applicable AOV regressions.
- Track cold/warm startup, 64² and 256² rendering throughput, SPIR-V size,
  driver resource use and Windows timeout/device-loss outcomes. Do not claim a
  performance fix from smaller SPIR-V or a stubbed graph alone.
- On nodes where Vulkan tests are disabled, use HIP/OpenCL through the
  non-Vulkan parity host and perform Vulkan validation on an allowed host.
