// SPDX-License-Identifier: Apache-2.0
// lusdview - HIP/ROCm ray tracing backend.
//
// The AMD counterpart of CudaRayTracer: a self-contained BVH path tracer
// (primary + one shadow ray) that runs on the HIP runtime loaded *at runtime*
// via hipew (no build-time ROCm link) and compiles its trace kernel at runtime
// via hiprtc. If HIP / hiprtc / a device is unavailable the tracer reports
// `initialized() == false` and the caller falls back to another backend.
//
// It shares the exact trace kernel source (raytracer_kernel_src.txt) and the 2-level
// BVH build with the CUDA backend; only the GPU runtime/driver calls differ.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "gpu_scene.hh"
#include "rt_camera.hh"
#include "path_trace.hh"
#include "rt_scene_build.hh"  // BuildProgress, HostScene, RefitMap

namespace lusdview {

class HipRayTracer {
 public:
  void setGsplatKernel(bool cycles, bool srgb) {
    gsplatCycles_ = cycles;
    gsplatSrgb_ = srgb;
  }
  void setGsplatShutterSegment(float center, float width) {
    gsSegCenter_ = center;
    gsSegWidth_ = width;
  }
  // --subd-direct: trace catmullClark meshes that carry limit-surface patches
  // (DrawMeshCPU::subd) directly (kernel LU_SUBD_DIRECT, LightRT Bezier
  // clipping). Set before init(): it selects the compiled programs (and keeps
  // the hardware BVH to 4-wide box nodes, whose leaves can hold patches).
  void setSubdDirect(bool on);
  void setRibbonCurves(bool on);
  bool subdDirect() const { return subdDirect_; }
  HipRayTracer() = default;
  ~HipRayTracer();

  HipRayTracer(const HipRayTracer&) = delete;
  HipRayTracer& operator=(const HipRayTracer&) = delete;

  // Runtime detection: load HIP + hiprtc via hipew, select a device, compile the
  // kernel. Returns false (with *err set) if anything is missing. Safe to call
  // once; subsequent calls are no-ops returning the cached result.
  bool init(std::string* err);
  static bool enumerateDevices(std::vector<std::string>* names,
                               std::string* err);
  bool selectDevice(int index, std::string* err);
  int deviceIndex() const { return device_; }
  bool initialized() const { return ready_; }
  // hiprtc counterpart of CudaRayTracer::reloadKernel. The scene stays live and
  // the old module is retained unless compilation and entry-point validation
  // both succeed.
  bool reloadKernel(const std::string& sourcePath, std::string* err);
  uint64_t kernelGeneration() const { return kernelGeneration_; }
  double lastKernelCompileMs() const { return lastKernelCompileMs_; }
  void setTextureBudgetBytes(size_t bytes) { textureBudgetBytes_ = bytes; }

  // Flatten `scene` into world-space triangles, build a BVH, and upload to the
  // device. See CudaRayTracer::build for the full contract. `retainForRefit`
  // keeps the host-side arrays + tri permutation so a later refit() can re-pose
  // without a rebuild (costs host memory; only worth it for deformable scenes).
  bool build(const DrawScene& scene, size_t maxTris, size_t maxInstances,
             std::string* err, float displacementScale = 0.0f,
             BuildProgress* progress = nullptr, bool retainForRefit = false,
             uint32_t purposeVisibleMask = 0x3u,
             GsplatGpuData* packedSplats = nullptr);
  bool updateMaterialConstants(int materialId,
                               const DrawMaterialCPU& material,
                               std::string* err);
  size_t triangleCount() const { return triCount_; }
  bool truncated() const { return truncated_; }

  // Re-pose the built scene from `scene`'s CURRENT vertices: rewrite tris/nrms
  // in leaf order, refit BLAS/TLAS bounds over the unchanged trees, and upload
  // only those four buffers (materials/textures/uvs stay resident). Requires
  // build(..., retainForRefit=true); returns false (fall back to build) when
  // refit is unavailable or the topology changed.
  bool refit(const DrawScene& scene, std::string* err);
  bool canRefit() const { return retained_ != nullptr && refitMap_.valid; }

  // Trace one frame. See CudaRayTracer::trace for the argument contract.
  bool trace(const float invViewProj[16], const float viewProj[16],
             const float camPos[3],
             const float lightDir[3], const float clearColor[3], float exposure,
             int renderMode,
             float depthScale, const float sceneMin[3], const float sceneExtent[3],
             int w, int h, std::vector<uint8_t>* rgba, std::string* err,
             int spp = 1, const RtCameraLens* lens = nullptr,
             const PathTraceSettings* pathTrace = nullptr,
             std::vector<float>* linearRgba = nullptr,
             uint32_t* renderedSamples = nullptr,
             float sceneTime = 0.0f, float sceneFrame = 0.0f,
             uint32_t accumulationStart = 0);

