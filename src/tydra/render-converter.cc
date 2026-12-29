// SPDX-License-Identifier: Apache-2.0
// Copyright 2024-Present Light Transport Entertainment Inc.
//
// Tydra - Render Scene Converter Implementation

#include "render-converter-internal.hh"
#include "render-converter-failures.hh"
#include <optional>
#include "render-extract.hh"
#include <algorithm>
#include <cmath>

namespace lightusd {
namespace tydra {

using ::lightusd::Stage;
using ::lightusd::UsdPrim;
using ::lightusd::Value;


//
// Constructor / Destructor
//

ConverterConfig MakeHardenedConverterConfig(size_t max_memory) {
  ConverterConfig config;
  // Zero must never turn a hardened request into an unlimited mode.
  max_memory = std::max<size_t>(max_memory, 1);
  config.limits.max_resident_bytes = max_memory;
  config.execution.max_threads = 1;
  config.execution.max_in_flight_bytes = max_memory;
  config.execution.callback_concurrency =
      ::lightusd::CallbackConcurrency::Serialized;
  return config;
}

RenderSceneConverter::RenderSceneConverter(const ConverterConfig& config)
    : impl_(new Impl(config)) {}
RenderSceneConverter::~RenderSceneConverter() = default;

ConvertResult RenderSceneConverter::Convert(const ::lightusd::Stage& stage) {
  return impl_->Convert(stage);
}

StreamConvertResult RenderSceneConverter::ConvertToSink(::lightusd::Stage& stage,
                                    SceneSink* sink) {
  return impl_->ConvertToSink(stage, sink);
}

GeometryInfo RenderSceneConverter::GetGeometryInfo(const UsdPrim& prim, GeometryKind kind,
                               int32_t id) const {
  return impl_->GetGeometryInfo(prim, kind, id);
}

void RenderSceneConverter::BeginOperation() {
  impl_->ResetOperationState();
  impl_->individual_budget_.reset();
  impl_->individual_status_ = OperationStatus::Ok;
}

OperationStatus RenderSceneConverter::GetLastIndividualStatus() const {
  return impl_->individual_status_;
}

// Keep failure collection outside the individual conversion algorithms.
// The same algorithms also run inside the scene drivers' worker scopes.
class RenderSceneConverter::Impl::IndividualCall {
 public:
  explicit IndividualCall(Impl& impl) : impl_(impl), scope_(failures_) {
    // Application-managed streaming can supply a shared chunk budget.
    if (!ScopedChunkAllocationBudget::HasCurrent()) {
      if (!impl_.individual_budget_) {
        impl_.individual_budget_ =
            std::make_shared<ChunkAllocationBudget>(impl_.OperationByteLimit());
      }
      chunks_.emplace(impl_.individual_budget_);
    }
    impl_.SetLastError({});
  }

  bool Finish(bool converted) {
    ConverterStateLock lk(impl_.state_mu_);
    if (ConversionFailed(failures_, impl_.individual_status_, impl_.last_error_))
      return false;
    impl_.individual_status_ = converted ? OperationStatus::Ok
                                         : OperationStatus::Unsupported;
    return converted;
  }

 private:
  Impl& impl_;
  OperationFailures failures_;
  OperationFailures::Scope scope_;
  std::optional<ScopedChunkAllocationBudget> chunks_;
};

bool RenderSceneConverter::ConvertExtentProxy(const UsdPrim& prim, RenderMesh* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertExtentProxy(prim, out));
}

bool RenderSceneConverter::ConvertBoundsProxy(const UsdPrim& prim, const Float3& minimum,
                          const Float3& maximum, RenderMesh* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertBoundsProxy(prim, minimum, maximum, out));
}

bool RenderSceneConverter::ConvertRenderableMesh(const Stage& stage, const UsdPrim& prim,
                             RenderMesh* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertRenderableMesh(stage, prim, out));
}

bool RenderSceneConverter::ConvertMesh(const Stage& stage, const UsdPrim& prim, RenderMesh* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertMesh(stage, prim, out));
}

bool RenderSceneConverter::ConvertPoints(const Stage& stage, const UsdPrim& prim,
                     RenderPoints* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertPoints(stage, prim, out));
}

