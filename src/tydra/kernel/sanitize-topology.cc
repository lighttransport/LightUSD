// SPDX-License-Identifier: Apache-2.0
#include "sanitize-topology.hh"

#include <algorithm>

namespace lightusd { namespace tydra { namespace kernel {

SanitizedTopology SanitizeTopology(const TopologyInput& in) {
  SanitizedTopology out;
  const size_t index_count = in.face_vertex_indices.size();
  const uint32_t point_count = in.point_count;
  const size_t authored_faces = in.face_vertex_counts.size();

  out.face_vertex_counts.reserve(authored_faces);
  out.face_vertex_indices.reserve(index_count);
  out.face_remap.assign(authored_faces, -1);

  size_t offset = 0;
  size_t dropped = 0;
  bool changed = false;

  for (size_t authored_face = 0; authored_face < authored_faces; ++authored_face) {
    const uint32_t c = in.face_vertex_counts[authored_face];
    // counts overrunning the index buffer: drop this and all later faces.
    if (offset > index_count || c > index_count - offset) {
      dropped += 1;
      changed = true;
      break;
    }
    bool face_ok = true;
    for (uint32_t i = 0; i < c; ++i) {
      // uint32 index; negative authored values arrive wrapped and fail OOB.
      if (in.face_vertex_indices[offset + i] >= point_count) { face_ok = false; break; }
    }
    if (face_ok) {
      out.face_remap[authored_face] = static_cast<int32_t>(out.face_vertex_counts.size());
      out.face_vertex_counts.push_back(c);
      for (uint32_t i = 0; i < c; ++i) {
        out.face_vertex_indices.push_back(in.face_vertex_indices[offset + i]);
      }
    } else {
      ++dropped;
      changed = true;
    }
    offset += c;
  }

  // trailing extra indices are dropped.
  if (out.face_vertex_indices.size() != index_count) changed = true;
  // counts overrun case: remaining authored faces dropped by `break`.
  if (out.face_vertex_counts.size() != authored_faces) changed = true;

  out.dropped_faces = static_cast<uint32_t>(authored_faces - out.face_vertex_counts.size());
  // Keep remap only when faces dropped (matches historical contract).
  if (out.dropped_faces == 0) out.face_remap.clear();

  out.hole_faces = in.hole_faces;
  if (changed && out.dropped_faces > 0 && !in.hole_faces.empty()) {
    std::vector<uint32_t> remapped;
    remapped.reserve(in.hole_faces.size());
    for (uint32_t h : in.hole_faces) {
      if (h < out.face_remap.size() && out.face_remap[h] >= 0) {
        remapped.push_back(static_cast<uint32_t>(out.face_remap[h]));
      }
    }
    std::sort(remapped.begin(), remapped.end());
    out.hole_faces = std::move(remapped);
  }

  out.changed = changed;
  return out;
}

}}} // namespace lightusd::tydra::kernel
