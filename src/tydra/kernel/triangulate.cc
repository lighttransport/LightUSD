// SPDX-License-Identifier: Apache-2.0
#include "triangulate.hh"

#include <algorithm>
#include <array>
#include <cmath>

#include "external/mapbox/earcut/earcut.hpp"
#include "material-binding.hh"

namespace lightusd { namespace tydra { namespace kernel {
namespace {

constexpr size_t kMaxTriangulationCornerCount = 150'000'000u;
constexpr uint32_t kEarcutMaxVertices = 16384;

float dist_sq(const std::vector<float>& pts, uint32_t a, uint32_t b) {
  const float dx = pts[size_t(a)*3+0] - pts[size_t(b)*3+0];
  const float dy = pts[size_t(a)*3+1] - pts[size_t(b)*3+1];
  const float dz = pts[size_t(a)*3+2] - pts[size_t(b)*3+2];
  return dx*dx + dy*dy + dz*dz;
}

} // namespace

bool TriangulateFan(const uint32_t* face_vertex_counts, size_t face_count,
                    const uint32_t* indices, size_t index_count,
                    std::vector<uint32_t>* out_indices,
                    size_t max_triangulation_corner_count) {
  if (!out_indices) return false;
  out_indices->clear();
  size_t tri_count = 0, required_index_count = 0;
  for (size_t i=0;i<face_count;++i) {
    const uint32_t nverts = face_vertex_counts[i];
    // total overflow guard
    if (nverts > (size_t(~size_t(0)) - required_index_count)) return false;
    required_index_count += nverts;
    if (nverts >= 3) {
      size_t add = size_t(nverts-2);
      if (add > (size_t(~size_t(0)) - tri_count)) return false;
      tri_count += add;
    }
  }
  if (required_index_count > index_count) return false;
  size_t tri_corner_count = tri_count*3;
  if (tri_count > (size_t(~size_t(0))/3)) return false;
  if (tri_corner_count >= max_triangulation_corner_count) return false;
  out_indices->reserve(tri_corner_count);
  size_t idx_offset = 0;
  for (size_t f=0;f<face_count;++f) {
    const uint32_t nverts = face_vertex_counts[f];
    if (nverts < 3) { idx_offset += nverts; continue; }
    const uint32_t v0 = indices[idx_offset];
    for (uint32_t i=1;i<nverts-1;++i) {
      out_indices->push_back(v0);
      out_indices->push_back(indices[idx_offset+i]);
      out_indices->push_back(indices[idx_offset+i+1]);
    }
    idx_offset += nverts;
  }
  return true;
}

TriangulatedMesh Triangulate(const TriangulateInput& in) {
  TriangulatedMesh out;
  const size_t nfaces = in.face_vertex_counts.size();
  const size_t index_count = in.face_vertex_indices.size();
  const uint32_t point_count = in.point_count;
  out.face_triangle_offsets.assign(nfaces + 1, 0);

  std::vector<uint32_t> holes = in.hole_faces;
  std::sort(holes.begin(), holes.end());

  auto is_hole = [&](size_t f) {
    return std::binary_search(holes.begin(), holes.end(), static_cast<uint32_t>(f));
  };

  // fast path: all triangles, !left_handed, no holes, all in-range, no overrun.
  bool all_triangles = true;
  for (size_t i=0;i<nfaces;++i) if (in.face_vertex_counts[i]!=3) { all_triangles=false; break; }
  if (all_triangles && !in.left_handed && holes.empty()) {
    bool in_range = true;
    size_t off=0;
    for (size_t f=0;f<nfaces;++f) {
      if (off+3 > index_count) { in_range=false; break; }
      for (uint32_t i=0;i<3;++i) if (in.face_vertex_indices[off+i] >= point_count) { in_range=false; break; }
      if (!in_range) break;
      off+=3;
    }
    if (in_range && off == index_count) {
      out.triangulated_indices = in.face_vertex_indices;
      out.triangulated_face_vertex_indices.resize(index_count);
      for (size_t i=0;i<index_count;++i) out.triangulated_face_vertex_indices[i]=uint32_t(i);
      for (size_t f=0;f<=nfaces;++f) out.face_triangle_offsets[f]=uint32_t(f);
      out.triangle_count = nfaces;
      out.material_subsets = RemapMaterialSubsetsToTriangles(
          in.material_subsets, out.face_triangle_offsets);
      return out;
    }
  }

  // reserve conservative
  size_t max_tri=0;
  for (uint32_t c : in.face_vertex_counts) if (c>=3) max_tri += c-2;
  out.triangulated_indices.reserve(max_tri*3);
  out.triangulated_face_vertex_indices.reserve(max_tri*3);

  auto emit = [&](uint32_t base, uint32_t a, uint32_t b, uint32_t c, bool left) {
    if (left) std::swap(b,c);
    uint32_t corners[3] = {a,b,c};
    for (uint32_t corner : corners) {
      out.triangulated_indices.push_back(in.face_vertex_indices[size_t(base)+corner]);
      out.triangulated_face_vertex_indices.push_back(base + corner);
    }
  };

  size_t idx_offset=0;
  uint32_t oob=0, earcut_fallback=0;
  std::vector<std::vector<std::array<double,2>>> earcut_polygon(1);

  for (size_t f=0;f<nfaces;++f) {
    out.face_triangle_offsets[f] = uint32_t(out.triangulated_indices.size()/3);
    const uint32_t nverts = in.face_vertex_counts[f];
    // total overrun guard: drop this face. (C++ historical `return false`; kernel total.)
    if (idx_offset > index_count || nverts > index_count - idx_offset) {
      // mark rest offsets final
      for (size_t k=f;k<=nfaces;++k) out.face_triangle_offsets[k]=uint32_t(out.triangulated_indices.size()/3);
      break;
    }
    const uint32_t base = uint32_t(idx_offset);

    bool face_in_range=true;
    for (uint32_t i=0;i<nverts;++i) if (in.face_vertex_indices[idx_offset+i] >= point_count) { face_in_range=false; break; }
    if (!face_in_range) ++oob;

    const bool hole = is_hole(f);
    if (nverts >= 3 && !hole && face_in_range) {
      if (nverts == 4) {
        const uint32_t i0=in.face_vertex_indices[idx_offset+0];
        const uint32_t i1=in.face_vertex_indices[idx_offset+1];
        const uint32_t i2=in.face_vertex_indices[idx_offset+2];
        const uint32_t i3=in.face_vertex_indices[idx_offset+3];
        if (dist_sq(in.points,i1,i3) < dist_sq(in.points,i0,i2)) {
          emit(base,0,1,3,in.left_handed); emit(base,1,2,3,in.left_handed);
        } else {
          emit(base,0,1,2,in.left_handed); emit(base,0,2,3,in.left_handed);
        }
      } else {
        bool used_earcut=false;
        if (in.method==TriangulationMethod::Earcut && nverts>4 && nverts<=kEarcutMaxVertices) {
          auto& polygon=earcut_polygon; polygon[0].clear(); polygon[0].reserve(nverts);
          double normal[3]={0,0,0};
          for (uint32_t i=0;i<nverts;++i) {
            const uint32_t ia=in.face_vertex_indices[idx_offset+i];
            const uint32_t ib=in.face_vertex_indices[idx_offset+((i+1)%nverts)];
            const size_t a=size_t(ia)*3, b=size_t(ib)*3;
            normal[0]+=(in.points[a+1]-in.points[b+1])*(in.points[a+2]+in.points[b+2]);
            normal[1]+=(in.points[a+2]-in.points[b+2])*(in.points[a+0]+in.points[b+0]);
            normal[2]+=(in.points[a+0]-in.points[b+0])*(in.points[a+1]+in.points[b+1]);
          }
          int drop_axis=0; if(std::fabs(normal[1])>std::fabs(normal[drop_axis]))drop_axis=1; if(std::fabs(normal[2])>std::fabs(normal[drop_axis]))drop_axis=2;
          for (uint32_t i=0;i<nverts;++i) {
            const uint32_t vertex=in.face_vertex_indices[idx_offset+i]; const size_t p=size_t(vertex)*3;
            if(drop_axis==0) polygon[0].push_back({in.points[p+1],in.points[p+2]});
            else if(drop_axis==1) polygon[0].push_back({in.points[p+0],in.points[p+2]});
            else polygon[0].push_back({in.points[p+0],in.points[p+1]});
          }
          std::vector<uint32_t> local=mapbox::earcut<uint32_t>(polygon);
          if(!local.empty() && local.size()%3==0) {
            used_earcut=true; bool local_in_range=true; for(uint32_t li:local) if(li>=nverts){local_in_range=false;break;}
            if(!local_in_range){ used_earcut=false; ++earcut_fallback; }
            else {
              double ring_area2=0.0; const auto& ring=polygon[0];
              for(size_t i=0;i<ring.size();++i){ const auto&a=ring[i]; const auto&b=ring[(i+1)%ring.size()]; ring_area2+=a[0]*b[1]-b[0]*a[1]; }
              double tri_cross=0.0;
              for(size_t i=0;i<local.size()&&tri_cross==0.0;i+=3){ const auto&a=ring[local[i]]; const auto&b=ring[local[i+1]]; const auto&c=ring[local[i+2]]; tri_cross=(b[0]-a[0])*(c[1]-a[1])-(b[1]-a[1])*(c[0]-a[0]); }
              const bool flip=(ring_area2!=0.0)&&(tri_cross!=0.0)&&((ring_area2>0.0)!=(tri_cross>0.0));
              for(size_t i=0;i<local.size();i+=3){ if(flip) emit(base,local[i],local[i+2],local[i+1],in.left_handed); else emit(base,local[i],local[i+1],local[i+2],in.left_handed); }
            }
          } else { ++earcut_fallback; }
        }
        if(!used_earcut) { for(uint32_t i=1;i<nverts-1;++i) emit(base,0,i,i+1,in.left_handed); }
      }
    }
    idx_offset += nverts;
  }
  // ensure final offset
  out.face_triangle_offsets[nfaces] = uint32_t(out.triangulated_indices.size()/3);
  // monotonic fix
  for (size_t i=1;i<out.face_triangle_offsets.size();++i) if(out.face_triangle_offsets[i]<out.face_triangle_offsets[i-1]) out.face_triangle_offsets[i]=out.face_triangle_offsets[i-1];
  out.triangle_count = out.triangulated_indices.size()/3;
  out.dropped_oob_faces = oob; out.earcut_fallback_faces=earcut_fallback;

  // material subsets -> triangle space
  out.material_subsets = RemapMaterialSubsetsToTriangles(
      in.material_subsets, out.face_triangle_offsets);

  if (out.triangulated_indices.size()/3 > kMaxTriangulationCornerCount/3) { out.ok=false; }
  return out;
}

}}} // namespace lightusd::tydra::kernel
