// SPDX-License-Identifier: Apache-2.0
// Pure total mesh triangulation + corner map. No USD, no I/O, no exceptions.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

enum class TriangulationMethod { Earcut, Fan };

struct MaterialSubset {
  uint32_t face_start = 0;
  uint32_t face_count = 0;
  int32_t material_id = -1;
  std::string name{};
};

struct TriangulateInput {
  uint32_t point_count = 0;
  std::vector<uint32_t> face_vertex_counts;
  std::vector<uint32_t> face_vertex_indices;
  std::vector<float> points;            // xyz interleaved, point_count*3
  std::vector<uint32_t> hole_faces;     // post-sanitize face numbering
  bool left_handed = false;
  TriangulationMethod method = TriangulationMethod::Earcut;
  std::vector<MaterialSubset> material_subsets; // authored/post-sanitize face space
};

struct TriangulatedMesh {
  bool ok = true;
  std::vector<uint32_t> triangulated_indices;          // vertex indices, 3 per tri
  std::vector<uint32_t> triangulated_face_vertex_indices; // original corner per tri-corner
  std::vector<uint32_t> face_triangle_offsets;         // nfaces+1 prefix sums
  std::vector<MaterialSubset> material_subsets;        // triangle space
  bool is_triangulated = true;
  uint32_t dropped_oob_faces = 0;
  uint32_t earcut_fallback_faces = 0;
  size_t triangle_count = 0;
};

// Total. Mirrors Tydra TriangulateMesh semantics:
// - triangles emitted against ORIGINAL point indices (no weld);
// - `left_handed` swaps b/c; fast path only when !left_handed;
// - holes + OOB + counts-overrun faces contribute zero triangles;
// - n==3 passthrough; n==4 shorter diagonal (tie -> 0-2);
// - n>4 Earcut with Newell dominant-axis projection + orientation fix +
//   triangle-fan fallback (`TriangulationMethod::Fan` always fan);
// - corner map `triangulated_face_vertex_indices` parallel to output;
// - `face_triangle_offsets` size nfaces+1; monotonic; back == triangle_count;
// - `material_subsets` remapped to triangle space. No UB. No throw.
TriangulatedMesh Triangulate(const TriangulateInput& in);

// Pure triangle fan (no OOB check; caller must sanitize). Total w.r.t. counts.
bool TriangulateFan(const uint32_t* face_vertex_counts, size_t face_count,
                    const uint32_t* indices, size_t index_count,
                    std::vector<uint32_t>* out_indices,
                    size_t max_triangulation_corner_count = 150'000'000u);

}}} // namespace lightusd::tydra::kernel
