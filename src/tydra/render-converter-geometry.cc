// SPDX-License-Identifier: Apache-2.0
// Geometry foundation (extent/size estimation) shared by the retained and
// streaming conversion drivers. Split from render-converter.cc.
#include "render-converter-internal.hh"
#include "render-converter-prop-ids.hh"

namespace lightusd {
namespace tydra {

namespace {

size_t AuthoredArraySize(const UsdPrim& prim,
                        const ::lightusd::PropNameId& name_id) {
  const Value* value = prim.GetPropertyValue(name_id);
  return value && value->is_array() ? value->array_size() : 0;
}

bool HasAuthoredExtent(const UsdPrim& prim) {
  return AuthoredArraySize(prim, kIdExtent()) >= 2;
}
}  // namespace

GeometryInfo BuildGeometryInfo(const UsdPrim& prim, GeometryKind kind,
                               int32_t id) {
  GeometryInfo info;
  info.kind = kind;
  info.id = id;
  info.prim_path = prim.GetPath().str();
  info.type_name = prim.GetTypeName();
  info.point_count = AuthoredArraySize(prim, kIdPoints());
  info.has_authored_extent = HasAuthoredExtent(prim);

  size_t estimate = 0;
  if (kind == GeometryKind::Mesh) {
    info.index_count = AuthoredArraySize(prim, kIdFaceVertexIndices());
    // Account for decoded source arrays, render arrays, triangulation, and
    // face-varying remaps. This intentionally errs high for residency policy.
    estimate = SaturatingMul(info.point_count, 24);
    estimate = SaturatingAdd(estimate,
                             SaturatingMul(info.index_count, 16));
    estimate = SaturatingAdd(
        estimate,
        SaturatingMul(AuthoredArraySize(prim, kIdFaceVertexCounts()), 8));
    estimate = SaturatingAdd(
        estimate, SaturatingMul(AuthoredArraySize(prim, kIdNormals()), 24));
    estimate = SaturatingAdd(
        estimate,
        SaturatingMul(AuthoredArraySize(prim, kIdPrimvarsSt()), 16));
    estimate = SaturatingAdd(
        estimate,
        SaturatingMul(AuthoredArraySize(prim, kIdDisplayColor()), 24));
    estimate = SaturatingAdd(
        estimate,
        SaturatingMul(AuthoredArraySize(prim, kIdDisplayOpacity()), 8));
    estimate = SaturatingAdd(
        estimate,
        SaturatingMul(AuthoredArraySize(prim, kIdTetVertexIndices()), 16));
    estimate = SaturatingAdd(
        estimate,
        SaturatingMul(AuthoredArraySize(prim, kIdHoleIndices()), 8));
  } else if (kind == GeometryKind::Points) {
    estimate = SaturatingMul(info.point_count, 48);
    estimate = SaturatingAdd(
        estimate, SaturatingMul(AuthoredArraySize(prim, kIdWidths()), 8));
    estimate = SaturatingAdd(
        estimate, SaturatingMul(AuthoredArraySize(prim, kIdDisplayColor()), 16));
    estimate = SaturatingAdd(
        estimate, SaturatingMul(AuthoredArraySize(prim, kIdDisplayOpacity()), 8));
  } else {
    estimate = SaturatingMul(info.point_count, 40);
    estimate = SaturatingAdd(
        estimate,
        SaturatingMul(AuthoredArraySize(prim, kIdCurveVertexCounts()), 8));
    estimate = SaturatingAdd(
        estimate, SaturatingMul(AuthoredArraySize(prim, kIdWidths()), 12));
    estimate = SaturatingAdd(
        estimate, SaturatingMul(AuthoredArraySize(prim, kIdDisplayColor()), 20));
    estimate = SaturatingAdd(
        estimate, SaturatingMul(AuthoredArraySize(prim, kIdDisplayOpacity()), 8));
  }
  info.estimated_resident_bytes = estimate;
  return info;
}

GeometryInfo RenderSceneConverter::Impl::GetGeometryInfo(const UsdPrim& prim,
                                                    GeometryKind kind,
                                                    int32_t id) const {
  return BuildGeometryInfo(prim, kind, id);
}

}  // namespace tydra
}  // namespace lightusd
