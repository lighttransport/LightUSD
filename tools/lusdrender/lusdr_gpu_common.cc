// SPDX-License-Identifier: Apache-2.0
// lusdrender — shared LightRT GPU-backend helpers (see lusdr_gpu_common.hh).
#include <cstdio>
#include <set>
#include <mutex>
#include "lusdr_gpu_common.hh"
#include "lusdr_context.hh"  // PerturbNormalStorm, SampleTangentNormal

#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <iostream>
#include <fstream>
#include <limits>
#include <thread>
#include <unordered_map>
#include <vector>

#include "image-writer.hh"

namespace lusdr {

namespace {

// Run fn(y0, y1) over disjoint row slabs on up to `nthreads` threads. Each
// pixel's work is independent and written to a disjoint output range, so the
// result is byte-identical to the serial loop.
template <typename F>
void ParallelRows(int h, unsigned nthreads, F &&fn) {
  if (h <= 0) return;
  nthreads = std::min(nthreads, unsigned(h));
  if (nthreads <= 1) {
    fn(0, h);
    return;
  }
  const int chunk = (h + int(nthreads) - 1) / int(nthreads);
  std::vector<std::thread> workers;
  workers.reserve(nthreads);
  for (unsigned t = 0; t < nthreads; ++t) {
    const int y0 = int(t) * chunk;
    const int y1 = std::min(h, y0 + chunk);
    if (y0 >= y1) break;
    workers.emplace_back([y0, y1, &fn] { fn(y0, y1); });
  }
  for (auto &w : workers) w.join();
}

template <typename Sample>
bool WriteGpuDataAov(const Options& opt, int w, int h, int spp, const Sample& sample) {
  if(spp!=1 || opt.output.size()<4 || opt.output.substr(opt.output.size()-4)!=".pfm") {
    std::cerr << "GPU data AOVs require one sample per pixel and .pfm output\n";
    return false;
  }
  std::ofstream out(opt.output,std::ios::binary);
  out << "PF\n" << w << " " << h << "\n-1.0\n";
  for(int y=h-1;y>=0;--y)for(int x=0;x<w;++x) {
    Vec3 value{0,0,0};
    if(!sample(size_t(y)*size_t(w)+size_t(x),&value)) {
      std::cerr << "Invalid GPU hit in data capture\n";return false;
    }
    const float channels[3]={value.x,value.y,value.z};
    for(float channel:channels) {
      if(!std::isfinite(channel)){std::cerr << "Nonfinite GPU data AOV\n";return false;}
      uint32_t bits;std::memcpy(&bits,&channel,4);
      char bytes[4];for(unsigned b=0;b<4;++b)bytes[b]=char(bits>>(8*b));
      out.write(bytes,4);
    }
  }
  out.close();
  if(!out)std::cerr << "Failed to write GPU data AOV\n";
  return bool(out);
}

}  // namespace

bool BuildGpuTriScene(const std::vector<Vec3> &base_colors,
                      const std::vector<RTPreviewStats::MeshGeometry> &geos,
                      int threads, bool build_cpu_scene, GpuTriScene *out,
                      lrt_tri_quality quality) {
  if (!out) return false;
  auto discard = [&]() {
    if (out->scene) {
      lrt_tri_scene_free(out->scene);
      out->scene = nullptr;
    }
    std::vector<float>().swap(out->flat_verts);
    std::vector<float>().swap(out->flat_attrs);
    std::vector<uint32_t>().swap(out->flat_idx);
    std::vector<uint32_t>().swap(out->flat_ptex);
    std::vector<Vec3>().swap(out->base_colors);
    std::vector<uint32_t>().swap(out->material_ids);
    std::vector<uint8_t>().swap(out->single_sided);
    std::vector<float>().swap(out->tri_uvs);
    std::vector<float>().swap(out->tri_uvs1);
    std::vector<Vec3>().swap(out->normals);
    std::vector<Vec3>().swap(out->vn0);
    std::vector<Vec3>().swap(out->vn1);
    std::vector<Vec3>().swap(out->vn2);
    out->ntris = 0;
    out->has_vertex_normals = false;
  };
  // This function is also used after backend retries. Do not append to a
  // previous failed/consumed result, and release its capacity before rebuilding
  // so a smaller chunk can actually reduce the process peak.
  discard();
  out->has_vertex_normals = false;
  // Flatten all meshes into one indexed vertex/index array LightRT can build:
  // flat_verts = unique positions, flat_idx = 3*ntris vertex ids.
  size_t total_pos = 0;
  size_t total_idx = 0;
  size_t total_vertices = 0;
  const size_t max_u32 = size_t(std::numeric_limits<uint32_t>::max());
  for (const auto &g : geos) {
    if ((g.positions.size() % 3u) != 0u) {
      std::cerr << "Invalid mesh positions: component count is not a multiple of 3.\n";
      discard();
      return false;
    }
    if ((g.indices.size() % 3u) != 0u) {
      std::cerr << "Invalid mesh indices: index count is not a multiple of 3.\n";
      discard();
      return false;
    }
    const size_t nv = g.positions.size() / 3u;
    if (nv > max_u32 || total_vertices > max_u32 - nv) {
      std::cerr << "Too many flattened vertices for 32-bit GPU indices.\n";
      discard();
      return false;
    }
    total_pos += g.positions.size();
    total_idx += g.indices.size();
    total_vertices += nv;
  }
  const size_t total_tris = total_idx / 3;
  if (total_tris > max_u32) {
    std::cerr << "Too many triangles for 32-bit GPU tracing.\n";
    discard();
    return false;
  }
  out->flat_verts.reserve(total_pos);
  out->flat_idx.reserve(total_idx);
  out->flat_attrs.reserve(total_vertices * 10u);
  out->normals.reserve(total_tris);
  for (const auto &g : geos) {
    const size_t nv = g.positions.size() / 3u;
    if (g.normals.size() == nv * 3u) {
      out->has_vertex_normals = true;
      break;
    }
  }
  if (out->has_vertex_normals) {
    out->vn0.reserve(total_tris);
    out->vn1.reserve(total_tris);
    out->vn2.reserve(total_tris);
  }
  out->base_colors.reserve(total_tris);
  bool any_ptex = false;
  for (const auto &g : geos) any_ptex = any_ptex || !g.ptex_tri.empty();
  if (any_ptex) out->flat_ptex.reserve(total_tris);
  bool any_uv1 = false;
  for (const auto &g : geos) any_uv1 = any_uv1 || !g.uvs1.empty();
  if (any_uv1) out->tri_uvs1.reserve(total_tris * 6u);
  uint32_t base_idx = 0;
  for (size_t mesh_idx = 0; mesh_idx < geos.size(); ++mesh_idx) {
    const auto &g = geos[mesh_idx];
    uint32_t nv = uint32_t(g.positions.size() / 3);
    for (uint32_t j = 0; j < nv; ++j) {
      const float px = g.positions[j * 3 + 0];
      const float py = g.positions[j * 3 + 1];
      const float pz = g.positions[j * 3 + 2];
      out->flat_verts.insert(out->flat_verts.end(), {px, py, pz});
      const bool has_n = g.normals.size() == size_t(nv) * 3u;
      const bool has_uv = g.uvs.size() == size_t(nv) * 2u;
      const bool has_uv1 = g.uvs1.size() == size_t(nv) * 2u;
      out->flat_attrs.insert(out->flat_attrs.end(),
          {px, py, pz,
           has_n ? g.normals[j * 3u] : 0.0f,
           has_n ? g.normals[j * 3u + 1u] : 0.0f,
           has_n ? g.normals[j * 3u + 2u] : 0.0f,
           has_uv ? g.uvs[j * 2u] : 0.0f,
           has_uv ? g.uvs[j * 2u + 1u] : 0.0f,
           has_uv1 ? g.uvs1[j * 2u] : 0.0f,
           has_uv1 ? g.uvs1[j * 2u + 1u] : 0.0f});
    }
    for (uint32_t j = 0; j < uint32_t(g.indices.size()); ++j) {
      if (g.indices[j] >= nv) {
        std::cerr << "Invalid mesh index " << g.indices[j] << " for "
                  << nv << " vertices.\n";
        discard();
        return false;
      }
      out->flat_idx.push_back(base_idx + g.indices[j]);
    }
    // Only trust per-vertex normals when they are exactly one-per-position
    // (USD faceVarying normals have a different layout, so fall back to flat).
    const bool perVertexN = (g.normals.size() == size_t(nv) * 3u);
    auto vnorm = [&](uint32_t vi) -> Vec3 {
      return perVertexN ? Vec3{g.normals[vi * 3 + 0], g.normals[vi * 3 + 1],
                               g.normals[vi * 3 + 2]}
                        : Vec3{0, 0, 0};
    };
    // Per-triangle shading data (flat normal + the three vertex normals).
    for (uint32_t j = 0; j < uint32_t(g.indices.size()) / 3; ++j) {
      uint32_t i0 = g.indices[j * 3 + 0];
      uint32_t i1 = g.indices[j * 3 + 1];
      uint32_t i2 = g.indices[j * 3 + 2];
      Vec3 p0{g.positions[i0 * 3 + 0], g.positions[i0 * 3 + 1], g.positions[i0 * 3 + 2]};
      Vec3 p1{g.positions[i1 * 3 + 0], g.positions[i1 * 3 + 1], g.positions[i1 * 3 + 2]};
      Vec3 p2{g.positions[i2 * 3 + 0], g.positions[i2 * 3 + 1], g.positions[i2 * 3 + 2]};
      Vec3 e1 = Sub(p1, p0), e2 = Sub(p2, p0);
      out->normals.push_back(Normalize(Cross(e1, e2)));
      if (out->has_vertex_normals) {
        out->vn0.push_back(vnorm(i0));
        out->vn1.push_back(vnorm(i1));
        out->vn2.push_back(vnorm(i2));
      }
      out->material_ids.push_back(g.source_material_id==UINT32_MAX?static_cast<uint32_t>(mesh_idx):g.source_material_id);
      out->single_sided.push_back(g.double_sided ? 0 : g.front_reversed ? 2 : 1);
      const bool perVertexUv = g.uvs.size() == size_t(nv) * 2u;
      const bool perVertexUv1 = g.uvs1.size() == size_t(nv) * 2u;
      const uint32_t uv_idx[3] = {i0, i1, i2};
      for (uint32_t corner : uv_idx) {
        out->tri_uvs.push_back(perVertexUv ? g.uvs[corner * 2u] : 0.0f);
        out->tri_uvs.push_back(perVertexUv ? g.uvs[corner * 2u + 1u] : 0.0f);
      }
      if (any_uv1) {
        for (uint32_t corner : uv_idx) {
          out->tri_uvs1.push_back(perVertexUv1 ? g.uvs1[corner * 2u] : 0.0f);
          out->tri_uvs1.push_back(perVertexUv1 ? g.uvs1[corner * 2u + 1u] : 0.0f);
        }
      }
    }
    if (any_ptex) {
      // Keep flat_ptex in triangle order: meshes without Ptex data get invalid
      // entries, so one buffer indexes by global triangle id.
      const size_t ntri_g = g.indices.size() / 3u;
      if (g.ptex_tri.size() == ntri_g) {
        out->flat_ptex.insert(out->flat_ptex.end(), g.ptex_tri.begin(),
                              g.ptex_tri.end());
      } else {
        out->flat_ptex.insert(out->flat_ptex.end(), ntri_g, kPtexTriInvalid);
      }
    }
    size_t nm = (base_colors.size() > geos.size()) ? geos.size() : base_colors.size();
    Vec3 bc = mesh_idx < nm ? base_colors[mesh_idx] : Vec3{0.5f, 0.5f, 0.5f};
    for (uint32_t j = 0; j < uint32_t(g.indices.size()) / 3; ++j) {
      out->base_colors.push_back(bc);
    }
    base_idx += nv;
  }

  out->ntris = uint32_t(out->flat_idx.size() / 3);
  if (out->ntris == 0) {
    std::cerr << "No triangles to render.\n";
    discard();
    return false;
  }
  if (!build_cpu_scene) return true;
  if (!BuildGpuCpuScene(threads, out, quality)) {
    discard();
    return false;
  }
  return true;
}

void AppendGpuSmoothNormals(const GpuTriScene &src, GpuTriScene *dst,
                            size_t prior) {
  if (!dst || (!src.has_vertex_normals && !dst->has_vertex_normals)) return;
  if (!dst->has_vertex_normals) {
    dst->vn0.assign(prior, Vec3{0.0f, 0.0f, 0.0f});
    dst->vn1.assign(prior, Vec3{0.0f, 0.0f, 0.0f});
    dst->vn2.assign(prior, Vec3{0.0f, 0.0f, 0.0f});
    dst->has_vertex_normals = true;
  }
  if (src.has_vertex_normals) {
    dst->vn0.insert(dst->vn0.end(), src.vn0.begin(), src.vn0.end());
    dst->vn1.insert(dst->vn1.end(), src.vn1.begin(), src.vn1.end());
    dst->vn2.insert(dst->vn2.end(), src.vn2.begin(), src.vn2.end());
  } else {
    dst->vn0.insert(dst->vn0.end(), src.ntris, Vec3{0.0f, 0.0f, 0.0f});
    dst->vn1.insert(dst->vn1.end(), src.ntris, Vec3{0.0f, 0.0f, 0.0f});
    dst->vn2.insert(dst->vn2.end(), src.ntris, Vec3{0.0f, 0.0f, 0.0f});
  }
}

bool ValidateGpuTriangleCount(size_t ntris, const char *backend) {
  if (ntris <= size_t(std::numeric_limits<uint32_t>::max())) return true;
  std::cerr << (backend ? backend : "GPU")
            << " scene has " << ntris
            << " triangles; 32-bit GPU hit IDs cannot represent this scene.\n";
  return false;
}

bool BuildGpuTriChunk(
    const std::vector<Vec3> &base_colors,
    std::vector<RTPreviewStats::MeshGeometry> &geos, size_t limit,
    size_t *mesh_index, size_t *tri_index,
    std::vector<Vec3> *chunk_colors,
    std::vector<RTPreviewStats::MeshGeometry> *chunk_geos,
    size_t *chunk_triangles) {
  if (!mesh_index || !tri_index || !chunk_colors || !chunk_geos ||
      !chunk_triangles || limit == 0) return false;
  chunk_colors->clear();
  chunk_geos->clear();
  *chunk_triangles = 0;
  while (*mesh_index < geos.size() && *chunk_triangles < limit) {
    const size_t source_mesh = *mesh_index;
    const auto &src = geos[source_mesh];
    const size_t nv = src.positions.size() / 3u;
    const size_t ntri = src.indices.size() / 3u;
    if (src.positions.size() % 3u != 0u || src.indices.size() % 3u != 0u) {
      std::cerr << "Invalid GPU mesh chunk source at mesh " << *mesh_index
                << ".\n";
      return false;
    }
    if (*tri_index >= ntri) {
      if (ntri == 0) {
        RTPreviewStats::MeshGeometry &released = geos[source_mesh];
        std::vector<float>().swap(released.positions);
        std::vector<float>().swap(released.normals);
        std::vector<float>().swap(released.uvs);
        std::vector<uint32_t>().swap(released.indices);
        std::vector<uint32_t>().swap(released.ptex_tri);
      }
      ++*mesh_index;
      *tri_index = 0;
      continue;
    }
    const size_t remaining = limit - *chunk_triangles;
    if (*tri_index == 0 && ntri <= remaining &&
        src.positions.size() % 9u == 0u &&
        src.positions.size() / 9u == ntri &&
        src.indices.size() % 3u == 0u &&
        src.indices.size() / 3u == ntri) {
      // Curve/point fallback tessellation emits a complete bounded mesh with
      // identity indices. Transfer that already-sized carrier directly into
      // the upload batch; copying it again would briefly retain two full
      // position/index streams.
      bool identity = true;
      for (size_t i = 0; i < src.indices.size(); ++i) {
        if (src.indices[i] != i) {
          identity = false;
          break;
        }
      }
      if (identity) {
        if(source_mesh>UINT32_MAX)return false;
        if(geos[source_mesh].source_material_id==UINT32_MAX)
          geos[source_mesh].source_material_id=static_cast<uint32_t>(source_mesh);
        chunk_geos->push_back(std::move(geos[source_mesh]));
        chunk_colors->push_back(
            source_mesh < base_colors.size() ? base_colors[source_mesh]
                                             : Vec3{0.5f, 0.5f, 0.5f});
        ++*mesh_index;
        *chunk_triangles += ntri;
        continue;
      }
    }
    const size_t take = std::min(limit - *chunk_triangles, ntri - *tri_index);
    RTPreviewStats::MeshGeometry dst;
    dst.double_sided = src.double_sided;
    dst.front_reversed = src.front_reversed;
    if(source_mesh>UINT32_MAX)return false;
    dst.source_material_id=src.source_material_id==UINT32_MAX?static_cast<uint32_t>(source_mesh):src.source_material_id;
    const bool per_vertex_normals = src.normals.size() == nv * 3u;
    const bool per_vertex_uvs = src.uvs.size() == nv * 2u;
    const size_t first_index = *tri_index * 3u;
    const size_t index_count = take * 3u;
    dst.positions.reserve(index_count * 3u);
    dst.indices.reserve(index_count);
    if (src.ptex_tri.size() == ntri) {
      dst.ptex_tri.assign(src.ptex_tri.begin() + std::ptrdiff_t(*tri_index),
                          src.ptex_tri.begin() + std::ptrdiff_t(*tri_index + take));
    }
    if (per_vertex_normals) dst.normals.reserve(index_count * 3u);
    if (per_vertex_uvs) dst.uvs.reserve(index_count * 2u);
    bool sequential = first_index + index_count <= src.indices.size() &&
                      first_index + index_count <= nv;
    for (size_t i = 0; sequential && i < index_count; ++i) {
      if (src.indices[first_index + i] != first_index + i) sequential = false;
    }
    if (sequential) {
      // Curve and point fallback tessellation emits independent triangles
      // with identity indices. Copy that contiguous range directly instead
      // of paying for a hash-map remap on every triangle.
      const size_t vertex_begin = first_index;
      const size_t vertex_count = index_count;
      dst.positions.insert(dst.positions.end(),
                           src.positions.begin() + vertex_begin * 3u,
                           src.positions.begin() + (vertex_begin + vertex_count) * 3u);
      if (per_vertex_normals) {
        dst.normals.insert(dst.normals.end(),
                           src.normals.begin() + vertex_begin * 3u,
                           src.normals.begin() + (vertex_begin + vertex_count) * 3u);
      }
      if (per_vertex_uvs) {
        dst.uvs.insert(dst.uvs.end(), src.uvs.begin() + vertex_begin * 2u,
                       src.uvs.begin() + (vertex_begin + vertex_count) * 2u);
      }
      dst.indices.resize(index_count);
      for (size_t i = 0; i < index_count; ++i)
        dst.indices[i] = static_cast<uint32_t>(i);
    } else {
      dst.normals.reserve(std::min(nv, take * 3u) * 3u);
      // Only vertices touched by this bounded chunk need a remap. A dense
      // vertex-count array made a tiny chunk retain an additional allocation
      // proportional to a potentially enormous source mesh.
      std::unordered_map<uint32_t, uint32_t> remap;
      remap.reserve(std::min(nv, take * size_t(3)));
      for (size_t t = 0; t < take; ++t) {
        const size_t src_tri = *tri_index + t;
        for (size_t k = 0; k < 3; ++k) {
          const uint32_t old_id = src.indices[src_tri * 3u + k];
          if (old_id >= nv) {
            std::cerr << "Invalid GPU mesh index " << old_id << " at mesh "
                      << *mesh_index << ".\n";
            return false;
          }
          auto remap_it = remap.find(old_id);
          uint32_t new_id = 0;
          if (remap_it == remap.end()) {
            new_id = static_cast<uint32_t>(dst.positions.size() / 3u);
            remap.emplace(old_id, new_id);
            dst.positions.insert(dst.positions.end(),
                                 src.positions.begin() + old_id * 3u,
                                 src.positions.begin() + old_id * 3u + 3u);
            if (per_vertex_normals) {
              dst.normals.insert(dst.normals.end(),
                                 src.normals.begin() + old_id * 3u,
                                 src.normals.begin() + old_id * 3u + 3u);
            }
            if (per_vertex_uvs) {
              dst.uvs.insert(dst.uvs.end(), src.uvs.begin() + old_id * 2u,
                             src.uvs.begin() + old_id * 2u + 2u);
            }
          } else {
            new_id = remap_it->second;
          }
          dst.indices.push_back(new_id);
        }
      }
    }
    chunk_geos->push_back(std::move(dst));
    chunk_colors->push_back(
        source_mesh < base_colors.size() ? base_colors[source_mesh]
                                         : Vec3{0.5f, 0.5f, 0.5f});
    *tri_index += take;
    *chunk_triangles += take;
    if (*tri_index == ntri) {
      RTPreviewStats::MeshGeometry &released = geos[source_mesh];
      std::vector<float>().swap(released.positions);
      std::vector<float>().swap(released.normals);
      std::vector<float>().swap(released.uvs);
      std::vector<uint32_t>().swap(released.indices);
      std::vector<uint32_t>().swap(released.ptex_tri);
      ++*mesh_index;
      *tri_index = 0;
    }
  }
  return *chunk_triangles != 0;
}

bool BuildGpuCpuScene(int threads, GpuTriScene *out, lrt_tri_quality quality) {
  if (!out || out->ntris == 0 || out->flat_verts.empty() || out->flat_idx.empty()) {
    std::cerr << "No flattened triangles for LightRT scene build.\n";
    return false;
  }
  if (out->scene) return true;

  lrt_tri_build_options bopts;
  std::memset(&bopts, 0, sizeof(bopts));
  bopts.quality = quality;
  bopts.layout = LRT_TRI_LAYOUT_BVH4;
  bopts.num_threads = WorkerThreadCount(threads);

  lrt_result lrterr = LRT_RESULT_OK;
  out->scene = lrt_tri_scene_build_indexed(out->flat_verts.data(),
                                           out->flat_verts.size() / 3,
                                           out->flat_idx.data(), out->ntris,
                                           &bopts, &lrterr);
  if (!out->scene || lrterr != LRT_RESULT_OK) {
    // Some backends can return a handle together with a non-OK diagnostic.
    // Never leave that partial BVH attached to the scene: callers may retry
    // with a smaller chunk and would otherwise retain the failed allocation.
    if (out->scene) {
      lrt_tri_scene_free(out->scene);
      out->scene = nullptr;
    }
    std::cerr << "Failed to build LightRT scene (err=" << int(lrterr)
              << ", vertices=" << (out->flat_verts.size() / 3)
              << ", triangles=" << out->ntris << ").\n";
    return false;
  }
  return true;
}

bool ValidateGpuFrameSize(int w, int h, int spp, const char *backend,
                          size_t *nrays) {
  const char *name = backend ? backend : "GPU";
  if (w <= 0 || h <= 0 || spp <= 0) {
    std::cerr << name << " invalid frame size: " << w << "x" << h
              << " spp=" << spp << "\n";
    return false;
  }
  const size_t sw = size_t(w);
  const size_t sh = size_t(h);
  const size_t ss = size_t(spp);
  const size_t max_rays = size_t(std::numeric_limits<uint32_t>::max());
  if (sw > max_rays / sh) {
    std::cerr << name << " frame is too large for 32-bit GPU ray count: "
              << w << "x" << h << " spp=" << spp << "\n";
    return false;
  }
  const size_t npix = sw * sh;
  if (npix > max_rays / ss) {
    std::cerr << name << " sample count is too large for 32-bit GPU ray count: "
              << w << "x" << h << " spp=" << spp << "\n";
    return false;
  }
  if (nrays) *nrays = npix * ss;
  return true;
}

namespace {

// Base-colour sample of a lazy Ptex texture for the instanced path. The
// instanced prototype has no per-pixel ray differential, so this uses mip 0;
// the chunked/descriptor paths retain their footprint and cross-face logic.
bool SampleInstPtexBase(const Texture &texture, uint32_t ref, float b1,
                        float b2, uint32_t mip, Vec3 *out,
                        uint32_t *face_out = nullptr,
                        uint32_t *mip_out = nullptr, float *u_out = nullptr,
                        float *v_out = nullptr, float *rgb_out = nullptr) {
  if (!texture.is_ptex || !texture.ptex || !texture.ptex->valid()) return false;
  if (ref == kPtexTriInvalid) return false;
  const uint32_t face = PtexTriFace(ref);
  if (face >= texture.ptex->info().faces) return false;
  float u = 0.0f, v = 0.0f;
  PtexTriUv(ref, b1, b2, &u, &v);
  float rgb[3];
  if (!texture.ptex->Sample(face, mip, u, v, texture.srgb, rgb)) return false;
  if (face_out) *face_out = face;
  if (mip_out) *mip_out = mip;
  if (u_out) *u_out = u;
  if (v_out) *v_out = v;
  if (rgb_out) {
    rgb_out[0] = rgb[0];
    rgb_out[1] = rgb[1];
    rgb_out[2] = rgb[2];
  }
  *out = texture.apply_value_transform(Vec3{rgb[0], rgb[1], rgb[2]});
  return true;
}

// Per-face Ptex mip for the instanced path, from the primary-ray differential
// footprint of the prototype triangle. Falls back to mip 0 when the neighbours
// are unavailable or the footprint degenerates.
uint32_t InstPtexMip(const GpuInstProto &pr, const GpuInstPlacement &pl,
                     uint32_t local, uint32_t ref, const Texture &texture,
                     const std::vector<lrt_ray> &rays, int w, int h, int spp,
                     int x, int y, int sp) {
  if (w <= 1 || h <= 1 || !texture.ptex || ref == kPtexTriInvalid) return 0;
  const size_t pixel_base = (size_t(y) * size_t(w) + size_t(x)) * size_t(spp);
  const size_t nx =
      (size_t(y) * size_t(w) +
       (size_t(x) + 1 < size_t(w) ? size_t(x) + 1 : size_t(x) - 1)) *
          size_t(spp) +
      size_t(sp);
  const size_t ny =
      ((size_t(y) + 1 < size_t(h) ? size_t(y) + 1 : size_t(y) - 1) *
           size_t(w) +
       size_t(x)) *
          size_t(spp) +
      size_t(sp);
  if (nx >= rays.size() || ny >= rays.size() ||
      pixel_base + size_t(sp) >= rays.size())
    return 0;
  const lrt_ray &ray = rays[pixel_base + size_t(sp)];
  RayDiff rd;
  rd.ox = {rays[nx].org[0], rays[nx].org[1], rays[nx].org[2]};
  rd.dx = {rays[nx].dir[0], rays[nx].dir[1], rays[nx].dir[2]};
  rd.oy = {rays[ny].org[0], rays[ny].org[1], rays[ny].org[2]};
  rd.dy = {rays[ny].dir[0], rays[ny].dir[1], rays[ny].dir[2]};
  rd.valid = true;
  const size_t t = size_t(local) * 3u;
  if (t + 2u >= pr.idx.size()) return 0;
  auto world = [&](uint32_t index) {
    const float *p = pr.verts.data() + size_t(index) * 3u;
    const float *m = pl.o2w;
    return Vec3{m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3],
                m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7],
                m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11]};
  };
  const Vec3 p0 = world(pr.idx[t]), p1 = world(pr.idx[t + 1u]),
             p2 = world(pr.idx[t + 2u]);
  uint32_t i1 = (ref & 1u) + 1u, i2 = i1 + 1u;
  if (ref & 2u) std::swap(i1, i2);
  float u0, v0, u1, v1, u2, v2;
  PtexCornerUv(0, &u0, &v0);
  PtexCornerUv(i1, &u1, &v1);
  PtexCornerUv(i2, &u2, &v2);
  float dudx = 0, dvdx = 0, dudy = 0, dvdy = 0;
  if (!ComputeUVFootprint({ray.org[0], ray.org[1], ray.org[2]},
                          {ray.dir[0], ray.dir[1], ray.dir[2]}, rd, p0, p1, p2,
                          Normalize(Cross(Sub(p1, p0), Sub(p2, p0))), u0, v0,
                          u1, v1, u2, v2, &dudx, &dvdx, &dudy, &dvdy))
    return 0;
  const float per_pixel =
      std::max(std::hypot(dudx, dvdx), std::hypot(dudy, dvdy));
  if (!std::isfinite(per_pixel) || per_pixel <= 0.0f) return 0;
  return texture.ptex->ChooseMip(PtexTriFace(ref), per_pixel);
}

