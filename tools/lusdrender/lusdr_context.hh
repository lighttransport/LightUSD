// SPDX-License-Identifier: Apache-2.0
// lusdrender — the RenderContext aggregator (persistent render state shared by
// the core-loader pipeline) plus the cross-TU function prototype surface (added
// as the monolith is split into per-module .cc files).
#pragma once

#include <chrono>
#include <atomic>
#include <cstdint>
#include <functional>

#include "eval/value-clip.hh"
#include "tydra/render-extract.hh"
#include "lusdr_types.hh"
#ifdef HAVE_CUDA_RT
#include "gpu_scene.hh"
#endif

namespace lusdr {

struct GeneratedMeshCore;
bool RefinePreviewMeshCore(
    const lightusd::UsdPrim &prim,
    const lightusd::tydra::ValueArrayRead<float> &points,
    const lightusd::tydra::ValueArrayRead<int32_t> &counts,
    const lightusd::tydra::ValueArrayRead<int32_t> &indices,
    const lightusd::tydra::MeshFloatAttribute *st, double time,
    GeneratedMeshCore *out, std::vector<uint32_t> *face_source);
struct MixedGsplatFrame;

// -frames reuse on the flat (non-instanced) path: the frame's mesh jobs with
// their resolved materials and each job's triangle run, so a later frame can
// re-stream only the jobs that change and rebuild only their BVH chunks
// (UpdateFlatFrame).
struct FlatFrameCache {
  bool valid{false};
  std::vector<MeshJobCore> jobs;      // material-resolved, GeomSubset-expanded
  std::vector<size_t> first, count;   // triangle run of each job
  std::vector<Bounds> job_bounds;     // each job's streamed bounds
  std::vector<char> dynamic;          // re-stream every frame (deforming data)
  bool want_openpbr{false};
};

struct RenderContext {
  lightusd::Stage stage;  // keeps the lazy point/index arrays alive
  // Loader used by procedural/value-clip curves. It is populated while the
  // composed session is still alive so relative clip assets can use its layer
  // dependency anchors.
  lightusd::ValueClipStageLoader clip_stage_loader;
  // Flat (no-instance) path buffers: default allocator so the shared
  // Shade/RenderImage signatures stay std::vector. The big, OOM-prone instanced
  // geometry lives in the budget-tracked Blas buffers below.
  std::vector<float> vertices;  // packed triangle positions (flat-path BVH input)
  std::vector<FlatTri> tris;    // slim per-triangle: geometry + purpose + mat_id
  std::vector<TriMat> flat_mats;  // flat-path material table (one per mesh-job)
  std::vector<lightusd::tydra::LightRtOpenPBRParams> flat_openpbr_mats;
  std::vector<Texture> textures;  // diffuse textures referenced by flat_mats[].tex_id
  std::vector<float> tri_uvs;  // 6 floats/tri (parallel to tris); empty if none
  std::vector<float> tri_uvs1;  // second UV set, parallel to tri_uvs; or empty
  std::vector<MtlxGeomPropRequest> mtlx_geomprop_requests;
  std::vector<float> tri_geomprops;
  ByteVec tri_geomprops_valid;
  ByteVec tri_colors;  // 12 bytes/tri (per-corner RGBA8); empty if none
  std::vector<float> tri_normals;  // 9 floats/tri (per-corner normals); empty if none
  std::vector<VolumeData> volumes;  // UsdVol volumes (OpenVDB) for raymarching
  Bounds bounds;
  Bounds geometry_bounds;
  RTPreviewStats stats;
  lrt_tri_scene *scene{nullptr};  // owned flat BVH (no-instance path)
  std::vector<TriangleSceneChunk> triangle_chunks;
  // Two-level (instanced) BVH path: built when the composed scene has native
  // instances. blas[0] is the base (non-instanced) geometry; blas[1..] are the
  // unique prototypes. instances[] place them; tlas is the top-level BVH.
  std::vector<Blas> blas;
  std::vector<InstanceRT> instances;
  lrt_tlas *tlas{nullptr};
  bool use_tlas{false};
  DirectScene direct;             // empty for the core path
  LightCache lights;              // empty -> camera-headlight fallback
  IblCache ibl;                   // image-based lighting (--env / DomeLight)
  lusdr::Axis up_axis{lusdr::Axis::Y};
  CameraFrame camera;
  std::vector<BackPlateImage> backplates;
  Options opt;  // mutable render parameters (width/height/ambient/bg/...)
  int width{960};
  int height{540};
  // Time at which geometry + transforms are evaluated (NaN = default value).
  double frame_time{std::numeric_limits<double>::quiet_NaN()};
  // Once the initial extraction has proved that rendered Mesh geometry is
  // static, authored non-time-sampled geometry can be dropped from the
  // composed Stage. Animated scenes retain it for per-frame re-streaming.
  bool geometry_animated{false};
  // Set by a run that renders one time and exits: nothing extracts geometry or
  // materials again, so their scene data is dropped once consumed.
  bool single_frame{false};
  std::chrono::steady_clock::time_point created{std::chrono::steady_clock::now()};
  FlatFrameCache flat_frame;  // -frames reuse (flat path only)
  size_t released_static_geometry_bytes{0};
  double load_seconds{0.0}, stream_seconds{0.0}, bvh_seconds{0.0};

