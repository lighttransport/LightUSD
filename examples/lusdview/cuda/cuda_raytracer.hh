// SPDX-License-Identifier: Apache-2.0
// lusdview - CUDA ray tracing backend.
//
// A self-contained BVH path tracer (primary + one shadow ray) that runs on the
// CUDA driver API loaded *at runtime* via cuew (no build-time CUDA link) and
// compiles its trace kernel at runtime via NVRTC. If CUDA / NVRTC / a device is
// unavailable the tracer reports `available() == false` and the caller falls back
// to another backend.
//
// Geometry is stored once per prototype in local-space BLAS nodes, with a TLAS
// and affine instance records providing two-level traversal without expanding
// repeated instances into duplicate world-space triangles.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "cuda/cuda_moving_curves.hh"
#include "cuda/cuda_swept_spheres.hh"
#include "gpu_scene.hh"
#include "renderer.hh"
#include "rt_camera.hh"
#include "path_trace.hh"
#include "rt_scene_build.hh"  // BuildProgress, HostScene, RefitMap
#if defined(LUSDVIEW_HAVE_OPTIX)
#include "cuda/optix_runtime.hh"
#endif

namespace lusdview {

class CudaRayTracer {
 public:
  void setGsplatKernel(bool cycles, bool srgb) {
    gsplatCycles_ = cycles;
    gsplatSrgb_ = srgb;
  }
  void setGsplatShutterSegment(float center, float width) {
    gsSegCenter_ = center;
    gsSegWidth_ = width;
  }
  CudaRayTracer() = default;
  ~CudaRayTracer();

  CudaRayTracer(const CudaRayTracer&) = delete;
  CudaRayTracer& operator=(const CudaRayTracer&) = delete;

  // Runtime detection: load CUDA + NVRTC via cuew, create a context, compile the
  // kernel. Returns false (with *err set) if anything is missing. Safe to call
  // once; subsequent calls are no-ops returning the cached result.
  bool init(std::string* err);
  static bool enumerateDevices(std::vector<std::string>* names,
                               std::string* err);
  bool selectDevice(int index, std::string* err);
  int deviceIndex() const { return device_; }
  bool initialized() const { return ctx_ != nullptr; }
  // --subd-direct / --ribbon-curves: trace catmullClark limit surfaces and
  // BasisCurves analytically (kernel LU_SUBD_DIRECT, LightRT's patch kernel
  // as an NVRTC header), as the HIP backend does. Set before init(): it
  // selects the compiled programs. OptiX has no patch leaves, so these keep
  // the shared kernels (no OptiX transport, no WF2 hardware traversal).
  void setSubdDirect(bool on);
  void setRibbonCurves(bool on);
  bool subdDirect() const { return subdDirect_; }
  // --moving-curves: before init(), like the two above. updateMovingCurves
  // re-poses only them; false (with a reason) when the scene must be built anew.
  void setMovingCurves(bool on);
  bool updateMovingCurves(const DrawScene& scene, std::string* err, double* packMs = nullptr);
  bool optixAvailable() const {
#if defined(LUSDVIEW_HAVE_OPTIX)
    return optixRuntime_.attached();
#else
    return false;
#endif
  }
  const std::string& optixStatus() const { return optixStatus_; }
  int optixAbiVersion() const {
#if defined(LUSDVIEW_HAVE_OPTIX)
    return optixRuntime_.loaded() ? optixRuntime_.abiVersion() : 0;
#else
    return 0;
#endif
  }
  size_t optixGasBytes() const { return optixGasBytes_; }
  size_t optixIasBytes() const { return optixIasBytes_; }
  size_t optixAccelerationBytes() const {
    return optixGasBytes_ + optixIasBytes_;
  }
  const std::string& optixFallbackReason() const {
    return optixFallbackReason_;
  }
  // Compile `sourcePath` with NVRTC and atomically replace only the module and
  // trace entry point. Device scene/BVH/texture buffers remain resident; a
  // compile or module-validation failure keeps the previous kernel active.
  bool reloadKernel(const std::string& sourcePath, std::string* err);
  uint64_t kernelGeneration() const { return kernelGeneration_; }
  double lastKernelCompileMs() const { return lastKernelCompileMs_; }
  // Override the platform lusdview CUDA-kernel cache directory. An empty path
  // keeps the platform default (for example ~/.cache/lusdview/cuda on Linux).
  void setCacheDirectory(const std::string& path) { cacheDirectory_ = path; }
  // UsdVol media for the path tracer: `volumes` is a VdbVolumes and `lanes` its
  // LvLanes[LV_MAX] (lightrt/mtlxrender), `source` the text of
  // tinyvdb_bricks_device.h and light_volume.h. Call before init(); all three
  // are borrowed until build() returns. Only in builds with
  // LUSD_LIGHT_VOLUME_HOST (lusdrender).
  void setLightVolumes(const void* volumes, const void* lanes, int maxEvents,
                       const char* source) {
    lightVolumes_ = volumes; lightVolumeLanes_ = lanes;
    lightVolumeEvents_ = maxEvents; lightVolumeSource_ = source;
  }
  void setTextureBudgetBytes(size_t bytes) { textureBudgetBytes_ = bytes; }
  void setRtBackend(CudaRtBackend backend) { rtBackend_ = backend; }
  CudaRtBackend rtBackend() const { return rtBackend_; }
  bool usesOptixTransport() const { return lastUsedOptix_; }

