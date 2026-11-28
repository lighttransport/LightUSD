// SPDX-License-Identifier: Apache-2.0
#include "render-mesh-validate.hh"

#include <algorithm>
#include <cmath>
#include <limits>

namespace lightusd { namespace tydra {
namespace {
void Add(RenderMeshValidation* out, MeshIssueCode code, const std::string& msg) {
  out->ok = false;
  out->issues.push_back(RenderMeshIssue{code, msg});
}
} // namespace

size_t CornerCountFromFaceCounts(const std::vector<uint32_t>& counts) noexcept {
  size_t total = 0;
  for (uint32_t c : counts) {
    if (c > (std::numeric_limits<size_t>::max)() - total)
      return (std::numeric_limits<size_t>::max)();
    total += c;
  }
  return total;
}

RenderMeshValidation ValidateRenderMesh(const RenderMesh& m) {
  RenderMeshValidation out;
  const auto counts = m.face_vertex_counts.flatten();
  const auto idx = m.face_vertex_indices.flatten();
  const auto tri = m.triangulated_indices.flatten();
  const auto corner = m.triangulated_face_vertex_indices.flatten();
  const size_t corners = CornerCountFromFaceCounts(counts);
  const size_t point_count = m.point_count();
  const size_t tri_count = tri.size() / 3;

  if (m.points.size() % 3 != 0)
    Add(&out, MeshIssueCode::PointArraySize, "points is not xyz triples");
  for (size_t i = 0; i < m.points.size(); ++i)
    if (!std::isfinite(m.points[i]))
      { Add(&out, MeshIssueCode::NonFinitePoint, "non-finite point"); break; }
  if (corners != idx.size())
    Add(&out, MeshIssueCode::FaceCornerCountMismatch,
        "faceVertexCounts sum != faceVertexIndices size");
  for (uint32_t v : idx)
    if (v >= point_count)
      { Add(&out, MeshIssueCode::PointIndexOutOfRange, "face index OOB"); break; }
  for (uint32_t h : m.hole_faces)
    if (h >= counts.size())
      { Add(&out, MeshIssueCode::HoleFaceOutOfRange, "hole face OOB"); break; }

  if (tri.size() % 3 != 0)
    Add(&out, MeshIssueCode::TriangleArraySize, "triangulatedIndices not triples");
  for (uint32_t v : tri)
    if (v >= point_count)
      { Add(&out, MeshIssueCode::TriangleIndexOutOfRange, "triangle index OOB"); break; }
  if (!corner.empty() && corner.size() != tri.size())
    Add(&out, MeshIssueCode::CornerMapSize,
        "triangulatedFaceVertexIndices length != triangulatedIndices");
  for (uint32_t c : corner)
    if (!idx.empty() && c >= idx.size())
      { Add(&out, MeshIssueCode::CornerMapOutOfRange, "corner map OOB"); break; }

  if (!m.face_triangle_offsets.empty()) {
    if (m.face_triangle_offsets.size() != counts.size() + 1)
      Add(&out, MeshIssueCode::FaceTriangleOffsetsSize,
          "face_triangle_offsets size != faces+1");
    else {
      if (m.face_triangle_offsets.front() != 0)
        Add(&out, MeshIssueCode::FaceTriangleOffsetsMismatch,
            "face_triangle_offsets must start at 0");
      for (size_t i = 1; i < m.face_triangle_offsets.size(); ++i) {
        if (m.face_triangle_offsets[i] < m.face_triangle_offsets[i - 1])
          Add(&out, MeshIssueCode::FaceTriangleOffsetsNotMonotonic,
              "face_triangle_offsets not monotonic");
        if (m.face_triangle_offsets[i] > tri_count)
          Add(&out, MeshIssueCode::FaceTriangleOffsetsMismatch,
              "face_triangle_offsets exceeds triangle count");
      }
      if (m.face_triangle_offsets.back() != tri_count)
        Add(&out, MeshIssueCode::FaceTriangleOffsetsMismatch,
            "face_triangle_offsets back != triangle count");
    }
  } else if (!tri.empty()) {
    Add(&out, MeshIssueCode::FaceTriangleOffsetsSize,
        "triangulated indices require face_triangle_offsets");
  }

  const size_t subset_limit =
      !m.face_triangle_offsets.empty() ? tri_count : counts.size();
  std::vector<std::pair<uint32_t, uint32_t>> ranges;
  for (const auto& s : m.material_subsets) {
    if (s.face_start > subset_limit || s.face_count > subset_limit - s.face_start)
      Add(&out, MeshIssueCode::MaterialSubsetRange, "material subset OOB");
    else ranges.push_back({s.face_start, s.face_start + s.face_count});
  }
  std::sort(ranges.begin(), ranges.end());
  for (size_t i = 1; i < ranges.size(); ++i)
    if (ranges[i].first < ranges[i - 1].second)
      Add(&out, MeshIssueCode::MaterialSubsetOverlap, "material subsets overlap");

  if (m.skin) {
    const size_t inf = m.skin->influences_per_vertex;
    if (point_count * inf != m.skin->joint_weights.size() ||
        m.skin->joint_indices.size() != m.skin->joint_weights.size())
      Add(&out, MeshIssueCode::SkinSize, "skin influence sizes mismatch");
    for (float w : m.skin->joint_weights)
      if (!std::isfinite(w))
        { Add(&out, MeshIssueCode::SkinNonFiniteWeight, "non-finite skin weight"); break; }
  }
  for (const auto& b : m.blend_shapes) {
    const size_t elems = b.point_indices.empty() ? point_count : b.point_indices.size();
    if (b.point_offsets.size() % 3 != 0 || b.point_offsets.size() / 3 != elems ||
        (!b.normal_offsets.empty() &&
         (b.normal_offsets.size() % 3 != 0 || b.normal_offsets.size() / 3 != elems)))
      Add(&out, MeshIssueCode::BlendShapeSize, "blend shape offset size mismatch");
    for (uint32_t p : b.point_indices)
      if (p >= point_count)
        { Add(&out, MeshIssueCode::BlendShapeSparseIndexOutOfRange,
               "blend shape sparse index OOB"); break; }
    for (const auto& ib : b.inbetweens)
      if (ib.point_offsets.size() != b.point_offsets.size())
        Add(&out, MeshIssueCode::BlendShapeInbetweenSize, "inbetween size mismatch");
  }

  if (!m.subdivision_face_source.empty()) {
    if (m.subdivision_face_source.size() != counts.size())
      Add(&out, MeshIssueCode::SubdivisionSourceSize,
          "subdivision_face_source size != faces");
    for (uint32_t s : m.subdivision_face_source)
      if (s > counts.size())
        { Add(&out, MeshIssueCode::SubdivisionSourceOutOfRange,
               "subdivision source OOB"); break; }
  }
  if (m.has_bbox) {
    auto bbox_bad = [&](float lo, float hi) {
      return !std::isfinite(lo) || !std::isfinite(hi) || lo > hi;
    };
    if (bbox_bad(m.bbox_min.x, m.bbox_max.x) ||
        bbox_bad(m.bbox_min.y, m.bbox_max.y) ||
        bbox_bad(m.bbox_min.z, m.bbox_max.z))
      Add(&out, MeshIssueCode::BoundsInvalid, "invalid bbox");
  }
  if (m.sanitize_dropped_faces > 0) {
    const size_t authored = counts.size() + m.sanitize_dropped_faces;
    if (m.sanitize_face_remap.size() != authored)
      Add(&out, MeshIssueCode::SanitizeRemapSize, "sanitize remap size mismatch");
    for (int32_t r : m.sanitize_face_remap)
      if (r < -1 || r >= static_cast<int32_t>(counts.size()))
        { Add(&out, MeshIssueCode::SanitizeRemapOutOfRange,
               "sanitize remap OOB"); break; }
  }

  auto check_attr = [&](const FloatChunked& a, size_t comps, const char* name) {
    if (!a.empty() && a.size() % comps != 0)
      Add(&out, MeshIssueCode::AttributeSize, std::string(name) + " size mismatch");
  };
  check_attr(m.normals, 3, "normals");
  check_attr(m.tangents, 4, "tangents");
  check_attr(m.texcoords_0, 2, "texcoords_0");
  check_attr(m.texcoords_1, 2, "texcoords_1");
  check_attr(m.opacities, 1, "opacities");
  if (!m.colors.empty() && m.colors.size() % 3 != 0 &&
      m.colors.size() % 4 != 0)
    Add(&out, MeshIssueCode::AttributeSize, "colors size mismatch");
  return out;
}

}} // namespace lightusd::tydra
