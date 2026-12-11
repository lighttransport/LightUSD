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