  // Build prototype-local BLASes plus a world-space instance TLAS and upload
  // everything to the device. `maxTris` caps unique prototype triangles; 0 = no
  // cap. Returns false
  // on OOM / build failure. Replaces any previously built scene.
  // displacementScale > 0 bakes coarse UsdPreviewSurface displacement into the
  // traced geometry (ray tracers intersect real triangles, so displacement can't
  // be a shader effect here). 0 = no displacement.
  bool build(const DrawScene& scene, size_t maxTris, size_t maxInstances,
             std::string* err, float displacementScale = 0.0f,
             BuildProgress* progress = nullptr,
             bool retainForRefit = false,
             uint32_t purposeVisibleMask = 0x3u,
             GsplatGpuData* packedSplats = nullptr);
  bool refit(const DrawScene& scene, std::string* err);
  // Compiles for curves with values; before the kernels are compiled.
  void setCurveScalars(bool on);
  // --curve-lod: curves that do not move get fewer points, so that their surface
  // stays within this many pixels of where it was. 0: off. Before the scene build.
  void setCurveLod(float pixels) { curveLod_ = pixels; }
  // For the next trace; not while one runs on another thread.
  void setCurveDisplay(const CurveDisplay& display) { curveDisplay_ = display; }
  const CurveDisplay& curveDisplay() const { return curveDisplay_; }
  // Range of the scene's colour (or clip) values; null: it has none.
  const float* curveRange(bool clip) const { return dCurveValues_[clip] ? curveRange_[clip] : nullptr; }
  bool canRefit() const { return retained_ != nullptr && refitMap_.valid; }
  bool updateMaterialConstants(int materialId,
                               const DrawMaterialCPU& material,
                               std::string* err);
  size_t triangleCount() const { return triCount_; }
  bool truncated() const { return truncated_; }
  size_t deviceUsedBytes() const { return deviceUsedBytes_; }
  size_t deviceTotalBytes() const { return deviceTotalBytes_; }
  double lastTraceMs() const { return lastTraceMs_; }

  // Trace one frame. `invViewProj` is the column-major inverse(proj*view) (16
  // floats), `camPos`/`lightDir` are 3-float world vectors (lightDir points toward
  // the light), `clearColor` is the 3-float background. Writes a top-down RGBA8
  // image (row 0 = top) of size w*h*4 into *rgba. Returns false on launch failure.
  // renderMode mirrors RenderMode (0=shaded, 1=wireframe, 2=normals, 3=material-id,
  // 4=geom normal, 5=uv, 6=depth). depthScale normalizes the depth AOV.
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
  bool uploadLightVolumes(std::string* err);
  const void* lightVolumes_{nullptr};
  const void* lightVolumeLanes_{nullptr};
  const char* lightVolumeSource_{nullptr};
  int lightVolumeEvents_{0};
  std::vector<uintptr_t> dLightVolumes_;