  const char* deviceName() const { return deviceName_.c_str(); }

 private:
  bool previewAlbedo_{false};
  void freeScene();
  void freeRuntime();

  // Opaque HIP handles (void* to avoid leaking hipew types into the header).
  bool ready_{false};        // device selected + kernel compiled
  void* module_{nullptr};    // hipModule_t
  void* kernel_{nullptr};    // hipFunction_t (trace): preview stage (every mode but path tracing)
  // Path-tracing stage: the same source compiled with LU_STAGE_PATH. Without
  // the preview modes beside it the integrator gets the registers to itself
  // (a combined kernel spills hundreds of VGPRs to scratch).
  void* pathModule_{nullptr};
  void* pathKernel_{nullptr};
  template <class CamT> void* StageKernel(const CamT& cam) const {
    const int flags = static_cast<int>(cam.lens[3] + 0.5f);
    const bool path = (flags & 0x800000) != 0 &&
                      static_cast<int>(cam.clear[3] + 0.5f) == 0;
    return path && pathKernel_ ? pathKernel_ : kernel_;
  }
  // Queue-driven wavefront (pt_wf2_*, as CudaRayTracer's WF2): the path
  // program holds pt_wf2_init/drain/gate; each other kernel is a program
  // of its own (wfModules_: intersect, shade, shadow, intersect-lean,
  // shadow-plain, regen).
  static constexpr int kWf2Programs = 6;
  static constexpr int kWf2Kernels = 7;  // init + the six programs' kernels
  void bindWf2();
  void freeWf2();
  bool compileWf2Programs(const char* source, std::string* err);
  bool respecializeWf2(int program, const std::vector<std::string>& defines);
  void specializeWf2();
  bool launchWf2(int w, int h, void** args, std::string* err);
  void* wfModules_[kWf2Programs]{};
  void* wf2Kernels_[kWf2Kernels]{};
  uint64_t wf2Vars_[kWf2Kernels]{};       // each program's luWf2
  uint64_t wf2SceneVars_[kWf2Kernels]{};  // each program's luPtScene
  size_t wf2SceneBytes_{0};
  void* wf2Compact_{nullptr};
  void* wf2Sort_[3]{};
  void* wf2Drain_{nullptr};
  void* wf2Gate_{nullptr};
  unsigned* wf2HostStop_{nullptr};  // page-locked: two chunks' stop flags
  void* wf2Events_[2]{};
  uintptr_t wf2Buffer_{0};
  size_t wf2BufferBytes_{0};
  unsigned wf2StateWords_{0};
  unsigned wf2DrainThreads_{0};
  bool wf2Ready_{false};
  // Per scene (build): the specialization inputs and what the programs
  // were last built for.
  bool sceneMaybeCutouts_{true};
  bool hwBvh8_{false};
  uint32_t hwTlasRoot_{0xffffffffu};  // BVH8 top level root id, or 0xffffffff (software TLAS)  // the compiled programs walk HwBvh8Node (LUSDVIEW_HIP_HWBVH=8 on gfx12)
  int graphMaterials_{0};
  int graphSlots_{64};
  uint32_t graphOps_[4]{};
  std::string wf2Specialized_[kWf2Programs];
  // Programs a specialization replaced: unloaded with the others in
  // freeWf2, not mid-run (rocprofv3 aborts on a mid-run hipModuleUnload).
  std::vector<void*> wf2Retired_;
  // LUSDVIEW_HIP_WF2_PROFILE=1: GPU time per WF2 kernel (event pairs, a
  // pool reused across launches), printed after each trace.
  std::vector<void*> wf2ProfEvents_;
  std::vector<const char*> wf2ProfNames_;
  void* stream_{nullptr};    // non-default hipStream_t for trace + readback
  void* hostOut_{nullptr};   // page-locked RGBA readback buffer
  size_t hostOutCap_{0};
  int device_{0};
  uint64_t kernelGeneration_{0};
  double lastKernelCompileMs_{0.0};