// Bounded per-sample dump for the instanced-path oracle. The format matches
// tests/verification/repros/ptex-element-probe-verify.cc.
struct InstPtexProbe {
  std::mutex mutex;
  std::set<size_t> announced;
  std::FILE *file{nullptr};
  explicit InstPtexProbe(const std::string &path) {
    if (!path.empty()) file = std::fopen(path.c_str(), "w");
  }
  ~InstPtexProbe() {
    if (file) std::fclose(file);
  }
};

}  // namespace

bool ShadeAndWriteImageInstanced(
    const Options &opt, const GpuInstancedScene &s,
    const std::vector<lusdr::Texture> &textures,
    const std::vector<lrt_ray> &rays, const std::vector<InstSampleHit> &hits,
    int w, int h, int spp) {
  InstPtexProbe probe(opt.ptex_probe);
  if(opt.aov!=CaptureAov::Color) {
    return WriteGpuDataAov(opt,w,h,spp,[&](size_t i,Vec3* value) {
      const auto& hit=hits[i];if(!hit.valid)return true;
      if(hit.inst>=s.insts.size())return false;
      const auto& placement=s.insts[hit.inst];
      if(placement.proto>=s.protos.size())return false;
      const auto& prototype=s.protos[placement.proto];
      if(hit.local>=prototype.ntris)return false;
      if(opt.aov==CaptureAov::Depth){*value={hit.t,hit.t,hit.t};return true;}
      auto world_point=[&](uint32_t index) {
        const float* p=prototype.verts.data()+size_t(index)*3;
        const float* m=placement.o2w;
        return Vec3{m[0]*p[0]+m[1]*p[1]+m[2]*p[2]+m[3],
                    m[4]*p[0]+m[5]*p[1]+m[6]*p[2]+m[7],
                    m[8]*p[0]+m[9]*p[1]+m[10]*p[2]+m[11]};
      };
      const size_t triangle=size_t(hit.local)*3;
      const Vec3 p0=world_point(prototype.idx[triangle]);
      const Vec3 p1=world_point(prototype.idx[triangle+1]);
      const Vec3 p2=world_point(prototype.idx[triangle+2]);
      *value=Normalize(Cross(Sub(p1,p0),Sub(p2,p0)));
      if(opt.aov!=CaptureAov::GeometricNormal && hit.local<prototype.vn0.size() && hit.local<prototype.vn1.size() && hit.local<prototype.vn2.size()) {
        const Vec3 normal=Add(Add(Mul(prototype.vn0[hit.local],1-hit.u-hit.v),Mul(prototype.vn1[hit.local],hit.u)),Mul(prototype.vn2[hit.local],hit.v));
        if(Length(normal)>1e-8f) {
          const float* m=placement.n2w;
          *value=Normalize(Vec3{m[0]*normal.x+m[1]*normal.y+m[2]*normal.z,
              m[3]*normal.x+m[4]*normal.y+m[5]*normal.z,
              m[6]*normal.x+m[7]*normal.y+m[8]*normal.z});
        }
      }
      return true;
    });
  }
  const float ambient = opt.ambient;
  const Vec3 light = Normalize(Vec3{0.5f, 0.8f, 0.6f});

  lightusd::Image img;
  img.width = w;
  img.height = h;
  img.channels = 4;
  img.bpp = 8;
  img.data.resize(size_t(w) * size_t(h) * 4, 0);

  // Apply a row-major 3x3 (normal matrix) to an object-space normal.
  auto xform_n = [](const float m[9], const Vec3 &n) -> Vec3 {
    return Vec3{m[0] * n.x + m[1] * n.y + m[2] * n.z,
                m[3] * n.x + m[4] * n.y + m[5] * n.z,
                m[6] * n.x + m[7] * n.y + m[8] * n.z};
  };

  ParallelRows(h, WorkerThreadCount(opt.threads), [&](int yBegin, int yEnd) {
    for (int y = yBegin; y < yEnd; ++y) {
      for (int x = 0; x < w; ++x) {
        size_t base = (size_t(y) * size_t(w) + size_t(x)) * size_t(spp);
        Vec3 color{0, 0, 0};
        for (int sp = 0; sp < spp; ++sp) {
          const InstSampleHit &hit = hits[base + size_t(sp)];
          if (!hit.valid) continue;
          const uint32_t inst = hit.inst;
          const uint32_t local = hit.local;
          if (inst >= s.insts.size()) continue;
          const GpuInstPlacement &pl = s.insts[inst];
          if (pl.proto >= s.protos.size()) continue;
          const GpuInstProto &pr = s.protos[pl.proto];
          if (local >= pr.ntris) continue;

          Vec3 bc = pr.base_color, emission{0, 0, 0};
          const uint32_t i0=pr.idx[size_t(local)*3],i1=pr.idx[size_t(local)*3+1],i2=pr.idx[size_t(local)*3+2];
          const auto point=[&](uint32_t i){return Vec3{pr.verts[size_t(i)*3],pr.verts[size_t(i)*3+1],pr.verts[size_t(i)*3+2]};};
          const Vec3 face=Cross(Sub(point(i1),point(i0)),Sub(point(i2),point(i0)));
          const lrt_ray &ray = rays[base + size_t(sp)];
          const bool back =
              pr.has_back && Dot(xform_n(pl.n2w, face),
                                 Vec3{ray.dir[0], ray.dir[1], ray.dir[2]}) > 0.0f;
          if (back) {
            bc = pr.back_color;
            emission = pr.back_emission;
          }
          if (!back && local < pr.ptex_tri.size() && pr.ptex_tex_id >= 0 &&
              size_t(pr.ptex_tex_id) < textures.size()) {
            const Texture &ptex = textures[size_t(pr.ptex_tex_id)];
            Vec3 ptex_color;
            const uint32_t ref = pr.ptex_tri[local];
            const uint32_t wanted_mip =
                InstPtexMip(pr, pl, local, ref, ptex, rays, w, h, spp, x, y, sp);
            uint32_t face = 0, mip = 0;
            float pu = 0.0f, pv = 0.0f, rgb[3] = {0.0f, 0.0f, 0.0f};
            if (SampleInstPtexBase(ptex, ref, hit.u, hit.v, wanted_mip,
                                   &ptex_color, &face, &mip, &pu, &pv, rgb)) {
              bc = ptex_color;
              if (probe.file) {
                std::lock_guard<std::mutex> lock(probe.mutex);
                const size_t tid = size_t(pr.ptex_tex_id);
                if (probe.announced.insert(tid).second)
                  std::fprintf(probe.file, "# texture %zu %s\n", tid,
                               ptex.ptex_path.c_str());
                std::fprintf(probe.file,
                             "%d %d %zu %u %u %d %.7f %.7f %.7f %.7f %.7f\n",
                             x, y, tid, face, mip, ptex.srgb ? 1 : 0,
                             double(pu), double(pv), double(rgb[0]),
                             double(rgb[1]), double(rgb[2]));
              }
            }
          }
          // Smooth normal in prototype space, then transform to world.
          Vec3 Nobj=Normalize(face);
          const float w0 = 1.0f - hit.u - hit.v, w1 = hit.u, w2 = hit.v;
          if(local<pr.vn0.size() && local<pr.vn1.size() && local<pr.vn2.size()) {
            Vec3 sn = Add(Add(Mul(pr.vn0[local], w0), Mul(pr.vn1[local], w1)),
                          Mul(pr.vn2[local], w2));
            if (Length(sn) > 1.0e-8f) Nobj = sn;
          }
          Vec3 N = xform_n(pl.n2w, Nobj);
          if (Length(N) > 1.0e-8f) N = Normalize(N);
          Vec3 V = Vec3{-rays[base + size_t(sp)].dir[0],
                        -rays[base + size_t(sp)].dir[1],
                        -rays[base + size_t(sp)].dir[2]};
          if (Dot(N, V) < 0.0f) N = Mul(N, -1.0f);
          float key = std::max(0.0f, Dot(N, light));
          float head = std::max(0.0f, Dot(N, V));
          float lit = ambient + 0.8f * key + 0.35f * head;
          color = Add(color, Add(Mul(bc, lit), emission));
        }
        color = Mul(color, 1.0f / float(spp));
        size_t pi = (size_t(y) * size_t(w) + size_t(x)) * 4;
        img.data[pi + 0] = uint8_t(std::min(255.0f, color.x * 255.0f));
        img.data[pi + 1] = uint8_t(std::min(255.0f, color.y * 255.0f));
        img.data[pi + 2] = uint8_t(std::min(255.0f, color.z * 255.0f));
        img.data[pi + 3] = 255;
      }
    }
  });

  lightusd::image::WriteOption wopt;
  wopt.format = lightusd::image::WriteImageFormat::Autodetect;
  auto ret = lightusd::image::WriteImageToFile(opt.output, img, wopt);
  if (!ret) {
    std::cerr << "Failed to write image: " << ret.error() << "\n";
    return false;
  }
  return true;
}