  // Opaque CUDA handles (void* to avoid leaking cuew/driver types into the header).
  void* ctx_{nullptr};       // CUcontext
  void* greenCtx_{nullptr};  // CUgreenCtx when the SM count is limited
  void* module_{nullptr};    // CUmodule
  void* kernel_{nullptr};    // CUfunction (trace, preview stage)
  // The camera rays of --moving-curves previews: CUmodules and CUfunctions of
  // primary_curves, primary_rest and, for hardware swept spheres in place of the
  // first, primary_rays. The first null: trace() traces them.
  void* primaryModules_[6] = {};
  void* primaryKernels_[6] = {};
  uintptr_t dPrimary_{0};  // LuPrimaryHit (20 bytes) per pixel
  size_t primaryCap_{0};
  int primaryCurves_[2] = {-1, -1};  // the curves' patch box and instance
  std::vector<int> primaryMaterials_;  // the curves' materials
  bool primaryRest_{false};            // the scene has other geometry
  bool sceneTransmits_{false};         // materials that rays pass through
  bool sceneLean_{false};              // nothing that LU_LEAN programs leave out
  int shadowLights_{0};                // lights that cast shadows
  void loadPrimaryPrograms(bool rest, bool rays, bool shadows);
  void createSweptSpheres(int triOffset, const std::vector<float>& clipValues);
  void poseSweptSpheres();
  // Rays through transparent curves on the swept spheres too. Per carrier the constants
  // of its layers and its material; layerColors_ holds colour and opacity.
  void createSweptLayers(const HostScene& hs);
  bool uploadSweptLayers(std::string* why);
  bool setLayerMaterial(CudaSweptSpheres::LayerRecord* r, const float* pbr, const float* base, const float* lightRt) const;
  std::vector<CudaSweptSpheres::LayerRecord> layerRecords_;
  std::vector<int> layerMaterials_;
  // Whether all but the curves is opaque or has holes: then it ends the layers.
  static bool RestIsOpaque(const HostScene& hs, size_t curvesFirst, size_t curvesCount, int curvesInstance);
  float layerTint_[4] = {1, 1, 1, 1};  // of the curves' instance
  void freePrimaryPrograms();
  // Compiles `stage` with `defines` as `name`, or takes it from the disk cache.
  void* loadStageProgram(const char* name, const char* stageName, const char* stageDefine,
                         const std::vector<std::string>& defines, bool* cachedOut,
                         const std::string& sourcePrefix);
  // The frame's hit buffer; lights: whose shadow rays the swept spheres trace;
  // skip: no ray of the frame may walk the curves' tree.
  // layers: the rays go on through transparent curves.
  bool preparePrimary(int w, int h, bool use, int lights, bool skip, bool layers, std::string* err);
  void* pathModule_{nullptr};  // CUmodule (path-tracing stage)
  void* pathKernel_{nullptr};  // CUfunction (trace, path-tracing stage)
  // pt_wf2_* stage programs (kWf2Stages, stages 2-7).
  void* wfModules_[6]{};  // CUmodule
  bool sceneMaybeCutouts_{true};  // a mask-mode or back-face material: cutout tests
  // Queue-driven wavefront (pt_wf2_*, default; LUSDVIEW_CUDA_WF2=0: off): its descriptor
  // (kernel LuWf2) and one buffer for state, shadow records and queues.
  using Wf2Desc = RtWf2Desc;
  // init, intersect, shade, shadow, intersect_lean, shadow (no cutouts), regen
  static constexpr int kWf2Kernels = 7;
  void* wf2Compact_{nullptr};  // pt_wf2_compact
  void* wf2Drain_{nullptr};
  void* wf2Gate_{nullptr};       // pt_wf2_gate
  // Hardware traversal for WF2 (OptiX): pt_wf2_intersect_hw finishes the lean
  // intersect after __raygen__wf2_closest; the raygen programs' SBT records
  // and launch parameters; the state offsets they use (luWf2HwOffsets).
  void* wf2Hw_{nullptr};
  uint32_t wf2HwOffsets_[8]{};
  uintptr_t dOptixWf2Raygen_{0};
  uintptr_t dOptixWf2Params_{0};
  bool sceneShadowLinked_{false};  // an instance not linked to every light
  bool wf2HwLogged_{false};
  bool wf2HardwareReady() const;
  void* wf2Sort_[3]{};           // pt_wf2_hist, pt_wf2_scan, pt_wf2_scatter
  int graphMaterials_{0};        // materials with a graph route
  uint32_t graphOps_[4]{};       // graph ops the scene uses (bit op)
  uint32_t shadeOps_[4]{~0u, ~0u, ~0u, ~0u};  // ops of the loaded shade program
  bool liveSource_{false};       // kernels were live-reloaded from a file
  int graphSlots_{1};            // most value slots a scene graph needs
  int shadeSlots_{0};
  std::string graphShapeSrc_;     // generated LU_GRAPH_SHAPES prefix (mtlx_graph_shapes.hh)
  uint64_t graphShapeKey_{0};
  uint64_t shadeShapeKey_{0};
  bool travUnified_[6]{};        // wfModules_[k] built with LU_TRAV_UNIFIED=1
  bool regenNoVolumes_{false};   // wfModules_[5] built with LU_NO_VOLUMES            // LU_GRAPH_SLOTS of the loaded shade program
  void specializeWf2Shade();
  void specializeWf2Traversal();
  void specializeWf2Regen();
  bool respecializeWf2(int stage, const char* name, const std::vector<std::string>& defines,
                       bool* cached, const std::string& sourcePrefix = std::string());
  unsigned* wf2HostStop_{nullptr};  // pinned: stop flags read back per chunk
  void* wf2Events_[2]{};
  unsigned wf2DrainThreads_{0};  // live paths at or under which pt_wf2_drain takes over
  void* wf2Kernels_[kWf2Kernels]{};
  uint64_t wf2Vars_[kWf2Kernels]{};       // luWf2 in each kernel's module
  uint64_t wf2SceneVars_[kWf2Kernels]{};  // luPtScene in each kernel's module
  size_t wf2SceneBytes_{0};
  uint64_t wf2Buffer_{0};
  size_t wf2BufferBytes_{0};
  unsigned wf2StateWords_{0};
  bool wf2Ready_{false};
  void bindWf2();
  bool launchWf2(int w, int h, void** args, std::string* err);
  // The stage program a frame launches: path tracing (cam.lens[3] path flag
  // and no clear pass) or preview. Mirrors the branch at the top of trace().
  template <class CamT> void* StageKernel(const CamT& cam) const {
    const int flags = static_cast<int>(cam.lens[3] + 0.5f);
    const bool path = (flags & 0x800000) != 0 &&
                      static_cast<int>(cam.clear[3] + 0.5f) == 0;
    return path && pathKernel_ ? pathKernel_ : kernel_;
  }
  void* stream_{nullptr};    // non-default CUstream for trace + readback
  void* hostOut_{nullptr};   // page-locked RGBA readback buffer
  size_t hostOutCap_{0};
  int device_{0};
  int deviceArch_ = 0;  // sm_XX of the device, for nvJitLink SASS
  int compileArch_{0};
  uint64_t kernelGeneration_{0};
  double lastKernelCompileMs_{0.0};
  double lastTraceMs_{0.0};