  // Free the TLAS before the BLAS scenes it references (blas[] destructs after
  // this body runs).
  ~RenderContext() {
    if (tlas) lrt_tlas_free(tlas);
    if (scene) lrt_tri_scene_free(scene);
  }
  RenderContext() = default;
  RenderContext(const RenderContext &) = delete;
  RenderContext &operator=(const RenderContext &) = delete;
};

// ---- lusdr_args.cc / lusdr_material.cc ----
bool ParseIntStrict(const std::string &s, int *out);

bool ParseFloatStrict(const std::string &s, float *out);

bool ParseDoubleStrict(const std::string &s, double *out);

bool ParseColor(const std::string &s, Vec3 *out);

void PrintUsage(const char *prog);

bool ParseArgs(int argc, char **argv, Options *opt);







// ---- lusdr_lighting.cc ----
void AppendPowerCdf(std::vector<PreviewLight> *lights, std::vector<float> *cdf);

Vec3 DirectionFromLatlong(float u, float v);

void LatlongUV(const Vec3 &dir, float *u, float *v);

Vec3 SampleEnvNearest(const EnvImage &img, float u, float v);

Vec3 SampleEnv(const EnvImage &img, const Vec3 &dir);


// Resample a light-probe environment (UsdLux texture:format "mirroredBall" = 2
// or "angular" = 3, the RenderLight::DomeTextureFormat values) into the latlong
// layout every sampler here assumes; other formats pass through untouched.
// Same probe mapping as lusdview's TexToolsProbeToEquirect, so both tools read
// a probe identically.
EnvImage RemapProbeToLatlong(EnvImage &&env, int format);

EnvImage ConvolveDiffuseEnv(const EnvImage &env, int width, int height);

EnvImage PrefilterEnvMip(const EnvImage &env, int width, int height,
                         float roughness);

float RadicalInverseVdc(uint32_t bits);

Vec3 ImportanceSampleGGX(float xi0, float xi1, float roughness, const Vec3 &n);

float GeometrySchlickGGX(float ndotv, float roughness);

float GeometrySmith(float ndotv, float ndotl, float roughness);

void BuildBrdfLut(int size, IblCache *ibl);

bool BuildIblFromEnv(EnvImage &&env, IblCache *ibl);
// -ibl envmap: switch BuildIblFromEnv to the vendored envmap-library backend
// (opt-in; no-op when built without LUSDR_WITH_TEXTOOLS).
void SetIblBackendEnvmap(bool enabled);
// -usdrecordLook: build Storm's dome-light maps (cubemap-density prefilter).
void SetIblStorm(bool enabled);


// `lookup_only`: the caller reads single pixels (Pixel, SampleEnv), so a half-float
// file may be kept packed, without `pixels`.
bool LoadEnvImageFromFile(const std::string &path, const Vec3 &scale,
                          EnvImage *out, bool lookup_only = false);
bool LoadBackPlateImage(const std::string &color_path,
                        const std::string &alpha_path,
                        const std::string &depth_path,
                        BackPlateImage *out);

// Bilinear latlong lookup (longitude wraps, latitude clamps), for the small
// prefiltered and irradiance maps.
Vec3 SampleEnvBilinear(const EnvImage &img, const Vec3 &dir);
Vec3 SampleIblMip(const std::vector<EnvImage> &mips, const Vec3 &dir,
                  float roughness);

void SampleBrdfLut(const IblCache &ibl, float ndotv, float roughness, float *a,
                   float *b);








// ---- lusdr_geom.cc ----
void ExpandBoundsByVolume(const std::vector<VolumeData> &vols, Bounds *b);
lusdr::Axis GetUpAxis(const std::string &up);


matrix4d MatrixForPath(const std::unordered_map<std::string, matrix4d> &map,
                       const std::string &path);

Vec3 TransformNormal(const matrix4d &inv_world, const Vec3 &n);

int AxisIndex(lusdr::Axis axis);

Vec3 AxisVec(lusdr::Axis axis);

float Coord(const Vec3 &v, int axis);

Vec3 WithCoord(Vec3 v, int axis, float c);

Vec3 RadialPart(Vec3 v, int axis);

bool SolveQuadratic(float a, float b, float c, float *t0, float *t1);

bool IntersectTriangleMT(const Vec3 &o, const Vec3 &d, const Vec3 &a,
                         const Vec3 &b, const Vec3 &c, float tmin,
                         float tmax, float *t);

bool IntersectTetPrim(const TetPrim &tet, const Vec3 &o, const Vec3 &d,
                      float tmin, float tmax, float *best_t, Vec3 *normal);

int TetUserIntersect(const lrt_ray *ray, uint32_t prim_id, void *user,
                     float *t, float *u, float *v);

int TetUserOccluded(const lrt_ray *ray, uint32_t prim_id, void *user);

bool AcceptT(float t, float tmin, float tmax, float *best);

bool IntersectDirectShape(const DirectShape &shape, const Vec3 &ray_org,
                          const Vec3 &ray_dir, float tmin, float tmax,
                          DirectHit *hit);

float TriangleArea(const Vec3 &p0, const Vec3 &p1, const Vec3 &p2);

// ---- lusdr_integrator.cc ----
bool PurposeVisible(uint32_t purpose_bit, uint32_t purpose_mask);
unsigned WorkerThreadCount(int requested);
int PurposeAnyHitFilter(void *user, uint32_t prim_id, float, float, float);

// Back-face culling of single-sided triangles in the CPU visibility walk
// (default on; -usdrecordSidedness turns it off for the whole render).
void SetCullSingleSidedBackFaces(bool cull);
bool CullSingleSidedBackFaces();
// Smooth (Storm-style) normals for polygonal meshes without valid authored
// normals; default off (flat). -usdrecordNormals turns it on.
void SetSmoothFallbackNormals(bool smooth);
// -usdrecordLook Storm emulation shared by the loader: black useMetadata wrap,
// point-light stand-ins for shaped lights.
void SetStormLook(bool on);
void ResetDisplayPrimvarTime();
bool StormLookCore();

bool IntersectVisibleTriangles(
    lrt_tri_scene *scene, const std::vector<FlatTri> &tris,
    const lrt_ray &ray, uint32_t purpose_mask, lrt_hit *hit,
    size_t tri_first = 0, size_t tri_count = (std::numeric_limits<size_t>::max)());

bool IntersectVisibleTriangleChunks(
    const std::vector<TriangleSceneChunk> &chunks,
    const std::vector<FlatTri> &tris, const lrt_ray &ray,
    uint32_t purpose_mask, lrt_hit *hit);

bool Occluded(lrt_tri_scene *scene, const std::vector<FlatTri> &tris,
              const Vec3 &p, const Vec3 &n, const Vec3 &l, float max_t,
              const DirectScene *direct, uint32_t purpose_mask,
              const std::vector<TriangleSceneChunk> *chunks = nullptr);

bool OccludedTLAS(const lrt_tlas *tlas, const Vec3 &p, const Vec3 &n,
                  const Vec3 &l, float max_t);

bool IntersectDirectScene(const DirectScene *direct, const Vec3 &ray_org,
                          const Vec3 &ray_dir, float tmin, float tmax,
                          DirectHit *best);

Vec3 PerturbNormalStorm(const Vec3 &p0, const Vec3 &p1, const Vec3 &p2,
                        const Vec3 &N, float u0, float v0, float u1, float v1,
                        float u2, float v2, const Vec3 &Nt);

Vec3 SampleTangentNormal(const Texture &nm, float u, float v, float lod);

float TextureLod(float dudx, float dvdx, float dudy, float dvdy, int w, int h);

bool ComputeUVFootprint(const Vec3 &org, const Vec3 &dir, const RayDiff &rd,
                        const Vec3 &p0, const Vec3 &p1, const Vec3 &p2,
                        const Vec3 &N, float u0, float v0, float u1, float v1,
                        float u2, float v2, float *dudx, float *dvdx,
                        float *dudy, float *dvdy);

bool ResolveTLASHit(const lrt_tlas_hit &th, const std::vector<Blas> &blas,
                    const std::vector<InstanceRT> &instances,
                    const std::vector<Texture> *textures, const Vec3 &ray_org,
                    const Vec3 &ray_dir, const RayDiff &rd, TriInfo *out,
                    const lightusd::tydra::LightRtOpenPBRParams **out_openpbr =
                        nullptr);

bool WriteLinearPathImage(const std::string &path, const std::vector<float> &rgba,
                          int width, int height);

uint8_t ToSRGB8(float linear, bool srgb_display_transform);

void MakeRay(const CameraFrame &camera, float aspect, float sx, float sy,
             Vec3 *org, Vec3 *dir);


Vec3 CompositeVolumes(const std::vector<VolumeData> &vols, const Vec3 &worg,
                      const Vec3 &wdir, Vec3 bg);

lightusd::Image RenderImage(lrt_tri_scene *scene, const DirectScene *direct,
                            const std::vector<FlatTri> &tris,
                            const std::vector<TriMat> &mats,
                            const LightCache &lights, const IblCache *ibl,
                            const CameraFrame &camera, const Options &opt,
                            int height,
                            const std::vector<Texture> *textures = nullptr,
                            const std::vector<float> *tri_uvs = nullptr,
                            const std::vector<float> *tri_uvs1 = nullptr,
                            const lrt_tlas *tlas = nullptr,
                            const std::vector<Blas> *blas = nullptr,
                            const std::vector<InstanceRT> *instances = nullptr,
                            const ByteVec *tri_colors = nullptr,
                            const std::vector<float> *tri_normals = nullptr,
                            const std::vector<VolumeData> *volumes = nullptr,
                            const std::vector<lightusd::tydra::LightRtOpenPBRParams>
                                *openpbr_mats = nullptr,
                            const std::vector<TriangleSceneChunk> *triangle_chunks = nullptr,
                            const std::vector<BackPlateImage> *backplates = nullptr,
                            const std::vector<MtlxGeomPropRequest>* geomprop_requests = nullptr,
                            const std::vector<float>* tri_geomprops = nullptr,
                            const ByteVec* tri_geomprops_valid = nullptr);

bool LoadProgress(float progress, void *);

// ---- core-loader / driver (defined in lusdrender.cc for now) ----
bool BuildRenderContext(const Options &opt, RenderContext &ctx);
// `scene_collected`, if set, runs once the walk of the stage is over and before
// any geometry is built.
bool ExtractAndBuildBVH(RenderContext &ctx, double time,
                        const std::function<void()> &scene_collected = {});
bool RefreshVolumesCore(RenderContext &ctx, double time);
// Resolves every field:* binding of a Volume prim into out->fields.
void RetainMaterialXFields(const lightusd::Stage &stage, const lightusd::UsdPrim &volume,
                           double time, const std::string &base_dir,
                           lightusd::tydra::vol::FieldCache &cache,
                           lightusd::tydra::RenderVolume *out);
// The constants of a volume shader the dense preview understands.
void ResolveVolumeMaterialCore(const lightusd::Stage &stage, const lightusd::UsdPrim &volume,
                               VolumeData *out);
bool BuildCoreGaussianEllipses(const lightusd::Stage &stage,
                               RenderContext &ctx, double time,
                               bool defer_gpu_bvh = false);

// Materialize one deferred Gaussian chunk immediately before a GPU trace.
// The input arrays are released after the LightRT scene builds its acceleration
// data, keeping only one CPU BVH and one input chunk live.
bool BuildDeferredGaussianChunk(const Options &opt, EllipseSceneChunk *chunk);
void PrintRTStats(const RenderContext &ctx);
double RenderFrameTo(RenderContext &ctx, const std::string &path);
void ResolveCameraCore(RenderContext &ctx);
// Place a perspective camera at eye looking at target (vertical fov in degrees).
void LookAtCamera(CameraFrame &c, const Vec3 &eye, const Vec3 &target,
                  const Vec3 &up, float fov_deg);
// Make c orthographic: height scene units tall, height * aspect wide.
void SetOrthographic(CameraFrame &c, float height, float aspect);
// Process-wide look switches the CPU path reads (sidedness, normals, Storm
// look); set from the options before building a context.
void ApplyCoreLookGlobals(const Options &opt);
// Bring a built context to time t as one -frames step does (geometry, volumes,
// camera, back plate). `updated` reports whether the frame was updated in
// place rather than rebuilt.
bool AdvanceToTime(RenderContext &ctx, double t, bool geom_animated,
                   bool *updated = nullptr);
// Render the color image (or every RenderSettings product with
// --all-products) as the CLI does. Returns seconds, or < 0 on failure.
double RenderCaptureProducts(RenderContext &ctx, const Options &original,
                             const std::string &output);
// -mcp: native MCP server (stdio, or HTTP with -mcpHttp PORT).
int RunMCPServer(const Options &opt);

#ifdef LIGHTUSD_WITH_QJS
int RunJSScriptMode(const Options &opt, const std::string &script_path);
// MCP `eval` (QuickJS builds): run JavaScript against `ctx` (lusdrender.* API);
// the result as JSON text. McpJsReset drops the engine.
bool McpJsEval(RenderContext *ctx, const std::string &code, std::string *json_out,
               std::string *err);
void McpJsReset();
#endif

#ifdef LUSDRENDER_WITH_STREAM
// lusdr_stream.cc — WebSocket browser streaming server (orbit/pan/dolly from the
// browser, frames pushed as JPEG/QOI/PNG). Blocks until stopped.
int RunStreamServer(const Options &opt);
#endif

#ifdef HAVE_VULKAN
bool RunVulkanLightRT(const Options &opt,
                      const std::vector<Vec3> &base_colors,
                      std::vector<RTPreviewStats::MeshGeometry> &geos,
                      const std::vector<ResolvedMat> &materials,
                      const std::vector<Texture> &textures,
                      const LightCache &lights,
                      const CameraFrame &camera, int height,
                      MixedGsplatFrame* splats = nullptr);
bool RunVulkanGaussianLightRT(const Options &opt, DirectScene *direct,
                              const CameraFrame &camera, int height);
#endif

#if defined(HAVE_D3D11) || defined(HAVE_D3D12)
// -d3d (Direct3D 11) and -d3d12: GPU compute trace, host shading.
bool RunD3DLightRT(const Options &opt,
                   const std::vector<Vec3> &base_colors,
                   std::vector<RTPreviewStats::MeshGeometry> &geos,
                   const std::vector<ResolvedMat> &materials,
                   const std::vector<Texture> &textures,
                   const CameraFrame &camera, int height);
#endif

#ifdef HAVE_HIP
bool RunHipLightRT(const Options &opt,
                   const std::vector<Vec3> &base_colors,
                   std::vector<RTPreviewStats::MeshGeometry> &geos,
                   const CameraFrame &camera, int height);
bool RunHipSharedRT(const Options &opt,
                    const std::vector<Vec3> &base_colors,
                    std::vector<RTPreviewStats::MeshGeometry> &geos,
                    const std::vector<ResolvedMat> &materials,
                    const std::vector<Texture> &textures,
                    const LightCache &lights,
                    const CameraFrame &camera, int height,
                      MixedGsplatFrame* splats = nullptr);
bool RunHipGaussianLightRT(const Options &opt, DirectScene *direct,
                           const CameraFrame &camera, int height);
#endif

#ifdef HAVE_CUDA_RT
enum class GpuTextureTarget { NativeVulkan, SharedRayTracer, Raster };

bool BuildSharedDrawScene(
    const std::vector<Vec3> &base_colors,
    const std::vector<RTPreviewStats::MeshGeometry> &geos,
    const std::vector<ResolvedMat> &materials,
    const std::vector<Texture> &textures, const LightCache &lights,
    const std::string &asset_path, lusdview::DrawScene *scene,
    GpuTextureTarget texture_target);
bool RunCudaSharedRT(const Options &opt,
                     const std::vector<Vec3> &base_colors,
                     std::vector<RTPreviewStats::MeshGeometry> &geos,
                     const std::vector<ResolvedMat> &materials,
                     const std::vector<Texture> &textures,
                     const LightCache &lights,
                     const CameraFrame &camera, int height,
                     const std::vector<EllipseSceneChunk>* ellipses = nullptr);
#endif

// ---- lusdr_core.cc (core loader + driver) ----
unsigned WorkerThreadCount(int requested);
bool PurposeVisible(uint32_t purpose_bit, uint32_t purpose_mask);
matrix4d Mat4FromArray(const double d[16]);
// -subdiv level for the CPU / GPU mesh streams (lusdr_core.cc).
void SetPreviewSubdivisionLevel(int level);
int PreviewSubdivisionLevel();
// -subd direct: trace catmullClark meshes as their limit surface (tsd
// feature-adaptive Bezier patches + lightrt Bezier clipping, JCGT 4(1) 04)
// instead of refining them into triangles (flat CPU path).
void SetPreviewSubdDirect(bool on, int isolation_level, int crease_isolation_level = 0);
bool PreviewSubdDirect();
// The traced patch set of the current flat scene (null when none). Its cage
// triangles stay in tris[] (materials, primvars) but are degenerate in the
// triangle BVH; a patch hit is reported as a hit of the cage triangle that
// holds the hit's face parameter, with barycentrics in that triangle.
struct SubdDirectScene;
extern const SubdDirectScene *g_subd_direct_scene;
// Replace `hit` with the closest visible patch hit in [ray.tmin, current]
// (current = hit->t when `have` else ray.tmax). Returns whether a hit remains;
// the patch normal of a replaced hit is kept for SubdDirectShadingNormal.
bool SubdDirectClosest(const std::vector<FlatTri> &tris, const lrt_ray &ray,
                       uint32_t purpose_mask, bool have, lrt_hit *hit);
bool SubdDirectOccluded(const std::vector<FlatTri> &tris, const lrt_ray &ray,
                        uint32_t purpose_mask);
// Geometric normal of the last SubdDirectClosest hit on this thread when it
// was a patch hit of triangle `prim_id` at distance t.
bool SubdDirectHitNormal(uint32_t prim_id, float t, Vec3 *n);
void SetPreviewSphereSubdivisions(int level, bool openusd_sphere,
                                  bool openusd_primitive_tessellation = false);
int PreviewSphereSubdivisions();

// Auto-fit camera framing `bounds` (lusdr_scene.cc).
CameraFrame MakeCameraFrame(const Options &opt, const Bounds &bounds,
                            int height, lusdr::Axis up_axis);

uint32_t PurposeBit(lusdr::Purpose purpose);

std::vector<float> ReadFloatArrayLazy(const lightusd::UsdPrim &prim,
                                      const char *name, double time);

bool ReadFloatArrayViewLazy(
    const lightusd::UsdPrim &prim, const char *name, double time,
    lightusd::tydra::ValueArrayRead<float> *out);

// Sequential access to DC coefficients in the preview renderer.
class GaussianDcReader {
 public:
  GaussianDcReader(const lightusd::UsdPrim& prim, const std::string& name,
                   double time, size_t particles);
  const float* get(size_t particle);