void DropBackFaces(const Options &opt, const CameraFrame &camera, GpuTriScene *scene) {
  if (opt.usdrecord_sidedness || scene->single_sided.size() != scene->ntris) return;
  const size_t kBlock = 4096, ntris = scene->ntris;
  ParallelRows(int((ntris + kBlock - 1) / kBlock), WorkerThreadCount(opt.threads), [&](int begin, int end) {
    for (size_t t = size_t(begin) * kBlock; t < std::min(ntris, size_t(end) * kBlock); ++t) {
      if (!scene->single_sided[t]) continue;
      uint32_t *index = &scene->flat_idx[t * 3u];
      const float *p0 = &scene->flat_verts[size_t(index[0]) * 3u];
      const float *p1 = &scene->flat_verts[size_t(index[1]) * 3u];
      const float *p2 = &scene->flat_verts[size_t(index[2]) * 3u];
      double a[3], b[3];
      for (int c = 0; c < 3; ++c) {
        a[c] = double(p1[c]) - double(p0[c]);
        b[c] = double(p2[c]) - double(p0[c]);
      }
      const Vec3 &eye = camera.ortho ? camera.forward : camera.origin;
      const double e[3] = {eye.x, eye.y, eye.z};
      double away = 0.0;  // along the normal and the ray: positive from behind
      for (int c = 0; c < 3; ++c) {
        const int i = (c + 1) % 3, j = (c + 2) % 3;
        away += (a[i] * b[j] - a[j] * b[i]) * (camera.ortho ? e[c] : double(p0[c]) - e[c]);
      }
      if (scene->single_sided[t] == 2) away = -away;
      if (away > 0.0) index[1] = index[2] = index[0];
    }
  });
}

