# Plan: OpenCL path-tracing backend for lusdview

## Why

The Vulkan compute-BVH path tracer (`vk/shaders/raytrace_swbvh.comp`) is a
second, hand-maintained GLSL copy of the path tracer. It has two recurring
costs:

- **Driver compiler stability.** AMD's Windows Vulkan compiler (amdvlk, RX 570)
  crashes compiling the full MaterialX variant (access violation in
  `amdvlk64.dll`), or still hasn't finished after 15 minutes with optimization
  on. Large uber-shaders are where SPIR-V driver compilers are weakest.
- **Parity drift.** Every path-tracer fix lands three times (HIP/CUDA kernel,
  `raytrace.comp`, `raytrace_swbvh.comp`), and the swbvh copy lags. Recent
  examples: F82 metal tint, subsurface walk, area-light MIS.

An OpenCL backend would run the **same single-source kernel**
(`raytracer_kernel_src.txt`) that HIP, CUDA and now Metal run. Compute-only GPU
paths on AMD, Intel and NVIDIA would then get bit-for-bit the same algorithm,
compiled by the vendors' OpenCL (LLVM-based) compilers. Those compilers are
generally more robust with large kernels than the Vulkan pipeline compilers.

## Approach: reuse the Metal pattern (a hipew shim)

`metal/metal_hip_shim.mm` already shows that `HipRayTracer`'s host code can
drive another API unchanged when the hipew entry points are re-targeted. Do
the same for OpenCL in `opencl/opencl_hip_shim.cc`:

| hipew entry | OpenCL implementation |
|---|---|
| `hipInit`, `hipGetDeviceCount`, `hipDeviceGet[Name]`, `hipSetDevice` | `clGetPlatformIDs` / `clGetDeviceIDs` (GPU), one context and in-order queue per device |
| `hipMalloc` / `hipFree` | `clCreateBuffer`. Return a **fake device address**: a per-buffer base in a 64-bit table (`base = (slot+1) << 40`), so the host's pointer arithmetic (`dMatPbr_ + id*size`) keeps working |
| `hipMemcpyHtoD` / `DtoH[Async]` | `clEnqueueWrite/ReadBuffer` at `(addr - base)` offset, blocking |
| `hipHostMalloc` / `hipHostFree`, streams | malloc/free; streams map to the single queue |
| `hipMemGetInfo` | `CL_DEVICE_GLOBAL_MEM_SIZE` minus tracked allocations |
| `hiprtcCreate/Compile/GetCode…` | prepend an OpenCL compat prelude, rewrite the `trace` entry (as the Metal shim does), `clCreateProgramWithSource` + `clBuildProgram`. The build log becomes the program log |
| `hipModuleLaunchKernel` | `clSetKernelArg` per parameter: fake pointer → its `cl_mem` (NULL for 0), scalars and `Cam` by value; `clEnqueueNDRangeKernel` (global = grid×block, local = 8×8); `clFinish` |

Pointer arguments are always buffer bases (the host never passes an interior
pointer to the kernel), so mapping fake addresses to `cl_mem` handles per
argument is enough. OpenCL 1.2 is the target: no shared virtual memory (SVM),
so it works on Windows AMD, Intel and NVIDIA drivers alike.

Loading uses a small `clew`-style dynamic loader (as `hipew`/`cuew` do), so
builds need no OpenCL SDK and run where no ICD is installed.

## Kernel source changes (shared, CUDA/HIP behaviour unchanged)

The kernel is nearly C already. OpenCL C (1.2) needs:

1. **Address spaces.** `LU_DEV` → `__global`, `LU_TH` → nothing (private
   pointers are the default in 1.2). Already in place for Metal.
2. **References (10 parameters).** `mtlxBjMix`, `rndf`, `sampleLightPosition`,
   the light sampler (line ~655), `ptCosine`, `ptUniformSphere`, `ptSampleGgx`,
   `ptFresnelOpenPbr` (`const PtMat&`), `ptSampleHg`, and the line ~1426
   sampler. Convert them to pointers (`unsigned* seed`; `const PtMat* s`) with
   call-site `&`. This is a mechanical change, and CUDA/HIP/Metal stay
   identical.
3. **`nullptr` (3)** → `0`. **`static_assert` (1)** → behind `#ifndef __OPENCL_C_VERSION__`.
4. **Math names.** `fminf`/`fmaxf`/`sqrtf`… → prelude `#define`s to the OpenCL
   builtins (the Metal prelude list, reused); `__float_as_uint` →
   `as_uint`.
5. **`bool` in structs / `extern "C" __global__`**: handled by the entry
   rewrite. Struct layout must stay identical to the host's. Verify with
   host-side `sizeof`/`offsetof` checks plus a kernel-side layout probe kernel.

## Integration

- **Build:** `LUSDVIEW_WITH_OPENCL_RT` (default ON on Windows/Linux), adding
  `opencl/opencl_hip_shim.cc` and the clew loader to
  `lightusd_gpu_rt_common`.
- **Selection:** the HIP class gets a runtime backend switch, not a compile-time
  one, because HIP and OpenCL can both exist on one Linux box:
  `HipRuntimeInit(mask)` → `LusdviewOpenClShimInstall` when
  `--opencl-rt` (or `LUSDVIEW_RT_API=opencl`) is given. `--opencl-rt` implies the
  `--hip` code path, as `--metal-rt` does.
- **Compile cache:** store `clGetProgramInfo(CL_PROGRAM_BINARIES)` under the
  existing kernel cache directory, keyed by device name + driver version + source
  hash. Cold compile of a 3.4k-line kernel is expected to take seconds.
- **Watchdog (Windows TDR):** a 256² frame is a single short dispatch, but large
  frames may exceed the ~2 s timeout. The kernel already supports per-sample
  launches; add optional tiling (launch 256-row bands) when the device is a
  display GPU.
- **render-parity:** add a `lusdview-opencl` renderer (class `opencl`, run
  between HIP and Vulkan), plus `gpu.opencl` in `nodes.json` for `win` and
  `local`.

## Milestones

1. **Kernel C-ification (refs/nullptr/static_assert).** Linux HIP render
   bit-identical; Metal still compiles on the mba.
2. **Shim + loader, Linux first (ROCm OpenCL on the 9070 XT, or PoCL on CPU).**
   gold/plastic/glass/bubblegum match HIP to noise (<0.1% mean, same seed).
3. **Windows RX 570 (amdocl).** All four materials render with no crash and no
   hang. Record compile time.
4. **Cache, tiling, render-parity integration.** Commit with numbers.
5. Optional: Intel iGPU / NVIDIA OpenCL smoke runs.

## Risks

- **Compiler limits on old drivers.** The RX 570's OpenCL compiler is the PAL
  LLVM path shared with HIP, but older Windows drivers may still struggle with
  register pressure. Mitigate by building with `-cl-std=CL1.2` and adding an
  optional `-cl-opt-disable` fallback retried on build failure.
- **Fake-address arithmetic.** Any host code that passes an interior pointer to
  the kernel would break. Today none does: audit `trace()`'s arguments (all
  bases or 0) and assert in the shim.
- **Texture sampling.** The kernel samples texels from a byte buffer, not image
  objects, so no `image2d_t` work is needed.
- **Maintenance.** No new kernel copy. Only the prelude and the shim are
  OpenCL-specific.
