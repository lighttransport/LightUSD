// SPDX-License-Identifier: Apache-2.0
// lusdrender -subd direct: catmullClark meshes traced as their limit surface.
//
// Each mesh job builds a tsd feature-adaptive patch table (bicubic Bezier
// patches, world space) while streaming; the cage triangles are still emitted
// (materials, primvars, GeomSubsets keep working off them) but with degenerate
// BVH geometry so they are never hit. After the flat stream the patches of all
// jobs form one lightrt Bezier-clipping scene (lightrt_c_subd.h); the
// integrator queries it next to the triangle BVH and reports a patch hit as a
// hit of the cage triangle holding the hit's face parameter.
#pragma once

#include <cstdint>
#include <vector>

#include "lusdr_math.hh"
#include "tsd/tinysubdiv.hh"

namespace lightusd {
class UsdPrim;
}

namespace lusdr {

// One mesh job's patches with job-local cage-triangle ids.
struct SubdCapture {
  bool active{false};
  bool left_handed{false};
  std::vector<float> bezier;  // 48 floats per patch (world space)
  std::vector<lightusd::tsd::PatchInfo> info;
  // Per base face: first emitted cage triangle (job-local, UINT32_MAX = none)
  // and the number of fan triangles emitted for it.
  std::vector<uint32_t> face_first_tri;
  std::vector<uint8_t> face_ntri;
  std::vector<uint32_t> face_corners;
  void Clear() { *this = SubdCapture(); }
};

// Set by StreamMeshJobs (flat path, -subd direct) around each job.
extern thread_local SubdCapture *t_subd_capture;

bool SubdDirectEnabled();

// Builds `cap` for a catmullClark prim from its WORLD-space points. Faces not
// in `face_mask` (GeomSubset job split) get no patches. Returns false when the
// prim is not traced directly (the caller then streams it as usual).
bool BuildSubdCapture(const lightusd::UsdPrim &prim, const std::vector<float> &wpoints,
                      const std::vector<uint32_t> &counts,
                      const std::vector<uint32_t> &indices, double time,
                      const std::vector<char> *face_mask, SubdCapture *cap);

// Accumulation over the flat stream (serial: StreamMeshJobs' job-order concat).
void SubdAccumReset();
void SubdAccumAppend(SubdCapture *cap, size_t global_tri_base);
// Builds the traced scene from the accumulated patches (replaces the previous
// one). Returns false on a build failure (reported on stderr).
bool SubdAccumFinalize(bool stats);

// GPU primary rays (-subd direct with -hip / -cuda / -vk / -vkr): the patch
// scene's primary hits for a frame are traced in one batch on the GPU before
// the CPU integrator runs; it then picks them up per (pixel, sample).
enum class SubdGpuBackend;
void SetSubdGpu(SubdGpuBackend backend, int device);
SubdGpuBackend GetSubdGpu();
struct CameraFrame;
// Traces the frame's GenerateCameraRays(camera, w, h, spp) rays. Returns false
// (after reporting) when the GPU is unavailable: the CPU kernel is used.
bool SubdGpuPrimaryPass(const CameraFrame &camera, int w, int h, int spp, bool stats);
void SubdGpuPrimaryClear();
void SubdGpuPrimaryReport();
// The integrator's current primary sample, (y * w + x) * spp + s; -1 = none.
void SubdSetPrimarySample(int64_t index);

}  // namespace lusdr
