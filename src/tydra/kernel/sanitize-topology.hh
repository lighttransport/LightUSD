// SPDX-License-Identifier: Apache-2.0
// Pure total mesh-topology sanitation. No USD, no I/O, no exceptions, no UB.
#pragma once

#include <cstdint>
#include <vector>

namespace lightusd { namespace tydra { namespace kernel {

struct TopologyInput {
  uint32_t point_count = 0;
  std::vector<uint32_t> face_vertex_counts;
  std::vector<uint32_t> face_vertex_indices;
  std::vector<uint32_t> hole_faces;  // authored face numbering
};

struct SanitizedTopology {
  std::vector<uint32_t> face_vertex_counts;
  std::vector<uint32_t> face_vertex_indices;
  std::vector<uint32_t> hole_faces;  // post-sanitize numbering
  uint32_t dropped_faces = 0;
  std::vector<int32_t> face_remap;  // authored -> post-sanitize, -1 = dropped
  bool changed = false;
};

// Mirrors Tydra's historical SanitizeMeshTopology, but pure and total:
// drops faces with OOB/negative(u32-wrapped) indices or counts overrunning the
// index buffer; drops trailing extra indices; remaps holeIndices. Never throws.
SanitizedTopology SanitizeTopology(const TopologyInput& in);

}}} // namespace lightusd::tydra::kernel