bool RenderSceneConverter::ConvertCurves(const UsdPrim& prim, RenderCurves* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertCurves(prim, out));
}

bool RenderSceneConverter::ConvertPointInstancer(const UsdPrim& prim, RenderPointInstancer* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertPointInstancer(prim, out));
}

bool RenderSceneConverter::ConvertMaterial(const ::lightusd::Stage& stage, const UsdPrim& prim, RenderMaterial* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertMaterial(stage, prim, out));
}

bool RenderSceneConverter::ConvertMaterial(const ::lightusd::Stage& stage,
                       const UsdPrim& prim, RenderMaterial* out,
                       RenderScene* scene) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertMaterial(stage, prim, out, scene));
}

bool RenderSceneConverter::ConvertLight(const ::lightusd::Stage& stage,
                                       const UsdPrim& prim, RenderLight* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertLight(stage, prim, out));
}

bool RenderSceneConverter::ConvertCamera(const ::lightusd::Stage& stage,
                     const UsdPrim& prim, RenderCamera* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertCamera(stage, prim, out));
}

bool RenderSceneConverter::ConvertSkeleton(const UsdPrim& prim, Skeleton* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertSkeleton(prim, out));
}

bool RenderSceneConverter::ConvertAnimation(const ::lightusd::Stage& stage,
                        const UsdPrim& prim, AnimationClip* out) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->ConvertAnimation(stage, prim, out));
}

bool RenderSceneConverter::TriangulateMesh(RenderMesh* mesh) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(impl_->TriangulateMesh(mesh));
}

bool RenderSceneConverter::ComputeVertexTangents(RenderMesh* mesh) {
  Impl::IndividualCall call(*impl_);
  return call.Finish(mesh && impl_->ComputeVertexTangents(mesh));
}

bool RenderSceneConverter::LoadTexture(const std::string& asset_path, TextureImage* out) {
  return impl_->LoadTexture(asset_path, out);
}

std::string RenderSceneConverter::GetLastError() const {
  return impl_->GetLastError();
}

void RenderSceneConverter::SetTimeCode(double time_code) {
  impl_->SetTimeCode(time_code);
}

double RenderSceneConverter::GetTimeCode() const {
  return impl_->GetTimeCode();
}

RenderSceneConverter::Impl::Impl(const ConverterConfig& config)
    : MeshConversion(config) {}

RenderSceneConverter::Impl::~Impl() = default;

bool RenderSceneConverter::Impl::ConvertRenderableMesh(const Stage& stage,
                                                 const UsdPrim& prim,
                                                 RenderMesh* out) {
  if (!prim.IsValid() || !IsMeshRenderableTypeName(prim.GetTypeName())) {
    SetLastError("Invalid renderable mesh prim");
    return false;
  }
  return prim.GetTypeName() == "Mesh" ? ConvertMesh(stage, prim, out)
                                      : ConvertGeomPrimitive(prim, out);
}

bool RenderSceneConverter::Impl::LoadTexture(const std::string& asset_path, TextureImage* out) {
  if (!out) return false;

  // Use custom loader if provided
  if (config_.material.custom_texture_loader) {
    return config_.material.custom_texture_loader(asset_path, out);
  }

  // Built-in loader is metadata-only by design. Applications that need decoded
  // pixels should provide `MaterialConfig::custom_texture_loader`.
  out->resolved_path = asset_path;

  return true;
}

//
// Utility functions
//

void ComputeTriangleNormal(const float* p0, const float* p1, const float* p2, float* normal) {
  float e1[3] = {p1[0]-p0[0], p1[1]-p0[1], p1[2]-p0[2]};
  float e2[3] = {p2[0]-p0[0], p2[1]-p0[1], p2[2]-p0[2]};

  normal[0] = e1[1]*e2[2] - e1[2]*e2[1];
  normal[1] = e1[2]*e2[0] - e1[0]*e2[2];
  normal[2] = e1[0]*e2[1] - e1[1]*e2[0];

  float len = std::sqrt(normal[0]*normal[0] + normal[1]*normal[1] + normal[2]*normal[2]);
  if (len > 1e-8f) {
    normal[0] /= len;
    normal[1] /= len;
    normal[2] /= len;
  }
}


}  // namespace tydra
}  // namespace lightusd