  // Device buffers (CUdeviceptr stored as uintptr_t).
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
  // 2-level instancing: per-prototype BLAS nodes (concatenated, global-rebased) +
  // a TLAS over per-instance world AABBs + the instance table.
  uintptr_t dBlasNodes_{0};  // concatenated BLAS nodes (local-space geometry)
  uintptr_t dTlasNodes_{0};  // TLAS nodes over instance world AABBs
  uintptr_t dInstances_{0};  // Inst[] table (w2o,o2w,tint,blasRoot,instId)
  std::vector<uintptr_t> dOptixGases_;
  std::vector<uint64_t> optixGasHandles_;
  std::vector<size_t> optixGasOutputBytes_;
  size_t optixGasBytes_{0};
  bool optixGasUpdateEnabled_{false};
  uintptr_t dOptixInstances_{0};
  uintptr_t dOptixIas_{0};
  uint64_t optixIasHandle_{0};
  size_t optixIasBytes_{0};
  uintptr_t dOptixSbt_{0};
  uint32_t optixSbtMissOffset_{0};
  uint32_t optixSbtHitOffset_{0};
  uint32_t optixSbtHitStride_{0};
  uint32_t optixSbtHitCount_{0};
  bool optixCameraProbeDone_{false};
  bool optixRefitLogged_{false};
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
  // --subd-direct / --ribbon-curves: HostScene::subdWords/subdBoxes/subdMeshes
  // (module globals luSubdWords/luSubdBoxes/luSubdMeshes/luSubdMeshCount).
  bool subdDirect_{false};
  bool ribbonCurves_{false};
  bool movingCurves_{false};
  CudaMovingCurves moving_;
  CudaSweptSpheres swept_;
  // --curve-color-by, --curve-clip-by
  CurveDisplay curveDisplay_;
  float curveRange_[2][2]{{0.0f, 1.0f}, {0.0f, 1.0f}};  // of the colour and the clip values
  uintptr_t dCurveValues_[2]{0, 0};
  bool curveValuesOwned_[2]{false, false};  // else another's buffer
  uintptr_t dCurveRecords_{0}, dCurveColors_{0};
  bool curveColorsOwned_{false};
  uintptr_t dCurveMap_{0};
  size_t curveBytes_{0};  // of the records, colours and values
  int curveMapLoaded_{-1};
  int curveFirstTri_{0};
  bool applyCurveDisplay(float timeCode, std::string* err);
  MovingCurveLayout movingLayout_;  // of the curves on the device
  float curveLod_{0.0f};
  CurveSource curveFull_;  // with curveLod_: all points
  CurveView curveView_;    // that movingLayout_ is for
  bool curveViewSet_{false};
  bool curvesSwept_{false};  // swept spheres traced them when the scene was built
  size_t curveColorBytes_{0};
  void freeCurves();
  void logCurveBytes() const;
  CurveSource simplifiedCurves(const CurveView& view) const;
  bool uploadCurves(const DrawScene* scene, const std::vector<float>& points, const std::vector<float> values[2],
                    std::string* err);
  bool updateCurveLod(const float invViewProj[16], const float camPos[3], int w, int h, std::string* err);
  uint32_t movingPurposeMask_{0};
  uintptr_t dSubdWords_{0}, dSubdBoxes_{0}, dSubdMeshes_{0};
  int subdMeshCount_{0};
  float subdEpsCone_{-1.0f};  // last value written to luSubdEpsCone
  bool writeSubdGlobals(std::string* err);
  bool buildCurveTree(std::string* err);
  bool writeSubdEpsCone(const float invViewProj[16], const float camPos[3], int w,
                        std::string* err);
  float gsSegCenter_{-1.0f}, gsSegWidth_{1.0f};  // app shutter segment
  bool sceneAllLevelSetVolumes_{true};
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
  std::string optixStatus_{"not built"};
  std::string optixFallbackReason_;
  CudaRtBackend rtBackend_{CudaRtBackend::Auto};
  bool lastUsedOptix_{false};
  bool sceneHasMaterialGraphs_{false};
#if defined(LUSDVIEW_HAVE_OPTIX)
  OptixRuntime optixRuntime_;
#endif
  std::string cacheDirectory_;
  size_t textureBudgetBytes_{0};
  size_t deviceUsedBytes_{0};
  size_t deviceTotalBytes_{0};
  bool pointPaging_{false};
  std::unique_ptr<HostScene> pointHost_;
  std::unique_ptr<HostScene> retained_;
  RefitMap refitMap_;
};

}  // namespace lusdview
