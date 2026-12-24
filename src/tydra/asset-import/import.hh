// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/minijson.hh"

namespace lightusd {
namespace tydra {
namespace import_asset {
using Json = ::lightusd::minijson::Value;
using AssetBytes = std::shared_ptr<const std::vector<uint8_t>>;
using AssetMap = std::map<std::string, AssetBytes>;
struct AssetSource {
  std::string identifier;
  /// Final identity after alias resolution (for example a shared texture
  /// payload); empty means `identifier`. Only byte caches key on this, so
  /// authored identifiers keep their spelling in USD output.
  std::string canonical;
  std::function<bool(std::vector<uint8_t>*, std::string*)> read;
};
enum class UnsupportedPolicy { Warn, Error, Preserve };
// Versioned, bounded import telemetry. Estimates describe importer accounting,
// not process RSS. A caller may reuse a collector between synchronous imports;
// each outermost ImportSession resets it. No resolver callbacks are retained.
struct ImportReport {
  Json diagnostics = Json::array(), dependencies = Json::array();
  Json features = Json::array(), counts = Json::object();
  std::string source, format, error, status = "pending";
  size_t input_bytes = 0, peak_memory = 0, retained_texture_bytes = 0;
  size_t dependency_reads = 0, dependency_bytes = 0, texture_cache_hits = 0;
  size_t dropped_records = 0, truncated_fields = 0;
  size_t max_memory = 0, max_input = 0, max_depth = 0;
  double elapsed_seconds = 0;
  void Diagnostic(const char* severity, const char* code,
                  const std::string& message, const std::string& location = {},
                  size_t line = 0, const std::string& prim_path = {});
  void Dependency(const std::string& name, const std::string& anchor,
                  const std::string& identifier, size_t bytes, bool read,
                  bool cached, bool success, bool texture);
  void Feature(const char* name, const char* disposition,
               const std::string& location = {}, size_t line = 0);
  void ObserveMemory(size_t bytes) { if (bytes > peak_memory) peak_memory = bytes; }
  Json ToJSON() const;
 private:
  friend struct ImportSession;
  size_t sessions_ = 0, storage_bytes_ = 0, storage_limit_ = 1024 * 1024;
  bool Reserve(size_t bytes, size_t entries);
  std::string Text(const std::string& text);
};
struct Options {
  std::string format = "auto";
  std::string up_axis = "Z";
  // up_axis was set by the caller. glTF keeps its native Y-up unless "Z" is
  // requested explicitly (the default "Z" is the OBJ/URDF/MJCF convention).
  bool up_axis_explicit = false;
  // USD output profile: "newton" (Newton 1.8 / newton-usd-schemas 0.6 /
  // MuJoCo 3.16 decoder parity), "openusd" (standard schemas + MjcPhysics) or
  // "legacy" (historical output). See doc/usd-physics.md.
  std::string profile = "newton";
  // Keep mesh positions/normals/uvs/indices as typed buffers (Result::meshes)
  // instead of one JSON value per scalar. Consumers must pass them to the
  // converter; JSON dumps then carry only `meshRef`.
  bool typed_meshes = false;
  // URDF/MJCF link prims: "flat" (all under /World/Links) or "nested" (each
  // dynamic link under its parent link, following the kinematic tree).
  std::string layout = "flat";
  // Progress/cancellation: called with a phase name, bytes accounted so far
  // and the memory budget as the import proceeds; returning false cancels it
  // ("Import cancelled").
  std::function<bool(const char* phase, uint64_t done, uint64_t total)> progress;
  // OBJ import topology: "expanded" (split points per unique corner) or
  // "indexed" (source positions, face-varying indexed normals/UVs).
  std::string obj_topology = "expanded";
  // MJCF type="sdf" colliders (newton profile): "auto" computes a narrow-band
  // level set of the collider mesh as a .vdb sidecar (generated asset) with
  // sdf_resolution voxels across the mesh's largest extent and sdf_band
  // voxels each side; "off" only marks the collider with
  // NewtonSDFCollisionAPI.
  std::string sdf = "auto";
  int sdf_resolution = 64;
  double sdf_band = 3;
  // MJCF flexcomp dim=3 type=mesh tets: "mujoco" (MuJoCo's fan of every
  // surface triangle to `origin`) or "stuffing" (isosurface stuffing of the
  // mesh's level set, flex_tet_spacing apart; 0 picks extent / 12).
  std::string flex_tetrahedralize = "mujoco";
  double flex_tet_spacing = 0;
  double flex_tet_coarse_spacing = 0; // opt in to experimental CPU grading
  bool flex_tet_surface_guard = false; // refine cells that may contain the surface
  // Device for those level sets and tets: "cpu", "cuda", "hip" or "auto"
  // (volumetric.hh). An unavailable CUDA/HIP device falls back to the CPU
  // with asset.volumetric_device_unavailable; results are the same.
  std::string volumetric_device = "cpu";
  bool allow_missing = false;
  bool tessellate_collision_shapes = false;
  UnsupportedPolicy unsupported_policy = UnsupportedPolicy::Warn;
  size_t max_memory = size_t(1024) * 1024 * 1024;
  size_t max_input = size_t(512) * 1024 * 1024;
  size_t max_depth = 64;
  // Mesh-asset parse workers: 0 picks up to 8, 1 parses serially. Output is
  // identical either way.
  int threads = 0;
  std::vector<std::string> asset_dirs;
  std::map<std::string, std::string> packages;
  std::shared_ptr<ImportReport> report;
  // Resolve and read an asset, returning its resolved identifier. False may
  // carry a diagnostic; no direct filesystem fallback follows a callback.
  std::function<bool(const std::string&, const std::string&,
                     std::vector<uint8_t>*, std::string*, std::string*)>
      read;
  // Separate resolution from I/O so aliases can share retained texture bytes.
  // The source reader keeps any resolver identity/security checks captured by
  // resolution. When supplied, it is authoritative and takes precedence.
  std::function<bool(const std::string&, const std::string&, AssetSource*,
                     std::string*)> open;
};
// Nestable so file I/O, parsing and conversion contribute to one report.
struct ImportSession {
  ImportSession(Options* options, const std::string& source,
                const std::string& format, const std::string* error);
  ImportSession(const ImportSession&) = delete;
  ImportSession& operator=(const ImportSession&) = delete;
  ~ImportSession();
  void Succeed() { success_ = true; }
 private:
  std::shared_ptr<ImportReport> report_;
  const std::string* error_;
  std::chrono::steady_clock::time_point started_;
  bool success_ = false;
};
// Mesh arrays moved out of the payload JSON (Options::typed_meshes); the
// payload references them with `meshRef`.
struct MeshBuffer {
  std::vector<float> positions, normals, uvs;
  std::vector<int32_t> indices;
};
struct Result {
  Json payload;
  std::map<std::string, MeshBuffer> meshes;
  size_t memory_estimate = 0;  // OBJ conversion budget, including the input.
  AssetMap assets;
  std::string warnings;
  std::shared_ptr<ImportReport> report;
};
// Read-only bytes of one asset: a private mapping of a local file, or a
// buffer when the bytes came through Read. The file must not shrink while
// mapped.
class MappedAsset {
 public:
  MappedAsset() = default;
  ~MappedAsset();
  MappedAsset(const MappedAsset&) = delete;
  MappedAsset& operator=(const MappedAsset&) = delete;
  const uint8_t* data() const { return map_ ? static_cast<const uint8_t*>(map_) : bytes_.data(); }
  size_t size() const { return map_ ? map_size_ : bytes_.size(); }
  bool mapped() const { return map_ != nullptr; }
  std::string_view text() const { return {reinterpret_cast<const char*>(data()), size()}; }