void GenerateCameraRays(const CameraFrame &camera, int w, int h, int spp,
                        std::vector<lrt_ray> *rays) {
  const float aspect = float(w)/float(h);
  const size_t nrays = size_t(w) * size_t(h) * size_t(spp);
  rays->resize(nrays);
  ParallelRows(h, std::thread::hardware_concurrency(), [&](int yBegin, int yEnd) {
  for (int y = yBegin; y < yEnd; ++y) {
    for (int x = 0; x < w; ++x) {
      size_t base = (size_t(y) * size_t(w) + size_t(x)) * size_t(spp);
      for (int s = 0; s < spp; ++s) {
        float jx, jy;
        PixelJitter(s, spp, &jx, &jy);
        Vec3 origin, direction;
        MakeRay(camera,aspect,(float(x)+jx)/float(w),(float(y)+jy)/float(h),&origin,&direction);
        lrt_ray &ray=(*rays)[base+size_t(s)];
        ray.org[0]=origin.x; ray.org[1]=origin.y; ray.org[2]=origin.z;
        ray.dir[0]=direction.x; ray.dir[1]=direction.y; ray.dir[2]=direction.z;
        const float cosine=camera.ortho?1.0f:std::max(1.0e-6f,Dot(camera.forward,direction));
        ray.tmin=camera.znear/cosine; ray.tmax=camera.zfar/cosine;
      }
    }
  }
  });
}