  // Device buffers (hipDeviceptr_t stored as uintptr_t).
  uintptr_t dTris_{0};       // float[9] positions per tri
  uintptr_t dNrms_{0};       // float[9] vertex normals per tri
  uintptr_t dCols_{0};       // float[9] per-vertex color per tri (base*displayColor)
  uintptr_t dGeo_{0};        // uint8 geometricNormal flag per tri
  uintptr_t dEmask_{0};      // uint8 wireframe edge mask per tri (orig-polygon edges)
  uintptr_t dMat_{0};        // material id per tri (GeomSubset shading + AOV)
  uintptr_t dBackMat_{0};    // optional back-face material id per triangle
  uintptr_t dMatPbr_{0};     // float[6] per material: metal,rough,emitRGB,alpha
  uintptr_t dMatBase_{0};    // float[3] per material: base color
  uintptr_t dMatLightRt_{0};  // float[80] per material: LightRT/OpenPBR params
  uintptr_t dMatGraph_{0};    // fixed-size per-material MaterialX graph IR
  uintptr_t dGeomPropDesc_{0};
  uintptr_t dGeomPropValues_{0};
  int geomPropCount_{0};
  uintptr_t dMatTex_{0};     // int[6]: base,metal,rough,normal,emissive,opacity
  uintptr_t dMatTexParam_{0}; // float[56] per material: texture UV/channel params
  int numMats_{0};           // material count (matPbr index bound)
  uintptr_t dLightParams_{0}; // float[32] per light: packed DrawLightCPU params
  int numLights_{0};
  uintptr_t dTexels_{0};     // RGBA8 texture texels
  uintptr_t dTextures_{0};   // HostTextureDesc[]
  int numTextures_{0};
  uintptr_t dUV_{0};         // float[6] per-vertex uv per tri (uv viz)
  uintptr_t dUV1_{0};        // float[6] per-vertex uv set 1 per tri (multi-UV AOV)
  uintptr_t dInfl_{0};       // float[3] per-vertex blendshape influence per tri
  uintptr_t dFace_{0};       // int source USD face id per tri (source-face-id AOV)
  uintptr_t dDomW_{0};       // float[3] per-vertex dominant skin weight per tri
  uintptr_t dDomJoint_{0};   // int provoking-vertex dominant joint per tri (skin-weights)
  uintptr_t dBlasNodes_{0};  // concatenated BLAS nodes (local-space geometry)
  uintptr_t dTlasNodes_{0};  // TLAS nodes over instance world AABBs
  uintptr_t dInstances_{0};  // Inst[] table (w2o,o2w,tint,blasRoot,instId)
  uintptr_t dHwBvh_{0};      // LUSDVIEW_HIP_HWBVH: HwBox4Node[] (rt_bvh.hh), all BLASes
  uintptr_t dHwRoots_{0};    // LUSDVIEW_HIP_HWBVH: per instance, its root in dHwBvh_
  // --subd-direct: HostScene::subdWords/subdBoxes/subdMeshes (module globals
  // luSubdWords/luSubdBoxes/luSubdMeshes).
  bool subdDirect_{false};
  bool ribbonCurves_{false};
  uintptr_t dSubdWords_{0}, dSubdBoxes_{0}, dSubdMeshes_{0};
  int subdMeshCount_{0};
  float subdEpsCone_{-1.0f};  // last value written to luSubdEpsCone
  bool writeSubdGlobals(std::string* err);
  uintptr_t dVolDens_{0};    // UsdVol: concatenated dense float density grids
  uintptr_t dVolParams_{0};  // UsdVol: VolParam[] (one per volume)
  uintptr_t dPointCenters_{0};
  uintptr_t dPointMajorAxes_{0};
  uintptr_t dPointNormals_{0};
  uintptr_t dPointRadii_{0};
  uintptr_t dPointColors_{0};
  uintptr_t dPointOrder_{0};
  uintptr_t dPointBvh_{0};
  uintptr_t dPointChunks_{0};
  uintptr_t dPointDepth_{0};
  int pointCount_{0};
  int pointChunkCount_{0};
  // --gsplat-kernel cycles (pointCount_ < 0 selects the kernel path).
  bool gsplatCycles_{false}, gsplatSrgb_{false}, gsActive_{false};
  float gsSegCenter_{-1.0f}, gsSegWidth_{1.0f};  // app shutter segment
  int numVols_{0};           // UsdVol: volume count
  uintptr_t dOut_{0};        // RGBA8 output image
  size_t outCap_{0};         // bytes currently allocated for dOut_
  uintptr_t dAccum_{0};      // float RGBA supersample accumulator (spp > 1)
  size_t accumCap_{0};       // bytes currently allocated for dAccum_
  size_t pointDepthCap_{0};

  size_t triCount_{0};       // unique prototype triangles (geometry stored once)
  size_t instCount_{0};      // total instances (TLAS leaves)
  size_t blasNodeCount_{0};
  size_t tlasNodeCount_{0};
  size_t nodeCount_{0};
  bool truncated_{false};
  std::string deviceName_;

  // Refit state (build(..., retainForRefit=true)): the host scene stays alive
  // so refit() can rewrite tris/nrms + node bounds in place and re-upload them.
  std::unique_ptr<HostScene> retained_;
  RefitMap refitMap_;
  size_t textureBudgetBytes_{0};
  bool pointPaging_{false};
  std::unique_ptr<HostScene> pointHost_;
};

}  // namespace lusdview
