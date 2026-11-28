// SPDX-License-Identifier: Apache-2.0
// Pure RenderMesh invariant checker (no USD, no I/O).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "render-data-mesh.hh"

namespace lightusd { namespace tydra {

enum class MeshIssueCode : uint8_t {
  FaceCornerCountMismatch = 0,
  PointIndexOutOfRange,
  PointArraySize,
  NonFinitePoint,
  HoleFaceOutOfRange,
  TriangleIndexOutOfRange,
  TriangleArraySize,
  CornerMapSize,
  CornerMapOutOfRange,
  FaceTriangleOffsetsSize,
  FaceTriangleOffsetsMismatch,
  FaceTriangleOffsetsNotMonotonic,
  MaterialSubsetRange,
  MaterialSubsetOverlap,
  SkinSize,
  SkinNonFiniteWeight,
  BlendShapeSize,
  BlendShapeSparseIndexOutOfRange,
  BlendShapeInbetweenSize,
  SubdivisionSourceSize,
  SubdivisionSourceOutOfRange,
  BoundsInvalid,
  SanitizeRemapSize,
  SanitizeRemapOutOfRange,
  AttributeSize,
};

struct RenderMeshIssue {
  MeshIssueCode code = MeshIssueCode::FaceCornerCountMismatch;
  std::string message;
};

struct RenderMeshValidation {
  bool ok = true;
  std::vector<RenderMeshIssue> issues;
};

size_t CornerCountFromFaceCounts(const std::vector<uint32_t>& counts) noexcept;

// Checks authored topology, triangulated arrays/corner map, face_triangle
// offsets, material subsets, skin influences, blend shapes, subdivision
// ancestry, sanitization remap, bbox and attribute array sizes. Total.
RenderMeshValidation ValidateRenderMesh(const RenderMesh& mesh);

}} // namespace lightusd::tydra