namespace {

// Optional per-sample Ptex probe for verification oracles: with
// -ptexProbe <file>, every Ptex base-colour sample is appended in the
// format tests/verification/repros/ptex-element-probe-verify.cc reads
// ("x y tex face mip srgb u v r g b", plus "# texture <id> <path>" headers).
struct PtexProbe {
  std::mutex mutex;
  std::FILE *file{nullptr};
  std::set<size_t> announced;
  explicit PtexProbe(const std::string &path) {
    if (!path.empty()) file = std::fopen(path.c_str(), "w");
  }
  ~PtexProbe() { if (file) std::fclose(file); }
};


// Base-colour sample of a lazy Ptex texture at a hit of the chunked path. The
// face and face-local (u,v) come from the triangle's compact reference; the mip
// is selected per face from the ray-differential UV footprint (the same
// machinery the other lanes use), then sampled with the C11 core (per-face mips,
// cross-face taps). Returns false when the triangle has no Ptex face.
struct GpuPtexHit {
  uint32_t face{0};
  uint32_t mip{0};
  float u{0.0f}, v{0.0f};
};

// Resolve the compact per-triangle Ptex reference to a face, face-local UV and
// per-face mip for a primary hit of the chunked/CPU path.
bool ResolveGpuPtexHit(const Texture &texture, const GpuTriScene &s,
                       const GpuTrianglePositions &triangle_positions,
                       const std::vector<lrt_ray> &rays, int w, int h, int spp,
                       int x, int y, int sp, const lrt_hit &hit,
                       GpuPtexHit *out) {
  if (!texture.is_ptex || !texture.ptex || !texture.ptex->valid() || !out)
    return false;
  if (hit.prim_id >= s.flat_ptex.size()) return false;
  const uint32_t ref = s.flat_ptex[hit.prim_id];
  if (ref == kPtexTriInvalid) return false;
  const uint32_t face = PtexTriFace(ref);
  if (face >= texture.ptex->info().faces) return false;
  float u = 0.0f, v = 0.0f;
  PtexTriUv(ref, hit.u, hit.v, &u, &v);
  out->face = face;
  out->mip = 0;
  out->u = u;
  out->v = v;

  Vec3 positions[3];
  bool have_positions = false;
  if (triangle_positions) {
    have_positions = triangle_positions(hit.prim_id, positions);
  } else if (size_t(hit.prim_id) * 3u + 2u < s.flat_idx.size()) {
    have_positions = true;
    for (size_t corner = 0; corner < 3; ++corner) {
      const size_t vertex =
          size_t(s.flat_idx[size_t(hit.prim_id) * 3u + corner]) * 3u;
      if (vertex + 2 >= s.flat_verts.size()) {
        have_positions = false;
        break;
      }
      positions[corner] = {s.flat_verts[vertex], s.flat_verts[vertex + 1],
                           s.flat_verts[vertex + 2]};
    }
  }
  if (have_positions && w > 1 && h > 1) {
    const size_t sp_idx = size_t(sp);
    const size_t pixel_base =
        (size_t(y) * size_t(w) + size_t(x)) * size_t(spp);
    const size_t nx =
        (size_t(y) * size_t(w) +
         (size_t(x) + 1 < size_t(w) ? size_t(x) + 1 : size_t(x) - 1)) *
            size_t(spp) +
        sp_idx;
    const size_t ny =
        ((size_t(y) + 1 < size_t(h) ? size_t(y) + 1 : size_t(y) - 1) *
             size_t(w) +
         size_t(x)) *
            size_t(spp) +
        sp_idx;
    if (nx < rays.size() && ny < rays.size() &&
        pixel_base + sp_idx < rays.size()) {
      const lrt_ray &ray = rays[pixel_base + sp_idx];
      RayDiff differential;
      differential.ox = {rays[nx].org[0], rays[nx].org[1], rays[nx].org[2]};
      differential.dx = {rays[nx].dir[0], rays[nx].dir[1], rays[nx].dir[2]};
      differential.oy = {rays[ny].org[0], rays[ny].org[1], rays[ny].org[2]};
      differential.dy = {rays[ny].dir[0], rays[ny].dir[1], rays[ny].dir[2]};
      differential.valid = true;
      uint32_t i1 = (ref & 1u) + 1u, i2 = i1 + 1u;
      if (ref & 2u) std::swap(i1, i2);
      float u0, v0, u1, v1, u2, v2;
      PtexCornerUv(0, &u0, &v0);
      PtexCornerUv(i1, &u1, &v1);
      PtexCornerUv(i2, &u2, &v2);
      float dudx = 0, dvdx = 0, dudy = 0, dvdy = 0;
      if (ComputeUVFootprint(
              {ray.org[0], ray.org[1], ray.org[2]},
              {ray.dir[0], ray.dir[1], ray.dir[2]}, differential,
              positions[0], positions[1], positions[2],
              Normalize(Cross(Sub(positions[1], positions[0]),
                              Sub(positions[2], positions[0]))),
              u0, v0, u1, v1, u2, v2, &dudx, &dvdx, &dudy, &dvdy)) {
        const float per_pixel =
            std::max(std::hypot(dudx, dvdx), std::hypot(dudy, dvdy));
        if (std::isfinite(per_pixel) && per_pixel > 0.0f)
          out->mip = texture.ptex->ChooseMip(face, per_pixel);
      }
    }
  }
  return true;
}

bool SampleGpuPtexBase(const Texture &texture, size_t texture_id,
                       const GpuTriScene &s,
                       const GpuTrianglePositions &triangle_positions,
                       const std::vector<lrt_ray> &rays, int w, int h, int spp,
                       int x, int y, int sp, const lrt_hit &hit, Vec3 *out,
                       PtexProbe *probe) {
  GpuPtexHit ph;
  if (!ResolveGpuPtexHit(texture, s, triangle_positions, rays, w, h, spp, x, y,
                         sp, hit, &ph))
    return false;
  float rgb[3];
  if (!texture.ptex->Sample(ph.face, ph.mip, ph.u, ph.v, texture.srgb, rgb))
    return false;
  if (probe && probe->file) {
    std::lock_guard<std::mutex> lock(probe->mutex);
    if (probe->announced.insert(texture_id).second)
      std::fprintf(probe->file, "# texture %zu %s\n", texture_id,
                   texture.ptex_path.c_str());
    std::fprintf(probe->file,
                 "%d %d %zu %u %u %d %.7f %.7f %.7f %.7f %.7f\n", x, y,
                 texture_id, ph.face, ph.mip, texture.srgb ? 1 : 0,
                 double(ph.u), double(ph.v), double(rgb[0]), double(rgb[1]),
                 double(rgb[2]));
  }
  *out = texture.apply_value_transform(Vec3{rgb[0], rgb[1], rgb[2]});
  return true;
}

bool SampleGpuPtexScalar(const Texture &texture,
                         const GpuTriScene &s,
                         const GpuTrianglePositions &triangle_positions,
                         const std::vector<lrt_ray> &rays, int w, int h,
                         int spp, int x, int y, int sp, const lrt_hit &hit,
                         int channel, float *out) {
  GpuPtexHit ph;
  if (!ResolveGpuPtexHit(texture, s, triangle_positions, rays, w, h, spp, x, y,
                         sp, hit, &ph))
    return false;
  return texture.ptex->SampleChannel(ph.face, ph.mip, ph.u, ph.v, channel, out);
}

}  // namespace

namespace {
// The material a ray sees at a hit: of the back when it comes from behind.
const ResolvedMat *HitMaterial(const GpuTriScene &s,
                               const std::vector<ResolvedMat> *materials,
                               const lrt_hit &hit, const lrt_ray &ray) {
  if (!materials || hit.prim_id >= s.material_ids.size() ||
      s.material_ids[hit.prim_id] >= materials->size())
    return nullptr;
  const ResolvedMat &front = (*materials)[s.material_ids[hit.prim_id]];
  if (!front.back_material || hit.prim_id >= s.normals.size() ||
      Dot(s.normals[hit.prim_id], Vec3{ray.dir[0], ray.dir[1], ray.dir[2]}) <= 0.0f)
    return &front;
  return front.back_material.get();
}
}  // namespace

