// SPDX-License-Identifier: Apache-2.0
// lusdview — shared host-side scene build for the CUDA/HIP screenshot tracers.
// Flattens the DrawScene into world/local-space triangle SoA + per-prototype
// BLAS + a TLAS over instances, ready to upload to the device. The per-mesh
// geometry build (flatten + per-prototype BLAS) is parallelized across meshes;
// the result is byte-identical to a serial build. Both tracers call this and
// then just upload the arrays (the only per-backend difference).
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "moving_curves.hh"
#include "gpu_scene.hh"  // DrawScene
#include "rt_bvh.hh"     // Node
#include <memory>
#include "lightrt_c_gsplat.h"
#include "tydra/gsplat-tracer.hh"

namespace lusdview {

// 20 vec4 per light: 10 rows of packed DrawLightCPU params, 3 rows holding
// the world->environment rotation (rows of R^T; dome env sampling on miss),
// and 7 rows carrying the order-2 SH irradiance (27 floats, coeff-major RGB;
// the RT surface ambient term).
// --subd-direct: BLAS leaf refs at or above this address patch boxes
// (HostScene::subdBoxes) instead of triangles; kernel LU_SUBD_LEAF_BASE.
constexpr size_t kSubdLeafBase = size_t(1) << 28;
constexpr int kRtLightParamFloats = 80;
// Optional table after the light records (see AppendEnvironmentProposalTable):
// 32 environment cell weights, then their 32 running sums.
constexpr int kRtEnvironmentTableFloats = 64;
constexpr int kMaxRtLinkedLights = 32;

// Pack a DrawLightCPU into the vec4-friendly RT light layout. `mappedEnvmapTexture`
// is backend-specific: HostScene maps to its compact RT texture table, while
// raster/RT backends may pass their own texture slot id.
void PackRtLightParams(const DrawLightCPU& light, int mappedEnvmapTexture,
                       float* dst);
void PackRtMaterialConstants(const DrawMaterialCPU& material, float* pbr,
                             float* base, float* lightRt);
uint32_t RtLightCollectionMaskForMesh(const std::vector<DrawLightCPU>& lights,
                                      int meshIndex, bool shadow);

// Resolve the same bounded stage-order collection mask for a native point or
// curve carrier, which has an authored USD path but no mesh index.
uint32_t RtLightCollectionMaskForPath(const std::vector<DrawLightCPU>& lights,
                                      const std::string& carrierPath,
                                      bool shadow);

// Live progress for a (possibly background-threaded) scene build. Polled by the
// UI to show a responsive progress overlay during the multi-second build.
struct BuildProgress {
  std::atomic<int> phase{0};        // 0 geometry, 1 assemble, 2 TLAS, 3 upload, 4 done
  std::atomic<size_t> done{0};      // items completed in the current phase
  std::atomic<size_t> total{0};     // items in the current phase (0 = indeterminate)
  static const char* phaseName(int p) {
    switch (p) {
      case 0: return "building geometry";
      case 1: return "assembling scene";
      case 2: return "building TLAS";
      case 3: return "uploading to GPU";
      default: return "finalizing";
    }
  }
};

// Per-instance record (must match `Inst` in the trace kernel: all 4-byte fields).
constexpr int kInstCullBack = 1 << 30;  // Inst::instId: hide back faces from the camera
struct Inst {
  float w2o[12];   // world->object (affine inverse of o2w)
  float o2w[12];   // object->world (row-major 3x4)
  float tint[4];   // per-instance color/opacity
  int blasRoot;    // global node index of this instance's BLAS root
  int instId;      // stable instance id (instance-id AOV) | kInstCullBack
  uint32_t directLightMask;
  uint32_t shadowLightMask;
};

// Stable prototype geometry span for hardware RT acceleration builders.
// `triOffset`/`triCount` address HostScene's triangle-parallel arrays; instances
// refer to this table through HostScene::instancePrototype without changing the
// packed software-kernel Inst ABI.
struct HostPrototype {
  size_t triOffset{0};
  size_t triCount{0};
};

// Per-volume params (must match `VolParam` in the trace kernel).
struct HostVolParam {
  float invModel[16];
  float bmin[4];  // .w = level-set selector
  float bmax[4];  // .w = isovalue
  int dim[4];  // .xyz dims, .w = float offset into volDens
  float albedo[4];
  float emission[4];
};
static_assert(sizeof(HostVolParam) == 144, "RT volume host/device layout mismatch");

// Compact RT texture descriptor. offset indexes HostScene::texels as RGBA8 bytes.
struct HostTextureDesc {
  int offset{0};
  int width{0};
  int height{0};
  int wrapS{0};
  int wrapT{0};
  int srgb{0};
  int isUdim{0};
  int isPtex{0};
  int ptexCols{0};
  int ptexRows{0};
  int ptexTileEdge{0};
  int ptexRectTexelOffset{0};
  int ptexFaceCount{0};
  int ptexMipLevels{1};  // per-face chain entries packed in the atlas
  int mipCount{1};       // levels including this descriptor's base level
  int firstMip{-1};      // descriptor id of level 1; consecutive thereafter
  int imageSlot{-1};     // source VkImage slot for direct compressed Ptex sampling
  int udimLayer[100]{};  // texture descriptor ids for tiles 1001..1100
};
static_assert(sizeof(HostTextureDesc) == 468,
              "RT texture descriptor layout mismatch");

struct HostTextureTable {
  std::vector<uint8_t> texels;
  std::vector<HostTextureDesc> textures;
  std::vector<int> matTex;
  std::vector<float> matTexParam;
  std::vector<int> sourceToTable;
};

// Generic float/vector primvars expanded to triangle-corner order. Values are
// components floats per triangle vertex, so a value at hit barycentrics can be
// reconstructed without retaining DrawMeshCPU objects.
struct HostGeomProp {
  std::string name;
  uint32_t components{0};
  std::vector<float> values;
};

// Device-neutral lookup table for the CUDA/HIP graph interpreter. Values are
// stored as triangle-corner triples, so valueOffset is a float offset into the
// packed value stream and each triangle consumes 3 * components entries.
struct HostGeomPropDesc {
  uint32_t hash{0};
  uint32_t components{0};
  uint32_t valueOffset{0};
};

// A bounded analytic-Gaussian BVH range. Point attributes remain in one
// compact global stream; each range owns a local BVH root and order span so
// backends can build/traverse large fields incrementally without one monolithic
// point-BVH working set.
struct PointBvhChunk {
  int first{0};
  int count{0};
  int orderFirst{0};
  int bvhFirst{0};
  int bvhCount{0};
};

// Build the backend-neutral mipmapped texture table used by CUDA/HIP and
// Vulkan ray query. Handles decoded images, compressed-only inputs, sparse
// UDIM tiles, semantic material slots, UV transforms, and channel metadata.
void BuildHostTextureTable(const std::vector<DrawTextureCPU>& sourceTextures,
                           const std::vector<DrawMaterialCPU>& materials,
                           HostTextureTable* out,
                           const std::vector<DrawLightCPU>* lights = nullptr,
                           size_t maxTexelBytes = 0,
                           bool wideTexels = false);

// Texel formats, stored in HostTextureDesc::srgb bits 4..7 (bit 0 stays the
// sRGB transfer flag). Only the shared CUDA/HIP kernel decodes the wide ones,
// so only those backends ask BuildHostTextureTable for them.
constexpr int kTexFmtRgba8 = 0;    // 4 bytes/texel
constexpr int kTexFmtRgba16 = 1;   // unorm16 x4, 8 bytes/texel
constexpr int kTexFmtRgba16F = 2;  // half x4 (linear), 8 bytes/texel

// Build camera-independent solid approximations for Points and Curves. RT
// backends consume these; raster backends retain the original carriers and
// generate camera-facing billboards/ribbons at draw time.
// Build triangle proxies for point/curve carriers. Compact mode keeps the
// carrier coverage while using fewer tessellation segments for bounded RT
// previews; full mode preserves the higher-quality legacy proxy.
std::vector<DrawMeshCPU> BuildNonMeshRtProxyMeshes(const DrawScene& scene,
                                                  bool compact = false,
                                                  size_t maxTriangles = 0,
                                                  bool tessellateAnalytic = false,
                                                  bool skipGaussianPoints = false,
                                                  // Leave curves with control data
                                                  // out (--ribbon-curves).
                                                  bool skipRibbonCurves = false,
                                                  // Leave CarrierMotion::Round carriers out.
                                                  bool skipMoving = false);

// --ribbon-curves: one proxy mesh per curve prim with control data, one
// triangle per analytic ribbon segment (DrawMeshCPU::ribbon), world space.
std::vector<DrawMeshCPU> BuildRibbonProxyMeshes(const DrawScene& scene,
                                                bool skipMoving = false);

// Fully-built host scene, device-upload ready. Arrays mirror the kernel inputs.
struct HostScene {
  // Native Gaussian ellipse carriers: centers, major axes, normals, radii and
  // RGBA display color are parallel by point. These bypass triangle proxies.
  std::vector<float> pointCenters, pointMajorAxes, pointNormals;
  std::vector<float> pointRadii, pointColors;
  std::vector<int> pointOrder;
  std::vector<Node> pointBvh;
  std::vector<PointBvhChunk> pointChunks;
  size_t pointCount{0};
  // cols is RGBA per triangle vertex: displayColor.rgb + displayOpacity.
  std::vector<float> tris, nrms, cols, uv, uv1, infl, domw;
  // Optional authored tangent frame (3 floats/triangle corner), world space.
  // Empty when the mesh has no authored primvars:tangents.
  std::vector<float> tan, bin;
  std::vector<HostGeomProp> geomProps;
  std::vector<uint8_t> geo;
  // Per-triangle wireframe edge mask (bit0: edge v1v2, bit1: edge v2v0, bit2: edge
  // v0v1 is an original polygon edge). Lets the RT wireframe draw quad/ngon edges
  // and skip triangulation diagonals.
  std::vector<uint8_t> emask;
  std::vector<int> mat, face, domj;
  // Optional back-face material id per triangle. Empty when the scene has no
  // distinct back binding; entries < 0 fall back to mat. Keeping this sparse at
  // scene level avoids another 4 B/triangle on ordinary large scenes.
  std::vector<int> backMat;
  std::vector<Node> blas;       // BLAS nodes, rebased to the global arrays
  // --subd-direct (BuildHostScene subdDirect): per-mesh word blobs
  // (subd_words.hh) concatenated; 4 words per patch box (blob offset, patch,
  // rectangle code, mesh's first triangle), addressed by BLAS leaves
  // kSubdLeafBase + box; 4 words per subd mesh (first triangle, end, blob
  // offset, 0) in triangle order.
  std::vector<uint32_t> subdWords, subdBoxes, subdMeshes;
  std::vector<Node> tlas;       // TLAS nodes (root at 0)
  std::vector<Inst> instances;  // leaf-order (matches the TLAS)
  std::vector<HostPrototype> prototypes;
  std::vector<uint32_t> instancePrototype;
  std::vector<float> matPbr;
  std::vector<float> matBase;  // 3 floats/material; base color constant
  // 80 floats/material: vec4-friendly LightRT/OpenPBR constant fallback.
  // See lightrt_mtlx_bridge.hh PackLightRtOpenPBR.
  std::vector<float> matLightRt;
  // Packed MaterialX graph IR, kRtMaterialGraphFloats per material.
  std::vector<float> matGraph;
  // kRtMaterialTexSlots semantic slots/material. Packed inputs may map several
  // semantics to one texture; see lightrt_mtlx_bridge.hh for the stable order.
  std::vector<int> matTex;
  // UV affine rows, scale/bias vectors and scalar channel selectors. See
  // lightrt_mtlx_bridge.hh PackRtMaterialTextureParams.
  std::vector<float> matTexParam;
  int numMats = 0;
  std::vector<uint8_t> texels;
  std::vector<HostTextureDesc> textures;
  // Source DrawScene texture index -> packed table index (or -1). The CPU
  // PTex sampler uses it to pair table entries with their source descriptors.
  std::vector<int> sourceToTable;
  int numTextures = 0;
  // kRtLightParamFloats/light: type/flags/texture ids, transform basis,
  // derived radiance, shape size, shaping, shadow, dome metadata, IES LUTs,
  // and resolved GeometryLight triangle ranges.
  std::vector<float> lightParams;
  int numLights = 0;
  std::vector<float> volDens;
  std::vector<HostVolParam> volParams;
  int numVols = 0;
  size_t triCount = 0, instCount = 0, blasNodeCount = 0, tlasNodeCount = 0;
  bool truncated = false;
};

bool UpdateHostMaterialConstants(HostScene* scene, int materialId,
                                 const DrawMaterialCPU& material,
                                 std::string* err);

// Refit support: enough of the build's mapping to re-pose an existing
// HostScene in place when only VERTEX DATA changed (skin/morph re-pose; same
// meshes, same topology, same worlds). Recorded by BuildHostScene on request.
struct RefitMeshMap {
  size_t sceneMesh{0};        // index into DrawScene.meshes
  size_t triOffset{0};        // this mesh's block in HostScene.tris (tri index)
  std::vector<int> leafOrder; // output slot i holds original triangle leafOrder[i]
};
struct RefitInstanceMap {
  size_t sceneMesh{~size_t(0)};
  size_t sceneInstance{0};
  bool instanced{false};
};
struct RefitMap {
  bool valid{false};
  std::vector<RefitMeshMap> meshes;
  std::vector<RefitInstanceMap> instances;
};

// Build `out` from `scene`. `maxTris` caps unique prototype triangles, `maxInstances`
// caps the instance count (0 = unlimited). `displacementScale` bakes coarse
// UsdPreviewSurface displacement into the traced geometry (0 = none). Returns
// false (with *err) only when the scene has no triangles/instances.
// `refitOut` (optional) records the tri permutation per mesh so RefitHostScene
// can later re-pose `out` without a rebuild; only recorded when
// displacementScale == 0 (a displaced flatten cannot be refit -- it re-samples
// textures per pose).
bool BuildHostScene(const DrawScene& scene, size_t maxTris, size_t maxInstances,
                    float displacementScale, HostScene* out, std::string* err,
                    BuildProgress* progress = nullptr, RefitMap* refitOut = nullptr,
                    size_t textureBudgetBytes = 0,
                    const std::vector<uint8_t>* meshVisible = nullptr,
                    uint32_t purposeVisibleMask = 0x3u,
                    bool nativePointCarriers = true,
                    // Leave Gaussian carriers out (traced separately by the
                    // Cycles splat kernel, --gsplat-kernel cycles).
                    bool skipGaussianPoints = false,
                    // Pack HDR and 16-bit sources as wide texels (see
                    // kTexFmtRgba16*), converted at texel fetch.
                    bool wideTexels = false,
                    // Build catmullClark meshes that carry limit-surface
                    // patches (DrawMeshCPU::subd) as patch-box BLASes (HIP
                    // kernel LU_SUBD_DIRECT); see subdWords below.
                    bool subdDirect = false,
                    // Trace curves with control data (--ribbon-curves) as
                    // analytic ribbons (DrawMeshCPU::ribbon proxies).
                    bool ribbonCurves = false,
                    // Trace moving round carriers over a tree of their own
                    // (moving_curves.hh); receives its layout.
                    MovingCurveLayout* movingCurves = nullptr);

// Re-pose `hs` in place from `scene`'s CURRENT vertex data: rewrite tris/nrms
// in the recorded leaf order, then refit every BLAS/TLAS node bound over the
// UNCHANGED tree topology (children are appended after their parent by the
// builders, so one reverse-index sweep computes children before parents).
// Instance transforms are refreshed from the current DrawScene before instance
// AABBs are re-derived, so the same map supports object-transform animation as
// well as vertex deformation.
// Returns false (with *err) when the map is invalid or topology changed;
// the caller should fall back to a full build.
bool RefitHostScene(const DrawScene& scene, const RefitMap& map, HostScene* hs,
                    std::string* err);

// Compact BVH2 copies (WNode) of hs.blas and hs.tlas for the GPU traversal,
// and the instance table with blasRoot remapped to the wide BLAS. The TLAS
// root is wide node 0. False (with *err) if a leaf can't be encoded.
bool BuildWideBvhScene(const HostScene& hs, std::vector<WNode>* blas,
                       std::vector<WNode>* tlas, std::vector<Inst>* insts,
                       std::string* err);

// --gsplat-kernel cycles on the GPU backends: the Blender Cycles splat scene in
// the LightRT encoding (src/external/lightrt/lightrt_c_gsplat.h), shared by the
// Vulkan shader (raytrace.comp, bindings 15-18) and the CUDA/HIP kernel.
//   splats : 16 floats per splat: mu.xyz, opacity, A (row-major 3x3, world ->
//            unit Gaussian frame), radius, SH offset (uint bits, floats into
//            shData), meta (uint bits: degree | srgb << 2 | field << 8)
//   nodes  : 8 words per node: lo.xyz, hi.xyz (float bits), first, count;
//            count == 0 => inner node, children first and first + 1 (chunk
//            local); leaf splats first..first+count-1 (chunk local)
//   chunks : {nodeFirst, splatFirst} per BVH chunk
//   shData : 4-word header {dcBase, 0, fieldBase, 0} (uint bits),
//            per field 12 floats from fieldBase (row-major inverse linear
//            part, padded), the SH coefficients, then (dcBase != 0) animated
//            DC colour keys at dcBase + (splat * nkeys + key) * 3
struct GsplatGpuData {
  std::vector<float> splats;
  std::vector<uint32_t> nodes;
  std::vector<int32_t> chunks;
  std::vector<float> shData;
  uint32_t splatCount = 0, nodeCount = 0, chunkCount = 0;
  uint32_t nkeys = 1;  // motion keys: splats holds nkeys records per splat
  size_t skipped = 0;  // carriers without kernel data or culled splats
  size_t bytes() const {
    return splats.size() * 4 + nodes.size() * 4 + chunks.size() * 4 +
           shData.size() * 4;
  }
};

// Index-aligned Cycles splat motion keys from the carriers' kernel data:
// center = splats at the render time (SH + per-field transforms for radiance;
// placeholders keep indices aligned), keys = nkeys key-major LightRT records
// (nkeys > 1 when a carrier has motion keys across the camera shutter).
struct GsplatKeys {
  std::shared_ptr<lightusd::gsplat::GSplatTracer> center;
  std::vector<lrt_gsplat> keys;
  uint32_t nkeys = 1;
  size_t count = 0;
  // Animated DC colour (Cycles motion radiance_base): key-major
  // nkeys * count * 3; empty = render-time colour.
  std::vector<float> dc;
  size_t skipped = 0;
};
bool BuildGsplatKeys(const std::vector<DrawPointsCPU>& points, GsplatKeys* out);

// Collects every Gaussian carrier that has kernel data (LoadOptions::
// gaussianKernelData). Returns false when no splat survives.
bool BuildGsplatGpuData(const std::vector<DrawPointsCPU>& points, bool srgb,
                        GsplatGpuData* out);

bool BuildGsplatGpuData(const GsplatKeys& keys, bool srgb, GsplatGpuData* out);

// Device budget for the splat buffers: LUSDVIEW_GSPLAT_VRAM_MB, default 4 GiB.
uint64_t GsplatGpuBudgetBytes();

// ---- Device-upload preparation shared by the GPU path tracers (HIP/OpenCL/
// Metal via hipew, CUDA, Vulkan compute-BVH; D3D12 next) --------------------

// Pack MaterialX geomprops into the kernel lookup table: one descriptor per
// usable prop (1-4, 9 or 16 components, exactly valuesPerComponent values per
// component) and their values concatenated in order.
uint32_t MaterialXGeomPropHash(const std::string& name);  // lightrt_mtlx_bridge.hh
template <typename Prop, typename Desc>
void PackGeomProps(const std::vector<Prop>& props, size_t valuesPerComponent,
                   std::vector<Desc>* desc, std::vector<float>* values) {
  desc->clear();
  values->clear();
  for (const Prop& prop : props) {
    if (((prop.components < 1 || prop.components > 4) &&
         prop.components != 9 && prop.components != 16) ||
        prop.values.size() != valuesPerComponent * prop.components) continue;
    Desc d{};
    d.hash = MaterialXGeomPropHash(prop.name);
    d.components = prop.components;
    d.valueOffset = static_cast<uint32_t>(values->size());
    desc->push_back(d);
    values->insert(values->end(), prop.values.begin(), prop.values.end());
  }
}

// LUSDVIEW_GAUSSIAN_GPU_BUDGET_MB in bytes, or 0 when unset/invalid.
uint64_t GaussianGpuBudgetOverrideBytes();
// Budget for resident analytic-Gaussian buffers: the env override, else the
// free device memory less 256 MiB headroom (0 = unknown, no limit).
uint64_t GaussianGpuBudgetBytes(uint64_t freeDeviceBytes);
// Host bytes of the analytic-Gaussian point arrays the kernel consumes.
uint64_t GaussianHostBytes(const HostScene& hs);
// Move the point arrays (centers .. chunks, count) from one scene to another;
// the source keeps pointCount 0 (used for chunk paging).
void MoveGaussianPoints(HostScene* from, HostScene* to);
// Replace the analytic point arrays with the Cycles splat encoding (the
// kernel sees pointCount < 0 with this). Returns the kernel's chunk word:
// chunkCount | min(nkeys, 64) << 24.
int ApplyCyclesGsplats(GsplatGpuData* gs, HostScene* hs);
// After upload, a scene retained for refit keeps only tris/nrms/BVH/instances.
void DropUploadedHostArrays(HostScene* hs);

}  // namespace lusdview