 private:
  const lightusd::Value* ranged_ = nullptr;
  lightusd::tydra::ValueArrayRead<float> full_;
  std::vector<float> window_;
  size_t stride_ = 0, first_ = 0, elements_ = 0;
};

std::vector<int32_t> ReadIntArrayLazy(const lightusd::UsdPrim &prim,
                                      const char *name, double time);

std::vector<int64_t> ReadInt64ArrayLazy(const lightusd::UsdPrim &prim,
                                        const char *name, double time);

std::string DirName(const std::string &path);

bool UsdzEntryMatches(const std::string &entry, const std::string &asset);


lightusd::UsdPrim ConnectedPrimCore(const lightusd::Stage &stage,
                                          const lightusd::UsdPrim &prim,
                                          const std::string &prop);

WrapMode ParseWrapMode(const std::string &s);

void ResolveScalarTextureCore(const lightusd::Stage &stage,
                              const lightusd::UsdPrim &surf,
                              const std::string &input, TextureCache &tc,
                              ScalarTex *out);

UvXform ResolveUvXform(const lightusd::Stage &stage,
                       const lightusd::UsdPrim &uvtex);

void ResolveMeshMaterialCore(const lightusd::Stage &stage,
                             const lightusd::UsdPrim &mesh,
                             TextureCache &tc, Vec3 *base_color, int32_t *tex_id,
                             float *roughness, float *metallic,
                             int32_t *normal_tex_id, UvXform *uv_xform,
                             std::array<UvXform, kRtTexUvLaneCount> *uv_xforms,
                             ScalarTex *rough_tex, ScalarTex *metal_tex,
                             Vec3 *emission, int32_t *emission_tex_id,
                             float *occlusion, ScalarTex *occ_tex,
                             float *opacity = nullptr,
                             ScalarTex *opacity_tex = nullptr,
                             float *opacity_threshold = nullptr,
                             float *clearcoat = nullptr,
                             float *clearcoat_roughness = nullptr,
                             ScalarTex *clearcoat_tex = nullptr,
                             ScalarTex *clearcoat_rough_tex = nullptr,
                             Vec3 *specular_color = nullptr,
                             int32_t *specular_tex_id = nullptr,
                             float *ior = nullptr,
                             uint8_t *use_specular_workflow = nullptr,
                             bool *vertex_color = nullptr,
                             float *displacement = nullptr,
                             ScalarTex *displacement_tex = nullptr);

void ResolveMeshMaterialCached(
    const lightusd::Stage &stage, const lightusd::UsdPrim &mesh,
    TextureCache &tc, std::unordered_map<std::string, ResolvedMat> &cache,
    MeshJobCore *job);

void ExpandGeomSubsetJobsCore(const lightusd::Stage &stage, double time,
                              std::vector<MeshJobCore> *jobs);

bool PathMatchesMask(const std::string &path,
                     const std::vector<std::string> &mask);

bool PrimHasAnimatedXform(const lightusd::UsdPrim &prim);

bool MeshHasAnimatedGeom(const lightusd::UsdPrim &prim);

bool SubtreeGeometryAnimated(const lightusd::UsdPrim &prim,
                             const std::vector<std::string> &mask,
                             bool ancestor_xform_animated);

// -frames: bring the flat-path scene to time `t` by re-streaming only the mesh
// jobs that change and rebuilding only the BVH chunks holding them. Returns false when the frame needs a
// full ExtractAndBuildBVH (job list or triangle counts changed, instancing,
// curves/splats, or animated data this update does not handle).
bool UpdateFlatFrame(RenderContext &ctx, double t);

bool SceneGeometryAnimated(const lightusd::Stage &stage,
                           const std::vector<std::string> &mask);

// When `expand_instancers` is true, UsdGeomPointInstancer prims are EXPANDED in
// place: every visible instance's prototype meshes are emitted as world-space
// MeshJobCore (transform = prototype-local * instance TRS * instancer world),
// recursively (nested instancers expand too). This is the GPU flatten path's
// only way to render instanced geometry (no GPU TLAS). Default false keeps the
// two-level proto-collection callers byte-identical (they stop at instancers and
// place prototype BLAS via the TLAS instead).
//
// `max_jobs` (0 = unlimited) caps the emitted-job count: once `jobs` reaches it,
// instancer expansion stops early. This bounds host memory on scenes with tens of
// millions of instances (e.g. Moana island) -- the -vkInstanced collector passes
// a budget so a huge instancer yields a bounded preview instead of OOMing.
void CollectRTPreviewMeshesCore(const lightusd::Stage &stage,
                                const lightusd::UsdPrim &prim,
                                const matrix4d &parent_world,
                                lusdr::Purpose inherited_purpose, double time,
                                const std::vector<std::string> &mask,
                                std::vector<MeshJobCore> *jobs,
                                bool expand_instancers = false,
                                size_t max_jobs = 0);

// Streaming instance sink: called once per emitted placement with the prototype
// mesh prim, its world transform, and purpose. Same (prim, world, purpose) an
// expanded MeshJobCore would carry -- the two-level -vkInstanced collector uses
// this to group placements on the fly instead of materializing one MeshJobCore
// per instance (each ~392 B); a large instanced scene then costs ~88 B/placement
// of host memory during collection instead of ~392 B, so Moana island fits in far
// less RAM. See CollectRTInstancePlacementsCore.
using RtInstanceSink = std::function<void(const lightusd::UsdPrim & /*prim*/,
                                          const matrix4d & /*world*/,
                                          lusdr::Purpose /*purpose*/)>;

// Streaming counterpart of CollectRTPreviewMeshesCore(expand_instancers=true):
// traverses `prim`, expands PointInstancer / native instances, and delivers each
// placement to `sink` instead of appending a MeshJobCore. Stops after
// `max_placements` sink calls (0 = unlimited). Returns the number of placements
// emitted (so the caller can report a hit budget).
size_t CollectRTInstancePlacementsCore(const lightusd::Stage &stage,
                                       const lightusd::UsdPrim &prim,
                                       const matrix4d &parent_world,
                                       lusdr::Purpose inherited_purpose,
                                       double time,
                                       const std::vector<std::string> &mask,
                                       const RtInstanceSink &sink,
                                       size_t max_placements);

float ReadCamFloatCore(const lightusd::UsdPrim &prim, const char *name,
                       float fallback);

bool FindCoreCameraFrameRecursive(const lightusd::Stage &stage,
                                  const lightusd::UsdPrim &prim,
                                  const matrix4d &parent_world,
                                  const std::string &query, double time,
                                  CameraFrame *frame, float *aspect);

bool FindCoreCameraFrame(const lightusd::Stage &stage,
                         const std::string &query, double time,
                         CameraFrame *frame, float *aspect);

Bounds ComputeUsdRecordFrameBounds(const lightusd::Stage &stage, double time,
                                   uint32_t purpose_mask, const Bounds &geometry,
                                   bool include_lights = false);
CameraFrame MakeUsdRecordCamera(const Bounds &bounds, lusdr::Axis up_axis,
                                int width, int *out_height);

bool IsCurvePrimCore(const lightusd::UsdPrim &prim);

std::vector<lusdr::value::point3f> ReadCurvePointsCore(
    const lightusd::UsdPrim &prim, double time,
    const lightusd::ValueClipStageLoader &clip_loader);

bool BuildCoreCurves(RenderContext &ctx, const std::vector<CurveJobCore> &jobs,
                     double time, bool include_flat = true);

// Convert authored flat/ribbon curves to bounded camera-facing triangle
// carriers for GPU backends. The CPU path continues to use LightRT's native
// flat-curve intersector.
bool BuildCoreFlatCurveMeshes(
    const std::vector<CurveJobCore> &jobs, double time,
    const lightusd::ValueClipStageLoader &clip_loader,
    const CameraFrame &camera, const Options &opt,
    std::vector<RTPreviewStats::MeshGeometry> *geos,
    std::vector<Vec3> *base_colors);

bool BuildCoreFlatCurveBounds(
    const std::vector<CurveJobCore> &jobs, double time,
    const lightusd::ValueClipStageLoader &clip_loader, Bounds *bounds);

matrix4d InstanceTRS(const float *pos, const float *quat_xyzw,
                     const float *scale3);

void CollectCurvesCoreRec(const lightusd::UsdPrim &prim,
                          const matrix4d &parent_world,
                          lusdr::Purpose inherited_purpose, double time,
                          std::vector<CurveJobCore> *out);

void CollectProtoCurves(const lightusd::Stage &stage,
                        const std::string &proto_path,
                        lusdr::Purpose start_purpose, double time,
                        std::vector<CurveJobCore> *out);

int32_t ReserveCurveProto(const lightusd::Stage &stage,
                          const std::string &proto_path,
                          lusdr::Purpose purpose, double time,
                          CurveProtoCollect *curve_inst);

void CollectPointInstancer(const lightusd::Stage &stage,
                           const lightusd::UsdPrim &instancer,
                           const matrix4d &instancer_world,
                           lusdr::Purpose purpose, double time,
                           const std::vector<std::string> &mask,
                           std::vector<InstanceRT> *instances,
                           std::unordered_map<std::string, uint32_t> *proto_ids,
                           std::vector<ProtoBuildReq> *protos,
                           CurveProtoCollect *curve_inst, RTPreviewStats *stats,
                           // When set, curve placements go here (in `instancer_world`
                           // space) instead of curve_inst->instances -- used to
                           // capture a NESTED instancer's curve placements per
                           // prototype for later flattening. Curve prototypes are
                           // still deduped into curve_inst.
                           std::vector<CurveInstanceRT> *curve_out = nullptr);

void CollectSceneSplit(const lightusd::Stage &stage,
                       const lightusd::UsdPrim &prim,
                       const matrix4d &parent_world,
                       lusdr::Purpose inherited_purpose, double time,
                       const std::vector<std::string> &mask,
                       std::vector<MeshJobCore> *base_jobs,
                       std::vector<InstanceRT> *instances,
                       std::unordered_map<std::string, uint32_t> *proto_ids,
                       std::vector<ProtoBuildReq> *protos,
                       std::vector<CurveJobCore> *curve_jobs,
                       CurveProtoCollect *curve_inst, RTPreviewStats *stats,
                       const std::unordered_set<std::string> *proto_holders);

void CollectProtoMeshNestingRec(
    const lightusd::Stage &stage, const lightusd::UsdPrim &prim,
    const matrix4d &parent_world, lusdr::Purpose inherited_purpose, double time,
    const std::vector<std::string> &mask, std::vector<InstanceRT> *nested,
    std::vector<CurveInstanceRT> *nested_curves,
    std::unordered_map<std::string, uint32_t> *proto_ids,
    std::vector<ProtoBuildReq> *protos, CurveProtoCollect *curve_inst,
    RTPreviewStats *stats,
    const std::unordered_set<std::string> *proto_holders);

void CollectProtoMeshNesting(
    const lightusd::Stage &stage, const std::string &proto_path,
    lusdr::Purpose purpose, double time, const std::vector<std::string> &mask,
    std::vector<InstanceRT> *nested, std::vector<CurveInstanceRT> *nested_curves,
    std::unordered_map<std::string, uint32_t> *proto_ids,
    std::vector<ProtoBuildReq> *protos, CurveProtoCollect *curve_inst,
    RTPreviewStats *stats,
    const std::unordered_set<std::string> *proto_holders);

void CollectPrototypePaths(const lightusd::UsdPrim &prim,
                           std::unordered_set<std::string> *out);

void CollectProtoJobs(const lightusd::Stage &stage,
                      const std::string &proto_path,
                      lusdr::Purpose start_purpose, double time,
                      std::vector<MeshJobCore> *jobs);

inline size_t EstimateTrisForJob(const lightusd::UsdPrim &prim,
                                 double time);

void ExpandBoundsByTransformedO2W(Bounds *g, const Bounds &local,
                                  const float o2w[12]);

void CollectLightsCore(const lightusd::Stage &stage,
                       const lightusd::UsdPrim &prim,
                       const matrix4d &parent_world, double time,
                       LightCache *cache, bool parent_visible = true);

lightusd::UsdPrim FindDomeLightRec(const lightusd::UsdPrim &prim);

bool BuildCoreIbl(const lightusd::Stage &stage, const Options &opt,
                  const std::string &base_dir, double time, IblCache *ibl);

// Decode the authored dome into scene-linear latlong radiance for GPU paths.
bool CollectDomeLightForGpu(const lightusd::Stage &stage, double time,
                            const std::string &base_dir,
                            bool camera_visible, LightCache *cache);

bool ParseFrameSpec(const std::string &spec, std::vector<double> *times);

std::string SubstituteFrame(const std::string &path, long frame);

int RunRTPreviewCore(const Options &opt);

// Compose through the persistent core session with aggregate accounting,
// then release transient PCP caches before returning the retained Stage.
bool LoadCoreStageBudgeted(const Options &opt, lightusd::Stage *stage,
                           std::string *warn, std::string *err,
                           lightusd::ValueClipStageLoader *clip_loader = nullptr);

// ---- lusdr_lod.cc (view-dependent district LOD pre-pass) ----
// Largest DEVICE_LOCAL Vulkan heap (VRAM) in bytes; 0 if no Vulkan/device.
size_t QueryDeviceLocalVRAMBytes();

// When opt.lod_stream is set, compose the scene in proxy LOD, rank districts by
// camera distance, and write a wrapper layer that promotes the nearest districts
// to districtLod=full within the host/VRAM budgets. On success rewrites
// opt->input to the generated wrapper path (so the normal render flow loads it)
// and returns true. Returns false (leaving opt->input unchanged) if no districts
// were found or composition failed -- the caller renders the scene as-is.
bool PrepareLodStream(Options *opt, std::string *generated_wrapper);

// ---- shared helpers (defined in lusdrender.cc) ----
void AppendLinearCurveStrands(const std::vector<lusdr::value::point3f> &points,
                              const std::vector<int> &counts,
                              const std::vector<float> &widths,
                              const matrix4d &world,
                              std::vector<float> *curve_points,
                              std::vector<float> *curve_radii,
                              std::vector<uint32_t> *first,
                              std::vector<uint32_t> *count,
                              Bounds *bounds);
void AppendLinearCurveStrands(const float *points, size_t point_count,
                              const std::vector<int> &counts,
                              const std::vector<float> &widths,
                              const matrix4d &world,
                              std::vector<float> *curve_points,
                              std::vector<float> *curve_radii,
                              std::vector<uint32_t> *first,
                              std::vector<uint32_t> *count,
                              Bounds *bounds);
void AppendHermiteCurveStrands(const float *points, const float *tangents,
                               size_t point_count,
                               const std::vector<int> &counts,
                               const std::vector<float> &widths,
                               unsigned tessellation_segments,
                               const matrix4d &world,
                               std::vector<float> *curve_points,
                               std::vector<float> *curve_radii,
                               std::vector<uint32_t> *first,
                               std::vector<uint32_t> *count,
                               Bounds *bounds);
void MergeStats(RTPreviewStats *dst, const RTPreviewStats &src);
void MergeBounds(Bounds *dst, const Bounds &src);
inline const Vec3 kCurveColor{0.62f, 0.50f, 0.34f};

// ---- lusdr_legacy.cc (legacy loader + shared utils) ----



// Textures bound by one legacy RenderMaterial, as indices into the `Texture`
// table filled by BuildLegacyTextures. -1 = not textured.
struct LegacyMaterialTex {
  int32_t diffuse{-1};
  int32_t emissive{-1};
  int32_t normal{-1};
  int32_t roughness{-1};
  int32_t metallic{-1};
  int32_t occlusion{-1};
  int32_t opacity{-1};
  uint8_t roughness_ch{0};  // scalar source channel: 0=r,1=g,2=b,3=a
  uint8_t metallic_ch{0};
  uint8_t occlusion_ch{0};
  uint8_t opacity_ch{0};
  // UV primvar each textured lane reads (UsdPrimvarReader inputs:varname).
  // Empty = the lane has no texture. `AddMeshTriangles` matches these against
  // the mesh's texcoord slot names to select the per-lane UV set.
  std::array<std::string, kUvLaneCount> uv_names;
};


// Absolute prim path -> inherited purpose bit; 0 = visibility="invisible"
// (subtree pruned). Built by BuildLegacyPurposeVisibility.
using PurposeVisibilityMap = std::unordered_map<std::string, uint32_t>;















float ApproxScale(const matrix4d &m);

void AddNurbsTriangle(const Vec3 &p0, const Vec3 &p1, const Vec3 &p2,
                      std::vector<float> *vertices, std::vector<TriInfo> *tris,
                      Bounds *bounds);

void AddDirectTriangle(const Vec3 &p0, const Vec3 &p1, const Vec3 &p2,
                       const Vec3 &color, std::vector<float> *vertices,
                       std::vector<TriInfo> *tris, Bounds *bounds);

void AddDirectCube(double size, const matrix4d &world, std::vector<float> *vertices,
                   std::vector<TriInfo> *tris, Bounds *bounds);

void AddDirectPlane(double width, double length, lusdr::Axis axis,
                    const matrix4d &world, std::vector<float> *vertices,
                    std::vector<TriInfo> *tris, Bounds *bounds);

double BSplineBasis(int i, int degree, double u, const std::vector<double> &knots);

Vec3 EvalNurbsPatchPoint(const std::vector<lusdr::value::point3f> &points,
                         const std::vector<double> &weights, int u_count,
                         int v_count, int u_order, int v_order,
                         const std::vector<double> &u_knots,
                         const std::vector<double> &v_knots, double u, double v);





}  // namespace lusdr