bool ShadeAndWriteImage(const Options &opt, const GpuTriScene &s,
                        const std::vector<lrt_ray> &rays,
                        const std::vector<lrt_hit> &hits, int w, int h, int spp,
                        const std::vector<ResolvedMat> *materials,
                        const std::vector<Texture> *textures,
                        const GpuTraceContinuation& trace_continuation,
                        const GpuTrianglePositions& triangle_positions) {
  PtexProbe probe(opt.ptex_probe);
  if (!opt.ptex_probe.empty() && !probe.file) {
    std::cerr << "Cannot open Ptex probe output: " << opt.ptex_probe << "\n";
    return false;
  }
  if(opt.aov!=CaptureAov::Color) {
    return WriteGpuDataAov(opt,w,h,spp,[&](size_t i,Vec3* value) {
      const auto& hit=hits[i];
      if(hit.prim_id==LRT_TRI_NO_HIT)return true;
      if(hit.prim_id>=s.ntris)return false;
      if(opt.aov==CaptureAov::Depth){*value={hit.t,hit.t,hit.t};return true;}
      if(hit.prim_id>=s.normals.size())return false;
      *value=s.normals[hit.prim_id];
      if(opt.aov!=CaptureAov::GeometricNormal && s.has_vertex_normals &&
          hit.prim_id<s.vn0.size() && hit.prim_id<s.vn1.size() && hit.prim_id<s.vn2.size()) {
        const Vec3 normal=Add(Add(Mul(s.vn0[hit.prim_id],1-hit.u-hit.v),Mul(s.vn1[hit.prim_id],hit.u)),Mul(s.vn2[hit.prim_id],hit.v));
        if(Length(normal)>1e-8f)*value=Normalize(normal);
      }
      return true;
    });
  }
  std::vector<Vec3> diagnostic;
  if (opt.diagnostic_emission) {
    diagnostic.resize(rays.size(), Vec3{0, 0, 0});
    std::vector<lrt_ray> active_rays = rays;
    std::vector<lrt_hit> active_hits = hits;
    std::vector<size_t> indices(rays.size());
    std::vector<float> weights(rays.size(), 1.0f);
    for (size_t i = 0; i < indices.size(); ++i) indices[i] = i;
    for (unsigned layer = 0; !indices.empty(); ++layer) {
      std::vector<lrt_ray> next_rays;
      std::vector<size_t> next_indices;
      std::vector<float> next_weights;
      for (size_t i = 0; i < indices.size(); ++i) {
        const auto& hit = active_hits[i];
        const auto& ray = active_rays[i];
        const size_t pixel = indices[i];
        if (hit.prim_id == LRT_TRI_NO_HIT) {
          diagnostic[pixel] = Add(diagnostic[pixel], Mul(opt.bg, weights[i]));
          continue;
        }
        if (hit.prim_id >= s.ntris) return false;
        Vec3 emission{0, 0, 0};
        float opacity = 1.0f;
        bool attenuate_emission = true;
        if (const ResolvedMat *found = HitMaterial(s, materials, hit, ray)) {
          const ResolvedMat &material = *found;
          emission = material.emission;
          const bool material_diagnostic =
              opt.diagnostic_material != MaterialDiagnostic::None;
          const ScalarTex& diagnostic_texture =
              opt.diagnostic_material == MaterialDiagnostic::Roughness
                  ? material.rough_tex : material.metal_tex;
          if (material_diagnostic) {
            const float value = opt.diagnostic_material == MaterialDiagnostic::Roughness
                ? material.roughness : material.metallic;
            emission = Vec3{value, value, value};
          }
          opacity = material.opacity;
          attenuate_emission = material.opacity_presence || material.opacity_threshold > 0.0f;
          if (size_t(hit.prim_id) * 6u + 5u < s.tri_uvs.size()) {
            const size_t uv = size_t(hit.prim_id) * 6u;
            const float a = 1.0f - hit.u - hit.v;
            float u = s.tri_uvs[uv] * a + s.tri_uvs[uv + 2] * hit.u + s.tri_uvs[uv + 4] * hit.v;
            float v = s.tri_uvs[uv + 1] * a + s.tri_uvs[uv + 3] * hit.u + s.tri_uvs[uv + 5] * hit.v;
            material.uv_xform.apply(&u, &v);
            float dudx = 0, dvdx = 0, dudy = 0, dvdy = 0;
            bool footprint = false;
            const size_t triangle = size_t(hit.prim_id) * 3u;
            if ((triangle_positions || triangle + 2 < s.flat_idx.size()) && w > 1 && h > 1) {
              Vec3 positions[3];
              bool valid = triangle_positions ? triangle_positions(hit.prim_id, positions) : true;
              for (size_t corner = 0; !triangle_positions && corner < 3; ++corner) {
                const size_t vertex = size_t(s.flat_idx[triangle + corner]) * 3u;
                if (vertex + 2 >= s.flat_verts.size()) { valid = false; break; }
                positions[corner] = {s.flat_verts[vertex], s.flat_verts[vertex + 1], s.flat_verts[vertex + 2]};
              }
              if (valid) {
                const size_t screen = pixel / size_t(spp);
                const size_t x = screen % size_t(w), y = screen / size_t(w);
                const size_t neighbor_x = (y * size_t(w) + (x + 1 < size_t(w) ? x + 1 : x - 1)) * size_t(spp) + pixel % size_t(spp);
                const size_t neighbor_y = ((y + 1 < size_t(h) ? y + 1 : y - 1) * size_t(w) + x) * size_t(spp) + pixel % size_t(spp);
                const auto& rx = rays[neighbor_x];
                const auto& ry = rays[neighbor_y];
                RayDiff differential;
                differential.ox = {rx.org[0], rx.org[1], rx.org[2]};
                differential.dx = {rx.dir[0], rx.dir[1], rx.dir[2]};
                differential.oy = {ry.org[0], ry.org[1], ry.org[2]};
                differential.dy = {ry.dir[0], ry.dir[1], ry.dir[2]};
                differential.valid = true;
                float transformed[6];
                for (size_t corner = 0; corner < 3; ++corner) {
                  transformed[corner * 2] = s.tri_uvs[uv + corner * 2];
                  transformed[corner * 2 + 1] = s.tri_uvs[uv + corner * 2 + 1];
                  material.uv_xform.apply(&transformed[corner * 2], &transformed[corner * 2 + 1]);
                }
                footprint = ComputeUVFootprint(
                    {ray.org[0], ray.org[1], ray.org[2]},
                    {ray.dir[0], ray.dir[1], ray.dir[2]}, differential,
                    positions[0], positions[1], positions[2],
                    Normalize(Cross(Sub(positions[1], positions[0]), Sub(positions[2], positions[0]))),
                    transformed[0], transformed[1], transformed[2], transformed[3], transformed[4], transformed[5],
                    &dudx, &dvdx, &dudy, &dvdy);
              }
            }
            const size_t diagnostic_screen = pixel / size_t(spp);
            const int diagnostic_x = int(diagnostic_screen % size_t(w));
            const int diagnostic_y = int(diagnostic_screen / size_t(w));
            const int diagnostic_sp = int(pixel % size_t(spp));
            auto ptex_scalar = [&](const Texture &texture, int channel,
                                   float *value) {
              return SampleGpuPtexScalar(
                  texture, s, triangle_positions, rays, w, h, spp,
                  diagnostic_x, diagnostic_y, diagnostic_sp, hit, channel,
                  value);
            };
            if (material_diagnostic && textures && diagnostic_texture.id >= 0 &&
                size_t(diagnostic_texture.id) < textures->size()) {
              const auto& texture = (*textures)[size_t(diagnostic_texture.id)];
              float value = 0.0f;
              bool sampled = false;
              if (texture.is_ptex) {
                sampled = ptex_scalar(texture, int(diagnostic_texture.ch),
                                      &value);
              } else {
                value = footprint
                    ? texture.sample_channel_aniso(u, v, dudx, dvdx, dudy, dvdy,
                                                   kMaxAniso,
                                                   int(diagnostic_texture.ch))
                    : texture.sample_channel(u, v, 0,
                                             int(diagnostic_texture.ch));
                sampled = true;
              }
              if (sampled) {
                value = value * diagnostic_texture.scale +
                        diagnostic_texture.bias;
                if (std::isfinite(value)) {
                  const float clamped = std::clamp(value, 0.0f, 1.0f);
                  emission = Vec3{clamped, clamped, clamped};
                }
              }
            }
            if (!material_diagnostic && textures && material.emission_tex_id >= 0 &&
                size_t(material.emission_tex_id) < textures->size()) {
              const auto& texture = (*textures)[size_t(material.emission_tex_id)];
              Vec3 texel{1, 1, 1};
              bool sampled = false;
              if (texture.is_ptex) {
                sampled = SampleGpuPtexBase(
                    texture, size_t(material.emission_tex_id), s,
                    triangle_positions, rays, w, h, spp, diagnostic_x,
                    diagnostic_y, diagnostic_sp, hit, &texel, nullptr);
              } else {
                texel = texture.apply_value_transform(footprint
                    ? texture.sample_aniso(u, v, dudx, dvdx, dudy, dvdy,
                                           kMaxAniso)
                    : texture.sample(u, v));
                sampled = true;
              }
              if (sampled)
                emission = Vec3{emission.x * texel.x, emission.y * texel.y,
                                emission.z * texel.z};
            }
            if (textures && material.opacity_tex.id >= 0 &&
                size_t(material.opacity_tex.id) < textures->size()) {
              const auto& texture = (*textures)[size_t(material.opacity_tex.id)];
              float value = 1.0f;
              bool sampled = false;
              if (texture.is_ptex) {
                sampled = ptex_scalar(texture, int(material.opacity_tex.ch),
                                      &value);
              } else {
                value = footprint
                    ? texture.sample_channel_aniso(
                          u, v, dudx, dvdx, dudy, dvdy, kMaxAniso,
                          int(material.opacity_tex.ch))
                    : texture.sample_channel(u, v, 0,
                                             int(material.opacity_tex.ch));
                sampled = true;
              }
              if (sampled)
                opacity *= value * material.opacity_tex.scale +
                           material.opacity_tex.bias;
            }
          }
          if (material.opacity_threshold > 0.0f)
            opacity = opacity < material.opacity_threshold ? 0.0f : 1.0f;
        }
        opacity = std::max(0.0f, std::min(1.0f, opacity));
        diagnostic[pixel] = Add(diagnostic[pixel], Mul(emission, weights[i] * (attenuate_emission ? opacity : 1.0f)));
        const float remaining = weights[i] * (1.0f - opacity);
        if (remaining <= 1.0e-5f) continue;
        if (layer >= 15 || !trace_continuation) {
          std::cerr << "Emissive opacity diagnostic requires supported continuation tracing (maximum 16 layers).\n";
          return false;
        }
        lrt_ray behind = ray;
        float position[3];
        float magnitude = 0.0f;
        for (unsigned c = 0; c < 3; ++c) {
          position[c] = ray.org[c] + ray.dir[c] * hit.t;
          magnitude = std::max(magnitude, std::fabs(position[c]));
        }
        const float epsilon = std::max(1.0e-4f, magnitude * 3.0e-6f);
        for (unsigned c = 0; c < 3; ++c)
          behind.org[c] = position[c] + ray.dir[c] * epsilon;
        behind.tmin = epsilon;
        behind.tmax = ray.tmax - hit.t - epsilon;
        if (behind.tmax <= behind.tmin) {
          diagnostic[pixel] = Add(diagnostic[pixel], Mul(opt.bg, remaining));
          continue;
        }
        next_rays.push_back(behind);
        next_indices.push_back(pixel);
        next_weights.push_back(remaining);
      }
      if (next_rays.empty()) break;
      active_rays.swap(next_rays);
      indices.swap(next_indices);
      weights.swap(next_weights);
      active_hits.assign(active_rays.size(), lrt_hit{});
      if (!trace_continuation(active_rays, &active_hits)) return false;
    }
  }
  struct PreviewLayer {
    lrt_hit hit;
    float weight;
    float opacity;
    bool presence;
  };
  std::vector<std::vector<PreviewLayer>> preview_layers;
  if (!opt.diagnostic_emission && trace_continuation && materials) {
    preview_layers.resize(rays.size());
    std::vector<lrt_ray> active_rays = rays;
    std::vector<lrt_hit> active_hits = hits;
    std::vector<size_t> indices(rays.size());
    std::vector<float> weights(rays.size(), 1.0f);
    for (size_t i = 0; i < indices.size(); ++i) indices[i] = i;
    for (unsigned layer = 0; !indices.empty(); ++layer) {
      std::vector<lrt_ray> next_rays;
      std::vector<size_t> next_indices;
      std::vector<float> next_weights;
      for (size_t i = 0; i < indices.size(); ++i) {
        const lrt_hit &hit = active_hits[i];
        const lrt_ray &ray = active_rays[i];
        const size_t pixel = indices[i];
        float opacity = 1.0f;
        bool presence = true;
        if (const ResolvedMat *found = HitMaterial(s, materials, hit, ray)) {
          const ResolvedMat &mat = *found;
          opacity = mat.opacity;
          presence = mat.opacity_presence || mat.opacity_threshold > 0.0f;
          if (textures && mat.opacity_tex.id >= 0 &&
              size_t(mat.opacity_tex.id) < textures->size() &&
              size_t(hit.prim_id) * 6u + 5u < s.tri_uvs.size()) {
            const Texture &texture = (*textures)[size_t(mat.opacity_tex.id)];
            const size_t uv = size_t(hit.prim_id) * 6u;
            const float a = 1.0f - hit.u - hit.v;
            const std::vector<float> &set =
                RtTexUvSet(mat.uv_set_bits, kRtTexUvOpacity) &&
                        uv + 5u < s.tri_uvs1.size() ? s.tri_uvs1 : s.tri_uvs;
            float u = set[uv] * a + set[uv + 2] * hit.u + set[uv + 4] * hit.v;
            float v = set[uv + 1] * a + set[uv + 3] * hit.u + set[uv + 5] * hit.v;
            mat.uv_xforms[kRtTexUvOpacity].apply(&u, &v);
            float value = 1.0f;
            bool sampled = false;
            if (texture.is_ptex) {
              const size_t screen = pixel / size_t(spp);
              sampled = SampleGpuPtexScalar(
                  texture, s, triangle_positions, rays, w, h, spp,
                  int(screen % size_t(w)), int(screen / size_t(w)),
                  int(pixel % size_t(spp)), hit, int(mat.opacity_tex.ch), &value);
            } else {
              value = texture.sample_channel(u, v, 0.0f, int(mat.opacity_tex.ch));
              sampled = true;
            }
            if (sampled) opacity *= value * mat.opacity_tex.scale + mat.opacity_tex.bias;
          }
          opacity = std::isfinite(opacity) ? std::clamp(opacity, 0.0f, 1.0f) : 1.0f;
          if (mat.opacity_threshold > 0.0f)
            opacity = opacity < mat.opacity_threshold ? 0.0f : 1.0f;
        }
        preview_layers[pixel].push_back({hit, weights[i], opacity, presence});
        if (hit.prim_id == LRT_TRI_NO_HIT || opacity >= 0.99999f) continue;
        if (layer >= 63) {
          std::cerr << "CPU-shaded GPU opacity continuation exceeded 64 layers.\n";
          return false;
        }
        lrt_ray behind = ray;
        float magnitude = 0.0f;
        float position[3];
        for (unsigned c = 0; c < 3; ++c) {
          position[c] = ray.org[c] + ray.dir[c] * hit.t;
          magnitude = std::max(magnitude, std::fabs(position[c]));
        }
        const float epsilon = std::max(1.0e-4f, magnitude * 3.0e-6f);
        for (unsigned c = 0; c < 3; ++c) behind.org[c] = position[c] + ray.dir[c] * epsilon;
        behind.tmin = epsilon;
        behind.tmax = ray.tmax - hit.t - epsilon;
        const float remaining = weights[i] * (1.0f - opacity);
        if (behind.tmax <= behind.tmin) {
          lrt_hit miss{}; miss.prim_id = LRT_TRI_NO_HIT;
          preview_layers[pixel].push_back({miss, remaining, 1.0f, true});
        } else {
          next_rays.push_back(behind); next_indices.push_back(pixel); next_weights.push_back(remaining);
        }
      }
      if (next_rays.empty()) break;
      active_rays.swap(next_rays); indices.swap(next_indices); weights.swap(next_weights);
      active_hits.assign(active_rays.size(), lrt_hit{});
      if (!trace_continuation(active_rays, &active_hits)) return false;
    }
  }
  const float ambient = opt.ambient;
  const Vec3 light = Normalize(Vec3{0.5f, 0.8f, 0.6f});

  lightusd::Image img;
  img.width = w;
  img.height = h;
  img.channels = 4;
  img.bpp = 8;
  img.data.resize(size_t(w) * size_t(h) * 4, 0);

  ParallelRows(h, WorkerThreadCount(opt.threads), [&](int yBegin, int yEnd) {
    for (int y = yBegin; y < yEnd; ++y) {
      for (int x = 0; x < w; ++x) {
        size_t base = (size_t(y) * size_t(w) + size_t(x)) * size_t(spp);
        Vec3 color{0, 0, 0};
        for (int sp = 0; sp < spp; ++sp) {
          if (opt.diagnostic_emission) {
            color = Add(color, diagnostic[base + size_t(sp)]);
            continue;
          }
          const size_t ray_index = base + size_t(sp);
          const size_t count = preview_layers.empty() ? 1 : preview_layers[ray_index].size();
          for (size_t layer_index = 0; layer_index < count; ++layer_index) {
          const PreviewLayer fallback{hits[ray_index], 1.0f, 1.0f, true};
          const PreviewLayer &layer = preview_layers.empty() ? fallback : preview_layers[ray_index][layer_index];
          const lrt_hit &hit = layer.hit;
          if (hit.prim_id != 0xFFFFFFFFu && hit.prim_id < s.ntris) {
            Vec3 bc = hit.prim_id < s.base_colors.size()
                          ? s.base_colors[hit.prim_id]
                          : Vec3{0.5f, 0.5f, 0.5f};
            const ResolvedMat *mat = nullptr;
            Vec3 emission{0,0,0};
            float roughness = 0.55f, metallic = 0.0f;
            if ((mat = HitMaterial(s, materials, hit, rays[ray_index]))) {
              bc = mat->base_color;
              emission=mat->emission;
              const bool have_uv=hit.prim_id*6u+5u<s.tri_uvs.size();
              const bool have_uv1=hit.prim_id*6u+5u<s.tri_uvs1.size();
              float u=0,v=0,u1=0,v1=0;
              if(have_uv) {
                const size_t uv=size_t(hit.prim_id)*6u;
                const float w0=1-hit.u-hit.v;
                u=s.tri_uvs[uv]*w0+s.tri_uvs[uv+2]*hit.u+s.tri_uvs[uv+4]*hit.v;
                v=s.tri_uvs[uv+1]*w0+s.tri_uvs[uv+3]*hit.u+s.tri_uvs[uv+5]*hit.v;
                if(have_uv1) {
                  u1=s.tri_uvs1[uv]*w0+s.tri_uvs1[uv+2]*hit.u+s.tri_uvs1[uv+4]*hit.v;
                  v1=s.tri_uvs1[uv+1]*w0+s.tri_uvs1[uv+3]*hit.u+s.tri_uvs1[uv+5]*hit.v;
                }
              }
              auto transformed_uv = [&](uint32_t slot) {
                // A lane bound to the second UV set (uv_set_bits) reads it.
                const bool second = have_uv1 && RtTexUvSet(mat->uv_set_bits, slot);
                float tu = second ? u1 : u, tv = second ? v1 : v;
                mat->uv_xforms[slot].apply(&tu, &tv);
                return std::pair<float, float>{tu, tv};
              };
              auto sample_scalar = [&](const ScalarTex &lane, float default_value) {
                if (!textures || lane.id < 0 ||
                    size_t(lane.id) >= textures->size())
                  return default_value;
                const Texture &texture = (*textures)[size_t(lane.id)];
                float value = default_value;
                bool sampled = false;
                if (texture.is_ptex) {
                  sampled = SampleGpuPtexScalar(
                      texture, s, triangle_positions, rays, w, h, spp, x, y, sp,
                      hit, int(lane.ch), &value);
                } else if (have_uv) {
                  uint32_t slot = kRtTexUvRoughness;
                  if (&lane == &mat->metal_tex) slot = kRtTexUvMetallic;
                  else if (&lane == &mat->occ_tex) slot = kRtTexUvOcclusion;
                  else if (&lane == &mat->opacity_tex) slot = kRtTexUvOpacity;
                  else if (&lane == &mat->clearcoat_tex) slot = kRtTexUvCoatWeight;
                  else if (&lane == &mat->clearcoat_rough_tex) slot = kRtTexUvCoatRoughness;
                  const auto uv = transformed_uv(slot);
                  value = texture.sample_channel(uv.first, uv.second, 0, int(lane.ch));
                  sampled = true;
                }
                return sampled ? value * lane.scale + lane.bias : default_value;
              };
              roughness = sample_scalar(mat->rough_tex, mat->roughness);
              metallic = sample_scalar(mat->metal_tex, mat->metallic);
              if(textures && mat->tex_id>=0 && size_t(mat->tex_id)<textures->size()) {
                const Texture& texture=(*textures)[size_t(mat->tex_id)];
                Vec3 texel{1,1,1};
                bool sampled=false;
                if(texture.is_ptex) {
                  sampled=SampleGpuPtexBase(texture,size_t(mat->tex_id),s,triangle_positions,rays,w,h,spp,x,y,sp,hit,&texel,&probe);
                } else if(have_uv) {
                  const auto uv = transformed_uv(kRtTexUvBase);
                  texel=texture.apply_value_transform(texture.sample(uv.first,uv.second));
                  sampled=true;
                }
                if(sampled) bc=Vec3{bc.x*texel.x,bc.y*texel.y,bc.z*texel.z};
              }
              if(textures && mat->emission_tex_id>=0 && size_t(mat->emission_tex_id)<textures->size()) {
                const Texture& texture=(*textures)[size_t(mat->emission_tex_id)];
                Vec3 texel{1,1,1};
                bool sampled=false;
                if(texture.is_ptex) {
                  sampled=SampleGpuPtexBase(texture,size_t(mat->emission_tex_id),s,triangle_positions,rays,w,h,spp,x,y,sp,hit,&texel,nullptr);
                } else if(have_uv) {
                  const auto uv = transformed_uv(kRtTexUvEmissive);
                  texel=texture.apply_value_transform(texture.sample(uv.first,uv.second));
                  sampled=true;
                }
                if(sampled) emission=Vec3{emission.x*texel.x,emission.y*texel.y,emission.z*texel.z};
              }
            }

            // Smooth normal: barycentric-interpolate the triangle's vertex normals
            // (hit.u, hit.v are the v1/v2 weights). Fall back to the flat face
            // normal when vertex normals are absent/degenerate.
            Vec3 N = hit.prim_id < s.normals.size()
                         ? s.normals[hit.prim_id]
                         : Vec3{0.0f, 1.0f, 0.0f};
            if (s.has_vertex_normals && hit.prim_id < s.vn0.size() &&
                hit.prim_id < s.vn1.size() && hit.prim_id < s.vn2.size()) {
              const float w0 = 1.0f - hit.u - hit.v, w1 = hit.u, w2 = hit.v;
              Vec3 sn = Add(Add(Mul(s.vn0[hit.prim_id], w0),
                                Mul(s.vn1[hit.prim_id], w1)),
                            Mul(s.vn2[hit.prim_id], w2));
              if (Length(sn) > 1.0e-8f) N = Normalize(sn);
            }
            // Orient the normal toward the camera so a surface visible to the eye
            // is never left unlit by a back-facing normal (USD winding/normals are
            // not guaranteed consistent for a quick preview).
            Vec3 V = Vec3{-rays[base + size_t(sp)].dir[0],
                          -rays[base + size_t(sp)].dir[1],
                          -rays[base + size_t(sp)].dir[2]};
            if (Dot(N, V) < 0.0f) N = Mul(N, -1.0f);
            // Tangent-space normal map, as the CPU integrator: the tangent
            // basis comes from the triangle's positions and the UVs of the set
            // the normal texture reads (after its UV transform).
            if (mat && textures && mat->normal_tex_id >= 0 &&
                size_t(mat->normal_tex_id) < textures->size() &&
                hit.prim_id * 6u + 5u < s.tri_uvs.size()) {
              const Texture &nt = (*textures)[size_t(mat->normal_tex_id)];
              Vec3 P[3];
              bool have_p = false;
              if (triangle_positions) {
                have_p = triangle_positions(hit.prim_id, P);
              } else if (size_t(hit.prim_id) * 3u + 2u < s.flat_idx.size()) {
                have_p = true;
                for (int k = 0; k < 3; ++k) {
                  const size_t vi = size_t(s.flat_idx[size_t(hit.prim_id) * 3u + k]) * 3u;
                  if (vi + 2u >= s.flat_verts.size()) { have_p = false; break; }
                  P[k] = Vec3{s.flat_verts[vi], s.flat_verts[vi + 1], s.flat_verts[vi + 2]};
                }
              }
              if (!nt.is_ptex && have_p) {
                const bool second =
                    hit.prim_id * 6u + 5u < s.tri_uvs1.size() &&
                    RtTexUvSet(mat->uv_set_bits, kRtTexUvNormal);
                const std::vector<float> &set = second ? s.tri_uvs1 : s.tri_uvs;
                const size_t o = size_t(hit.prim_id) * 6u;
                float tu[3], tv[3];
                for (int k = 0; k < 3; ++k) {
                  tu[k] = set[o + 2 * k];
                  tv[k] = set[o + 2 * k + 1];
                  mat->uv_xforms[kRtTexUvNormal].apply(&tu[k], &tv[k]);
                }
                const float w0 = 1.0f - hit.u - hit.v;
                const float su = tu[0] * w0 + tu[1] * hit.u + tu[2] * hit.v;
                const float sv = tv[0] * w0 + tv[1] * hit.u + tv[2] * hit.v;
                const Vec3 Nt = SampleTangentNormal(nt, su, sv, 0.0f);
                N = PerturbNormalStorm(P[0], P[1], P[2], N, tu[0], tv[0], tu[1],
                                       tv[1], tu[2], tv[2], Nt);
              }
            }
            // Fixed key light + a dim camera headlight so the silhouette reads even
            // when the key grazes the surface; ambient lifts the shadow terminator.
            float key = std::max(0.0f, Dot(N, light));
            float head = std::max(0.0f, Dot(N, V));
            const float diffuse = (ambient + 0.8f * key + 0.25f * head) *
                                  (1.0f - metallic);
            const float specular = std::pow(head, 2.0f +
                126.0f * (1.0f - std::max(0.0f, std::min(1.0f, roughness))));
            Vec3 diffuse_color = Mul(bc, diffuse);
            Vec3 other = Add(Mul(Vec3{1.0f, 1.0f, 1.0f},
                                 specular * (0.04f + 0.96f * metallic)), emission);
            Vec3 shaded = layer.presence
                ? Mul(Add(diffuse_color, other), layer.opacity)
                : Add(Mul(diffuse_color, layer.opacity), other);
            color = Add(color, Mul(shaded, layer.weight));
          } else color=Add(color,Mul(opt.bg, layer.weight));
          }
        }
        color = Mul(color, 1.0f / float(spp));
        size_t pi = (size_t(y) * size_t(w) + size_t(x)) * 4;
        img.data[pi + 0] = opt.diagnostic_emission?EncodeDiagnosticSRGB(color.x):uint8_t(std::max(0.0f,std::min(255.0f, color.x * 255.0f)));
        img.data[pi + 1] = opt.diagnostic_emission?EncodeDiagnosticSRGB(color.y):uint8_t(std::max(0.0f,std::min(255.0f, color.y * 255.0f)));
        img.data[pi + 2] = opt.diagnostic_emission?EncodeDiagnosticSRGB(color.z):uint8_t(std::max(0.0f,std::min(255.0f, color.z * 255.0f)));
        img.data[pi + 3] = 255;
      }
    }
  });

  lightusd::image::WriteOption wopt;
  wopt.format = lightusd::image::WriteImageFormat::Autodetect;
  auto ret = lightusd::image::WriteImageToFile(opt.output, img, wopt);
  if (!ret) {
    std::cerr << "Failed to write image: " << ret.error() << "\n";
    return false;
  }
  return true;
}

