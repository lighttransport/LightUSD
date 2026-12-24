// SPDX-License-Identifier: Apache-2.0
// lusdrender — backend-neutral chunked GPU compute trace.
//
// The scene is split into bounded triangle chunks (BuildGpuTriChunk); each chunk
// gets a CPU-built BVH that a GPU compute tracer walks for the whole frame of
// primary rays. The nearest hit per ray is kept across chunks and the frame is
// shaded on the host with the same ShadeAndWriteImage the Vulkan path uses, so
// Vulkan compute, D3D11 and D3D12 produce the same image from the same hits.
#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <limits>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lusdr_context.hh"
#include "lusdr_gpu_common.hh"

namespace lusdr {

namespace {

double SecondsSince(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

lrt_hit MissingHit() {
  lrt_hit hit{};
  hit.t = std::numeric_limits<float>::max();
  hit.prim_id = LRT_TRI_NO_HIT;
  return hit;
}

}  // namespace

size_t GpuSceneTriangleCount(const std::vector<RTPreviewStats::MeshGeometry> &geos) {
  size_t n = 0;
  for (const auto &geo : geos) n += geo.indices.size() / 3u;
  return n;
}

bool GpuNeedsOpacityContinuation(const Options &opt,
                                 const std::vector<ResolvedMat> &materials) {
  if (opt.aov != CaptureAov::Color || opt.diagnostic_emission ||
      opt.gpu_shade != Options::GpuShadeMode::Cpu)
    return false;
  return std::any_of(materials.begin(), materials.end(), [](const ResolvedMat &m) {
    return m.opacity < 1.0f || m.opacity_tex.id >= 0 || m.opacity_threshold > 0.0f;
  });
}

bool RunGpuComputeChunked(const Options &opt, const std::vector<Vec3> &base_colors,
                          std::vector<RTPreviewStats::MeshGeometry> &geos,
                          const std::vector<ResolvedMat> &materials,
                          const std::vector<Texture> &textures, const CameraFrame &camera,
                          int height, size_t chunk_limit, const GpuComputeTracer &tracer) {
  const int w = opt.width > 0 ? opt.width : 960;
  const int h = height > 0 ? height : 540;
  const int spp = std::max(1, opt.samples);
  size_t nrays = 0;
  if (!ValidateGpuFrameSize(w, h, spp, tracer.name, &nrays)) return false;
  const size_t total_triangles = GpuSceneTriangleCount(geos);
  if (!ValidateGpuTriangleCount(total_triangles, tracer.name)) return false;
  const bool opacity_continuation = GpuNeedsOpacityContinuation(opt, materials);
  const bool shade_materials = opt.diagnostic_emission || opacity_continuation ||
                               opt.gpu_shade != Options::GpuShadeMode::Cpu;
  const bool keep_chunks = opt.diagnostic_emission || opacity_continuation;

  std::vector<lrt_ray> rays;
  GenerateCameraRays(camera, w, h, spp, &rays);
  std::vector<lrt_hit> hits(nrays, MissingHit()), chunk_hits(nrays);

  // Positions of Ptex triangles visible to primary rays (texture footprints).
  std::unordered_map<uint32_t, std::array<Vec3, 3>> ptex_positions;
  struct RetainedChunk {
    uint32_t first{0};
    uint32_t count{0};
    std::vector<float> positions;
    std::vector<uint32_t> indices;
    std::unique_ptr<GpuTriScene> scene;  // CPU BVH kept for continuation rays
  };
  std::vector<RetainedChunk> retained;
  auto free_retained = [&retained]() {
    for (auto &chunk : retained)
      if (chunk.scene && chunk.scene->scene) {
        lrt_tri_scene_free(chunk.scene->scene);
        chunk.scene->scene = nullptr;
      }
  };

  GpuTriScene shade;
  shade.ntris = static_cast<uint32_t>(total_triangles);
  size_t mesh = 0, tri = 0, global_first = 0, chunk_count = 0;
  double flatten_s = 0.0, trace_s = 0.0;
  while (mesh < geos.size()) {
    std::vector<Vec3> chunk_colors;
    std::vector<RTPreviewStats::MeshGeometry> chunk_geos;
    size_t chunk_tris = 0;
    if (!BuildGpuTriChunk(base_colors, geos, chunk_limit, &mesh, &tri, &chunk_colors,
                          &chunk_geos, &chunk_tris)) {
      free_retained();
      return false;
    }
    if (chunk_tris == 0) continue;
    auto scene = std::make_unique<GpuTriScene>();
    auto t0 = std::chrono::steady_clock::now();
    if (!BuildGpuTriScene(chunk_colors, chunk_geos, opt.threads, /*build_cpu_scene=*/false,
                          scene.get(), opt.quality)) {
      free_retained();
      return false;
    }
    DropBackFaces(opt, camera, scene.get());
    if (!BuildGpuCpuScene(opt.threads, scene.get(), opt.quality)) {
      free_retained();
      return false;
    }
    flatten_s += SecondsSince(t0);
    shade.base_colors.insert(shade.base_colors.end(), scene->base_colors.begin(),
                             scene->base_colors.end());
    shade.normals.insert(shade.normals.end(), scene->normals.begin(), scene->normals.end());
    AppendGpuSmoothNormals(*scene, &shade, global_first);
    if (opt.aov == CaptureAov::Color && shade_materials) {
      shade.material_ids.insert(shade.material_ids.end(), scene->material_ids.begin(),
                                scene->material_ids.end());
      shade.tri_uvs.insert(shade.tri_uvs.end(), scene->tri_uvs.begin(), scene->tri_uvs.end());
      if (!scene->tri_uvs1.empty() || !shade.tri_uvs1.empty()) {
        // Second UV set, parallel to tri_uvs across chunks (zeros where absent).
        shade.tri_uvs1.resize(global_first * 6u, 0.0f);
        if (scene->tri_uvs1.empty())
          shade.tri_uvs1.insert(shade.tri_uvs1.end(), scene->ntris * 6u, 0.0f);
        else
          shade.tri_uvs1.insert(shade.tri_uvs1.end(), scene->tri_uvs1.begin(),
                                scene->tri_uvs1.end());
      }
      if (!scene->flat_ptex.empty() || !shade.flat_ptex.empty()) {
        // Ptex references stay in global triangle order across chunks.
        shade.flat_ptex.resize(global_first, kPtexTriInvalid);
        if (scene->flat_ptex.empty())
          shade.flat_ptex.insert(shade.flat_ptex.end(), scene->ntris, kPtexTriInvalid);
        else
          shade.flat_ptex.insert(shade.flat_ptex.end(), scene->flat_ptex.begin(),
                                 scene->flat_ptex.end());
      }
    }

    std::fill(chunk_hits.begin(), chunk_hits.end(), MissingHit());
    t0 = std::chrono::steady_clock::now();
    std::string error;
    const bool traced = tracer.trace(scene->scene, rays, &chunk_hits, &error);
    trace_s += SecondsSince(t0);
    if (!traced) {
      std::cerr << tracer.name << " trace failed for chunk [" << global_first << ", "
                << (global_first + chunk_tris) << "]: " << error << "\n";
      lrt_tri_scene_free(scene->scene);
      free_retained();
      return false;
    }

    std::unordered_set<uint32_t> visible_ptex;
    for (size_t i = 0; i < nrays; ++i) {
      if (chunk_hits[i].prim_id != LRT_TRI_NO_HIT && chunk_hits[i].t < hits[i].t) {
        hits[i] = chunk_hits[i];
        hits[i].prim_id += static_cast<uint32_t>(global_first);
        const uint32_t local = chunk_hits[i].prim_id;
        if (!opt.diagnostic_emission && local < scene->flat_ptex.size() &&
            scene->flat_ptex[local] != kPtexTriInvalid &&
            ptex_positions.find(hits[i].prim_id) == ptex_positions.end()) {
          std::array<Vec3, 3> positions;
          for (size_t corner = 0; corner < 3; ++corner) {
            const size_t vertex = size_t(scene->flat_idx[size_t(local) * 3u + corner]) * 3u;
            positions[corner] = {scene->flat_verts[vertex], scene->flat_verts[vertex + 1u],
                                 scene->flat_verts[vertex + 2u]};
          }
          ptex_positions.emplace(hits[i].prim_id, positions);
        }
      }
      if (ptex_positions.find(hits[i].prim_id) != ptex_positions.end())
        visible_ptex.insert(hits[i].prim_id);
    }
    for (auto it = ptex_positions.begin(); it != ptex_positions.end();) {
      if (!visible_ptex.count(it->first)) it = ptex_positions.erase(it);
      else ++it;
    }

    if (keep_chunks) {
      RetainedChunk chunk;
      chunk.first = static_cast<uint32_t>(global_first);
      chunk.count = scene->ntris;
      chunk.positions = scene->flat_verts;
      chunk.indices = scene->flat_idx;
      chunk.scene = std::move(scene);
      retained.push_back(std::move(chunk));
    } else {
      lrt_tri_scene_free(scene->scene);
    }
    global_first += chunk_tris;
    ++chunk_count;
  }

  GpuTraceContinuation continuation;
  GpuTrianglePositions triangle_positions;
  if (!ptex_positions.empty()) {
    triangle_positions = [&ptex_positions](uint32_t id, Vec3 *positions) {
      auto it = ptex_positions.find(id);
      if (it == ptex_positions.end()) return false;
      std::copy(it->second.begin(), it->second.end(), positions);
      return true;
    };
  }
  if (keep_chunks) {
    triangle_positions = [&retained](uint32_t id, Vec3 *positions) {
      auto end = std::upper_bound(
          retained.begin(), retained.end(), id,
          [](uint32_t value, const RetainedChunk &chunk) { return value < chunk.first; });
      if (end == retained.begin()) return false;
      const auto &chunk = *--end;
      const size_t local = size_t(id - chunk.first);
      if (local >= chunk.count || local * 3u + 2u >= chunk.indices.size()) return false;
      for (size_t corner = 0; corner < 3; ++corner) {
        const size_t vertex = size_t(chunk.indices[local * 3u + corner]) * 3u;
        if (vertex + 2u >= chunk.positions.size()) return false;
        positions[corner] = {chunk.positions[vertex], chunk.positions[vertex + 1u],
                             chunk.positions[vertex + 2u]};
      }
      return true;
    };
    continuation = [&retained, &tracer](const std::vector<lrt_ray> &secondary,
                                        std::vector<lrt_hit> *secondary_hits) {
      secondary_hits->assign(secondary.size(), MissingHit());
      std::vector<lrt_hit> local_hits(secondary.size());
      for (const auto &chunk : retained) {
        std::fill(local_hits.begin(), local_hits.end(), MissingHit());
        std::string error;
        if (!tracer.trace(chunk.scene->scene, secondary, &local_hits, &error)) {
          std::cerr << tracer.name << " continuation trace failed: " << error << "\n";
          return false;
        }
        for (size_t ray = 0; ray < secondary.size(); ++ray) {
          const lrt_hit &hit = local_hits[ray];
          if (hit.prim_id != LRT_TRI_NO_HIT && hit.t < (*secondary_hits)[ray].t) {
            if (hit.prim_id >= chunk.count) return false;
            (*secondary_hits)[ray] = hit;
            (*secondary_hits)[ray].prim_id += chunk.first;
          }
        }
      }
      return true;
    };
  }
  const auto shade_t0 = std::chrono::steady_clock::now();
  const bool ok = ShadeAndWriteImage(opt, shade, rays, hits, w, h, spp,
                                     shade_materials ? &materials : nullptr,
                                     shade_materials ? &textures : nullptr, continuation,
                                     triangle_positions);
  free_retained();
  if (opt.stats) {
    std::cerr << "[gpu-stats] mesh chunks " << chunk_count << ", flatten+bvh " << flatten_s
              << " s, trace " << trace_s << " s, shade+write " << SecondsSince(shade_t0)
              << " s\n";
  }
  if (ok) {
    std::cerr << "triangles: " << shade.ntris << " (" << geos.size() << " meshes, "
              << chunk_count << " GPU chunks)\n";
    std::cerr << "backend: " << tracer.backend_label << " (compute trace"
              << (shade_materials ? ", OpenPBR preview" : "") << ")\n";
  }
  return ok;
}

}  // namespace lusdr