 private:
  friend struct Reader;
  void* map_ = nullptr;
  size_t map_size_ = 0;
  std::vector<uint8_t> bytes_;
};
struct Reader {
  explicit Reader(const Options& o) : options(o), packages(o.packages) {}
  const Options& options;
  // URDF package roots: Options::packages plus roots BuildURDF discovers.
  std::map<std::string, std::string> packages;
  // Further allowed asset roots found by the importer (a ROS package that
  // holds the URDF in urdf/ next to meshes/).
  std::vector<std::string> extra_roots;
  size_t bytes = 0;
  std::string warnings, failure, root_source;
  bool allow_unanchored = true;
  size_t reported_bytes = 0;  // last progress callback
  AssetMap textures;
  // Files the importer generates (relative output paths, e.g. sdf/<mesh>.vdb)
  // and their per-source cache.
  AssetMap generated;
  std::map<std::string, Json> generated_cache;
  std::string volumetric_device;  // options.volumetric_device once resolved
  std::map<std::string, MeshBuffer> meshes;
  bool obj_indexed = false;  // set by the OBJ scene import (obj_topology)
  // Whether the consumer reads Mesh::normal_indices/uv_indices and subd; other
  // imports get one normal and UV per point.
  bool obj_index_tables = false;
  struct TextureRequest {
    std::string resolved;   // authored/resolved identifier for USD output
    std::string canonical;  // retained-payload cache key (alias target)
  };
  std::map<std::pair<std::string, std::string>, TextureRequest>
      texture_requests;
  Json preserved = Json::array();
  // Highest `bytes`, and (when record_accesses is set) every dependency
  // trace and warning in order, so a speculative child reader's work can be
  // replayed into its parent.
  size_t peak_bytes = 0;
  // MJCF elements that <attach>, cable composites and <replicate> may still
  // add (one budget per import; see ChargeExpansion in mjcf-expand.cc).
  size_t expansion_elements_left = 1000000;
  bool record_accesses = false;
  struct Access {
    std::string name, anchor, identifier;
    size_t bytes = 0;
    bool read = false, cached = false, success = false, texture = false;
  };
  std::vector<Access> accesses;
  struct Warning {
    std::string message, code, source;
    size_t line = 0;
  };
  std::vector<Warning> recorded_warnings;
  bool Open(const std::string& name, const std::string& anchor,
            AssetSource* source, std::string* err);
  bool Read(const std::string& name, const std::string& anchor,
            std::vector<uint8_t>* data, std::string* resolved,
            std::string* err);
  // Record and budget a dependency whose bytes the caller obtained itself
  // (for example a memory-mapped file), with the same checks as Read.
  bool Account(const std::string& name, const std::string& anchor,
               const std::string& identifier, size_t size, std::string* err);
  // Read through a memory mapping when no open/read hooks are set (POSIX),
  // otherwise through Read; budgets and traces either way.
  bool Map(const std::string& name, const std::string& anchor, MappedAsset* out,
           std::string* resolved, std::string* err);
  bool ReadTexture(const std::string& name, const std::string& anchor,
                   AssetBytes* data, std::string* resolved, std::string* err);
  bool Charge(size_t amount, std::string* err);
  bool ChargeArray(size_t count, size_t stride, std::string* err);
  void Warn(const std::string& message, const char* code = "import.warning",
            const std::string& source = {}, size_t line = 0);
  bool Unsupported(const std::string& message, const char* code,
                   const char* feature, const std::string& source,
                   size_t line = 0, std::string data = {},
                   const char* encoding = "xml", bool approximated = false);
};
// Temporary operation storage contributes to the peak but is released from
// the retained budget on all exit paths, including cancellation/failure.
struct ScopedMemoryCharge {
  Reader& reader;
  size_t charged = 0;
  explicit ScopedMemoryCharge(Reader& value) : reader(value) {}
  ScopedMemoryCharge(const ScopedMemoryCharge&) = delete;
  ScopedMemoryCharge& operator=(const ScopedMemoryCharge&) = delete;
  bool Charge(size_t amount, std::string* err) {
    const size_t before = reader.bytes;
    const bool ok = reader.Charge(amount, err);
    charged += reader.bytes - before;
    return ok;
  }
  ~ScopedMemoryCharge() {
    reader.bytes -= charged;
    reader.reported_bytes = std::min(reader.reported_bytes, reader.bytes);
  }
};

// MJCF <texture builtin=...> parameters (type="2d").
struct BuiltinTexture {
  std::string builtin, mark;
  double rgb1[3] = {0.8, 0.8, 0.8}, rgb2[3] = {0.5, 0.5, 0.5}, markrgb[3] = {0, 0, 0};
  double random = 0.01;
  int width = 0, height = 0;
};
// RGB8 pixels as MuJoCo's Builtin2D produces them (row 0 first).
void GenerateBuiltin2D(const BuiltinTexture& texture, std::vector<uint8_t>* rgb);
// The six width x width RGB8 faces of MuJoCo's BuiltinCube, in cube-map
// order +X, -X, +Y, -Y, +Z, -Z (height is ignored, as in MuJoCo).
void GenerateBuiltinCube(const BuiltinTexture& texture, std::vector<uint8_t>* faces);
// Resample cube faces (nearest texel, OpenGL cube-map addressing) into a
// latitude-longitude RGB8 image: row 0 is the +Y pole and u = 0.5 faces +Z,
// as a USD DomeLight reads it.
void CubeToLatLong(const std::vector<uint8_t>& faces, int face_width, int width, int height,
                   std::vector<uint8_t>* rgb);
// 8-bit gray/RGB/RGBA PNG; fixed-Huffman deflate, no external dependency.
void EncodePNG(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t channels,
               std::vector<uint8_t>* out);
struct Mesh {
  std::string name;
  std::string type = "Mesh";
  std::vector<float> positions, normals, uvs, colors;
  std::vector<int32_t> indices, counts, materials;
  std::vector<int32_t> source_vertices, joint_indices;
  // Compact OBJ topology: per-corner indices into the normals/uvs tables.
  std::vector<int32_t> normal_indices, uv_indices;
  std::vector<float> joint_weights;
  int32_t influences = 0;
  // Subdivision tags (tinyobjloader subd-obj.md), accepted by tobj_subd.
  // Indices refer to this mesh's points and faces. Scalars are -1 when the
  // tag is absent; `subd` is false for a mesh without (accepted) tags.
  struct Subd {
    bool subd = false;
    int scheme = -1, interp_boundary = -1, fvar_interp_boundary = -1;
    int crease_method = -1, smooth_triangles = -1;
    std::vector<int32_t> crease_indices, corner_indices, hole_indices;
    std::vector<float> crease_sharpnesses, corner_sharpnesses;
    std::vector<std::string> unknown;  // canonical lines of unknown tags
  } subd;
};
// MuJoCo's analytic SDF plugins (mujoco.sdf.torus, bowl, gear, nut, bolt),
// meshed as MuJoCo's compiler meshes a plugin mesh asset. `config` holds the
// plugin instance's <config key value>; the grid must fit in max_bytes.
bool IsMjcfSdfPlugin(const std::string& plugin);
bool GenerateMjcfSdfMesh(const std::string& plugin, const std::map<std::string, std::string>& config,
                         size_t max_bytes, Mesh* mesh, std::string* err);

struct OBJ {
  std::vector<Mesh> meshes;
  // File-order vertex positions (xyz) when ReadOBJ was asked to collect them
  // and the file has no polygon primitives. MuJoCo hulls such mesh assets.
  std::vector<float> vertices;
  Json materials = Json::array();
  // Skeleton for the vw skin weights (tinyobjloader skel-obj.md), accepted by
  // tobj_skel. Joint i is vw joint id i. Matrices are 16 doubles, row-major,
  // translation in the last row; empty when not given inline. A sidecar's
  // bytes are read here (budgeted, through the importer's asset hooks).
  struct Skel {
    bool present = false;
    std::vector<std::string> names;
    std::vector<int> parents;
    std::vector<std::vector<double>> bind, rest;
    std::string lib, lib_skeleton, anim, anim_name;  // as written
    std::vector<uint8_t> lib_bytes, anim_bytes;
    size_t max_memory = SIZE_MAX;  // budget for decoding the sidecars
  } skel;
};
template <class T>
Json Array(const std::vector<T>& values) {
  Json result = Json::array();
  result.reserve(values.size());
  for (const T& value : values) result.push_back(Json(value));
  return result;
}
bool ReadOBJ(std::string_view text, const std::string& source, Reader& reader,
             bool triangulate, OBJ* obj, std::string* err,
             bool collect_vertices = false);
// COLLADA triangle meshes for URDF/MJCF assets (same layout as ReadOBJ).
bool ReadDAE(std::string_view text, const std::string& source, Reader& reader,
             OBJ* obj, std::string* err);
// Typed geometry path for large OBJ inputs; Result carries only materials/assets.
// Without `index_tables` meshes have one normal and UV per point and no
// subdivision tags, for callers that only read those.
bool BuildOBJScene(std::string_view text, const std::string& source,
                   const Options& options, OBJ* obj, Result* result,
                   std::string* err, bool index_tables = true);
bool BuildOBJPayload(std::string_view text, const std::string& source,
                     const Options& options, Result* result, std::string* err);
bool BuildOBJPayloadFile(const std::string& filename, const Options& options,
                         Result* result, std::string* err);
Json MeshJSON(const Mesh& mesh);
// MeshJSON, or with Options::typed_meshes the large arrays registered in
// reader.meshes and referenced by `meshRef`.
Json MeshRefJSON(const Mesh& mesh, Reader& reader);
bool BuildPayload(const std::string& text, const std::string& source,
                  const Options& options, Result* result, std::string* err);
bool BuildPayloadFile(const std::string& filename, const Options& options,
                      Result* result, std::string* err);
// Used by standalone OBJ imports and robot frontends to retain material maps.
bool GatherTextures(Reader& reader, Result* result, std::string* err);
}  // namespace import_asset
}  // namespace tydra
}  // namespace lightusd