bool ShadeAndWriteGaussianImage(
    const Options &opt, const std::vector<EllipseSceneChunk> &chunks,
    const std::vector<lrt_ray> &rays, const std::vector<lrt_hit> &hits, int w,
    int h, int spp) {
  const float ambient = opt.ambient;
  const Vec3 light = Normalize(Vec3{0.5f, 0.8f, 0.6f});
  lightusd::Image img;
  img.width = w;
  img.height = h;
  img.channels = 4;
  img.bpp = 8;
  img.data.resize(size_t(w) * size_t(h) * 4, 0);

  auto find_info = [&](uint32_t prim_id) -> const TriInfo * {
    size_t lo = 0, hi = chunks.size();
    while (lo < hi) {
      const size_t mid = lo + (hi - lo) / 2;
      if (chunks[mid].first <= prim_id)
        lo = mid + 1;
      else
        hi = mid;
    }
    if (lo == 0) return nullptr;
    const EllipseSceneChunk &chunk = chunks[lo - 1];
    const size_t local = size_t(prim_id) - chunk.first;
    return local < chunk.info.size() ? &chunk.info[local] : nullptr;
  };

  ParallelRows(h, WorkerThreadCount(opt.threads), [&](int yBegin, int yEnd) {
    for (int y = yBegin; y < yEnd; ++y) {
      for (int x = 0; x < w; ++x) {
        const size_t base = (size_t(y) * size_t(w) + size_t(x)) * size_t(spp);
        Vec3 color{0, 0, 0};
        for (int sp = 0; sp < spp; ++sp) {
          const lrt_hit &hit = hits[base + size_t(sp)];
          if (hit.prim_id == 0xFFFFFFFFu) {color=Add(color,opt.bg);continue;}
          const TriInfo *ti = find_info(hit.prim_id);
          if (!ti) continue;
          Vec3 normal = Normalize(ti->p1);
          if (Length(normal) < 1.0e-8f) normal = Vec3{0.0f, 1.0f, 0.0f};
          Vec3 view{-rays[base + size_t(sp)].dir[0],
                    -rays[base + size_t(sp)].dir[1],
                    -rays[base + size_t(sp)].dir[2]};
          if (Dot(normal, view) < 0.0f) normal = Mul(normal, -1.0f);
          const float key = std::max(0.0f, Dot(normal, light));
          const float head = std::max(0.0f, Dot(normal, view));
          color = Add(color, Mul(ti->base_color,
                                 ambient + 0.8f * key + 0.35f * head));
        }
        color = Mul(color, 1.0f / float(spp));
        const size_t pi = (size_t(y) * size_t(w) + size_t(x)) * 4;
        img.data[pi + 0] = uint8_t(std::min(255.0f, color.x * 255.0f));
        img.data[pi + 1] = uint8_t(std::min(255.0f, color.y * 255.0f));
        img.data[pi + 2] = uint8_t(std::min(255.0f, color.z * 255.0f));
        img.data[pi + 3] = 255;
      }
    }
  });
  lightusd::image::WriteOption wopt;
  wopt.format = lightusd::image::WriteImageFormat::Autodetect;
  auto ret = lightusd::image::WriteImageToFile(opt.output, img, wopt);
  if (!ret) {
    std::cerr << "Failed to write image: " << ret.error() << "\n";
    return false;
  }
  return true;
}

void ReportGpuMaterialGraphs(const std::vector<ResolvedMat>& materials,
                             const lusdview::DrawScene& scene) {
  if (!std::getenv("LIGHTUSD_RENDER_DIAGNOSTICS")) return;
  const size_t count = std::min(materials.size(), scene.materials.size());
  for (size_t i = 0; i < count; ++i) {
    if (materials[i].material_path.empty()) continue;
    const auto& material = scene.materials[i];
    const auto& graph = material.materialXGraph;
    const bool active = graph.valid &&
        std::any_of(graph.output.begin(), graph.output.end(),
                    [](int lane) { return lane >= 0; });
    const bool missing_image = std::any_of(
        graph.nodes.begin(), graph.nodes.end(),
        [](const auto& node) {
          return !node.imagePath.empty() && node.textureId < 0;
        });
    const char* mode = active && !missing_image ? "executable-graph" :
        !material.materialXNodeGraphJson.empty() ? "fallback" :
        material.hasOpenPBRSurface ? "constant-openpbr" : "preview-surface";
    std::cerr << "LIGHTUSD_MATERIAL " << materials[i].material_path << " "
              << mode << " nodes=" << graph.nodes.size() << "\n";
  }
}

}  // namespace lusdr
