// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Tydra - Render Scene Converter
//
// Converts ::lightusd::Stage to RenderScene with minimal intermediate copies

#pragma once

#include "render-converter-config.hh"
#include "render-data.hh"
#include "operation-status.hh"

namespace lightusd {
namespace tydra {

//
// Conversion result
//

struct ConvertResult {
  bool success = false;
  ::lightusd::OperationStatus status =
      ::lightusd::OperationStatus::InvalidData;
  std::string error;
  std::vector<std::string> warnings;

  RenderScene scene;
};

enum class ConversionProfile : uint8_t { Streaming, Retained };

enum class GeometryKind : uint8_t { Mesh, Points, Curves };
enum class GeometryDisposition : uint8_t { Full, Proxy, Skip, Cancel };

struct GeometryInfo {
  GeometryKind kind = GeometryKind::Mesh;
  int32_t id = -1;
  std::string prim_path;
  std::string type_name;
  size_t point_count = 0;
  size_t index_count = 0;
  size_t estimated_resident_bytes = 0;
  bool has_authored_extent = false;
};

struct StreamConvertResult {
  bool success = false;
  ::lightusd::OperationStatus status =
      ::lightusd::OperationStatus::InvalidData;
  bool cancelled = false;
  std::string error;
  std::vector<std::string> warnings;
  std::vector<ConversionDiagnostic> conversion_diagnostics;
  size_t mesh_count = 0;
  size_t point_count = 0;
  size_t curve_count = 0;
};

/// Receives a lightweight scene catalog followed by one converted geometry
/// prim at a time. The catalog contains stable node/material/prototype IDs and
/// placeholder geometry entries, but no large geometry arrays.
class SceneSink {
 public:
  virtual ~SceneSink() = default;
  virtual bool BeginScene(RenderScene&& catalog) = 0;
  virtual GeometryDisposition SelectGeometry(const GeometryInfo&) {
    return GeometryDisposition::Full;
  }
  virtual bool AddMesh(int32_t id, RenderMesh&& mesh) = 0;
  virtual bool AddPoints(int32_t id, RenderPoints&& points) = 0;
  virtual bool AddCurves(int32_t id, RenderCurves&& curves) = 0;
  virtual bool EndScene() = 0;
  virtual void AbortScene() {}
};

//
// Main converter class
//

class RenderSceneConverter {
 public:
  explicit RenderSceneConverter(const ConverterConfig& config = {});
  ~RenderSceneConverter();

  // Non-copyable
  RenderSceneConverter(const RenderSceneConverter&) = delete;
  RenderSceneConverter& operator=(const RenderSceneConverter&) = delete;

  // Main conversion entry point
  /// Read-only retained conversion. This never evicts values from `stage`, so
  /// it is safe to use with an immutable StageSnapshot.
  ConvertResult Convert(const ::lightusd::Stage& stage);

  // Low-memory, destructive conversion entry point. Only one converted
  // geometry prim is live outside the destination sink at a time. Static
  // source arrays may be evicted as their last consumer completes, hence the
  // deliberately mutable Stage reference.
  StreamConvertResult ConvertToSink(::lightusd::Stage& stage,
                                    SceneSink* sink);

  // Cheap preflight and extent-only conversion for application-managed
  // streaming pipelines. Neither method decodes the authored mesh payload.
  GeometryInfo GetGeometryInfo(const UsdPrim& prim, GeometryKind kind,
                               int32_t id = -1) const;
  bool ConvertExtentProxy(const UsdPrim& prim, RenderMesh* out);
  bool ConvertBoundsProxy(const UsdPrim& prim, const Float3& minimum,
                          const Float3& maximum, RenderMesh* out);

  /// Starts a new operation for the individual methods below: clears the
  /// accumulated memory estimate and warnings, as Convert and ConvertToSink do
  /// on entry. A converter reused for many small edits must call it per edit,
  /// or their estimates add up to the memory limit.
  void BeginOperation();

  /// Status of the last individual conversion. Unsupported indicates that
  /// the prim could not be converted by the requested method. Discard the
  /// output on failure. Whole-scene methods return their own status.
  OperationStatus GetLastIndividualStatus() const;

  // Individual conversion methods (for custom pipelines)
  bool ConvertRenderableMesh(const Stage& stage, const UsdPrim& prim,
                             RenderMesh* out);
  bool ConvertMesh(const Stage& stage, const UsdPrim& prim, RenderMesh* out);
  bool ConvertPoints(const Stage& stage, const UsdPrim& prim,
                     RenderPoints* out);
  bool ConvertCurves(const UsdPrim& prim, RenderCurves* out);
  bool ConvertPointInstancer(const UsdPrim& prim, RenderPointInstancer* out);
  bool ConvertMaterial(const ::lightusd::Stage& stage, const UsdPrim& prim, RenderMaterial* out);
  bool ConvertMaterial(const ::lightusd::Stage& stage,
                       const UsdPrim& prim, RenderMaterial* out,
                       RenderScene* scene);
  bool ConvertLight(const ::lightusd::Stage& stage,
                    const UsdPrim& prim, RenderLight* out);
  bool ConvertCamera(const ::lightusd::Stage& stage,
                     const UsdPrim& prim, RenderCamera* out);
  bool ConvertSkeleton(const UsdPrim& prim, Skeleton* out);
  bool ConvertAnimation(const ::lightusd::Stage& stage,
                        const UsdPrim& prim, AnimationClip* out);

  // Robustly triangulate an already-populated RenderMesh. Custom/lazy
  // pipelines can share the converter's earcut, quad-diagonal, winding and
  // hole handling without constructing a complete RenderScene.
  bool TriangulateMesh(RenderMesh* mesh);

  // Compute tangent frames for an already-converted mesh using this
  // converter's configured method. Useful for material-driven/deferred work.
  bool ComputeVertexTangents(RenderMesh* mesh);

  // Texture loading
  bool LoadTexture(const std::string& asset_path, TextureImage* out);

  // Get last error
  std::string GetLastError() const;

  /// Time code used by every conversion (time-sampled attributes, shader
  /// ports, transforms and volume material constants). Changing it affects the
  /// next Convert/ConvertToSink; nothing already converted is re-evaluated.
  void SetTimeCode(double time_code);
  double GetTimeCode() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

//
// Utility functions
//

// (Utility triangulation/normal/tangent free functions were declared here but
// never defined; the declarations were removed — a caller would only get a
// link error. Fan triangulation and vertex-normal generation live on
// RenderSceneConverter.)

}  // namespace tydra
}  // namespace lightusd
